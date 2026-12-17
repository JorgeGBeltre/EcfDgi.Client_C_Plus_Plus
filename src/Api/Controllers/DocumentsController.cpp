#include "Api/Controllers/DocumentsController.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <regex>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include <drogon/utils/Utilities.h>
#include <pqxx/pqxx>

#include "Api/AppServices.h"
#include "Api/JsonMapping.h"
#include "Api/Security/IdempotencyHandler.h"
#include "Application/Ecf/CanonicalXmlBuilder.h"
#include "Infrastructure/Dgii/EcfEnvironmentConfig.h"
#include "Infrastructure/EcfClient.h"
#include "Infrastructure/Persistence/RowMappers.h"
#include "Infrastructure/Security/EcfSecurityUtils.h"
#include "Infrastructure/Security/EcfXmlSigner.h"
#include "Infrastructure/Serialization/EcfXsdFileNameResolver.h"
#include "Shared/Common/Sys.h"

using namespace drogon;
using namespace ecf::infra;

namespace ecf::api {

namespace {

const std::unordered_set<std::string> NeverTransmittedStates = {
    "SequenceAllocated",
    "SigningFailed",
    "SchemaInvalid",
    "Unsigned"
};

const std::unordered_map<int, int> DgiiItbisSlots = {
    {18, 1},
    {16, 2},
    {0, 3}
};

const std::string TenantSourceTxnUniqueConstraint = "uq_ecf_documents_tenant_source_txn";
const auto MinimumUncertainAgeBeforeReconciliation = std::chrono::minutes(2);

HttpResponsePtr json(const Json::Value& body, HttpStatusCode code) {
    auto resp = HttpResponse::newHttpJsonResponse(body);
    resp->setStatusCode(code);
    return resp;
}

Json::Value err(const std::string& message) {
    Json::Value v;
    v["error"] = message;
    return v;
}

std::string cleanDigits(const std::string& s) {
    std::string out;
    for (char c : s) {
        if (std::isdigit(static_cast<unsigned char>(c))) out.push_back(c);
    }
    return out;
}

bool isValidUuid(const std::string& s) {
    if (s.size() != 36) return false;
    for (size_t i = 0; i < 36; ++i) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (s[i] != '-') return false;
        } else {
            if (!std::isxdigit(static_cast<unsigned char>(s[i]))) return false;
        }
    }
    return true;
}

bool hasAlpha(const std::string& s) {
    for (char c : s) {
        if (std::isalpha(static_cast<unsigned char>(c))) return true;
    }
    return false;
}

void applyCanonicalContent(domain::EcfDocument& doc,
                           const app::CanonicalDocumentDto& dto,
                           const std::string& editSequence,
                           const std::string& emisorRnc,
                           const std::string& emisorRazonSocial) {
    doc.editSequence = editSequence;
    doc.documentKind = dto.documentKind.empty() ? "Invoice" : dto.documentKind;
    if (dto.ncf.has_value()) doc.ncf = *dto.ncf;
    doc.rncEmisor = emisorRnc;
    doc.rncComprador = dto.header.rncComprador;
    double computedTotalDop = dto.totals.montoTotal;
    double computedItbisDop = dto.totals.montoItbis;
    doc.xmlContent = app::buildXmlFromCanonical(dto, doc.eNcf, emisorRnc, emisorRazonSocial, computedTotalDop, computedItbisDop);
    doc.totalAmount = computedTotalDop;
    doc.itbisAmount = computedItbisDop;
    doc.state = "SequenceAllocated";
}

std::string ambienteToString(domain::AmbienteEnum amb) {
    switch (amb) {
        case domain::AmbienteEnum::PreCertificacion: return "PreCertificacion";
        case domain::AmbienteEnum::Produccion: return "Produccion";
        case domain::AmbienteEnum::Certificacion: return "Certificacion";
        default: return "Certificacion";
    }
}

