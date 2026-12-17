#include "Infrastructure/Security/EcfXmlSigner.h"

#include <libxml/parser.h>
#include <libxml/tree.h>
#include <libxml/xpath.h>
#include <libxml/xpathInternals.h>

#include <openssl/pkcs12.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#include <openssl/evp.h>
#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/asn1.h>

#include <xmlsec/crypto.h>
#include <xmlsec/templates.h>
#include <xmlsec/xmldsig.h>
#include <xmlsec/xmlsec.h>
#include <xmlsec/xmltree.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <ctime>
#include <cstring>
#include <fstream>
#include <mutex>
#include <regex>
#include <stdexcept>

#include "Domain/Exceptions/EcfException.h"
#include "Infrastructure/Security/CertificateExpiryPolicy.h"

namespace ecf::infra {

using domain::EcfException;
using domain::EcfSigningException;

namespace {

void ensureXmlSecInit() {
    static std::once_flag flag;
    static bool ok = false;
    std::call_once(flag, [] {
        xmlInitParser();
        LIBXML_TEST_VERSION
        if (xmlSecInit() < 0) return;
        if (xmlSecCheckVersion() != 1) return;
        if (xmlSecCryptoAppInit(nullptr) < 0) return;
        if (xmlSecCryptoInit() < 0) return;
        ok = true;
    });
    if (!ok) throw EcfSigningException("No se pudo inicializar xmlsec/OpenSSL.");
}

std::vector<unsigned char> readFile(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) throw std::runtime_error("Certificado no encontrado: " + path);
    return std::vector<unsigned char>((std::istreambuf_iterator<char>(f)),
                                      std::istreambuf_iterator<char>());
}

static std::chrono::system_clock::time_point asn1ToTimePoint(const ASN1_TIME* aTime) {
    if (!aTime) return std::chrono::system_clock::time_point::min();
    struct tm tmTime = {};
    if (!ASN1_TIME_to_tm(aTime, &tmTime)) {
        return std::chrono::system_clock::time_point::min();
    }
#if defined(_WIN32)
    time_t t = _mkgmtime(&tmTime);
#else
    time_t t = timegm(&tmTime);
#endif
    if (t == static_cast<time_t>(-1)) {
        return std::chrono::system_clock::time_point::min();
    }
    return std::chrono::system_clock::from_time_t(t);
}

struct CertInfo {
    std::string subject;
    std::string issuer;
    std::string san;
    std::string thumbprint;
    bool isSelfSigned = false;
    std::chrono::system_clock::time_point notBefore = std::chrono::system_clock::time_point::min();
    std::chrono::system_clock::time_point notAfter = std::chrono::system_clock::time_point::min();
};

std::string formatX509NameFull(X509_NAME* name) {
    if (!name) return "";
    std::string out;
    char buf[1024];
    if (X509_NAME_oneline(name, buf, sizeof(buf))) {
        out = buf;
    }
    BIO* bio = BIO_new(BIO_s_mem());
    if (bio) {
        if (X509_NAME_print_ex(bio, name, 0, XN_FLAG_RFC2253 & ~ASN1_STRFLGS_ESC_MSB) > 0) {
            char* data = nullptr;
            long len = BIO_get_mem_data(bio, &data);
            if (len > 0 && data) {
                if (!out.empty()) out += " | ";
                out.append(data, static_cast<size_t>(len));
            }
        }
        BIO_free(bio);
    }
    return out;
}

CertInfo parseCertInfo(const std::vector<unsigned char>& pfx,
                       const std::string& password) {
    const unsigned char* p = pfx.data();
    PKCS12* p12 = d2i_PKCS12(nullptr, &p, static_cast<long>(pfx.size()));
    if (!p12) throw EcfSigningException("PKCS#12 inválido: no se pudo leer el certificado.");

    EVP_PKEY* pkey = nullptr;
    X509* cert = nullptr;
    STACK_OF(X509)* ca = nullptr;
    CertInfo info;
    if (PKCS12_parse(p12, password.c_str(), &pkey, &cert, &ca) && cert) {
        info.subject = formatX509NameFull(X509_get_subject_name(cert));
        info.issuer = formatX509NameFull(X509_get_issuer_name(cert));
        int sanIdx = X509_get_ext_by_NID(cert, NID_subject_alt_name, -1);
        if (sanIdx >= 0) {
            BIO* sanBio = BIO_new(BIO_s_mem());
            if (sanBio) {
                if (X509V3_EXT_print(sanBio, X509_get_ext(cert, sanIdx), 0, 0) == 1) {
                    char* data = nullptr;
                    long len = BIO_get_mem_data(sanBio, &data);
                    if (len > 0 && data) {
                        info.san.assign(data, static_cast<size_t>(len));
                    }
                }
                BIO_free(sanBio);
            }
        }
        info.isSelfSigned = (X509_NAME_cmp(X509_get_subject_name(cert),
                                           X509_get_issuer_name(cert)) == 0);
        info.notBefore = asn1ToTimePoint(X509_get0_notBefore(cert));
        info.notAfter = asn1ToTimePoint(X509_get0_notAfter(cert));

        unsigned char md[EVP_MAX_MD_SIZE];
        unsigned int mdLen = 0;
        if (X509_digest(cert, EVP_sha1(), md, &mdLen) == 1 && mdLen > 0) {
            static const char hex[] = "0123456789ABCDEF";
            info.thumbprint.reserve(mdLen * 2);
            for (unsigned int i = 0; i < mdLen; ++i) {
                info.thumbprint.push_back(hex[md[i] >> 4]);
                info.thumbprint.push_back(hex[md[i] & 0x0F]);
            }
        }
    }
    if (pkey) EVP_PKEY_free(pkey);
    if (cert) X509_free(cert);
    if (ca) sk_X509_pop_free(ca, X509_free);
    PKCS12_free(p12);

    if (info.subject.empty())
        throw EcfSigningException("No se pudo extraer el Subject del certificado (¿clave incorrecta?).");
    return info;
}

std::vector<unsigned char> generateSelfSignedPfx(const std::string& password) {
    EVP_PKEY* pkey = nullptr;
    X509* cert = nullptr;
    PKCS12* p12 = nullptr;
    BIO* bio = nullptr;
    std::vector<unsigned char> pfxBytes;

    EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr);
    if (!ctx) {
        throw std::runtime_error("Fallo al crear contexto de clave RSA.");
    }

