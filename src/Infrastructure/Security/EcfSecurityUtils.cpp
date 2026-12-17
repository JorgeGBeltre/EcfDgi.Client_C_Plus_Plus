#include "Infrastructure/Security/EcfSecurityUtils.h"

#include <libxml/parser.h>
#include <libxml/tree.h>
#include <libxml/xpath.h>
#include <libxml/xpathInternals.h>

#include <openssl/bio.h>
#include <openssl/evp.h>
#include <openssl/sha.h>
#include <openssl/x509.h>

#include <array>
#include <cctype>
#include <cstdio>
#include <sstream>

#include "Domain/Exceptions/EcfException.h"

namespace ecf::infra::EcfSecurityUtils {

namespace {

using domain::EcfException;

std::string money(double v) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.2f", v);
    return std::string(buf);
}

}

std::string extractSignatureValue(const std::string& signedXml) {
    if (signedXml.find('<') == std::string::npos) {
        size_t a = signedXml.find_first_not_of(" \t\r\n");
        size_t b = signedXml.find_last_not_of(" \t\r\n");
        if (a != std::string::npos) {
            return signedXml.substr(a, b - a + 1);
        }
        throw EcfException("El SignatureValue está vacío.");
    }

    xmlDocPtr doc = xmlReadMemory(signedXml.c_str(),
                                  static_cast<int>(signedXml.size()),
                                  "signed.xml", nullptr,
                                  XML_PARSE_NOERROR | XML_PARSE_NOWARNING | XML_PARSE_NONET);
    if (!doc) throw EcfException("El XML firmado es inválido.");

    xmlXPathContextPtr ctx = xmlXPathNewContext(doc);
    xmlXPathRegisterNs(ctx, reinterpret_cast<const xmlChar*>("ds"),
                       reinterpret_cast<const xmlChar*>("http://www.w3.org/2000/09/xmldsig#"));
    xmlXPathObjectPtr obj = xmlXPathEvalExpression(
        reinterpret_cast<const xmlChar*>("//ds:SignatureValue | //*[local-name()='SignatureValue']"), ctx);

    std::string value;
    if (obj && obj->nodesetval && obj->nodesetval->nodeNr > 0) {
        xmlChar* content = xmlNodeGetContent(obj->nodesetval->nodeTab[0]);
        if (content) {
            value = reinterpret_cast<const char*>(content);
            xmlFree(content);
        }
    }
    if (obj) xmlXPathFreeObject(obj);
    if (ctx) xmlXPathFreeContext(ctx);
    xmlFreeDoc(doc);

    size_t a = value.find_first_not_of(" \t\r\n");
    size_t b = value.find_last_not_of(" \t\r\n");
    if (a == std::string::npos)
        throw EcfException(
            "El XML no contiene un nodo SignatureValue. ¿Fue firmado correctamente?");
    return value.substr(a, b - a + 1);
}

std::string calcularCodigoSeguridad(const std::string& signedXml) {
    const std::string signatureValue = extractSignatureValue(signedXml);
    if (signatureValue.empty() || signatureValue.length() < 6) {
        throw EcfException("El SignatureValue es inválido o tiene menos de 6 caracteres.");
    }
    return signatureValue.substr(0, 6);
}

std::optional<std::string> extractFechaHoraFirma(const std::string& signedXml) {
    if (signedXml.find('<') == std::string::npos) return std::nullopt;

    xmlDocPtr doc = xmlReadMemory(signedXml.c_str(),
                                  static_cast<int>(signedXml.size()),
                                  "signed.xml", nullptr,
                                  XML_PARSE_NOERROR | XML_PARSE_NOWARNING | XML_PARSE_NONET);
    if (!doc) return std::nullopt;

    xmlXPathContextPtr ctx = xmlXPathNewContext(doc);
    if (!ctx) {
        xmlFreeDoc(doc);
        return std::nullopt;
    }

    xmlXPathObjectPtr obj = xmlXPathEvalExpression(
        reinterpret_cast<const xmlChar*>("//*[local-name()='FechaHoraFirma']"), ctx);

    std::string value;
    if (obj && obj->nodesetval && obj->nodesetval->nodeNr > 0) {
        xmlChar* content = xmlNodeGetContent(obj->nodesetval->nodeTab[0]);
        if (content) {
            value = reinterpret_cast<const char*>(content);
            xmlFree(content);
        }
    }
    if (obj) xmlXPathFreeObject(obj);
    xmlXPathFreeContext(ctx);
    xmlFreeDoc(doc);

    size_t a = value.find_first_not_of(" \t\r\n");
    size_t b = value.find_last_not_of(" \t\r\n");
    if (a == std::string::npos) return std::nullopt;
    return value.substr(a, b - a + 1);
}