bool equalsThumbprintIgnoreCase(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::toupper(static_cast<unsigned char>(a[i])) !=
            std::toupper(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

bool isWorkerAuthorizedForDocumentRnc(const std::string& rnc,
                                      const std::string& tenantId,
                                      AppServices& services) {
    const std::string cleanRnc = cleanDigits(rnc);
    if (cleanRnc.empty()) return false;

    const std::string& allowedCsv = services.config().workerAllowedRncs;
    std::string trimmedCsv = allowedCsv;
    while (!trimmedCsv.empty() && std::isspace(static_cast<unsigned char>(trimmedCsv.front()))) trimmedCsv.erase(trimmedCsv.begin());
    while (!trimmedCsv.empty() && std::isspace(static_cast<unsigned char>(trimmedCsv.back()))) trimmedCsv.pop_back();

    if (!trimmedCsv.empty() && trimmedCsv != "*") {
        return EcfSecurityUtils::isWorkerRncListedInCsv(trimmedCsv, cleanRnc);
    }

    if (cleanRnc == cleanDigits(services.emisorOptions().rnc)) {
        return true;
    }

    const std::string& connStr = services.config().connectionString;
    if (connStr.empty() || connStr == "InMemory" || connStr == "inmemory") {
        return true;
    }

    try {
        pqxx::connection conn(connStr);
        pqxx::nontransaction n(conn);
        pqxx::result r;
        if (!tenantId.empty() && tenantId != "default" && tenantId != "default-tenant") {
            r = n.exec_params(
                "SELECT 1 FROM \"Tenants\" "
                "WHERE REPLACE(REPLACE(\"Rnc\", '-', ''), ' ', '') = $1 "
                "  AND (\"Code\" = $2 OR \"Id\"::text = $2) "
                "  AND \"IsActive\" = true "
                "  AND COALESCE(\"IsDeleted\", false) = false "
                "LIMIT 1;",
                cleanRnc, tenantId);
        } else {
            r = n.exec_params(
                "SELECT 1 FROM \"Tenants\" "
                "WHERE REPLACE(REPLACE(\"Rnc\", '-', ''), ' ', '') = $1 "
                "  AND \"IsActive\" = true "
                "  AND COALESCE(\"IsDeleted\", false) = false "
                "LIMIT 1;",
                cleanRnc);
        }
        return !r.empty();
    } catch (...) {
        return false;
    }
}

std::shared_ptr<domain::IEcfXmlSigner> resolveSigner(
    const std::string& tenantId,
    const std::string& rncEmisor,
    const std::optional<app::CanonicalCertificateDto>& certDto,
    bool isDefaultFallback,
    AppServices& services,
    domain::AmbienteEnum ambiente = domain::AmbienteEnum::Certificacion) {
    if (isDefaultFallback) {
        return services.signer();
    }

    std::shared_ptr<domain::IEcfXmlSigner> registeredTenantSigner;
    if (services.tenantSignerResolver() && !rncEmisor.empty()) {
        registeredTenantSigner = services.tenantSignerResolver()->resolveTenantSignerOnly(rncEmisor, tenantId);
    }

    if (certDto.has_value() && certDto->certificateBase64.has_value() && !certDto->certificateBase64->empty()) {
        try {
            if (certDto->certificateBase64->size() <= 3 * 1024 * 1024) {
                std::string pwd = certDto->password.value_or("");
                std::string fpKey = drogon::utils::getSha256(
                    tenantId + ":" + rncEmisor + ":" + pwd + ":" + *certDto->certificateBase64);
                static std::mutex cacheMtx;
                struct CachedSignerEntry {
                    std::shared_ptr<domain::IEcfXmlSigner> signer;
                    std::chrono::steady_clock::time_point expiresAt;
                };
                static std::unordered_map<std::string, CachedSignerEntry> pkcs12Cache;
                auto now = std::chrono::steady_clock::now();
                {
                    std::lock_guard<std::mutex> lk(cacheMtx);
                    auto it = pkcs12Cache.find(fpKey);
                    if (it != pkcs12Cache.end() && it->second.expiresAt > now) {
                        if (ambiente != domain::AmbienteEnum::Produccion ||
                            !registeredTenantSigner ||
                            registeredTenantSigner->thumbprint().empty() ||
                            equalsThumbprintIgnoreCase(it->second.signer->thumbprint(), registeredTenantSigner->thumbprint())) {
                            return it->second.signer;
                        }
                    }
                }

                auto rawBytes = drogon::utils::base64Decode(*certDto->certificateBase64);
                if (rawBytes.size() <= 2 * 1024 * 1024) {
                    std::vector<unsigned char> bytes(rawBytes.begin(), rawBytes.end());
                    auto loadedSigner = std::make_shared<infra::EcfXmlSigner>(bytes, pwd, rncEmisor);
                    bool thumbprintAllowed = (ambiente != domain::AmbienteEnum::Produccion ||
                                              !registeredTenantSigner ||
                                              registeredTenantSigner->thumbprint().empty() ||
                                              equalsThumbprintIgnoreCase(loadedSigner->thumbprint(), registeredTenantSigner->thumbprint()));
                    if (thumbprintAllowed && (rncEmisor.empty() || loadedSigner->validateCertificateSn(rncEmisor))) {
                        std::lock_guard<std::mutex> lk(cacheMtx);
                        if (pkcs12Cache.size() >= 128) {
                            for (auto it = pkcs12Cache.begin(); it != pkcs12Cache.end();) {
                                if (it->second.expiresAt <= now) {
                                    it = pkcs12Cache.erase(it);
                                } else {
                                    ++it;
                                }
                            }
                            if (pkcs12Cache.size() >= 128) {
                                auto oldest = std::min_element(
                                    pkcs12Cache.begin(), pkcs12Cache.end(),
                                    [](const auto& a, const auto& b) {
                                        return a.second.expiresAt < b.second.expiresAt;
                                    });
                                if (oldest != pkcs12Cache.end()) {
                                    pkcs12Cache.erase(oldest);
                                }
                            }
                        }
                        if (pkcs12Cache.size() < 128) {
                            pkcs12Cache[fpKey] = CachedSignerEntry{
                                loadedSigner, now + std::chrono::minutes(15)};
                        }
                        return loadedSigner;
                    }
                }
            }
        } catch (...) {
        }
    }

    if (registeredTenantSigner && registeredTenantSigner != services.signer()) {
        return registeredTenantSigner;
    }

    std::string defaultCertDir = "/app/certificates";
    const char* envCertPwd = std::getenv("ECF_CERTIFICATE_PASSWORD");
    std::string defaultCertPwd = envCertPwd ? envCertPwd : "";
    static const std::regex safeTenantRgx(R"(^[a-zA-Z0-9_-]{1,100}$)");
    static const std::regex safeRncRgx(R"(^\d{9,11}$)");

    if (std::regex_match(tenantId, safeTenantRgx)) {
        std::string tenantCertFile = defaultCertDir + "/" + tenantId + ".pfx";
        std::ifstream tf(tenantCertFile);
        if (tf.good()) {
            std::string pwd = (certDto.has_value() && certDto->password.has_value()) ? *certDto->password : defaultCertPwd;
            try {
                return std::make_shared<infra::EcfXmlSigner>(tenantCertFile, pwd);
            } catch (...) {}
        }
    }

    if (std::regex_match(rncEmisor, safeRncRgx)) {
        std::string rncCertFile = defaultCertDir + "/" + rncEmisor + ".pfx";
        std::ifstream rf(rncCertFile);
        if (rf.good()) {
            std::string pwd = (certDto.has_value() && certDto->password.has_value()) ? *certDto->password : defaultCertPwd;
            try {
                return std::make_shared<infra::EcfXmlSigner>(rncCertFile, pwd);
            } catch (...) {}
        }
    }

    return services.signer();
}

std::shared_ptr<domain::IEcfClient> resolveEcfClient(
    const std::string& rncEmisor,
    std::shared_ptr<domain::IEcfXmlSigner> signer,
    domain::AmbienteEnum ambiente,
    bool isDefaultFallback,
    AppServices& services) {
    if (isDefaultFallback || (signer == services.signer() &&
        rncEmisor == services.emisorOptions().rnc &&
        ambiente == services.ecfClientOptions().toAmbiente(services.ecfClientOptions().environment))) {
        return services.ecfClient();
    }

    domain::EcfClientOptions tenantOptions;
    tenantOptions.rncEmisor = rncEmisor;
    switch (ambiente) {
        case domain::AmbienteEnum::PreCertificacion: tenantOptions.environment = domain::EcfEnvironment::Test; break;
        case domain::AmbienteEnum::Certificacion: tenantOptions.environment = domain::EcfEnvironment::Cert; break;
        case domain::AmbienteEnum::Produccion: tenantOptions.environment = domain::EcfEnvironment::Prod; break;
    }
    tenantOptions.mode = domain::IntegrationMode::DgiiDirect;
    tenantOptions.validateSchemasLocal = services.ecfClientOptions().validateSchemasLocal;
    tenantOptions.xsdDirectoryPath = services.ecfClientOptions().xsdDirectoryPath;

    return std::make_shared<infra::EcfClient>(tenantOptions, nullptr, services.cacheService(), services.schemaValidator(), signer);
}

HttpResponsePtr signAndSend(domain::EcfDocument& doc, AppServices::Scope& scope, AppServices& services,
                            std::shared_ptr<domain::IEcfXmlSigner> effectiveSigner = nullptr,
                            std::shared_ptr<domain::IEcfClient> effectiveClient = nullptr,
                            const app::CanonicalDocumentDto* dto = nullptr,
                            bool isDefaultFallback = true,
                            const std::string& emisorRazonSocial = "") {
    auto signer = effectiveSigner ? effectiveSigner : services.signer();
    auto client = effectiveClient ? effectiveClient : services.ecfClient();

    std::string signedXml;
    try {
        signedXml = signer->signXml(doc.xmlContent, doc.rncEmisor);
        std::string secCode = EcfSecurityUtils::calcularCodigoSeguridad(signedXml);

        doc.signedXmlContent = signedXml;
        doc.securityCode = secCode;
        doc.state = "AwaitingTransmission";
    } catch (const std::exception& ex) {
        doc.state = "SigningFailed";
        doc.signedXmlContent = doc.xmlContent;
        scope.docs->update(doc);
        scope.uow->saveChanges();
        return json(err(std::string("Error al firmar digitalmente el XML de e-CF: ") + ex.what()), k500InternalServerError);
    }

    const auto& ecfOpts = services.ecfClientOptions();
    if (ecfOpts.validateSchemasLocal) {
        auto xsdResult = services.schemaValidator()->validate(signedXml);
        if (!xsdResult.isValid) {
            doc.state = "SchemaInvalid";
            scope.docs->update(doc);
            scope.uow->saveChanges();
            Json::Value details(Json::arrayValue);
            for (const auto& error : xsdResult.errors) details.append(error);
            Json::Value responseObj;
            responseObj["error"] = "El XML firmado no es válido contra el esquema DGII (validación local, antes de enviar a DGII).";
            responseObj["details"] = details;
            return json(responseObj, k400BadRequest);
        }
    }

    if (signer->usesFallbackCertificate()) {
        doc.state = "Unsigned";
        doc.signedXmlContent = std::nullopt;
        doc.securityCode = std::nullopt;
        scope.docs->update(doc);
        scope.uow->saveChanges();
        Json::Value out;
        out["documentId"] = doc.id;
        out["eNcf"] = doc.eNcf;
        out["state"] = doc.state;
        out["trackId"] = Json::nullValue;
        out["securityCode"] = Json::nullValue;
        out["signedXml"] = Json::nullValue;
        out["dgiiResponse"] = doc.dgiiResponseXml.value_or("Certificado digital de producción no configurado para el tenant. Comprobante no firmado.");
        out["error"] = "Certificado digital de producción no configurado para el tenant. Comprobante no firmado.";
        return json(out, k422UnprocessableEntity);
    }

    scope.docs->update(doc);
    scope.uow->saveChanges();

    try {
        bool isRfce = (doc.eNcf.rfind("E32", 0) == 0 || doc.eNcf.rfind("e32", 0) == 0) && doc.totalAmount < 250000.0;
        if (isRfce) {
            std::string defaultRazon = !emisorRazonSocial.empty() ? emisorRazonSocial : services.emisorOptions().razonSocial;
            if (defaultRazon.empty()) defaultRazon = "EMPRESA EMISORA";

            std::string emisorRazon = (!isDefaultFallback && dto && !dto->header.razonSocialEmisor.empty())
                ? dto->header.razonSocialEmisor
                : defaultRazon;

            std::string rfceXml = app::buildRfceXml(doc, dto, emisorRazon);
            std::string signedRfce = signer->signXml(rfceXml, doc.rncEmisor);
            std::string rfceFileName = doc.rncEmisor + doc.eNcf + ".xml";

            auto rfceResp = client->sendRfce(signedRfce, rfceFileName);

            std::string estadoTrim = rfceResp.estado;
            while (!estadoTrim.empty() && std::isspace(static_cast<unsigned char>(estadoTrim.front()))) estadoTrim.erase(estadoTrim.begin());
            while (!estadoTrim.empty() && std::isspace(static_cast<unsigned char>(estadoTrim.back()))) estadoTrim.pop_back();

            std::string lowerEstado = estadoTrim;
            std::transform(lowerEstado.begin(), lowerEstado.end(), lowerEstado.begin(), ::tolower);

            if (rfceResp.codigo == 1 || lowerEstado == "aceptado" || lowerEstado == "aceptado condicional") {
                doc.trackId = doc.securityCode;
                doc.state = "AcceptedByDgii";
                doc.sentToDgiiAt = sys::utcNowIso();
                doc.dgiiResponseXml = "Aceptado por DGII (RecepcionFC): " + (rfceResp.estado.empty() ? "Aceptado" : rfceResp.estado);
            } else {
                doc.state = "RejectedByDgii";
                std::string errors;
                if (!rfceResp.mensajes.empty()) {
                    for (size_t i = 0; i < rfceResp.mensajes.size(); ++i) {
                        if (i > 0) errors += "; ";
                        errors += "[" + rfceResp.mensajes[i].codigo + "] " + rfceResp.mensajes[i].valor;
                    }
                } else {
                    errors = !rfceResp.estado.empty() ? rfceResp.estado : "Rechazado por RecepcionFC";
                }
                doc.dgiiResponseXml = errors;
            }
        } else {
            std::string fileName = doc.rncEmisor + doc.eNcf + ".xml";
            auto response = client->sendEcf(doc.signedXmlContent.value(), fileName);
            if (!response.trackId.empty()) {
                doc.trackId = response.trackId;
                doc.state = "Signed";
                doc.sentToDgiiAt = sys::utcNowIso();

                try {
                    auto resultado = client->consultarResultado(*doc.trackId);
                    std::string estadoCheck = resultado.estado;
                    while (!estadoCheck.empty() && std::isspace(static_cast<unsigned char>(estadoCheck.front()))) estadoCheck.erase(estadoCheck.begin());
                    while (!estadoCheck.empty() && std::isspace(static_cast<unsigned char>(estadoCheck.back()))) estadoCheck.pop_back();
                    std::string lowerCheck = estadoCheck;
                    std::transform(lowerCheck.begin(), lowerCheck.end(), lowerCheck.begin(), ::tolower);
                    if (lowerCheck == "en proceso") {
                        std::this_thread::sleep_for(std::chrono::milliseconds(350));
                        resultado = client->consultarResultado(*doc.trackId);
                    }
                    if (!resultado.estado.empty()) {
                        std::string estado = resultado.estado;
                        while (!estado.empty() && std::isspace(static_cast<unsigned char>(estado.front()))) estado.erase(estado.begin());
                        while (!estado.empty() && std::isspace(static_cast<unsigned char>(estado.back()))) estado.pop_back();

                        std::string lowerEstado = estado;
                        std::transform(lowerEstado.begin(), lowerEstado.end(), lowerEstado.begin(), ::tolower);

                        if (lowerEstado == "aceptado" || lowerEstado == "aceptado condicional") {
                            doc.state = "AcceptedByDgii";
                            doc.dgiiResponseXml = "Aceptado por DGII: " + estado;
                            doc.lastStatusCheckAt = sys::utcNowIso();
                            doc.statusCheckAttempts = std::max(1, doc.statusCheckAttempts + 1);
                        } else if (lowerEstado == "rechazado") {
                            doc.state = "RejectedByDgii";
                            std::string errors = "Rechazado por DGII";
                            if (!resultado.mensajes.empty()) {
                                errors = "";
                                for (size_t i = 0; i < resultado.mensajes.size(); ++i) {
                                    if (i > 0) errors += "; ";
                                    errors += "[" + resultado.mensajes[i].codigo + "] " + resultado.mensajes[i].valor;
                                }
                            }
                            doc.dgiiResponseXml = errors;
                            doc.lastStatusCheckAt = sys::utcNowIso();
                            doc.statusCheckAttempts = std::max(1, doc.statusCheckAttempts + 1);
                        }
                    }
                } catch (...) {
                }
            } else {
                std::string err = response.error.value_or(response.mensaje.value_or(""));
                if (!err.empty()) {
                    doc.state = "RejectedByDgii";
                    doc.dgiiResponseXml = err;
                } else {
                    doc.state = "Uncertain";
                    doc.dgiiResponseXml = "Transmisión incierta: DGII no devolvió trackId ni mensaje de rechazo.";
                }
            }
        }
    } catch (...) {
        doc.state = "Uncertain";
    }

    try {
        scope.docs->update(doc);
        scope.uow->saveChanges();
    } catch (...) {

        try {
            auto retryScope = services.makeScope(nullptr);
            retryScope.docs->update(doc);
            retryScope.uow->saveChanges();
        } catch (...) {

        }
    }

    Json::Value out;
    out["documentId"] = doc.id;
    out["eNcf"] = doc.eNcf;
    out["state"] = doc.state;
    out["totalAmount"] = doc.totalAmount;
    out["itbisAmount"] = doc.itbisAmount;
    out["trackId"] = doc.trackId.has_value() ? Json::Value(*doc.trackId) : Json::nullValue;
    out["securityCode"] = doc.securityCode.has_value() ? Json::Value(*doc.securityCode) : Json::nullValue;
    out["signedXml"] = doc.signedXmlContent.has_value() ? Json::Value(*doc.signedXmlContent) : Json::nullValue;
    out["dgiiResponse"] = doc.dgiiResponseXml.has_value() ? Json::Value(*doc.dgiiResponseXml) : Json::nullValue;
    out["dgiiResponseXml"] = doc.dgiiResponseXml.has_value() ? Json::Value(*doc.dgiiResponseXml) : Json::nullValue;

    if (doc.state == "AcceptedByDgii") {
        return json(out, k200OK);
    } else if (doc.state == "Signed") {
        return json(out, k202Accepted);
    } else if (doc.state == "RejectedByDgii") {
        out["error"] = doc.dgiiResponseXml.value_or("Rechazado por DGII");
        return json(out, k422UnprocessableEntity);
    } else if (doc.state == "AwaitingTransmission") {
        return json(out, k409Conflict);
    } else if (doc.state == "Uncertain") {
        out["error"] = doc.dgiiResponseXml.value_or("Transmisión incierta a DGII.");
        return json(out, k503ServiceUnavailable);
    }
    return json(out, k202Accepted);
}

HttpResponsePtr reconcileUncertain(domain::EcfDocument& doc,
                                   const app::CanonicalDocumentDto& dto,
                                   const std::string& editSequence,
                                   AppServices::Scope& scope,
                                   AppServices& services,
                                   const std::string& emisorRnc,
                                   const std::string& emisorRazonSocial,
                                   std::shared_ptr<domain::IEcfXmlSigner> effectiveSigner = nullptr,
                                   std::shared_ptr<domain::IEcfClient> effectiveClient = nullptr,
                                   bool isDefaultFallback = true) {
    auto client = effectiveClient ? effectiveClient : services.ecfClient();

    std::string timestampStr = doc.updatedAt.value_or(doc.createdAt);
    if (!timestampStr.empty()) {
        auto docTime = sys::parseIsoUtc(timestampStr);
        if (docTime != std::chrono::system_clock::time_point{}) {
            auto now = std::chrono::system_clock::now();
            if (now - docTime < MinimumUncertainAgeBeforeReconciliation) {
                Json::Value out;
                out["documentId"] = doc.id;
                out["eNcf"] = doc.eNcf;
                out["state"] = doc.state;
                out["trackId"] = doc.trackId.has_value() ? Json::Value(*doc.trackId) : Json::nullValue;
                out["securityCode"] = doc.securityCode.has_value() ? Json::Value(*doc.securityCode) : Json::nullValue;
                out["signedXml"] = doc.signedXmlContent.has_value() ? Json::Value(*doc.signedXmlContent) : Json::nullValue;
                out["dgiiResponse"] = doc.dgiiResponseXml.has_value() ? Json::Value(*doc.dgiiResponseXml) : Json::nullValue;
                return json(out, doc.state == "Signed" ? k202Accepted : k409Conflict);
            }
        }
    }

    domain::ConsultaEstadoResponse status;
    bool querySucceeded = false;
    try {
        status = client->consultarEstado(doc.rncEmisor, doc.eNcf);
        querySucceeded = true;
    } catch (...) {
        querySucceeded = false;
    }

    if (!querySucceeded) {
        Json::Value out;
        out["documentId"] = doc.id;
        out["eNcf"] = doc.eNcf;
        out["state"] = doc.state;
        out["trackId"] = doc.trackId.has_value() ? Json::Value(*doc.trackId) : Json::nullValue;
        out["securityCode"] = doc.securityCode.has_value() ? Json::Value(*doc.securityCode) : Json::nullValue;
        out["signedXml"] = doc.signedXmlContent.has_value() ? Json::Value(*doc.signedXmlContent) : Json::nullValue;
        out["dgiiResponse"] = doc.dgiiResponseXml.has_value() ? Json::Value(*doc.dgiiResponseXml) : Json::nullValue;
        out["error"] = "Fallo de comunicación al consultar estado en DGII. Documento permanece en estado incierto.";
        return json(out, k503ServiceUnavailable);
    }

    std::string estadoTrim = status.estado;
    while (!estadoTrim.empty() && std::isspace(static_cast<unsigned char>(estadoTrim.front()))) estadoTrim.erase(estadoTrim.begin());
    while (!estadoTrim.empty() && std::isspace(static_cast<unsigned char>(estadoTrim.back()))) estadoTrim.pop_back();

    bool isNotFound = (estadoTrim == "No encontrado" || estadoTrim == "no encontrado");
    if (!isNotFound && !estadoTrim.empty()) {
        std::string lowerEstado = estadoTrim;
        std::transform(lowerEstado.begin(), lowerEstado.end(), lowerEstado.begin(), ::tolower);

        if (!doc.trackId.has_value() || doc.trackId->empty()) {
            try {
                auto trackDetails = client->consultarTrackIds(doc.rncEmisor, doc.eNcf);
                if (!trackDetails.empty() && !trackDetails.front().trackId.empty()) {
                    doc.trackId = trackDetails.front().trackId;
                }
            } catch (...) {

            }
        }

        if (!doc.sentToDgiiAt.has_value() || doc.sentToDgiiAt->empty()) {
            doc.sentToDgiiAt = !status.fechaEmision.empty() ? status.fechaEmision : sys::utcNowIso();
        }

        if (lowerEstado == "aceptado" || lowerEstado == "aceptado condicional") {
            doc.state = "AcceptedByDgii";
            doc.dgiiResponseXml = "Aceptado por DGII (Reconciliado): " + estadoTrim;
        } else if (lowerEstado == "rechazado") {
            doc.state = "RejectedByDgii";
            doc.dgiiResponseXml = "Rechazado por DGII (Reconciliado): " + estadoTrim;
        } else {
            doc.state = "Signed";
            doc.dgiiResponseXml = "En proceso en DGII: " + estadoTrim;
        }

        scope.docs->update(doc);
        scope.uow->saveChanges();
        Json::Value out;
        out["documentId"] = doc.id;
        out["eNcf"] = doc.eNcf;
        out["state"] = doc.state;
        out["trackId"] = doc.trackId.has_value() ? Json::Value(*doc.trackId) : Json::nullValue;
        out["securityCode"] = doc.securityCode.has_value() ? Json::Value(*doc.securityCode) : Json::nullValue;
        out["signedXml"] = doc.signedXmlContent.has_value() ? Json::Value(*doc.signedXmlContent) : Json::nullValue;
        out["dgiiResponse"] = doc.dgiiResponseXml.has_value() ? Json::Value(*doc.dgiiResponseXml) : Json::nullValue;
        if (doc.state == "AcceptedByDgii") {
            return json(out, k200OK);
        } else if (doc.state == "Signed") {
            return json(out, k202Accepted);
        } else if (doc.state == "RejectedByDgii") {
            out["error"] = doc.dgiiResponseXml.value_or("Rechazado por DGII (Reconciliado)");
            return json(out, k422UnprocessableEntity);
        }
        return json(out, k202Accepted);
    }

    applyCanonicalContent(doc, dto, editSequence, emisorRnc, emisorRazonSocial);
    scope.docs->update(doc);
    scope.uow->saveChanges();
    return signAndSend(doc, scope, services, effectiveSigner, effectiveClient, &dto, isDefaultFallback, emisorRazonSocial);
}

bool startsWithNoCase(const std::string& s, const std::string& prefix) {
    if (s.size() < prefix.size()) return false;
    for (size_t i = 0; i < prefix.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(s[i])) != std::tolower(static_cast<unsigned char>(prefix[i]))) {
            return false;
        }
    }
    return true;
}