    if (EVP_PKEY_keygen_init(ctx) <= 0 ||
        EVP_PKEY_CTX_set_rsa_keygen_bits(ctx, 2048) <= 0 ||
        EVP_PKEY_keygen(ctx, &pkey) <= 0) {
        EVP_PKEY_CTX_free(ctx);
        throw std::runtime_error("Fallo al generar clave privada RSA.");
    }
    EVP_PKEY_CTX_free(ctx);

    cert = X509_new();
    if (!cert) {
        EVP_PKEY_free(pkey);
        throw std::runtime_error("Fallo al instanciar certificado X509.");
    }

    X509_set_version(cert, 2);
    ASN1_INTEGER_set(X509_get_serialNumber(cert), 1);
    X509_gmtime_adj(X509_get_notBefore(cert), -86400);
    X509_gmtime_adj(X509_get_notAfter(cert), 365LL * 5 * 86400);
    X509_set_pubkey(cert, pkey);

    X509_NAME* name = X509_get_subject_name(cert);
    if (!name ||
        X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, (const unsigned char*)"FALLBACK", -1, -1, 0) <= 0 ||
        X509_NAME_add_entry_by_txt(name, "O", MBSTRING_ASC, (const unsigned char*)"FALLBACK CERTIFICATE", -1, -1, 0) <= 0 ||
        X509_NAME_add_entry_by_txt(name, "C", MBSTRING_ASC, (const unsigned char*)"DO", -1, -1, 0) <= 0 ||
        X509_set_issuer_name(cert, name) <= 0 ||
        X509_sign(cert, pkey, EVP_sha256()) <= 0) {

        X509_free(cert);
        EVP_PKEY_free(pkey);
        throw std::runtime_error("Fallo al rellenar o firmar certificado X509.");
    }

    p12 = PKCS12_create(
        const_cast<char*>(password.c_str()),
        const_cast<char*>("EcfTestCert"),
        pkey,
        cert,
        nullptr, 0, 0, 0, 0, 0
    );

    if (!p12) {
        X509_free(cert);
        EVP_PKEY_free(pkey);
        throw std::runtime_error("Fallo al empaquetar certificado PKCS12.");
    }

    bio = BIO_new(BIO_s_mem());
    if (bio && i2d_PKCS12_bio(bio, p12)) {
        char* data = nullptr;
        long len = BIO_get_mem_data(bio, &data);
        if (len > 0 && data) {
            pfxBytes.assign(reinterpret_cast<unsigned char*>(data), reinterpret_cast<unsigned char*>(data) + len);
        }
    }

    if (bio) BIO_free(bio);
    PKCS12_free(p12);
    X509_free(cert);
    EVP_PKEY_free(pkey);

    if (pfxBytes.empty()) {
        throw std::runtime_error("Fallo al serializar certificado PKCS12 a memoria.");
    }

    return pfxBytes;
}

}