std::string buildTimbreUrl(const std::string& baseUrl,
                           const domain::TimbreEcfRequest& req) {
    bool isE43 = req.eNcf.rfind("E43", 0) == 0 || req.eNcf.rfind("e43", 0) == 0;
    bool omitEmptyBuyer = isE43 || (req.rncComprador.empty() && (
        req.eNcf.rfind("E33", 0) == 0 || req.eNcf.rfind("e33", 0) == 0 ||
        req.eNcf.rfind("E34", 0) == 0 || req.eNcf.rfind("e34", 0) == 0 ||
        req.eNcf.rfind("E47", 0) == 0 || req.eNcf.rfind("e47", 0) == 0));

    std::ostringstream os;
    os << baseUrl
       << "?rncemisor=" << urlEncode(req.rncEmisor);
    if (!omitEmptyBuyer) {
        os << "&rnccomprador=" << urlEncode(req.rncComprador);
    }
    os << "&encf=" << urlEncode(req.eNcf)
       << "&fechaemision=" << urlEncode(req.fechaEmision)
       << "&montototal=" << urlEncode(money(req.montoTotal))
       << "&fechafirma=" << urlEncode(req.fechaFirma)
       << "&codigoseguridad=" << urlEncode(req.codigoSeguridad);
    return os.str();
}

std::string buildTimbreFcUrl(const std::string& baseUrl,
                             const domain::TimbreFcRequest& req) {
    std::ostringstream os;
    os << baseUrl
       << "?rncemisor=" << urlEncode(req.rncEmisor)
       << "&encf=" << urlEncode(req.eNcf)
       << "&montototal=" << urlEncode(money(req.montoTotal))
       << "&codigoseguridad=" << urlEncode(req.codigoSeguridad);
    return os.str();
}

std::string extractEmbeddedCertThumbprint(const std::string& signedXml) {
    if (signedXml.empty() || signedXml.find('<') == std::string::npos) return "";

    xmlDocPtr doc = xmlReadMemory(signedXml.c_str(),
                                  static_cast<int>(signedXml.size()),
                                  "cert.xml", nullptr,
                                  XML_PARSE_NOERROR | XML_PARSE_NOWARNING | XML_PARSE_NONET);
    if (!doc) return "";

    xmlXPathContextPtr ctx = xmlXPathNewContext(doc);
    if (!ctx) {
        xmlFreeDoc(doc);
        return "";
    }
    xmlXPathRegisterNs(ctx, reinterpret_cast<const xmlChar*>("ds"),
                       reinterpret_cast<const xmlChar*>("http://www.w3.org/2000/09/xmldsig#"));
    xmlXPathObjectPtr obj = xmlXPathEvalExpression(
        reinterpret_cast<const xmlChar*>("//ds:X509Certificate | //*[local-name()='X509Certificate']"), ctx);

    std::string certB64Raw;
    if (obj && obj->nodesetval && obj->nodesetval->nodeNr > 0) {
        xmlChar* content = xmlNodeGetContent(obj->nodesetval->nodeTab[0]);
        if (content) {
            certB64Raw = reinterpret_cast<const char*>(content);
            xmlFree(content);
        }
    }
    if (obj) xmlXPathFreeObject(obj);
    xmlXPathFreeContext(ctx);
    xmlFreeDoc(doc);

    std::string cleanB64;
    cleanB64.reserve(certB64Raw.size());
    for (char c : certB64Raw) {
        if (!std::isspace(static_cast<unsigned char>(c))) cleanB64.push_back(c);
    }
    if (cleanB64.empty()) return "";

    BIO* b64 = BIO_new(BIO_f_base64());
    if (!b64) return "";
    BIO_set_flags(b64, BIO_FLAGS_BASE64_NO_NL);
    BIO* mem = BIO_new_mem_buf(cleanB64.data(), static_cast<int>(cleanB64.size()));
    if (!mem) {
        BIO_free(b64);
        return "";
    }
    BIO* bio = BIO_push(b64, mem);
    X509* cert = d2i_X509_bio(bio, nullptr);
    BIO_free_all(bio);
    if (!cert) return "";

    unsigned char md[EVP_MAX_MD_SIZE];
    unsigned int mdLen = 0;
    std::string hexOut;
    if (X509_digest(cert, EVP_sha1(), md, &mdLen) == 1 && mdLen > 0) {
        static const char hex[] = "0123456789ABCDEF";
        hexOut.reserve(mdLen * 2);
        for (unsigned int i = 0; i < mdLen; ++i) {
            hexOut.push_back(hex[md[i] >> 4]);
            hexOut.push_back(hex[md[i] & 0x0F]);
        }
    }
    X509_free(cert);
    return hexOut;
}