bool modifiesRncMandatoryVoucher(const std::string& rawRef) {
    if (rawRef.empty()) return false;
    std::string norm = app::normalizeNcfReference(rawRef);
    return startsWithNoCase(rawRef, "E31") || startsWithNoCase(norm, "E31") || startsWithNoCase(norm, "B01") ||
           startsWithNoCase(rawRef, "E41") || startsWithNoCase(norm, "E41") || startsWithNoCase(norm, "B11") ||
           startsWithNoCase(rawRef, "E45") || startsWithNoCase(norm, "E45") || startsWithNoCase(norm, "B15");
}

bool modifiesExportVoucher(const std::string& rawRef) {
    if (rawRef.empty()) return false;
    std::string norm = app::normalizeNcfReference(rawRef);
    return startsWithNoCase(rawRef, "E46") || startsWithNoCase(norm, "E46") || startsWithNoCase(norm, "B16");
}

bool modifiesGastosMenoresVoucher(const std::string& rawRef) {
    if (rawRef.empty()) return false;
    std::string norm = app::normalizeNcfReference(rawRef);
    return startsWithNoCase(rawRef, "E43") || startsWithNoCase(norm, "E43") || startsWithNoCase(norm, "B13");
}

std::string extractXmlTagText(const std::string& xml, const std::string& tagName) {
    if (xml.empty()) return "";
    std::string openTag = "<" + tagName + ">";
    std::string closeTag = "</" + tagName + ">";
    size_t start = xml.find(openTag);
    if (start == std::string::npos) return "";
    start += openTag.size();
    size_t end = xml.find(closeTag, start);
    if (end == std::string::npos || end <= start) return "";
    std::string val = xml.substr(start, end - start);
    while (!val.empty() && std::isspace(static_cast<unsigned char>(val.front()))) val.erase(val.begin());
    while (!val.empty() && std::isspace(static_cast<unsigned char>(val.back()))) val.pop_back();
    return val;
}