EcfXmlSigner::EcfXmlSigner() : EcfXmlSigner("", "") {}

EcfXmlSigner::EcfXmlSigner(const std::vector<unsigned char>& pfxBytes, const std::string& pfxPassword, std::string boundTenantRnc)
    : pfxBytes_(pfxBytes), pfxPassword_(pfxPassword) {
    for (char c : boundTenantRnc) {
        if (std::isdigit(static_cast<unsigned char>(c))) boundTenantRnc_.push_back(c);
    }
    ensureXmlSecInit();
    if (pfxBytes_.empty()) {
        pfxPassword_ = "EcfTestPassword123!";
        pfxBytes_ = generateSelfSignedPfx(pfxPassword_);
        usesFallbackCertificate_ = true;
    } else {
        usesFallbackCertificate_ = false;
    }
    auto info = parseCertInfo(pfxBytes_, pfxPassword_);
    certSubject_ = info.subject;
    certIssuer_ = info.issuer;
    certSan_ = info.san;
    certThumbprint_ = info.thumbprint;
    isSelfSigned_ = info.isSelfSigned;
    notBefore_ = info.notBefore;
    notAfter_ = info.notAfter;
}

EcfXmlSigner::EcfXmlSigner(const std::string& pfxPath, const std::string& pfxPassword, std::string boundTenantRnc)
    : pfxPassword_(pfxPassword) {
    for (char c : boundTenantRnc) {
        if (std::isdigit(static_cast<unsigned char>(c))) boundTenantRnc_.push_back(c);
    }
    ensureXmlSecInit();

    bool useSelfSigned = pfxPath.empty();
    if (!useSelfSigned) {
        std::ifstream f(pfxPath, std::ios::binary);
        if (!f) {
            useSelfSigned = true;
        } else {
            pfxBytes_ = std::vector<unsigned char>((std::istreambuf_iterator<char>(f)),
                                              std::istreambuf_iterator<char>());
        }
    }

    if (useSelfSigned) {
        pfxBytes_ = generateSelfSignedPfx(pfxPassword_);
        usesFallbackCertificate_ = true;
    } else {
        usesFallbackCertificate_ = false;
    }

    auto info = parseCertInfo(pfxBytes_, pfxPassword_);
    certSubject_ = info.subject;
    certIssuer_ = info.issuer;
    certSan_ = info.san;
    certThumbprint_ = info.thumbprint;
    isSelfSigned_ = info.isSelfSigned;
    notBefore_ = info.notBefore;
    notAfter_ = info.notAfter;
}