bool hasMismatchedEmbeddedCertificate(const std::string& signedXml,
                                      const std::string& expectedThumbprint) {
    if (expectedThumbprint.empty() || signedXml.empty()) return false;
    std::string embedded = extractEmbeddedCertThumbprint(signedXml);
    if (embedded.empty() || embedded.size() != expectedThumbprint.size()) return true;
    for (size_t i = 0; i < embedded.size(); ++i) {
        if (std::toupper(static_cast<unsigned char>(embedded[i])) !=
            std::toupper(static_cast<unsigned char>(expectedThumbprint[i]))) {
            return true;
        }
    }
    return false;
}

std::string stripXmlSignature(const std::string& signedXml) {
    if (signedXml.empty()) return signedXml;
    xmlDocPtr doc = xmlReadMemory(signedXml.c_str(),
                                  static_cast<int>(signedXml.size()),
                                  "strip.xml", nullptr,
                                  XML_PARSE_NOERROR | XML_PARSE_NOWARNING | XML_PARSE_NONET);
    if (!doc) return signedXml;

    xmlNodePtr root = xmlDocGetRootElement(doc);
    if (root) {
        for (xmlNodePtr cur = root->children; cur != nullptr;) {
            xmlNodePtr next = cur->next;
            if (cur->type == XML_ELEMENT_NODE && cur->name &&
                std::string(reinterpret_cast<const char*>(cur->name)) == "Signature") {
                xmlUnlinkNode(cur);
                xmlFreeNode(cur);
            }
            cur = next;
        }
    }

    xmlChar* out = nullptr;
    int size = 0;
    xmlDocDumpMemoryEnc(doc, &out, &size, "utf-8");
    std::string result = signedXml;
    if (out && size > 0) {
        result.assign(reinterpret_cast<const char*>(out), static_cast<size_t>(size));
        xmlFree(out);
    }
    xmlFreeDoc(doc);
    return result;
}

std::string updateRfceSecurityCode(const std::string& unsignedRfceXml,
                                   const std::string& newSecurityCode) {
    if (unsignedRfceXml.empty()) return unsignedRfceXml;
    xmlDocPtr doc = xmlReadMemory(unsignedRfceXml.c_str(),
                                  static_cast<int>(unsignedRfceXml.size()),
                                  "rfce.xml", nullptr,
                                  XML_PARSE_NOERROR | XML_PARSE_NOWARNING | XML_PARSE_NONET);
    if (!doc) return unsignedRfceXml;

    xmlXPathContextPtr ctx = xmlXPathNewContext(doc);
    if (ctx) {
        xmlXPathObjectPtr obj = xmlXPathEvalExpression(
            reinterpret_cast<const xmlChar*>("//*[local-name()='CodigoSeguridadeCF']"), ctx);
        if (obj && obj->nodesetval && obj->nodesetval->nodeNr > 0) {
            xmlChar* encoded = xmlEncodeSpecialChars(doc, reinterpret_cast<const xmlChar*>(newSecurityCode.c_str()));
            if (encoded) {
                xmlNodeSetContent(obj->nodesetval->nodeTab[0], encoded);
                xmlFree(encoded);
            }
        }
        if (obj) xmlXPathFreeObject(obj);
        xmlXPathFreeContext(ctx);
    }

    xmlChar* out = nullptr;
    int size = 0;
    xmlDocDumpMemoryEnc(doc, &out, &size, "utf-8");
    std::string result = unsignedRfceXml;
    if (out && size > 0) {
        result.assign(reinterpret_cast<const char*>(out), static_cast<size_t>(size));
        xmlFree(out);
    }
    xmlFreeDoc(doc);
    return result;
}

}