std::optional<std::string> resolveAndValidateNoteBuyerIdentifiers(app::CanonicalDocumentDto& dto,
                                                                  AppServices::Scope& scope,
                                                                  const std::string& effectiveRnc,
                                                                  const std::string& ambStr) {
    if (dto.tipoComprobante != "E34" && dto.tipoComprobante != "E33") {
        return std::nullopt;
    }
    std::string rawRef = dto.references.correctsENcf;
    while (!rawRef.empty() && std::isspace(static_cast<unsigned char>(rawRef.front()))) rawRef.erase(rawRef.begin());
    while (!rawRef.empty() && std::isspace(static_cast<unsigned char>(rawRef.back()))) rawRef.pop_back();
    if (rawRef.empty() || modifiesGastosMenoresVoucher(rawRef)) {
        return std::nullopt;
    }

    std::optional<domain::EcfDocument> modifiedDoc;
    if (startsWithNoCase(rawRef, "E")) {
        try {
            auto candidate = scope.docs->getByENcf(rawRef);
            if (candidate.has_value() &&
                candidate->rncEmisor == effectiveRnc &&
                (!candidate->ambiente.has_value() || *candidate->ambiente == ambStr) &&
                candidate->state != "RejectedByDgii") {
                modifiedDoc = candidate;
            }
        } catch (...) {}
    }

    std::string origXml = modifiedDoc.has_value()
        ? modifiedDoc->signedXmlContent.value_or(modifiedDoc->xmlContent)
        : "";
    std::string origXmlRnc = extractXmlTagText(origXml, "RNCComprador");
    std::string origXmlForeignId = extractXmlTagText(origXml, "IdentificadorExtranjero");

    if (modifiesRncMandatoryVoucher(rawRef) || !origXmlRnc.empty()) {
        dto.header.identificadorExtranjero = std::nullopt;
        std::string incomingRawRnc = dto.header.rncComprador;
        bool incomingHasAlpha = hasAlpha(incomingRawRnc);
        std::string incomingDigits = incomingHasAlpha ? "" : cleanDigits(incomingRawRnc);
        if (incomingDigits.length() != 9 && incomingDigits.length() != 11) {
            std::string fallbackSource = !origXmlRnc.empty()
                ? origXmlRnc
                : (modifiedDoc.has_value() ? modifiedDoc->rncComprador.value_or("") : "");
            std::string fallbackDigits = cleanDigits(fallbackSource);
            if (fallbackDigits.length() == 9 || fallbackDigits.length() == 11) {
                incomingDigits = fallbackDigits;
            }
        }
        if (incomingDigits.length() != 9 && incomingDigits.length() != 11) {
            return "[Rechazado] [1381] El campo RNCComprador del área Comprador de la sección Encabezado es obligatorio para " +
                   dto.tipoComprobante + " que modifica el comprobante '" + rawRef +
                   "'. Debe registrar un RNC (9 dígitos) o Cédula (11 dígitos) válido.";
        }
        dto.header.rncComprador = incomingDigits;
        return std::nullopt;
    }

    if (modifiesExportVoucher(rawRef) || (!origXmlForeignId.empty() && origXmlRnc.empty())) {
        dto.header.rncComprador.clear();
        if (!origXmlForeignId.empty()) {
            dto.header.identificadorExtranjero = origXmlForeignId;
        } else if (!dto.header.identificadorExtranjero.has_value() || dto.header.identificadorExtranjero->empty()) {
            dto.header.identificadorExtranjero = "EXTRANJERO";
        }
        return std::nullopt;
    }

    std::string rawRnc = dto.header.rncComprador;
    bool rncHasAlpha = hasAlpha(rawRnc);
    std::string cleanRnc = cleanDigits(rawRnc);
    std::string rawForeign = dto.header.identificadorExtranjero.value_or("");
    if (!rncHasAlpha && (cleanRnc.length() == 9 || cleanRnc.length() == 11) && !rawForeign.empty()) {
        std::string foreignDigits = cleanDigits(rawForeign);
        if (foreignDigits == cleanRnc || !hasAlpha(rawForeign)) {
            dto.header.identificadorExtranjero = std::nullopt;
        }
    }

    std::string normRef = app::normalizeNcfReference(rawRef);
    bool modifiesPagosExterior = startsWithNoCase(rawRef, "E47") || startsWithNoCase(normRef, "E47") || startsWithNoCase(normRef, "B17");
    if (!modifiesPagosExterior) {
        auto currRes = app::resolveCanonicalCurrency(dto.currency);
        double totalDop = std::round(dto.totals.montoTotal * currRes.exchangeRate * 100.0) / 100.0;
        if (totalDop >= 250000.0) {
            bool hasValidRnc = !rncHasAlpha && (cleanRnc.length() == 9 || cleanRnc.length() == 11);
            bool hasValidForeign = (dto.header.identificadorExtranjero.has_value() && !dto.header.identificadorExtranjero->empty()) || rncHasAlpha;
            if (!hasValidRnc && !hasValidForeign) {
                return "[Rechazado] [1381] El campo RNCComprador (o IdentificadorExtranjero) del área Comprador de la sección Encabezado es obligatorio para " +
                       dto.tipoComprobante + " con MontoTotal >= RD$250,000.00.";
            }
        }
    }

    return std::nullopt;
}

std::optional<std::string> resolveAndValidateNoteModificationMetadata(app::CanonicalDocumentDto& dto,
                                                                      AppServices::Scope& scope,
                                                                      const std::string& effectiveTenantId,
                                                                      const std::string& effectiveRnc,
                                                                      const std::string& ambStr) {
    std::string rawRef = dto.references.correctsENcf;
    while (!rawRef.empty() && std::isspace(static_cast<unsigned char>(rawRef.front()))) rawRef.erase(rawRef.begin());
    while (!rawRef.empty() && std::isspace(static_cast<unsigned char>(rawRef.back()))) rawRef.pop_back();

    std::string origXml;
    std::optional<std::string> origReceiptDate = std::nullopt;
    if (!rawRef.empty() && startsWithNoCase(rawRef, "E")) {
        try {
            auto candidate = scope.docs->getByENcf(rawRef);
            if (candidate.has_value() &&
                (candidate->tenantId == effectiveTenantId || candidate->rncEmisor == effectiveRnc) &&
                (!candidate->ambiente.has_value() || *candidate->ambiente == ambStr) &&
                candidate->state != "RejectedByDgii") {
                origXml = candidate->signedXmlContent.value_or(candidate->xmlContent);
                origReceiptDate = candidate->receiptDate;
            }
        } catch (...) {}
    }

    return app::resolveNoteModificationMetadata(dto, origXml, origReceiptDate);
}

HttpResponsePtr handleExistingDocument(domain::EcfDocument& existingDoc,
                                       app::CanonicalDocumentDto& dto,
                                       const std::string& editSequence,
                                       AppServices::Scope& scope,
                                       AppServices& services,
                                       const std::string& emisorRnc,
                                       const std::string& emisorRazonSocial,
                                       std::shared_ptr<domain::IEcfXmlSigner> effectiveSigner = nullptr,
                                       std::shared_ptr<domain::IEcfClient> effectiveClient = nullptr,
                                       const std::string& tenantId = "default-tenant",
                                       domain::AmbienteEnum ambiente = domain::AmbienteEnum::Certificacion,
                                       bool isDefaultFallback = true) {
    if (NeverTransmittedStates.count(existingDoc.state)) {
        applyCanonicalContent(existingDoc, dto, editSequence, emisorRnc, emisorRazonSocial);
        scope.docs->update(existingDoc);
        scope.uow->saveChanges();
        return signAndSend(existingDoc, scope, services, effectiveSigner, effectiveClient, &dto, isDefaultFallback, emisorRazonSocial);
    }

    if (existingDoc.state == "Uncertain" || existingDoc.state == "AwaitingTransmission") {
        return reconcileUncertain(existingDoc, dto, editSequence, scope, services, emisorRnc, emisorRazonSocial, effectiveSigner, effectiveClient, isDefaultFallback);
    }

    if (existingDoc.state == "RejectedByDgii") {
        std::string ambStr = ambienteToString(ambiente);
        auto buyerErr = resolveAndValidateNoteBuyerIdentifiers(dto, scope, emisorRnc, ambStr);
        if (buyerErr.has_value()) {
            return json(err(*buyerErr), k400BadRequest);
        }
        auto modMetaErr = resolveAndValidateNoteModificationMetadata(dto, scope, tenantId, emisorRnc, ambStr);
        if (modMetaErr.has_value()) {
            return json(err(*modMetaErr), k400BadRequest);
        }
        auto currInfo = app::resolveCanonicalCurrency(dto.currency);
        double incomingTotalDop = std::round(dto.totals.montoTotal * currInfo.exchangeRate * 100.0) / 100.0;
        if (dto.tipoComprobante == "E34" && !dto.references.correctsENcf.empty()) {
            try {
                auto modDoc = scope.docs->getByENcf(dto.references.correctsENcf);
                if (modDoc.has_value() &&
                    (modDoc->tenantId == tenantId || modDoc->rncEmisor == emisorRnc) &&
                    (!modDoc->ambiente.has_value() || *modDoc->ambiente == ambStr) &&
                    modDoc->state != "RejectedByDgii" &&
                    modDoc->totalAmount > 0.0 &&
                    incomingTotalDop > modDoc->totalAmount + 0.05) {
                    return json(err("Regla DGII [615]: El monto total de la Nota de Crédito Electrónica no puede ser mayor al monto total del NCF modificado (" + dto.references.correctsENcf + ")."), k400BadRequest);
                }
            } catch (...) {}
        }
        std::string prevResp = existingDoc.dgiiResponseXml.value_or("");
        std::string prevXml = existingDoc.signedXmlContent.value_or(existingDoc.xmlContent);
        if (app::isDuplicateRule156RejectedRetry(dto, prevResp, prevXml)) {
            Json::Value rejBody;
            rejBody["error"] = prevResp;
            rejBody["documentId"] = existingDoc.id;
            rejBody["eNcf"] = existingDoc.eNcf;
            rejBody["state"] = existingDoc.state;
            return json(rejBody, k400BadRequest);
        }
        if ((prevResp.find("[615]") != std::string::npos ||
             prevResp.find("no puede ser mayor al monto total") != std::string::npos) &&
            std::abs(incomingTotalDop - existingDoc.totalAmount) <= 0.05) {
            Json::Value rejBody;
            rejBody["error"] = prevResp;
            rejBody["documentId"] = existingDoc.id;
            rejBody["eNcf"] = existingDoc.eNcf;
            rejBody["state"] = existingDoc.state;
            return json(rejBody, k400BadRequest);
        }

        std::string sequenceScope = isDefaultFallback ? "default-tenant" : (tenantId + ":" + ambienteToString(ambiente));
        std::string newEncf = services.sequenceManager()->getNextEncf(sequenceScope, dto.tipoComprobante.empty() ? "E31" : dto.tipoComprobante);
        existingDoc.eNcf = newEncf;
        existingDoc.trackId = std::nullopt;
        existingDoc.securityCode = std::nullopt;
        existingDoc.dgiiResponseXml = std::nullopt;
        existingDoc.sentToDgiiAt = std::nullopt;
        existingDoc.state = "AwaitingTransmission";

        applyCanonicalContent(existingDoc, dto, editSequence, emisorRnc, emisorRazonSocial);
        try {
            scope.docs->update(existingDoc);
            scope.uow->saveChanges();
        } catch (...) {
            services.sequenceManager()->releaseUnusedEncf(sequenceScope, dto.tipoComprobante.empty() ? "E31" : dto.tipoComprobante, newEncf);
            throw;
        }
        return signAndSend(existingDoc, scope, services, effectiveSigner, effectiveClient, &dto, isDefaultFallback, emisorRazonSocial);
    }

    if (existingDoc.editSequence != editSequence) {
        Json::Value conflictObj;
        conflictObj["error"] = "SourceReference.EditSequence differs from the version already processed for this TxnId. "
                              "The invoice was modified after its e-CF was issued; issue a correction document instead of resubmitting.";
        conflictObj["documentId"] = existingDoc.id;
        conflictObj["eNcf"] = existingDoc.eNcf;
        conflictObj["state"] = existingDoc.state;
        conflictObj["previousEditSequence"] = existingDoc.editSequence;
        conflictObj["incomingEditSequence"] = editSequence;
        return json(conflictObj, k409Conflict);
    }

    Json::Value out;
    out["documentId"] = existingDoc.id;
    out["eNcf"] = existingDoc.eNcf;
    out["state"] = existingDoc.state;
    out["totalAmount"] = existingDoc.totalAmount;
    out["itbisAmount"] = existingDoc.itbisAmount;
    out["trackId"] = existingDoc.trackId.value_or("");
    out["securityCode"] = existingDoc.securityCode.value_or("");
    out["signedXml"] = existingDoc.signedXmlContent.value_or("");
    out["dgiiResponse"] = existingDoc.dgiiResponseXml.value_or("");
    out["dgiiResponseXml"] = existingDoc.dgiiResponseXml.value_or("");

    HttpStatusCode statusCode = k202Accepted;
    if (existingDoc.state == "AcceptedByDgii") {
        statusCode = k200OK;
    } else if (existingDoc.state == "RejectedByDgii") {
        statusCode = k422UnprocessableEntity;
    } else if (existingDoc.state == "AwaitingTransmission") {
        statusCode = k409Conflict;
    } else if (existingDoc.state == "Uncertain") {
        statusCode = k503ServiceUnavailable;
    }
    return json(out, statusCode);
}

}

