#include "Api/Controllers/EmisorReceptorController.h"

#include <chrono>
#include <cmath>
#include <ctime>
#include <iomanip>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <mutex>
#include <algorithm>
#include <cctype>

#include <jwt-cpp/jwt.h>
#include <libxml/parser.h>
#include <libxml/xpath.h>
#include <libxml/xpathInternals.h>
#include <drogon/MultiPart.h>
#include <spdlog/spdlog.h>

#include "Api/AppServices.h"
#include "Infrastructure/Security/CanonicalRequestHelper.h"
#include "Infrastructure/Security/EcfSecurityUtils.h"
#include "Infrastructure/Security/EcfXmlSigner.h"
#include "Shared/Common/Sys.h"

using namespace drogon;

namespace ecf::api {

namespace {

constexpr size_t kMaxSeedXmlBytes = 512 * 1024;
constexpr size_t kMaxEcfXmlBytes = 2 * 1024 * 1024;
constexpr size_t kMaxTrackedEntries = 10000;

struct IssuedSeedInfo {
    std::chrono::system_clock::time_point expiresAt;
};

std::mutex g_seedMutex;
std::unordered_map<std::string, IssuedSeedInfo> g_issuedSeeds;

struct ActiveTokenInfo {
    std::chrono::system_clock::time_point expiresAt;
    std::string certSubject;
};

std::mutex g_tokenMutex;
std::unordered_map<std::string, ActiveTokenInfo> g_activeTokens;

void pruneExpiredSeeds() {
    auto now = std::chrono::system_clock::now();
    for (auto it = g_issuedSeeds.begin(); it != g_issuedSeeds.end(); ) {
        if (it->second.expiresAt < now) {
            it = g_issuedSeeds.erase(it);
        } else {
            ++it;
        }
    }
    while (g_issuedSeeds.size() >= kMaxTrackedEntries) {
        auto oldest = std::min_element(
            g_issuedSeeds.begin(), g_issuedSeeds.end(),
            [](const auto& a, const auto& b) { return a.second.expiresAt < b.second.expiresAt; });
        if (oldest == g_issuedSeeds.end()) break;
        g_issuedSeeds.erase(oldest);
    }
}

void pruneExpiredTokens() {
    auto now = std::chrono::system_clock::now();
    for (auto it = g_activeTokens.begin(); it != g_activeTokens.end(); ) {
        if (it->second.expiresAt < now) {
            it = g_activeTokens.erase(it);
        } else {
            ++it;
        }
    }
    while (g_activeTokens.size() >= kMaxTrackedEntries) {
        auto oldest = std::min_element(
            g_activeTokens.begin(), g_activeTokens.end(),
            [](const auto& a, const auto& b) { return a.second.expiresAt < b.second.expiresAt; });
        if (oldest == g_activeTokens.end()) break;
        g_activeTokens.erase(oldest);
    }
}

bool isAuthorizedB2B(const HttpRequestPtr& req, std::string* outSubject = nullptr) {
    std::string auth = req->getHeader("Authorization");
    bool hadBearerPrefix = false;
    std::string token;
    if (auth.rfind("Bearer ", 0) == 0 || auth.rfind("bearer ", 0) == 0) {
        token = auth.substr(7);
        hadBearerPrefix = true;
    } else {
        token = req->getHeader("token");
    }
    while (!token.empty() && std::isspace(static_cast<unsigned char>(token.front()))) token.erase(token.begin());
    while (!token.empty() && std::isspace(static_cast<unsigned char>(token.back()))) token.pop_back();

    if (!token.empty()) {
        {
            std::lock_guard<std::mutex> lock(g_tokenMutex);
            auto it = g_activeTokens.find(token);
            if (it != g_activeTokens.end()) {
                if (std::chrono::system_clock::now() > it->second.expiresAt) {
                    g_activeTokens.erase(it);
                } else {
                    if (outSubject) {
                        *outSubject = it->second.certSubject;
                    }
                    return true;
                }
            }
        }

        if (hadBearerPrefix && token.find('.') != std::string::npos) {
            try {
                const auto& jwtCfg = AppServices::instance().config().jwt;
                if (!jwtCfg.secret.empty()) {
                    auto decoded = jwt::decode(token);
                    auto verifier = jwt::verify()
                                        .allow_algorithm(jwt::algorithm::hs256{jwtCfg.secret})
                                        .with_issuer(jwtCfg.issuer)
                                        .with_audience(jwtCfg.audience);
                    verifier.verify(decoded);
                    if (outSubject) {
                        std::string uname = decoded.has_payload_claim("name")
                                                ? decoded.get_payload_claim("name").as_string()
                                                : std::string("jwt-user");
                        *outSubject = "JWT:" + uname;
                    }
                    return true;
                }
            } catch (...) {
            }
        }
    }

    const std::string& keyId = req->getHeader("x-worker-key-id");
    const std::string& timestampStr = req->getHeader("x-request-timestamp");
    const std::string& nonce = req->getHeader("x-request-nonce");
    const std::string& signature = req->getHeader("x-request-signature");

    if (!keyId.empty() && !timestampStr.empty() && !nonce.empty() && !signature.empty()) {
        try {
            long long clientTs = std::stoll(timestampStr);
            long long serverTs = std::chrono::duration_cast<std::chrono::seconds>(
                                     std::chrono::system_clock::now().time_since_epoch())
                                     .count();
            if (std::abs(serverTs - clientTs) <= 300) {
                const auto& config = AppServices::instance().config();
                if (!config.workerKeyId.empty() && !config.workerSecretKey.empty() &&
                    keyId == config.workerKeyId) {
                    std::string body(req->bodyData(), req->bodyLength());
                    std::string pathAndQuery = req->path();
                    if (!req->query().empty()) {
                        pathAndQuery += "?" + req->query();
                    }
                    std::string canonicalString = infra::CanonicalRequestHelper::buildCanonicalString(
                        req->methodString(), pathAndQuery, timestampStr, nonce, body);
                    std::string computedSignature = infra::CanonicalRequestHelper::computeHmacSha256(
                        config.workerSecretKey, canonicalString);
                    auto nonceCache = AppServices::instance().nonceCache();
                    if (infra::CanonicalRequestHelper::safeCompare(computedSignature, signature) &&
                        nonceCache && nonceCache->tryAddNonce(keyId, nonce, 300.0)) {
                        if (outSubject) {
                            *outSubject = "Worker:" + keyId;
                        }
                        return true;
                    }
                }
            }
        } catch (...) {
        }
    }

    return false;
}

std::string extractXmlContent(const HttpRequestPtr& req) {
    MultiPartParser parser;
    if (parser.parse(req) == 0) {
        if (!parser.getFiles().empty()) {
            const auto& files = parser.getFiles();
            for (const auto& f : files) {
                if (f.getItemName() == "xml" || files.size() == 1) {
                    return std::string(f.fileData(), f.fileLength());
                }
            }
        }
        const auto& params = parser.getParameters();
        auto it = params.find("xml");
        if (it != params.end() && !it->second.empty()) {
            return it->second;
        }
    }
    return std::string(req->getBody());
}

std::string xpathValue(xmlXPathContextPtr ctx, const char* expr) {
    xmlXPathObjectPtr obj = xmlXPathEvalExpression(reinterpret_cast<const xmlChar*>(expr), ctx);
    if (!obj) return "";
    std::string val;
    if (obj->nodesetval && obj->nodesetval->nodeNr > 0) {
        xmlNodePtr node = obj->nodesetval->nodeTab[0];
        xmlChar* content = xmlNodeGetContent(node);
        if (content) {
            val = reinterpret_cast<char*>(content);
            xmlFree(content);
        }
    }
    xmlXPathFreeObject(obj);
    while (!val.empty() && std::isspace(static_cast<unsigned char>(val.front()))) val.erase(val.begin());
    while (!val.empty() && std::isspace(static_cast<unsigned char>(val.back()))) val.pop_back();
    return val;
}

std::string stripHyphens(std::string s) {
    s.erase(std::remove(s.begin(), s.end(), '-'), s.end());
    return s;
}

std::string formatIsoUtc(std::chrono::system_clock::time_point tp) {
    std::time_t tt = std::chrono::system_clock::to_time_t(tp);
    std::tm tm{};
#if defined(_WIN32)
    gmtime_s(&tm, &tt);
#else
    gmtime_r(&tt, &tm);
#endif
    char buf[64];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
    return std::string(buf);
}

std::string escapeXml(const std::string& input) {
    std::string out;
    out.reserve(input.size());
    for (char c : input) {
        switch (c) {
            case '&': out.append("&amp;"); break;
            case '<': out.append("&lt;"); break;
            case '>': out.append("&gt;"); break;
            case '"': out.append("&quot;"); break;
            case '\'': out.append("&apos;"); break;
            default: out.push_back(c); break;
        }
    }
    return out;
}

bool isValidRncOrCedula(const std::string& s) {
    if (s.size() != 9 && s.size() != 11) return false;
    for (char c : s) {
        if (!std::isdigit(static_cast<unsigned char>(c))) return false;
    }
    return true;
}

bool isValidEncf(const std::string& s) {

    if (s.size() != 13 || s[0] != 'E') return false;

    std::string type = s.substr(1, 2);
    static const std::unordered_set<std::string> validTypes = {
        "31", "32", "33", "34", "41", "43", "44", "45", "46", "47"
    };
    if (validTypes.find(type) == validTypes.end()) {
        return false;
    }

    for (size_t i = 3; i < s.size(); ++i) {
        if (!std::isdigit(static_cast<unsigned char>(s[i]))) return false;
    }
    return true;
}

bool enforceFeRateLimit(const HttpRequestPtr& req,
                        const std::function<void(const HttpResponsePtr&)>& callback) {
    std::string clientIp = req->getHeader("X-Forwarded-For");
    if (!clientIp.empty()) {
        auto comma = clientIp.find(',');
        if (comma != std::string::npos) clientIp = clientIp.substr(0, comma);
        while (!clientIp.empty() && std::isspace(static_cast<unsigned char>(clientIp.front()))) clientIp.erase(clientIp.begin());
        while (!clientIp.empty() && std::isspace(static_cast<unsigned char>(clientIp.back()))) clientIp.pop_back();
    }
    if (clientIp.empty()) {
        clientIp = req->getPeerAddr().toIp();
    }
    if (!infra::EcfSecurityUtils::checkPerIpRateLimit("fe-receptor", clientIp, 30, std::chrono::seconds(60))) {
        auto resp = HttpResponse::newHttpResponse();
        resp->setStatusCode(k429TooManyRequests);
        resp->setBody("Limite de solicitudes excedido en interfaz B2B Emisor-Receptor (maximo 30 por minuto).");
        callback(resp);
        return false;
    }
    return true;
}

}

void EmisorReceptorController::recepcioneCF(const HttpRequestPtr& req,
                                            std::function<void(const HttpResponsePtr&)>&& callback) {
    if (!enforceFeRateLimit(req, callback)) return;
    if (!isAuthorizedB2B(req)) {
        auto resp = HttpResponse::newHttpResponse();
        resp->setStatusCode(k401Unauthorized);
        resp->setBody("Acceso no autorizado: Token de autenticación B2B ausente, inválido o expirado.");
        callback(resp);
        return;
    }

    if (req->bodyLength() > kMaxEcfXmlBytes + 65536) {
        auto resp = HttpResponse::newHttpResponse();
        resp->setStatusCode(k400BadRequest);
        resp->setBody("El tamaño de la carga XML excede el límite máximo permitido (2 MB).");
        callback(resp);
        return;
    }

    std::string xmlContent = extractXmlContent(req);
    if (xmlContent.empty()) {
        auto resp = HttpResponse::newHttpResponse();
        resp->setStatusCode(k400BadRequest);
        resp->setBody("Archivo XML no provisto o vacío.");
        callback(resp);
        return;
    }

    if (xmlContent.size() > kMaxEcfXmlBytes) {
        auto resp = HttpResponse::newHttpResponse();
        resp->setStatusCode(k400BadRequest);
        resp->setBody("El tamaño del XML de e-CF excede el límite máximo permitido (2 MB).");
        callback(resp);
        return;
    }

    std::string senderSubject;
    std::string sigErr;
    if (!infra::EcfXmlSigner::verifyEnvelopedXmlSignature(xmlContent, {"ECF"}, senderSubject, sigErr)) {
        auto resp = HttpResponse::newHttpResponse();
        resp->setStatusCode(k400BadRequest);
        resp->setBody("Firma digital XMLDSig inválida en e-CF recibido: " + sigErr);
        callback(resp);
        return;
    }

    xmlDocPtr doc = xmlReadMemory(xmlContent.c_str(), static_cast<int>(xmlContent.size()), "ecf.xml", nullptr, XML_PARSE_NONET | XML_PARSE_NOERROR | XML_PARSE_NOWARNING);
    if (!doc) {
        auto resp = HttpResponse::newHttpResponse();
        resp->setStatusCode(k400BadRequest);
        resp->setBody("El archivo enviado no es un XML válido.");
        callback(resp);
        return;
    }

    xmlXPathContextPtr xpathCtx = xmlXPathNewContext(doc);
    std::string rncEmisor = xpathValue(xpathCtx, "//*[local-name()='RNCEmisor']");
    std::string rncComprador = xpathValue(xpathCtx, "//*[local-name()='RNCComprador']");
    std::string encf = xpathValue(xpathCtx, "//*[local-name()='eNCF']");
    xmlXPathFreeContext(xpathCtx);
    xmlFreeDoc(doc);

    if (rncEmisor.empty() || encf.empty() || rncComprador.empty()) {
        auto resp = HttpResponse::newHttpResponse();
        resp->setStatusCode(k400BadRequest);
        resp->setBody("El XML de e-CF provisto no contiene las etiquetas obligatorias RNCEmisor, RNCComprador o eNCF.");
        callback(resp);
        return;
    }

    if (!isValidRncOrCedula(rncEmisor) || !isValidRncOrCedula(rncComprador) || !isValidEncf(encf)) {
        auto resp = HttpResponse::newHttpResponse();
        resp->setStatusCode(k400BadRequest);
        resp->setBody("Valores fiscales con formato inválido en XML (RNCEmisor, RNCComprador o eNCF).");
        callback(resp);
        return;
    }

    auto resolver = AppServices::instance().tenantSignerResolver();
    auto signer = resolver ? resolver->resolveTenantSignerOnly(rncComprador) : nullptr;
    if (!signer || signer == AppServices::instance().signer() || signer->usesFallbackCertificate()) {
        auto resp = HttpResponse::newHttpResponse();
        resp->setStatusCode(k404NotFound);
        resp->setBody("El RNCComprador especificado no corresponde a ninguna empresa receptora registrada o con certificado activo en esta plataforma.");
        callback(resp);
        return;
    }

    auto now = std::chrono::system_clock::now();
    std::time_t tt = std::chrono::system_clock::to_time_t(now);
    std::time_t dom_tt = tt - (4 * 3600);
    std::tm tm{};
#if defined(_WIN32)
    gmtime_s(&tm, &dom_tt);
#else
    gmtime_r(&dom_tt, &tm);
#endif
    char fechaHora[64];
    std::strftime(fechaHora, sizeof(fechaHora), "%d-%m-%Y %H:%M:%S", &tm);

    std::ostringstream ss;
    ss << "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
       << "<ARECF>\n"
       << "  <DetalleAcusedeRecibo>\n"
       << "    <Version>1.0</Version>\n"
       << "    <RNCEmisor>" << escapeXml(rncEmisor) << "</RNCEmisor>\n"
       << "    <RNCComprador>" << escapeXml(rncComprador) << "</RNCComprador>\n"
       << "    <eNCF>" << escapeXml(encf) << "</eNCF>\n"
       << "    <Estado>0</Estado>\n"
       << "    <FechaHoraAcuseRecibo>" << fechaHora << "</FechaHoraAcuseRecibo>\n"
       << "  </DetalleAcusedeRecibo>\n"
       << "</ARECF>\n";

    std::string unsignedArecf = ss.str();
    try {
        std::string signedArecf = signer->signXml(unsignedArecf, rncComprador);
        auto resp = HttpResponse::newHttpResponse();
        resp->setStatusCode(k200OK);
        resp->setContentTypeCode(CT_APPLICATION_XML);
        resp->setBody(signedArecf);
        callback(resp);
    } catch (const std::exception& ex) {
        auto resp = HttpResponse::newHttpResponse();
        resp->setStatusCode(k400BadRequest);
        resp->setBody(std::string("Error al procesar la recepción de e-CF: ") + ex.what());
        callback(resp);
    }
}

void EmisorReceptorController::aprobacionComercial(const HttpRequestPtr& req,
                                                  std::function<void(const HttpResponsePtr&)>&& callback) {
    if (!enforceFeRateLimit(req, callback)) return;
    std::string callerSubject;
    if (!isAuthorizedB2B(req, &callerSubject)) {
        auto resp = HttpResponse::newHttpResponse();
        resp->setStatusCode(k401Unauthorized);
        resp->setBody("Acceso no autorizado: Token de autenticación B2B ausente, inválido o expirado.");
        callback(resp);
        return;
    }

    if (req->bodyLength() > kMaxEcfXmlBytes + 65536) {
        auto resp = HttpResponse::newHttpResponse();
        resp->setStatusCode(k400BadRequest);
        resp->setBody("El tamaño de la carga XML excede el límite máximo permitido (2 MB).");
        callback(resp);
        return;
    }

    std::string xmlContent = extractXmlContent(req);
    if (xmlContent.empty()) {
        auto resp = HttpResponse::newHttpResponse();
        resp->setStatusCode(k400BadRequest);
        resp->setBody("Archivo XML de aprobación comercial no provisto o vacío.");
        callback(resp);
        return;
    }

    if (xmlContent.size() > kMaxEcfXmlBytes) {
        auto resp = HttpResponse::newHttpResponse();
        resp->setStatusCode(k400BadRequest);
        resp->setBody("El tamaño del XML de aprobación comercial excede el límite máximo permitido (2 MB).");
        callback(resp);
        return;
    }

    std::string signerSubject;
    std::string sigErr;
    if (!infra::EcfXmlSigner::verifyEnvelopedXmlSignature(
            xmlContent, {"ACECF", "AprobacionComercial"}, signerSubject, sigErr)) {
        auto resp = HttpResponse::newHttpResponse();
        resp->setStatusCode(k400BadRequest);
        resp->setBody("Firma digital XMLDSig inválida en aprobación comercial: " + sigErr);
        callback(resp);
        return;
    }

    xmlDocPtr doc = xmlReadMemory(xmlContent.c_str(), static_cast<int>(xmlContent.size()), "aprobacion.xml", nullptr, XML_PARSE_NONET | XML_PARSE_NOERROR | XML_PARSE_NOWARNING);
    if (!doc) {
        auto resp = HttpResponse::newHttpResponse();
        resp->setStatusCode(k400BadRequest);
        resp->setBody("Error al procesar la aprobación comercial: XML inválido.");
        callback(resp);
        return;
    }

    xmlXPathContextPtr xpathCtx = xmlXPathNewContext(doc);
    std::string rncEmisor = xpathValue(xpathCtx, "//*[local-name()='RNCEmisor']");
    std::string rncComprador = xpathValue(xpathCtx, "//*[local-name()='RNCComprador']");
    std::string encf = xpathValue(xpathCtx, "//*[local-name()='eNCF']");
    std::string estado = xpathValue(xpathCtx, "//*[local-name()='Estado']");
    if (estado.empty()) {
        estado = xpathValue(xpathCtx, "//*[local-name()='EstadoAprobacion']");
    }
    xmlXPathFreeContext(xpathCtx);
    xmlFreeDoc(doc);

    if (rncEmisor.empty() || rncComprador.empty() || encf.empty() || estado.empty()) {
        auto resp = HttpResponse::newHttpResponse();
        resp->setStatusCode(k400BadRequest);
        resp->setBody("El XML de aprobación comercial no contiene las etiquetas obligatorias (RNCEmisor, RNCComprador, eNCF, Estado).");
        callback(resp);
        return;
    }

    if (!isValidRncOrCedula(rncEmisor) || !isValidRncOrCedula(rncComprador) || !isValidEncf(encf)) {
        auto resp = HttpResponse::newHttpResponse();
        resp->setStatusCode(k400BadRequest);
        resp->setBody("Valores fiscales con formato inválido en XML de aprobación comercial (RNCEmisor, RNCComprador o eNCF).");
        callback(resp);
        return;
    }

    auto resolver = AppServices::instance().tenantSignerResolver();
    auto signer = resolver ? resolver->resolveTenantSignerOnly(rncComprador) : nullptr;
    if (!signer || signer == AppServices::instance().signer() || signer->usesFallbackCertificate()) {
        auto resp = HttpResponse::newHttpResponse();
        resp->setStatusCode(k404NotFound);
        resp->setBody("El RNCComprador especificado no corresponde a ninguna empresa receptora registrada o con certificado activo en esta plataforma.");
        callback(resp);
        return;
    }

    spdlog::info("Aprobación comercial procesada para eNCF: {}, RNCEmisor: {}, RNCComprador: {}, Estado: {}, Caller: {}",
                 encf, rncEmisor, rncComprador, estado, callerSubject);

    std::string accept = req->getHeader("Accept");
    if (accept.find("application/json") != std::string::npos) {
        Json::Value j;
        j["codigo"] = "1";
        j["estado"] = "Aceptado";
        j["mensaje"] = "Aprobación comercial procesada correctamente.";
        auto resp = HttpResponse::newHttpJsonResponse(j);
        resp->setStatusCode(k200OK);
        callback(resp);
        return;
    }

    std::ostringstream ss;
    ss << "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
       << "<RespuestaAprobacionComercial>\n"
       << "  <codigo>1</codigo>\n"
       << "  <estado>Aceptado</estado>\n"
       << "  <mensaje>Aprobación comercial procesada correctamente.</mensaje>\n"
       << "</RespuestaAprobacionComercial>";

    auto resp = HttpResponse::newHttpResponse();
    resp->setStatusCode(k200OK);
    resp->setContentTypeCode(CT_APPLICATION_XML);
    resp->setBody(ss.str());
    callback(resp);
}

void EmisorReceptorController::getSemilla(const HttpRequestPtr& req,
                                         std::function<void(const HttpResponsePtr&)>&& callback) {
    if (!enforceFeRateLimit(req, callback)) return;
    std::string seedVal = sys::newUuid();
    auto now = std::chrono::system_clock::now();
    std::string fecha = infra::EcfSecurityUtils::formatDominicanIsoOffset(now);

    {
        std::lock_guard<std::mutex> lock(g_seedMutex);
        pruneExpiredSeeds();
        g_issuedSeeds[seedVal] = { now + std::chrono::minutes(10) };
    }

    std::ostringstream ss;
    ss << "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
       << "<SemillaModel xmlns:xsi=\"http://www.w3.org/2001/XMLSchema-instance\" xmlns:xsd=\"http://www.w3.org/2001/XMLSchema\">\n"
       << "  <valor>" << seedVal << "</valor>\n"
       << "  <fecha>" << fecha << "</fecha>\n"
       << "</SemillaModel>";

    auto resp = HttpResponse::newHttpResponse();
    resp->setStatusCode(k200OK);
    resp->setContentTypeCode(CT_APPLICATION_XML);
    resp->setBody(ss.str());
    callback(resp);
}

void EmisorReceptorController::validarSemilla(const HttpRequestPtr& req,
                                             std::function<void(const HttpResponsePtr&)>&& callback) {
    if (!enforceFeRateLimit(req, callback)) return;
    if (req->bodyLength() > kMaxSeedXmlBytes + 65536) {
        auto resp = HttpResponse::newHttpResponse();
        resp->setStatusCode(k400BadRequest);
        resp->setBody("El tamaño de la carga XML de semilla excede el límite permitido (512 KB).");
        callback(resp);
        return;
    }

    std::string xmlContent = extractXmlContent(req);
    if (xmlContent.empty()) {
        auto resp = HttpResponse::newHttpResponse();
        resp->setStatusCode(k400BadRequest);
        resp->setBody("Archivo XML de semilla firmada no provisto.");
        callback(resp);
        return;
    }

    if (xmlContent.size() > kMaxSeedXmlBytes) {
        auto resp = HttpResponse::newHttpResponse();
        resp->setStatusCode(k400BadRequest);
        resp->setBody("El tamaño del XML de semilla excede el límite permitido (512 KB).");
        callback(resp);
        return;
    }

    std::string subject;
    std::string sigErr;
    if (!infra::EcfXmlSigner::verifyEnvelopedXmlSignature(
            xmlContent, {"SemillaModel"}, subject, sigErr)) {
        auto resp = HttpResponse::newHttpResponse();
        resp->setStatusCode(k400BadRequest);
        resp->setBody("Error de validación de firma digital en semilla: " + sigErr);
        callback(resp);
        return;
    }

    xmlDocPtr doc = xmlReadMemory(xmlContent.c_str(), static_cast<int>(xmlContent.size()), "semilla.xml", nullptr, XML_PARSE_NONET | XML_PARSE_NOERROR | XML_PARSE_NOWARNING);
    if (!doc) {
        auto resp = HttpResponse::newHttpResponse();
        resp->setStatusCode(k400BadRequest);
        resp->setBody("Error al validar semilla: XML malformado.");
        callback(resp);
        return;
    }

    xmlXPathContextPtr xpathCtx = xmlXPathNewContext(doc);
    std::string valor = xpathValue(xpathCtx, "//*[local-name()='valor']");
    xmlXPathFreeContext(xpathCtx);
    xmlFreeDoc(doc);

    if (valor.empty()) {
        auto resp = HttpResponse::newHttpResponse();
        resp->setStatusCode(k400BadRequest);
        resp->setBody("La semilla provista no contiene el elemento valor.");
        callback(resp);
        return;
    }

    {
        std::lock_guard<std::mutex> lock(g_seedMutex);
        pruneExpiredSeeds();
        auto it = g_issuedSeeds.find(valor);
        if (it == g_issuedSeeds.end()) {
            auto resp = HttpResponse::newHttpResponse();
            resp->setStatusCode(k400BadRequest);
            resp->setBody("La semilla provista no fue emitida por este servidor o ya ha expirado.");
            callback(resp);
            return;
        }
        g_issuedSeeds.erase(it);
    }

    std::string token = stripHyphens(sys::newUuid());
    auto now = std::chrono::system_clock::now();
    std::string expedido = formatIsoUtc(now);
    auto expTime = now + std::chrono::hours(1);
    std::string expira = formatIsoUtc(expTime);

    {
        std::lock_guard<std::mutex> lock(g_tokenMutex);
        pruneExpiredTokens();
        g_activeTokens[token] = { expTime, subject };
    }

    std::string accept = req->getHeader("Accept");
    if (accept.find("application/json") != std::string::npos) {
        Json::Value j;
        j["token"] = token;
        j["expira"] = expira;
        j["expedido"] = expedido;
        auto resp = HttpResponse::newHttpJsonResponse(j);
        resp->setStatusCode(k200OK);
        callback(resp);
        return;
    }

    std::ostringstream ss;
    ss << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
       << "<RespuestaAutenticacion>\n"
       << "  <token>" << token << "</token>\n"
       << "  <expira>" << expira << "</expira>\n"
       << "  <expedido>" << expedido << "</expedido>\n"
       << "</RespuestaAutenticacion>";

    auto resp = HttpResponse::newHttpResponse();
    resp->setStatusCode(k200OK);
    resp->setContentTypeCode(CT_APPLICATION_XML);
    resp->setBody(ss.str());
    callback(resp);
}

}
