#include "Application/Services/EcfStatusReconciler.h"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <string>
#include <unordered_map>
#include <spdlog/spdlog.h>

#include "Application/Ecf/CanonicalXmlBuilder.h"
#include "Infrastructure/EcfClient.h"
#include "Infrastructure/Security/EcfSecurityUtils.h"
#include "Shared/Common/Sys.h"

namespace ecf::app {

EcfStatusReconciler::EcfStatusReconciler(std::shared_ptr<domain::IEcfDocumentRepository> docsRepo,
                                        std::shared_ptr<domain::IUnitOfWork> uow,
                                        std::shared_ptr<domain::IEcfClient> ecfClient,
                                        domain::EcfStatusPollingOptions options,
                                        std::shared_ptr<domain::ITenantSignerResolver> signerResolver,
                                        std::shared_ptr<domain::ICacheService> cacheService)
    : docsRepo_(std::move(docsRepo)),
      uow_(std::move(uow)),
      ecfClient_(std::move(ecfClient)),
      options_(options),
      signerResolver_(std::move(signerResolver)),
      cacheService_(std::move(cacheService)) {}

int EcfStatusReconciler::reconcile() {
    if (!docsRepo_ || !uow_ || !ecfClient_) return 0;

    auto now = std::chrono::system_clock::now();
    auto minAgeCutoff = now - std::chrono::minutes(options_.minDocumentAgeMinutes);
    auto pollDueCutoff = now - std::chrono::minutes(options_.pollingIntervalMinutes);

    std::string minAgeIso = sys::toIsoUtc(minAgeCutoff);
    std::string pollDueIso = sys::toIsoUtc(pollDueCutoff);

    std::vector<domain::EcfDocument> due;
    try {
        due = docsRepo_->getDueForStatusCheck(minAgeIso, pollDueIso, 150);
    } catch (const std::exception& ex) {
        spdlog::error("[EcfStatusReconciler] Error fetching due documents: {}", ex.what());
        return 0;
    }

    int processed = 0;
    std::string nowIso = sys::toIsoUtc(now);
    std::unordered_map<std::string, std::shared_ptr<domain::IEcfClient>> clientCache;

    for (auto& doc : due) {
        processed++;

        if (doc.sentToDgiiAt.has_value()) {
            auto sentTime = sys::parseIsoUtc(*doc.sentToDgiiAt);
            if (sentTime != std::chrono::system_clock::time_point{}) {
                auto age = now - sentTime;
                if (age >= std::chrono::hours(options_.maxPollingWindowHours)) {
                    doc.state = "RequiresManualReview";
                    doc.lastStatusCheckAt = nowIso;
                    spdlog::critical(
                        "e-CF {} (RNC {}) lleva {}h sin confirmación definitiva de DGII "
                        "(ventana de {}h agotada); requiere revisión manual.",
                        doc.eNcf, doc.rncEmisor,
                        std::chrono::duration_cast<std::chrono::hours>(age).count(),
                        options_.maxPollingWindowHours);
                    try {
                        docsRepo_->update(doc);
                    } catch (...) {}
                    continue;
                }
            }
        }

        domain::EcfEnvironment envToUse = domain::EcfEnvironment::Cert;
        if (doc.ambiente.has_value()) {
            std::string ambLower = *doc.ambiente;
            std::transform(ambLower.begin(), ambLower.end(), ambLower.begin(), ::tolower);
            if (ambLower == "produccion" || ambLower == "ecf" || ambLower == "prod" || ambLower == "3") {
                envToUse = domain::EcfEnvironment::Prod;
            } else if (ambLower == "precertificacion" || ambLower == "testecf" || ambLower == "test" || ambLower == "1") {
                envToUse = domain::EcfEnvironment::Test;
            } else {
                envToUse = domain::EcfEnvironment::Cert;
            }
        }

        std::string cacheKey = doc.rncEmisor + "_" + doc.tenantId + "_" + std::to_string(static_cast<int>(envToUse));
        auto clientToUse = ecfClient_;
        std::shared_ptr<domain::IEcfXmlSigner> dynamicSigner;
        if (signerResolver_ && !doc.rncEmisor.empty()) {
            try {
                dynamicSigner = signerResolver_->resolveTenantSignerOnly(doc.rncEmisor, doc.tenantId);
                if (!dynamicSigner) {
                    dynamicSigner = signerResolver_->resolveSigner(doc.rncEmisor);
                }
            } catch (const std::exception& ex) {
                spdlog::warn("[EcfStatusReconciler] No se pudo resolver signer para {} ({}): {}", doc.rncEmisor, doc.tenantId, ex.what());
                continue;
            }
        }
        auto cachedIt = clientCache.find(cacheKey);
        if (cachedIt != clientCache.end()) {
            clientToUse = cachedIt->second;
        } else if (dynamicSigner && !doc.rncEmisor.empty()) {
            try {
                domain::EcfClientOptions clientOpts;
                clientOpts.rncEmisor = doc.rncEmisor;
                clientOpts.environment = envToUse;
                clientOpts.mode = domain::IntegrationMode::DgiiDirect;
                clientOpts.validateSchemasLocal = false;
                clientToUse = std::make_shared<infra::EcfClient>(clientOpts, nullptr, cacheService_, nullptr, dynamicSigner);
                clientCache[cacheKey] = clientToUse;
            } catch (const std::exception& ex) {
                spdlog::debug("[EcfStatusReconciler] No se pudo construir cliente para {}: {}", doc.rncEmisor, ex.what());
            }
        }

        std::string estado;
        if (doc.trackId.has_value() && !doc.trackId->empty()) {
            try {
                auto resultado = clientToUse->consultarResultado(*doc.trackId);
                if (!resultado.estado.empty()) {
                    estado = resultado.estado;
                    while (!estado.empty() && std::isspace(static_cast<unsigned char>(estado.front()))) estado.erase(estado.begin());
                    while (!estado.empty() && std::isspace(static_cast<unsigned char>(estado.back()))) estado.pop_back();

                    if (!resultado.mensajes.empty()) {
                        std::string msg = "[" + resultado.estado + "] ";
                        for (size_t i = 0; i < resultado.mensajes.size(); ++i) {
                            if (i > 0) msg += "; ";
                            msg += "[" + resultado.mensajes[i].codigo + "] " + resultado.mensajes[i].valor;
                        }
                        doc.dgiiResponseXml = msg;
                    } else {
                        doc.dgiiResponseXml = "Estado DGII: " + estado;
                    }
                }
            } catch (...) {

            }
        }

        if (estado.empty() || estado == "No encontrado" || estado == "no encontrado") {
            try {
                auto response = clientToUse->consultarEstado(
                    doc.rncEmisor, doc.eNcf, doc.rncComprador, doc.securityCode);
                if (!response.estado.empty()) {
                    estado = response.estado;
                    while (!estado.empty() && std::isspace(static_cast<unsigned char>(estado.front()))) estado.erase(estado.begin());
                    while (!estado.empty() && std::isspace(static_cast<unsigned char>(estado.back()))) estado.pop_back();
                    doc.dgiiResponseXml = "Estado DGII: " + estado;
                }
            } catch (const std::exception& ex) {
                doc.lastStatusCheckAt = nowIso;
                doc.statusCheckAttempts += 1;
                try {
                    docsRepo_->update(doc);
                } catch (...) {}
                spdlog::warn("Fallo consultando estado DGII para e-CF {}: {}; se reintentará.", doc.eNcf, ex.what());
                continue;
            }
        }

        doc.lastStatusCheckAt = nowIso;
        doc.statusCheckAttempts += 1;

        std::string lowerEstado = estado;
        std::transform(lowerEstado.begin(), lowerEstado.end(), lowerEstado.begin(), ::tolower);

        if (lowerEstado == "aceptado" || lowerEstado == "aceptado condicional") {
            doc.state = "AcceptedByDgii";
            spdlog::info("e-CF {}: DGII confirmó '{}'.", doc.eNcf, estado);
        } else if (lowerEstado == "rechazado") {
            doc.state = "RejectedByDgii";
            spdlog::critical(
                "ALERTA: e-CF {} (RNC {}) fue aceptado en recepción y luego "
                "RECHAZADO por DGII tras verificación posterior. Requiere atención — el "
                "comprobante no tiene validez fiscal.",
                doc.eNcf, doc.rncEmisor);
        } else if (doc.state == "Uncertain" &&
                   (!doc.trackId.has_value() || doc.trackId->empty()) &&
                   (lowerEstado == "no encontrado") &&
                   doc.signedXmlContent.has_value() && !doc.signedXmlContent->empty()) {
            try {
                if (dynamicSigner && !dynamicSigner->usesFallbackCertificate() &&
                    !dynamicSigner->thumbprint().empty() &&
                    infra::EcfSecurityUtils::hasMismatchedEmbeddedCertificate(*doc.signedXmlContent, dynamicSigner->thumbprint())) {
                    std::string unsignedEcf = infra::EcfSecurityUtils::stripXmlSignature(*doc.signedXmlContent);
                    std::string reSignedEcf = dynamicSigner->signXml(unsignedEcf, doc.rncEmisor);
                    doc.signedXmlContent = reSignedEcf;
                    doc.securityCode = infra::EcfSecurityUtils::calcularCodigoSeguridad(reSignedEcf);
                }

                bool isRfce = (doc.eNcf.rfind("E32", 0) == 0 || doc.eNcf.rfind("e32", 0) == 0) && doc.totalAmount < 250000.0;
                std::string fileName = doc.rncEmisor + doc.eNcf + ".xml";
                if (isRfce && dynamicSigner && !dynamicSigner->usesFallbackCertificate()) {
                    std::string rfceXml = app::buildRfceXml(doc, nullptr, "");
                    std::string signedRfce = dynamicSigner->signXml(rfceXml, doc.rncEmisor);
                    auto rfceResp = clientToUse->sendRfce(signedRfce, fileName);
                    std::string rfceEstado = rfceResp.estado;
                    while (!rfceEstado.empty() && std::isspace(static_cast<unsigned char>(rfceEstado.front()))) rfceEstado.erase(rfceEstado.begin());
                    while (!rfceEstado.empty() && std::isspace(static_cast<unsigned char>(rfceEstado.back()))) rfceEstado.pop_back();
                    std::string lowerRfce = rfceEstado;
                    std::transform(lowerRfce.begin(), lowerRfce.end(), lowerRfce.begin(), ::tolower);
                    if (rfceResp.codigo == 1 || lowerRfce == "aceptado" || lowerRfce == "aceptado condicional") {
                        doc.trackId = doc.securityCode;
                        doc.state = "AcceptedByDgii";
                        doc.sentToDgiiAt = nowIso;
                        doc.dgiiResponseXml = "Aceptado por DGII (RecepcionFC - Retransmitido): " + (rfceEstado.empty() ? "Aceptado" : rfceEstado);
                    } else if (!rfceEstado.empty() || !rfceResp.mensajes.empty()) {
                        doc.state = "RejectedByDgii";
                        doc.dgiiResponseXml = !rfceEstado.empty() ? rfceEstado : "Rechazado por RecepcionFC";
                    }
                } else {
                    auto reResp = clientToUse->sendEcf(*doc.signedXmlContent, fileName);
                    if (!reResp.trackId.empty()) {
                        doc.trackId = reResp.trackId;
                        doc.state = "Signed";
                        doc.sentToDgiiAt = nowIso;
                        doc.dgiiResponseXml = "Retransmitido automáticamente tras estado incierto.";
                    } else if (reResp.error.has_value() && !reResp.error->empty()) {
                        doc.state = "RejectedByDgii";
                        doc.dgiiResponseXml = *reResp.error;
                    }
                }
            } catch (...) {}
        }
        try {
            docsRepo_->update(doc);
        } catch (...) {}
    }

    if (processed > 0) {
        try {
            uow_->saveChanges();
        } catch (const std::exception& ex) {
            spdlog::error("[EcfStatusReconciler] Error saving changes: {}", ex.what());
        }
    }

    return processed;
}

}