bool tryResolveAmbienteEnum(const std::string& rawEnv, domain::AmbienteEnum& outAmb) {
    if (rawEnv.empty()) return false;
    std::string lower = rawEnv;
    std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);
    while (!lower.empty() && std::isspace(static_cast<unsigned char>(lower.front()))) lower.erase(lower.begin());
    while (!lower.empty() && std::isspace(static_cast<unsigned char>(lower.back()))) lower.pop_back();

    if (lower == "test" || lower == "testecf" || lower.find("precert") != std::string::npos || lower == "1") {
        outAmb = domain::AmbienteEnum::PreCertificacion;
        return true;
    }
    if (lower == "cert" || lower == "certecf" || lower.find("certific") != std::string::npos || lower.find("homolog") != std::string::npos || lower == "3") {
        outAmb = domain::AmbienteEnum::Certificacion;
        return true;
    }
    if (lower == "prod" || lower == "prd" || lower == "production" || lower == "ecf" || lower.find("producc") != std::string::npos || lower == "2") {
        outAmb = domain::AmbienteEnum::Produccion;
        return true;
    }
    return false;
}

domain::AmbienteEnum resolveAmbienteEnum(const std::string& rawEnv, domain::AmbienteEnum defaultAmbiente) {
    domain::AmbienteEnum resolved;
    if (tryResolveAmbienteEnum(rawEnv, resolved)) {
        return resolved;
    }
    return defaultAmbiente;
}

void DocumentsController::submit(const HttpRequestPtr& req,
                                 std::function<void(const HttpResponsePtr&)>&& callback) {
    std::string tenantId = "default-tenant";
    if (req->attributes()->find("tenantId")) {
        tenantId = req->attributes()->get<std::string>("tenantId");
    }
    std::string hTenant = req->getHeader("X-Tenant-Id");
    if (!hTenant.empty()) {
        tenantId = hTenant;
    }
    std::string workerKeyId = "default-worker";
    if (req->attributes()->find("workerKeyId")) {
        workerKeyId = req->attributes()->get<std::string>("workerKeyId");
    }

    auto& services = AppServices::instance();
    IdempotencyHandler::handle(
        services.idempotencyStore(),
        req,
        tenantId,
        workerKeyId,
        std::move(callback),
        [req, tenantId, &services](std::function<void(const HttpResponsePtr&)>&& cb) {
            auto body = req->getJsonObject();
            if (!body) {
                cb(json(err("Invalid JSON body."), k400BadRequest));
                return;
            }

            app::CanonicalDocumentDto dto;
            try {
                dto = mapping::canonicalDocumentFromJson(*body);
            } catch (const std::exception& ex) {
                cb(json(err(std::string("JSON parsing error: ") + ex.what()), k400BadRequest));
                return;
            }

            if (dto.sourceReference.txnId.empty()) {
                cb(json(err("SourceReference.TxnId is required."), k400BadRequest));
                return;
            }

            auto currencyRes = app::resolveCanonicalCurrency(dto.currency);
            if (!currencyRes.validationError.empty()) {
                cb(json(err(currencyRes.validationError), k400BadRequest));
                return;
            }

            if (dto.lines.empty()) {
                cb(json(err("El documento debe contener al menos una línea de detalle."), k400BadRequest));
                return;
            }
            if (dto.lines.size() > 1000) {
                cb(json(err("El documento no puede contener más de 1,000 líneas de detalle."), k400BadRequest));
                return;
            }

            if (dto.lines[0].amount < 0.0 || dto.lines[0].unitPrice < 0.0) {
                cb(json(err("Una línea de descuento no puede preceder al ítem que descuenta."), k400BadRequest));
                return;
            }

            bool hasBillableLine = false;
            for (const auto& line : dto.lines) {
                if (line.quantity < 0.0) {
                    cb(json(err("La cantidad de cada línea no puede ser negativa (Ítem: '" + line.itemName + "')."), k400BadRequest));
                    return;
                }
                if (line.discountAmount < 0.0) {
                    cb(json(err("El monto de descuento por línea no puede ser negativo (Ítem: '" + line.itemName + "')."), k400BadRequest));
                    return;
                }
                if (!(line.amount == 0.0 && line.unitPrice == 0.0)) {
                    hasBillableLine = true;
                }
            }
            if (!hasBillableLine && dto.totals.montoTotal > 0.0) {
                cb(json(err("El comprobante no posee líneas facturables con importe mayor a cero."), k400BadRequest));
                return;
            }

            if (dto.totals.montoSubtotal < 0.0 || dto.totals.montoItbis < 0.0 || dto.totals.montoTotal < 0.0) {
                cb(json(err("Subtotal, ITBIS y MontoTotal no pueden ser negativos."), k400BadRequest));
                return;
            }

            if (!dto.header.rncEmisor.empty()) {
                std::string cleanRnc = cleanDigits(dto.header.rncEmisor);
                if (cleanRnc.length() != 9 && cleanRnc.length() != 11) {
                    cb(json(err("Header.RncEmisor '" + dto.header.rncEmisor + "' es inválido. Debe tener exactamente 9 dígitos (RNC) u 11 dígitos (Cédula)."), k400BadRequest));
                    return;
                }
            }

            std::string tipoComprobante = dto.tipoComprobante;
            std::transform(tipoComprobante.begin(), tipoComprobante.end(), tipoComprobante.begin(), ::toupper);
            while (!tipoComprobante.empty() && std::isspace(static_cast<unsigned char>(tipoComprobante.front()))) tipoComprobante.erase(tipoComprobante.begin());
            while (!tipoComprobante.empty() && std::isspace(static_cast<unsigned char>(tipoComprobante.back()))) tipoComprobante.pop_back();

            if (!tipoComprobante.empty() && tipoComprobante.front() != 'E' && std::isdigit(static_cast<unsigned char>(tipoComprobante.front()))) {
                tipoComprobante = "E" + tipoComprobante;
            }

            static const std::unordered_set<std::string> ValidTipoEcfSet = {
                "E31", "E32", "E33", "E34", "E41", "E43", "E44", "E45", "E46", "E47"
            };

            if (tipoComprobante.empty() || ValidTipoEcfSet.find(tipoComprobante) == ValidTipoEcfSet.end()) {
                cb(json(err("TipoComprobante '" + dto.tipoComprobante + "' es inválido o no está soportado. Valores válidos: E31, E32, E33, E34, E41, E43, E44, E45, E46, E47."), k400BadRequest));
                return;
            }
            dto.tipoComprobante = tipoComprobante;

            if (tipoComprobante == "E34" || tipoComprobante == "E33") {
                if (dto.references.correctsENcf.empty()) {
                    cb(json(err("References.CorrectsENcf (NCFModificado) is required for TipoComprobante " + dto.tipoComprobante + "."), k400BadRequest));
                    return;
                }
                if (!dto.references.codigoModificacion.has_value()) {
                    cb(json(err("References.CodigoModificacion is required for TipoComprobante " + dto.tipoComprobante + "."), k400BadRequest));
                    return;
                }
            } else if (!dto.references.correctsENcf.empty() &&
                       dto.references.codigoModificacion.value_or(0) != 4) {
                std::string modStr = dto.references.codigoModificacion.has_value()
                    ? std::to_string(*dto.references.codigoModificacion)
                    : "null";
                cb(json(err("References.CodigoModificacion (" + modStr + ") no es válido para TipoComprobante " + dto.tipoComprobante +
                            " (Regla DGII 613). Fuera de Notas de Débito (E33) y Notas de Crédito (E34), InformacionReferencia solo admite CodigoModificacion = 4 (Reemplazo de comprobante emitido en contingencia)."),
                        k400BadRequest));
                return;
            }

            if (tipoComprobante == "E31" || tipoComprobante == "E45") {
                if (dto.header.rncComprador.empty()) {
                    cb(json(err("Header.RncComprador es obligatorio para TipoComprobante " + dto.tipoComprobante + ". El cliente no tiene RNC/cédula registrado — corrígelo en el ERP, o emítelo como Factura de Consumo (E32), que no lo exige."), k400BadRequest));
                    return;
                }
                std::string clean = cleanDigits(dto.header.rncComprador);
                if (clean.length() != 9 && clean.length() != 11) {
                    cb(json(err("Header.RncComprador '" + dto.header.rncComprador + "' es inválido para " + dto.tipoComprobante + ". Debe tener exactamente 9 dígitos (RNC) u 11 dígitos (Cédula)."), k400BadRequest));
                    return;
                }
            } else if (tipoComprobante == "E32") {
                double totalDop = std::round(dto.totals.montoTotal * currencyRes.exchangeRate * 100.0) / 100.0;
                if (totalDop >= 250000.0) {
                    if (dto.header.rncComprador.empty() &&
                        (!dto.header.identificadorExtranjero.has_value() || dto.header.identificadorExtranjero->empty())) {
                        cb(json(err("Header.RncComprador (o pasaporte/identificación extranjera) es obligatorio para Factura de Consumo (E32) con MontoTotal ≥ RD$250,000.00 (DGII Regla de Validación tipo 32)."), k400BadRequest));
                        return;
                    }
                    if (!dto.header.rncComprador.empty()) {
                        std::string clean = cleanDigits(dto.header.rncComprador);
                        if (!hasAlpha(dto.header.rncComprador) && clean.length() != 9 && clean.length() != 11) {
                            cb(json(err("Header.RncComprador '" + dto.header.rncComprador + "' es inválido para E32 ≥ RD$250,000.00. Debe tener 9 dígitos (RNC), 11 dígitos (Cédula), o ser Identificador Extranjero."), k400BadRequest));
                            return;
                        }
                    }
                }
            } else if (tipoComprobante == "E41") {
                if (dto.header.rncComprador.empty()) {
                    cb(json(err("Header.RncComprador is required for TipoComprobante E41 (the informal vendor's RNC/Cédula)."), k400BadRequest));
                    return;
                }
                std::string clean = cleanDigits(dto.header.rncComprador);
                if (clean.length() != 9 && clean.length() != 11) {
                    cb(json(err("Header.RncComprador '" + dto.header.rncComprador + "' es inválido para E41. Debe tener 9 dígitos (RNC) u 11 dígitos (Cédula)."), k400BadRequest));
                    return;
                }
                if (!dto.retention.has_value()) {
                    cb(json(err("Retention is required for TipoComprobante E41."), k400BadRequest));
                    return;
                }
            } else if (tipoComprobante == "E47") {
                if (!dto.retention.has_value()) {
                    cb(json(err("Retention is required for TipoComprobante E47."), k400BadRequest));
                    return;
                }
            }

            for (const auto& bucket : dto.totals.taxBuckets) {
                if (DgiiItbisSlots.find(bucket.rate) == DgiiItbisSlots.end()) {
                    cb(json(err("Tasa(s) de ITBIS sin bucket DGII: " + std::to_string(bucket.rate) + ". Solo se admiten 18, 16, 0 (I1/I2/I3)."), k400BadRequest));
                    return;
                }
            }

            std::string emisorRnc = services.emisorOptions().rnc;
            if (emisorRnc.empty()) emisorRnc = services.ecfClientOptions().rncEmisor.value_or("101000001");
            std::string emisorRazonSocial = services.emisorOptions().razonSocial;
            if (emisorRazonSocial.empty()) emisorRazonSocial = "EMPRESA EMISORA";

            std::string role;
            if (req->attributes()->find("role")) role = req->attributes()->get<std::string>("role");
            std::string clientType;
            if (req->attributes()->find("clientType")) clientType = req->attributes()->get<std::string>("clientType");
            bool isWorkerOrSuperAdmin = (clientType == "worker" || role == "Worker" || role == "SuperAdmin");

            std::string effectiveTenantId = tenantId;
            if (isWorkerOrSuperAdmin) {
                std::string hTenant = req->getHeader("X-Tenant-Id");
                if (!hTenant.empty()) {
                    effectiveTenantId = hTenant;
                } else if (dto.tenantId.has_value() && !dto.tenantId->empty()) {
                    effectiveTenantId = *dto.tenantId;
                }
            } else {
                if (dto.tenantId.has_value() && !dto.tenantId->empty() && *dto.tenantId != effectiveTenantId) {
                    Json::Value errBody;
                    errBody["error"] = "Forbidden: Cannot submit document for another tenant.";
                    cb(json(errBody, k403Forbidden));
                    return;
                }
            }

            std::string rawEnv = req->getHeader("X-Environment");
            if (rawEnv.empty() && dto.environment.has_value()) {
                rawEnv = *dto.environment;
            }
            auto defaultAmbiente = services.ecfClientOptions().toAmbiente(services.ecfClientOptions().environment);
            domain::AmbienteEnum ambiente = defaultAmbiente;
            if (!rawEnv.empty()) {
                if (!tryResolveAmbienteEnum(rawEnv, ambiente)) {
                    cb(json(err("Ambiente fiscal '" + rawEnv + "' desconocido o inválido. Valores válidos: PreCertificacion (o Test/TestEcf), Certificacion (o Cert/CertEcf), Produccion (o Prod)."), k400BadRequest));
                    return;
                }
            }

            bool isDefaultFallback = (effectiveTenantId == "default-tenant" && rawEnv.empty() &&
                                      req->getHeader("X-Tenant-Id").empty() &&
                                      (!dto.tenantId.has_value() || dto.tenantId->empty()));
            std::string sequenceScope = isDefaultFallback ? "default-tenant" : (effectiveTenantId + ":" + ambienteToString(ambiente));

            std::string effectiveRnc = (!isDefaultFallback && !dto.header.rncEmisor.empty())
                ? dto.header.rncEmisor
                : emisorRnc;

            std::string effectiveRazonSocial = (!isDefaultFallback && !dto.header.razonSocialEmisor.empty())
                ? dto.header.razonSocialEmisor
                : emisorRazonSocial;

            if ((clientType == "worker" || role == "Worker") && !isDefaultFallback) {
                if (!isWorkerAuthorizedForDocumentRnc(effectiveRnc, effectiveTenantId, services)) {
                    Json::Value errBody;
                    errBody["error"] = "Forbidden: Emitter RNC is not registered or active on this platform.";
                    cb(json(errBody, k403Forbidden));
                    return;
                }
            }

            std::shared_ptr<domain::IEcfXmlSigner> effectiveSigner;
            try {
                effectiveSigner = resolveSigner(effectiveTenantId, effectiveRnc, dto.certificate, isDefaultFallback, services, ambiente);
            } catch (const std::exception& sex) {
                cb(json(err(std::string("Error de seguridad al cargar el certificado del tenant: ") + sex.what()), k422UnprocessableEntity));
                return;
            }
            auto effectiveClient = resolveEcfClient(effectiveRnc, effectiveSigner, ambiente, isDefaultFallback, services);

            auto scope = services.makeScope(mapping::currentUserFrom(req));
            std::string editSequence = dto.sourceReference.editSequence;
            std::string ambStr = ambienteToString(ambiente);

            try {
                auto existing = scope.docs->getBySourceTxnId(effectiveTenantId, dto.sourceReference.txnId, ambStr);
                if (existing.has_value()) {
                    auto res = handleExistingDocument(*existing, dto, editSequence, scope, services, effectiveRnc, effectiveRazonSocial, effectiveSigner, effectiveClient, effectiveTenantId, ambiente, isDefaultFallback);
                    cb(res);
                    return;
                }
            } catch (const std::exception& ex) {
                cb(json(err(std::string("Database query error: ") + ex.what()), k500InternalServerError));
                return;
            }

            auto buyerRuleError = resolveAndValidateNoteBuyerIdentifiers(dto, scope, effectiveRnc, ambStr);
            if (buyerRuleError.has_value()) {
                cb(json(err(*buyerRuleError), k400BadRequest));
                return;
            }

            auto modMetadataError = resolveAndValidateNoteModificationMetadata(dto, scope, effectiveTenantId, effectiveRnc, ambStr);
            if (modMetadataError.has_value()) {
                cb(json(err(*modMetadataError), k400BadRequest));
                return;
            }

            if (tipoComprobante == "E34" && !dto.references.correctsENcf.empty()) {
                try {
                    auto modDoc = scope.docs->getByENcf(dto.references.correctsENcf);
                    if (modDoc.has_value() &&
                        modDoc->rncEmisor == effectiveRnc &&
                        (!modDoc->ambiente.has_value() || *modDoc->ambiente == ambStr) &&
                        modDoc->state != "RejectedByDgii" &&
                        modDoc->totalAmount > 0.0) {
                        double incomingTotalDop = std::round(dto.totals.montoTotal * currencyRes.exchangeRate * 100.0) / 100.0;
                        if (incomingTotalDop > modDoc->totalAmount + 0.05) {
                            cb(json(err("Regla DGII [615]: El monto total de la Nota de Crédito Electrónica no puede ser mayor al monto total del NCF modificado (" + dto.references.correctsENcf + ")."), k400BadRequest));
                            return;
                        }
                    }
                } catch (...) {}
            }

            std::string eNcf;
            try {
                eNcf = services.sequenceManager()->getNextEncf(sequenceScope, dto.tipoComprobante);
            } catch (const std::exception& ex) {
                cb(json(err(ex.what()), k503ServiceUnavailable));
                return;
            }

            domain::EcfDocument doc;
            doc.id = sys::newUuid();
            doc.tenantId = effectiveTenantId;
            doc.sourceTxnId = dto.sourceReference.txnId;
            doc.eNcf = eNcf;
            doc.ambiente = ambStr;
            applyCanonicalContent(doc, dto, editSequence, effectiveRnc, effectiveRazonSocial);

            try {
                scope.docs->add(doc);
                scope.uow->saveChanges();
            } catch (const std::exception& ex) {
                std::string what = ex.what();
                if (what.find(TenantSourceTxnUniqueConstraint) != std::string::npos || what.find("23505") != std::string::npos) {

                    services.sequenceManager()->releaseUnusedEncf(sequenceScope, dto.tipoComprobante, eNcf);

                    auto recoveryScope = services.makeScope(mapping::currentUserFrom(req));
                    auto winner = recoveryScope.docs->getBySourceTxnId(effectiveTenantId, dto.sourceReference.txnId, ambStr);
                    if (winner.has_value()) {
                        auto res = handleExistingDocument(*winner, dto, editSequence, recoveryScope, services, effectiveRnc, effectiveRazonSocial, effectiveSigner, effectiveClient, effectiveTenantId, ambiente, isDefaultFallback);
                        cb(res);
                        return;
                    }
                } else {
                    services.sequenceManager()->releaseUnusedEncf(sequenceScope, dto.tipoComprobante, eNcf);
                }
                cb(json(err("Error interno al procesar el documento en base de datos."), k500InternalServerError));
                return;
            }

            auto res = signAndSend(doc, scope, services, effectiveSigner, effectiveClient, &dto, isDefaultFallback, effectiveRazonSocial);
            cb(res);
        }
    );
}