bool EcfXmlSigner::validateCertificateSn(const std::string& rncOCedula) const {
    if (rncOCedula.empty()) return false;

    std::string cleanSn;
    for (char c : rncOCedula) {
        if (std::isdigit(static_cast<unsigned char>(c))) cleanSn.push_back(c);
    }
    if (cleanSn.empty()) return false;
    if (!boundTenantRnc_.empty() && cleanSn != boundTenantRnc_) return false;

    if (usesFallbackCertificate_) {
        return true;
    }
    if (isSelfSigned_ && boundTenantRnc_.empty()) {
        return true;
    }

    auto toUpper = [](std::string s) {
        std::transform(s.begin(), s.end(), s.begin(),
                       [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
        return s;
    };

    std::string subjectUpper = toUpper(certSubject_);
    std::string issuerUpper = toUpper(certIssuer_);

    static const std::regex kDigitRunRegex(R"((\d{9,11}))");
    for (std::sregex_iterator it(certSubject_.begin(), certSubject_.end(), kDigitRunRegex), end; it != end; ++it) {
        if ((*it)[1].str() == cleanSn) {
            return true;
        }
    }
    if (!certSan_.empty()) {
        for (std::sregex_iterator it(certSan_.begin(), certSan_.end(), kDigitRunRegex), end; it != end; ++it) {
            if ((*it)[1].str() == cleanSn) {
                return true;
            }
        }
    }

    bool isTaxProcedures = (subjectUpper.find("TAX PROCEDURES") != std::string::npos ||
                            subjectUpper.find("PROCEDIMIENTOS TRIBUTARIOS") != std::string::npos);
    bool isNaturalPerson = (subjectUpper.find("NATURAL PERSON") != std::string::npos ||
                            subjectUpper.find("PERSONA FISICA") != std::string::npos);
    bool isDominicanCa = (issuerUpper.find("VIAFIRMA") != std::string::npos ||
                          issuerUpper.find("AVANSI") != std::string::npos ||
                          issuerUpper.find("CAMARA") != std::string::npos ||
                          issuerUpper.find("DIGIFIRMA") != std::string::npos ||
                          issuerUpper.find("INDOTEL") != std::string::npos ||
                          issuerUpper.find("OPTIC") != std::string::npos);

    if ((isTaxProcedures || isNaturalPerson) && isDominicanCa) {

        static const std::regex kCorpRncRegex(R"((?:VATDO|RNC)[-:\s=]?(\d{9})(?!\d))");
        bool hasExplicitOtherCorporateRnc = false;
        for (std::sregex_iterator it(subjectUpper.begin(), subjectUpper.end(), kCorpRncRegex), end; it != end; ++it) {
            if ((*it)[1].str() == cleanSn) {
                return true;
            }
            hasExplicitOtherCorporateRnc = true;
        }

        static const std::regex kPersonalCedulaRegex(R"((?:IDCDO|SERIALNUMBER|2\.5\.4\.5|CEDULA)[-:\s=]?(\d{11})(?!\d))");
        if (!boundTenantRnc_.empty() && !hasExplicitOtherCorporateRnc && std::regex_search(subjectUpper, kPersonalCedulaRegex)) {
            return true;
        }
    }

    return false;
}

std::string EcfXmlSigner::signXml(const std::string& xmlContent,
                                  const std::string& rncEmisor) {
    auto now = std::chrono::system_clock::now();
    if (notBefore_ != std::chrono::system_clock::time_point::min() && now < notBefore_) {
        throw EcfSigningException(
            "El certificado digital aún no es válido (fecha de inicio de vigencia futura).");
    }
    if (notAfter_ != std::chrono::system_clock::time_point::min() && now > notAfter_) {
        throw EcfSigningException(
            "El certificado digital está vencido. Debe renovarlo ante la entidad emisora autorizada.");
    }

    if (!validateCertificateSn(rncEmisor))
        throw EcfSigningException(
            "El RNC del certificado no coincide con el emisor: " + rncEmisor);

    xmlDocPtr doc = xmlReadMemory(xmlContent.c_str(),
                                  static_cast<int>(xmlContent.size()),
                                  "doc.xml", nullptr, XML_PARSE_NONET);
    if (!doc || !xmlDocGetRootElement(doc)) {
        if (doc) xmlFreeDoc(doc);
        throw EcfSigningException("Documento XML a firmar inválido.");
    }

    xmlNodePtr signNode = nullptr;
    xmlSecDSigCtxPtr dsigCtx = nullptr;
    xmlSecKeyPtr key = nullptr;
    std::string result;

    try {

        signNode = xmlSecTmplSignatureCreate(doc, xmlSecTransformExclC14NId,
                                             xmlSecTransformRsaSha256Id, nullptr);
        if (!signNode) throw EcfSigningException("No se pudo crear la plantilla de firma.");

        xmlNodePtr refNode = xmlSecTmplSignatureAddReference(
            signNode, xmlSecTransformSha256Id, nullptr,
            reinterpret_cast<const xmlChar*>(""), nullptr);
        if (!refNode) throw EcfSigningException("No se pudo crear la referencia de firma.");
        if (!xmlSecTmplReferenceAddTransform(refNode, xmlSecTransformEnvelopedId))
            throw EcfSigningException("No se pudo agregar la transformación enveloped.");
        if (!xmlSecTmplReferenceAddTransform(refNode, xmlSecTransformExclC14NId))
            throw EcfSigningException("No se pudo agregar la transformación ExcC14N.");

        xmlNodePtr keyInfoNode = xmlSecTmplSignatureEnsureKeyInfo(signNode, nullptr);
        if (!keyInfoNode || !xmlSecTmplKeyInfoAddX509Data(keyInfoNode))
            throw EcfSigningException("No se pudo agregar KeyInfo/X509Data.");

        xmlAddChild(xmlDocGetRootElement(doc), signNode);

        key = xmlSecCryptoAppKeyLoadMemory(
            pfxBytes_.data(), pfxBytes_.size(), xmlSecKeyDataFormatPkcs12,
            pfxPassword_.c_str(), nullptr, nullptr);
        if (!key) throw EcfSigningException("No se pudo cargar la clave del certificado.");

        dsigCtx = xmlSecDSigCtxCreate(nullptr);
        if (!dsigCtx) throw EcfSigningException("No se pudo crear el contexto de firma.");
        dsigCtx->signKey = key;
        key = nullptr;

        if (xmlSecDSigCtxSign(dsigCtx, signNode) < 0)
            throw EcfSigningException("Fallo al calcular la firma digital.");

        xmlChar* out = nullptr;
        int size = 0;
        xmlDocDumpMemory(doc, &out, &size);
        if (out) {
            result.assign(reinterpret_cast<const char*>(out), static_cast<size_t>(size));
            xmlFree(out);
        }
    } catch (...) {
        if (dsigCtx) xmlSecDSigCtxDestroy(dsigCtx);
        if (key) xmlSecKeyDestroy(key);
        xmlFreeDoc(doc);
        throw;
    }

    xmlSecDSigCtxDestroy(dsigCtx);
    xmlFreeDoc(doc);
    return result;
}

std::string EcfXmlSigner::extractSignatureValue(const std::string& signedXml) {
    xmlDocPtr doc = xmlReadMemory(signedXml.c_str(),
                                  static_cast<int>(signedXml.size()),
                                  "signed.xml", nullptr, XML_PARSE_NONET);
    if (!doc) throw EcfException("El XML firmado es inválido.");

    xmlXPathContextPtr ctx = xmlXPathNewContext(doc);
    xmlXPathRegisterNs(ctx, reinterpret_cast<const xmlChar*>("ds"),
                       reinterpret_cast<const xmlChar*>("http://www.w3.org/2000/09/xmldsig#"));
    xmlXPathObjectPtr obj = xmlXPathEvalExpression(
        reinterpret_cast<const xmlChar*>("//ds:SignatureValue"), ctx);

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

bool EcfXmlSigner::verifyEnvelopedXmlSignature(
    const std::string& xmlContent,
    const std::vector<std::string>& allowedRootNames,
    std::string& outSubject,
    std::string& outError) {
    outSubject.clear();
    outError.clear();

    if (xmlContent.empty()) {
        outError = "El contenido XML está vacío.";
        return false;
    }

    std::string upperProbe = xmlContent.substr(0, std::min<size_t>(xmlContent.size(), 4096));
    std::transform(upperProbe.begin(), upperProbe.end(), upperProbe.begin(),
                   [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    if (upperProbe.find("<!DOCTYPE") != std::string::npos ||
        upperProbe.find("<!ENTITY") != std::string::npos) {
        outError = "Declaraciones DTD/ENTITY no permitidas en documentos XML.";
        return false;
    }

    try {
        ensureXmlSecInit();
    } catch (const std::exception& ex) {
        outError = ex.what();
        return false;
    }

    xmlDocPtr doc = xmlReadMemory(
        xmlContent.c_str(),
        static_cast<int>(xmlContent.size()),
        "verify.xml",
        nullptr,
        XML_PARSE_NONET | XML_PARSE_NOERROR | XML_PARSE_NOWARNING);
    if (!doc) {
        outError = "El documento XML está malformado.";
        return false;
    }

    xmlNodePtr root = xmlDocGetRootElement(doc);
    if (!root || !root->name) {
        xmlFreeDoc(doc);
        outError = "El documento XML no posee elemento raíz.";
        return false;
    }

    std::string rootName(reinterpret_cast<const char*>(root->name));
    if (!allowedRootNames.empty() &&
        std::find(allowedRootNames.begin(), allowedRootNames.end(), rootName) == allowedRootNames.end()) {
        xmlFreeDoc(doc);
        outError = "Elemento raíz XML inesperado: " + rootName;
        return false;
    }

    xmlXPathContextPtr xpathCtx = xmlXPathNewContext(doc);
    if (!xpathCtx) {
        xmlFreeDoc(doc);
        outError = "No se pudo inicializar el contexto XPath.";
        return false;
    }
    xmlXPathRegisterNs(xpathCtx,
                       reinterpret_cast<const xmlChar*>("ds"),
                       reinterpret_cast<const xmlChar*>("http://www.w3.org/2000/09/xmldsig#"));

    xmlXPathObjectPtr sigObj = xmlXPathEvalExpression(
        reinterpret_cast<const xmlChar*>("//ds:Signature"), xpathCtx);
    if (!sigObj || !sigObj->nodesetval || sigObj->nodesetval->nodeNr != 1) {
        if (sigObj) xmlXPathFreeObject(sigObj);
        xmlXPathFreeContext(xpathCtx);
        xmlFreeDoc(doc);
        outError = "El documento debe contener exactamente un nodo ds:Signature.";
        return false;
    }

    xmlNodePtr sigNode = sigObj->nodesetval->nodeTab[0];
    xmlXPathFreeObject(sigObj);

    if (!sigNode || sigNode->parent != root) {
        xmlXPathFreeContext(xpathCtx);
        xmlFreeDoc(doc);
        outError = "El nodo ds:Signature debe ser hijo directo del elemento raíz.";
        return false;
    }

    xpathCtx->node = sigNode;
    xmlXPathObjectPtr refObj = xmlXPathEvalExpression(
        reinterpret_cast<const xmlChar*>("./ds:SignedInfo/ds:Reference"),
        xpathCtx);
    if (!refObj || !refObj->nodesetval || refObj->nodesetval->nodeNr != 1) {
        if (refObj) xmlXPathFreeObject(refObj);
        xmlXPathFreeContext(xpathCtx);
        xmlFreeDoc(doc);
        outError = "La firma XMLDSig debe contener exactamente un ds:Reference.";
        return false;
    }

    xmlNodePtr refNode = refObj->nodesetval->nodeTab[0];
    xmlXPathFreeObject(refObj);

    xmlChar* uriProp = xmlGetProp(refNode, reinterpret_cast<const xmlChar*>("URI"));
    std::string uriVal;
    if (uriProp) {
        uriVal = reinterpret_cast<const char*>(uriProp);
        xmlFree(uriProp);
    }
    if (!uriVal.empty()) {
        xmlXPathFreeContext(xpathCtx);
        xmlFreeDoc(doc);
        outError = "El atributo URI de ds:Reference debe ser vacío para cubrir todo el documento.";
        return false;
    }

    xpathCtx->node = refNode;
    xmlXPathObjectPtr trObj = xmlXPathEvalExpression(
        reinterpret_cast<const xmlChar*>("./ds:Transforms/ds:Transform"),
        xpathCtx);
    bool hasEnvelopedTransform = false;
    if (trObj && trObj->nodesetval) {
        for (int i = 0; i < trObj->nodesetval->nodeNr; ++i) {
            xmlNodePtr trNode = trObj->nodesetval->nodeTab[i];
            xmlChar* alg = xmlGetProp(trNode, reinterpret_cast<const xmlChar*>("Algorithm"));
            if (alg) {
                std::string algStr(reinterpret_cast<const char*>(alg));
                xmlFree(alg);
                if (algStr == "http://www.w3.org/2000/09/xmldsig#enveloped-signature") {
                    hasEnvelopedTransform = true;
                }
            }
        }
    }
    if (trObj) xmlXPathFreeObject(trObj);

    if (!hasEnvelopedTransform) {
        xmlXPathFreeContext(xpathCtx);
        xmlFreeDoc(doc);
        outError = "La firma XMLDSig debe incluir la transformación enveloped-signature.";
        return false;
    }

    xpathCtx->node = sigNode;
    xmlXPathObjectPtr certObj = xmlXPathEvalExpression(
        reinterpret_cast<const xmlChar*>("./ds:KeyInfo/ds:X509Data/ds:X509Certificate"),
        xpathCtx);
    std::string certB64Raw;
    if (certObj && certObj->nodesetval && certObj->nodesetval->nodeNr == 1) {
        xmlChar* content = xmlNodeGetContent(certObj->nodesetval->nodeTab[0]);
        if (content) {
            certB64Raw = reinterpret_cast<const char*>(content);
            xmlFree(content);
        }
    }
    if (certObj) xmlXPathFreeObject(certObj);
    xmlXPathFreeContext(xpathCtx);

    std::string cleanB64;
    cleanB64.reserve(certB64Raw.size());
    for (char c : certB64Raw) {
        if (!std::isspace(static_cast<unsigned char>(c))) {
            cleanB64.push_back(c);
        }
    }
    if (cleanB64.empty()) {
        xmlFreeDoc(doc);
        outError = "La firma XMLDSig no contiene un certificado ds:X509Certificate válido.";
        return false;
    }

    BIO* b64 = BIO_new(BIO_f_base64());
    if (!b64) {
        xmlFreeDoc(doc);
        outError = "Error interno al inicializar decodificador Base64.";
        return false;
    }
    BIO_set_flags(b64, BIO_FLAGS_BASE64_NO_NL);
    BIO* mem = BIO_new_mem_buf(cleanB64.data(), static_cast<int>(cleanB64.size()));
    if (!mem) {
        BIO_free(b64);
        xmlFreeDoc(doc);
        outError = "Error interno al asignar memoria para el certificado.";
        return false;
    }
    BIO* bio = BIO_push(b64, mem);
    X509* cert = d2i_X509_bio(bio, nullptr);
    BIO_free_all(bio);

    if (!cert) {
        xmlFreeDoc(doc);
        outError = "El certificado X.509 embebido no pudo ser decodificado.";
        return false;
    }

    outSubject = formatX509NameFull(X509_get_subject_name(cert));
    int notBeforeCmp = X509_cmp_current_time(X509_get0_notBefore(cert));
    int notAfterCmp = X509_cmp_current_time(X509_get0_notAfter(cert));

    std::vector<unsigned char> certDer;
    int derLen = i2d_X509(cert, nullptr);
    if (derLen > 0) {
        certDer.resize(static_cast<size_t>(derLen));
        unsigned char* p = certDer.data();
        i2d_X509(cert, &p);
    }
    X509_free(cert);

    if (notBeforeCmp > 0) {
        xmlFreeDoc(doc);
        outError = "El certificado digital provisto aún no ha entrado en vigencia.";
        return false;
    }
    if (notAfterCmp < 0) {
        xmlFreeDoc(doc);
        outError = "El certificado digital provisto ha expirado.";
        return false;
    }
    if (certDer.empty()) {
        xmlFreeDoc(doc);
        outError = "No se pudo serializar el certificado X.509 para verificación.";
        return false;
    }

    xmlSecKeyPtr key = xmlSecCryptoAppKeyLoadMemory(
        certDer.data(),
        certDer.size(),
        xmlSecKeyDataFormatCertDer,
        nullptr,
        nullptr,
        nullptr);
    if (!key) {
        xmlFreeDoc(doc);
        outError = "No se pudo extraer la llave pública del certificado X.509.";
        return false;
    }

    xmlSecDSigCtxPtr dsigCtx = xmlSecDSigCtxCreate(nullptr);
    if (!dsigCtx) {
        xmlSecKeyDestroy(key);
        xmlFreeDoc(doc);
        outError = "No se pudo crear el contexto de verificación XMLDSig.";
        return false;
    }
    dsigCtx->signKey = key;

    int verifyRc = xmlSecDSigCtxVerify(dsigCtx, sigNode);
    bool verified = (verifyRc == 0 && dsigCtx->status == xmlSecDSigStatusSucceeded);

    xmlSecDSigCtxDestroy(dsigCtx);
    xmlFreeDoc(doc);

    if (!verified) {
        outError = "La firma criptográfica XMLDSig es inválida o el documento fue alterado.";
        return false;
    }

    return true;
}

}