void DocumentsController::getBySourceTxnId(const HttpRequestPtr& req,
                                          std::function<void(const HttpResponsePtr&)>&& callback,
                                          std::string txnId) {
    std::string role;
    if (req->attributes()->find("role")) role = req->attributes()->get<std::string>("role");
    std::string clientType;
    if (req->attributes()->find("clientType")) clientType = req->attributes()->get<std::string>("clientType");
    bool isWorkerOrSuperAdmin = (clientType == "worker" || role == "Worker" || role == "SuperAdmin");

    std::string tenantId = "default-tenant";
    if (req->attributes()->find("tenantId")) {
        std::string t = req->attributes()->get<std::string>("tenantId");
        if (!t.empty()) tenantId = t;
    }
    if (isWorkerOrSuperAdmin) {
        std::string hTenant = req->getHeader("X-Tenant-Id");
        if (!hTenant.empty()) tenantId = hTenant;
    }

    std::string envHeader = req->getParameter("environment");
    if (envHeader.empty()) {
        envHeader = req->getHeader("X-Environment");
    }
    std::optional<std::string> ambOpt = std::nullopt;
    if (!envHeader.empty()) {
        domain::AmbienteEnum parsedAmb;
        if (tryResolveAmbienteEnum(envHeader, parsedAmb)) {
            ambOpt = ambienteToString(parsedAmb);
        } else {
            ambOpt = envHeader;
        }
    }

    try {
        auto& services = AppServices::instance();
        auto scope = services.makeScope(mapping::currentUserFrom(req));

        auto doc = scope.docs->getBySourceTxnId(tenantId, txnId, ambOpt);
        if (!doc.has_value()) {
            auto byTrack = scope.docs->getByTrackId(txnId);
            if (byTrack.has_value() && (isWorkerOrSuperAdmin || byTrack->tenantId == tenantId)) {
                if (!ambOpt.has_value() || !byTrack->ambiente.has_value() || byTrack->ambiente == ambOpt) {
                    doc = byTrack;
                }
            }
        }
        if (!doc.has_value()) {
            auto byNcf = scope.docs->getByENcf(txnId);
            if (byNcf.has_value() && (isWorkerOrSuperAdmin || byNcf->tenantId == tenantId)) {
                if (!ambOpt.has_value() || !byNcf->ambiente.has_value() || byNcf->ambiente == ambOpt) {
                    doc = byNcf;
                }
            }
        }

        if (!doc.has_value() || (!isWorkerOrSuperAdmin && doc->tenantId != tenantId)) {
            Json::Value errBody;
            errBody["error"] = "Document with source TxnId '" + txnId + "' not found.";
            callback(json(errBody, k404NotFound));
            return;
        }

        if (doc->state == "Signed" || doc->state == "SentToDgii" || doc->state == "Processing" || doc->state == "Uncertain" || doc->state == "AwaitingTransmission") {
            try {
                auto effectiveSigner = resolveSigner(doc->tenantId, doc->rncEmisor, std::nullopt, false, services);
                auto defaultAmbiente = services.ecfClientOptions().toAmbiente(services.ecfClientOptions().environment);
                auto amb = resolveAmbienteEnum(doc->ambiente.value_or(""), defaultAmbiente);
                auto client = resolveEcfClient(doc->rncEmisor, effectiveSigner, amb, false, services);

                if (doc->trackId.has_value() && !doc->trackId->empty()) {
                    auto resultado = client->consultarResultado(*doc->trackId);
                    if (!resultado.estado.empty()) {
                        std::string estado = resultado.estado;
                        while (!estado.empty() && std::isspace(static_cast<unsigned char>(estado.front()))) estado.erase(estado.begin());
                        while (!estado.empty() && std::isspace(static_cast<unsigned char>(estado.back()))) estado.pop_back();

                        std::string lowerEstado = estado;
                        std::transform(lowerEstado.begin(), lowerEstado.end(), lowerEstado.begin(), ::tolower);

                        if (lowerEstado == "aceptado" || lowerEstado == "aceptado condicional") {
                            doc->state = "AcceptedByDgii";
                            doc->dgiiResponseXml = "Aceptado por DGII: " + estado;
                            scope.docs->update(*doc);
                            scope.uow->saveChanges();
                        } else if (lowerEstado == "rechazado") {
                            doc->state = "RejectedByDgii";
                            std::string errors = "Rechazado por DGII";
                            if (!resultado.mensajes.empty()) {
                                errors = "";
                                for (size_t i = 0; i < resultado.mensajes.size(); ++i) {
                                    if (i > 0) errors += "; ";
                                    errors += "[" + resultado.mensajes[i].codigo + "] " + resultado.mensajes[i].valor;
                                }
                            }
                            doc->dgiiResponseXml = errors;
                            scope.docs->update(*doc);
                            scope.uow->saveChanges();
                        }
                    }
                } else if (!doc->eNcf.empty()) {

                    try {
                        auto status = client->consultarEstado(doc->rncEmisor, doc->eNcf);
                        std::string estadoTrim = status.estado;
                        while (!estadoTrim.empty() && std::isspace(static_cast<unsigned char>(estadoTrim.front()))) estadoTrim.erase(estadoTrim.begin());
                        while (!estadoTrim.empty() && std::isspace(static_cast<unsigned char>(estadoTrim.back()))) estadoTrim.pop_back();

                        if (!estadoTrim.empty() && estadoTrim != "No encontrado" && estadoTrim != "no encontrado") {
                            std::string lower = estadoTrim;
                            std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);

                            try {
                                auto trackDetails = client->consultarTrackIds(doc->rncEmisor, doc->eNcf);
                                if (!trackDetails.empty() && !trackDetails.front().trackId.empty()) {
                                    doc->trackId = trackDetails.front().trackId;
                                }
                            } catch (...) {}

                            if (lower == "aceptado" || lower == "aceptado condicional") {
                                doc->state = "AcceptedByDgii";
                                doc->dgiiResponseXml = "Aceptado por DGII (Reconciliado): " + estadoTrim;
                            } else if (lower == "rechazado") {
                                doc->state = "RejectedByDgii";
                                doc->dgiiResponseXml = "Rechazado por DGII (Reconciliado): " + estadoTrim;
                            } else {
                                doc->state = "Signed";
                                doc->dgiiResponseXml = "En proceso en DGII: " + estadoTrim;
                            }
                            scope.docs->update(*doc);
                            scope.uow->saveChanges();
                        }
                    } catch (...) {}
                }
            } catch (const std::exception& ex) {

            }
        }

        Json::Value out;
        out["documentId"] = doc->id;
        if (doc->ncf.has_value()) out["ncf"] = *doc->ncf;
        out["eNcf"] = doc->eNcf;
        out["state"] = doc->state;
        out["totalAmount"] = doc->totalAmount;
        out["itbisAmount"] = doc->itbisAmount;
        out["trackId"] = doc->trackId.value_or("");
        out["securityCode"] = doc->securityCode.value_or("");
        out["receiptDate"] = doc->receiptDate.value_or("");
        out["signedXml"] = doc->signedXmlContent.value_or("");
        out["dgiiResponse"] = doc->dgiiResponseXml.value_or("");
        out["dgiiResponseXml"] = doc->dgiiResponseXml.value_or("");
        out["environment"] = doc->ambiente.value_or("");
        out["sourceTxnId"] = doc->sourceTxnId;

        callback(json(out, k200OK));
    } catch (const std::exception& ex) {
        Json::Value errBody;
        errBody["error"] = ex.what();
        callback(json(errBody, k500InternalServerError));
    }
}

void DocumentsController::getXmlBySourceTxnId(const HttpRequestPtr& req,
                                              std::function<void(const HttpResponsePtr&)>&& callback,
                                              std::string txnId) {
    std::string role;
    if (req->attributes()->find("role")) role = req->attributes()->get<std::string>("role");
    std::string clientType;
    if (req->attributes()->find("clientType")) clientType = req->attributes()->get<std::string>("clientType");
    bool isWorkerOrSuperAdmin = (clientType == "worker" || role == "Worker" || role == "SuperAdmin");

    std::string tenantId = "default-tenant";
    if (req->attributes()->find("tenantId")) {
        tenantId = req->attributes()->get<std::string>("tenantId");
    }

    if (isWorkerOrSuperAdmin) {
        std::string hTenant = req->getHeader("X-Tenant-Id");
        if (!hTenant.empty()) tenantId = hTenant;
    }

    std::string envHeader = req->getParameter("environment");
    if (envHeader.empty()) {
        envHeader = req->getHeader("X-Environment");
    }
    std::optional<std::string> ambOpt = std::nullopt;
    if (!envHeader.empty()) {
        domain::AmbienteEnum parsedAmb;
        if (tryResolveAmbienteEnum(envHeader, parsedAmb)) {
            ambOpt = ambienteToString(parsedAmb);
        } else {
            ambOpt = envHeader;
        }
    }

    try {
        auto& services = AppServices::instance();
        auto scope = services.makeScope(mapping::currentUserFrom(req));

        auto doc = scope.docs->getBySourceTxnId(tenantId, txnId, ambOpt);
        if (!doc.has_value()) {
            auto byTrack = scope.docs->getByTrackId(txnId);
            if (byTrack.has_value() && (isWorkerOrSuperAdmin || byTrack->tenantId == tenantId)) {
                if (!ambOpt.has_value() || !byTrack->ambiente.has_value() || byTrack->ambiente == ambOpt) {
                    doc = byTrack;
                }
            }
        }
        if (!doc.has_value()) {
            auto byNcf = scope.docs->getByENcf(txnId);
            if (byNcf.has_value() && (isWorkerOrSuperAdmin || byNcf->tenantId == tenantId)) {
                if (!ambOpt.has_value() || !byNcf->ambiente.has_value() || byNcf->ambiente == ambOpt) {
                    doc = byNcf;
                }
            }
        }

        if (!doc.has_value() || !doc->signedXmlContent.has_value() || doc->signedXmlContent->empty()) {
            Json::Value errBody;
            errBody["error"] = "Document with source TxnId '" + txnId + "' not found or has no XML.";
            callback(json(errBody, k404NotFound));
            return;
        }

        auto resp = HttpResponse::newHttpResponse();
        resp->setStatusCode(k200OK);
        resp->setContentTypeCode(CT_APPLICATION_XML);
        std::string fileName = doc->rncEmisor + "-" + doc->eNcf + ".xml";
        resp->addHeader("Content-Disposition", "attachment; filename=\"" + fileName + "\"");
        resp->setBody(*doc->signedXmlContent);
        callback(resp);
    } catch (const std::exception& ex) {
        Json::Value errBody;
        errBody["error"] = ex.what();
        callback(json(errBody, k500InternalServerError));
    }
}

void DocumentsController::getXmlById(const HttpRequestPtr& req,
                                    std::function<void(const HttpResponsePtr&)>&& callback,
                                    std::string id) {
    if (!isValidUuid(id)) {
        Json::Value errBody;
        errBody["error"] = "El identificador proporcionado no es un UUID válido.";
        callback(json(errBody, k400BadRequest));
        return;
    }
    std::string role;
    if (req->attributes()->find("role")) role = req->attributes()->get<std::string>("role");
    std::string clientType;
    if (req->attributes()->find("clientType")) clientType = req->attributes()->get<std::string>("clientType");
    bool isWorkerOrSuperAdmin = (clientType == "worker" || role == "Worker" || role == "SuperAdmin");

    std::string tenantId = "default-tenant";
    if (req->attributes()->find("tenantId")) {
        tenantId = req->attributes()->get<std::string>("tenantId");
    }

    if (isWorkerOrSuperAdmin) {
        std::string hTenant = req->getHeader("X-Tenant-Id");
        if (!hTenant.empty()) tenantId = hTenant;
    }

    try {
        auto& services = AppServices::instance();
        auto scope = services.makeScope(mapping::currentUserFrom(req));

        auto doc = scope.docs->getById(id);
        if (!doc.has_value() || (!isWorkerOrSuperAdmin && doc->tenantId != tenantId) || !doc->signedXmlContent.has_value() || doc->signedXmlContent->empty()) {
            Json::Value errBody;
            errBody["error"] = "Document '" + id + "' not found or has no XML.";
            callback(json(errBody, k404NotFound));
            return;
        }

        auto resp = HttpResponse::newHttpResponse();
        resp->setStatusCode(k200OK);
        resp->setContentTypeCode(CT_APPLICATION_XML);
        std::string fileName = doc->rncEmisor + "-" + doc->eNcf + ".xml";
        resp->addHeader("Content-Disposition", "attachment; filename=\"" + fileName + "\"");
        resp->setBody(*doc->signedXmlContent);
        callback(resp);
    } catch (const std::exception& ex) {
        Json::Value errBody;
        errBody["error"] = ex.what();
        callback(json(errBody, k500InternalServerError));
    }
}

void DocumentsController::getById(const HttpRequestPtr& req,
                                  std::function<void(const HttpResponsePtr&)>&& callback,
                                  std::string id) {
    if (!isValidUuid(id)) {
        Json::Value errBody;
        errBody["error"] = "El identificador proporcionado no es un UUID válido.";
        callback(json(errBody, k400BadRequest));
        return;
    }
    std::string role;
    if (req->attributes()->find("role")) role = req->attributes()->get<std::string>("role");
    std::string clientType;
    if (req->attributes()->find("clientType")) clientType = req->attributes()->get<std::string>("clientType");
    bool isWorkerOrSuperAdmin = (clientType == "worker" || role == "Worker" || role == "SuperAdmin");

    std::string tenantId = "default-tenant";
    if (req->attributes()->find("tenantId")) {
        std::string t = req->attributes()->get<std::string>("tenantId");
        if (!t.empty()) tenantId = t;
    }
    if (isWorkerOrSuperAdmin) {
        std::string hTenant = req->getHeader("X-Tenant-Id");
        if (!hTenant.empty()) tenantId = hTenant;
    }

    try {
        auto& services = AppServices::instance();
        auto scope = services.makeScope(mapping::currentUserFrom(req));

        auto doc = scope.docs->getById(id);
        if (!doc.has_value() || (!isWorkerOrSuperAdmin && doc->tenantId != tenantId)) {
            Json::Value errBody;
            errBody["error"] = "Document '" + id + "' not found.";
            callback(json(errBody, k404NotFound));
            return;
        }

        Json::Value out;
        out["documentId"] = doc->id;
        if (doc->ncf.has_value()) out["ncf"] = *doc->ncf;
        out["eNcf"] = doc->eNcf;
        out["state"] = doc->state;
        out["totalAmount"] = doc->totalAmount;
        out["itbisAmount"] = doc->itbisAmount;
        out["trackId"] = doc->trackId.value_or("");
        out["securityCode"] = doc->securityCode.value_or("");
        out["receiptDate"] = doc->receiptDate.value_or("");
        out["signedXml"] = doc->signedXmlContent.value_or("");
        out["dgiiResponse"] = doc->dgiiResponseXml.value_or("");
        out["dgiiResponseXml"] = doc->dgiiResponseXml.value_or("");

        callback(json(out, k200OK));
    } catch (const std::exception& ex) {
        Json::Value errBody;
        errBody["error"] = "Ha ocurrido un error al obtener el documento.";
        callback(json(errBody, k500InternalServerError));
    }
}

void DocumentsController::reconcileBySourceTxnId(const HttpRequestPtr& req,
                                                std::function<void(const HttpResponsePtr&)>&& callback,
                                                std::string txnId) {
    std::string role;
    if (req->attributes()->find("role")) role = req->attributes()->get<std::string>("role");
    std::string clientType;
    if (req->attributes()->find("clientType")) clientType = req->attributes()->get<std::string>("clientType");
    bool isWorkerOrSuperAdmin = (clientType == "worker" || role == "Worker" || role == "SuperAdmin");

    std::string tenantId = "default-tenant";
    if (req->attributes()->find("tenantId")) {
        std::string t = req->attributes()->get<std::string>("tenantId");
        if (!t.empty()) tenantId = t;
    }
    if (isWorkerOrSuperAdmin) {
        std::string hTenant = req->getHeader("X-Tenant-Id");
        if (!hTenant.empty()) tenantId = hTenant;
    }

    std::string envHeader = req->getParameter("environment");
    if (envHeader.empty()) {
        envHeader = req->getHeader("X-Environment");
    }
    std::optional<std::string> ambOpt = std::nullopt;
    if (!envHeader.empty()) {
        domain::AmbienteEnum parsedAmb;
        if (tryResolveAmbienteEnum(envHeader, parsedAmb)) {
            ambOpt = ambienteToString(parsedAmb);
        } else {
            ambOpt = envHeader;
        }
    }

    try {
        auto& services = AppServices::instance();
        auto scope = services.makeScope(mapping::currentUserFrom(req));

        auto doc = scope.docs->getBySourceTxnId(tenantId, txnId, ambOpt);
        if (!doc.has_value()) {
            auto byTrack = scope.docs->getByTrackId(txnId);
            if (byTrack.has_value() && (isWorkerOrSuperAdmin || byTrack->tenantId == tenantId)) {
                if (!ambOpt.has_value() || !byTrack->ambiente.has_value() || byTrack->ambiente == ambOpt) {
                    doc = byTrack;
                }
            }
        }
        if (!doc.has_value()) {
            auto byNcf = scope.docs->getByENcf(txnId);
            if (byNcf.has_value() && (isWorkerOrSuperAdmin || byNcf->tenantId == tenantId)) {
                if (!ambOpt.has_value() || !byNcf->ambiente.has_value() || byNcf->ambiente == ambOpt) {
                    doc = byNcf;
                }
            }
        }

        if (!doc.has_value()) {
            Json::Value errBody;
            errBody["error"] = "Document with source TxnId '" + txnId + "' not found.";
            callback(json(errBody, k404NotFound));
            return;
        }

        if (doc->state == "Signed" || doc->state == "SentToDgii" || doc->state == "Processing" || doc->state == "Uncertain" || doc->state == "AwaitingTransmission") {
            try {
                auto effectiveSigner = resolveSigner(doc->tenantId, doc->rncEmisor, std::nullopt, false, services);
                auto defaultAmbiente = services.ecfClientOptions().toAmbiente(services.ecfClientOptions().environment);
                auto amb = resolveAmbienteEnum(doc->ambiente.value_or(""), defaultAmbiente);
                auto client = resolveEcfClient(doc->rncEmisor, effectiveSigner, amb, false, services);

                if (doc->trackId.has_value() && !doc->trackId->empty()) {
                    auto resultado = client->consultarResultado(*doc->trackId);
                    if (!resultado.estado.empty()) {
                        std::string estado = resultado.estado;
                        while (!estado.empty() && std::isspace(static_cast<unsigned char>(estado.front()))) estado.erase(estado.begin());
                        while (!estado.empty() && std::isspace(static_cast<unsigned char>(estado.back()))) estado.pop_back();
                        std::string lower = estado;
                        std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);
                        if (lower == "aceptado" || lower == "aceptado condicional") {
                            doc->state = "AcceptedByDgii";
                            doc->dgiiResponseXml = "Aceptado por DGII: " + estado;
                            scope.docs->update(*doc);
                            scope.uow->saveChanges();
                        } else if (lower == "rechazado") {
                            doc->state = "RejectedByDgii";
                            doc->dgiiResponseXml = "Rechazado por DGII: " + estado;
                            scope.docs->update(*doc);
                            scope.uow->saveChanges();
                        }
                    }
                } else if (!doc->eNcf.empty()) {
                    auto status = client->consultarEstado(doc->rncEmisor, doc->eNcf);
                    std::string estadoTrim = status.estado;
                    while (!estadoTrim.empty() && std::isspace(static_cast<unsigned char>(estadoTrim.front()))) estadoTrim.erase(estadoTrim.begin());
                    while (!estadoTrim.empty() && std::isspace(static_cast<unsigned char>(estadoTrim.back()))) estadoTrim.pop_back();
                    std::string lower = estadoTrim;
                    std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);

                    if (!lower.empty() && lower != "no encontrado") {
                        if (lower == "aceptado" || lower == "aceptado condicional") {
                            doc->state = "AcceptedByDgii";
                            doc->dgiiResponseXml = "Aceptado por DGII (Reconciliado): " + estadoTrim;
                        } else if (lower == "rechazado") {
                            doc->state = "RejectedByDgii";
                            doc->dgiiResponseXml = "Rechazado por DGII (Reconciliado): " + estadoTrim;
                        }
                        scope.docs->update(*doc);
                        scope.uow->saveChanges();
                    } else if (doc->state == "Uncertain" &&
                               lower == "no encontrado" &&
                               doc->signedXmlContent.has_value() && !doc->signedXmlContent->empty()) {
                        if (effectiveSigner && !effectiveSigner->usesFallbackCertificate() &&
                            !effectiveSigner->thumbprint().empty() &&
                            EcfSecurityUtils::hasMismatchedEmbeddedCertificate(*doc->signedXmlContent, effectiveSigner->thumbprint())) {
                            std::string unsignedEcf = EcfSecurityUtils::stripXmlSignature(*doc->signedXmlContent);
                            std::string reSignedEcf = effectiveSigner->signXml(unsignedEcf, doc->rncEmisor);
                            doc->signedXmlContent = reSignedEcf;
                            doc->securityCode = EcfSecurityUtils::calcularCodigoSeguridad(reSignedEcf);
                            scope.docs->update(*doc);
                            scope.uow->saveChanges();
                        }

                        bool isRfce = (doc->eNcf.rfind("E32", 0) == 0 || doc->eNcf.rfind("e32", 0) == 0) && doc->totalAmount < 250000.0;
                        std::string fileName = doc->rncEmisor + doc->eNcf + ".xml";
                        if (isRfce && effectiveSigner && !effectiveSigner->usesFallbackCertificate()) {
                            std::string rfceXml = app::buildRfceXml(*doc, nullptr, "");
                            std::string signedRfce = effectiveSigner->signXml(rfceXml, doc->rncEmisor);
                            auto rfceResp = client->sendRfce(signedRfce, fileName);
                            std::string rfceEstado = rfceResp.estado;
                            while (!rfceEstado.empty() && std::isspace(static_cast<unsigned char>(rfceEstado.front()))) rfceEstado.erase(rfceEstado.begin());
                            while (!rfceEstado.empty() && std::isspace(static_cast<unsigned char>(rfceEstado.back()))) rfceEstado.pop_back();
                            std::string lowerRfce = rfceEstado;
                            std::transform(lowerRfce.begin(), lowerRfce.end(), lowerRfce.begin(), ::tolower);
                            if (rfceResp.codigo == 1 || lowerRfce == "aceptado" || lowerRfce == "aceptado condicional") {
                                doc->trackId = doc->securityCode;
                                doc->state = "AcceptedByDgii";
                                doc->sentToDgiiAt = sys::utcNowIso();
                                doc->dgiiResponseXml = "Aceptado por DGII (RecepcionFC - Retransmitido): " + (rfceEstado.empty() ? "Aceptado" : rfceEstado);
                                scope.docs->update(*doc);
                                scope.uow->saveChanges();
                            }
                        } else {
                            auto reResp = client->sendEcf(*doc->signedXmlContent, fileName);
                            if (!reResp.trackId.empty()) {
                                doc->trackId = reResp.trackId;
                                doc->state = "Signed";
                                doc->sentToDgiiAt = sys::utcNowIso();
                                doc->dgiiResponseXml = "Retransmitido automáticamente tras estado incierto.";
                                scope.docs->update(*doc);
                                scope.uow->saveChanges();
                            }
                        }
                    }
                }
            } catch (...) {}
        }

        Json::Value out;
        out["documentId"] = doc->id;
        if (doc->ncf.has_value()) out["ncf"] = *doc->ncf;
        out["eNcf"] = doc->eNcf;
        out["state"] = doc->state;
        out["totalAmount"] = doc->totalAmount;
        out["itbisAmount"] = doc->itbisAmount;
        out["trackId"] = doc->trackId.value_or("");
        out["securityCode"] = doc->securityCode.value_or("");
        out["receiptDate"] = doc->receiptDate.value_or("");
        out["signedXml"] = doc->signedXmlContent.value_or("");
        out["dgiiResponse"] = doc->dgiiResponseXml.value_or("");
        out["dgiiResponseXml"] = doc->dgiiResponseXml.value_or("");
        out["environment"] = doc->ambiente.value_or("");
        out["sourceTxnId"] = doc->sourceTxnId;
        out["reconciled"] = true;

        callback(json(out, k200OK));
    } catch (const std::exception& ex) {
        Json::Value errBody;
        errBody["error"] = std::string("Error reconciling document: ") + ex.what();
        callback(json(errBody, k500InternalServerError));
    }
}

}
