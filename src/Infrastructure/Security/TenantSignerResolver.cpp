#include "Infrastructure/Security/TenantSignerResolver.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <openssl/bio.h>
#include <openssl/evp.h>
#include <openssl/kdf.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <pqxx/pqxx>
#include <spdlog/spdlog.h>
#include <drogon/utils/Utilities.h>

#include "Domain/Exceptions/EcfException.h"
#include "Infrastructure/Security/EcfXmlSigner.h"

namespace ecf::infra {

namespace {

std::string extractDigits(const std::string& s) {
    std::string out;
    for (char c : s) {
        if (std::isdigit(static_cast<unsigned char>(c))) out.push_back(c);
    }
    return out;
}

std::string trimWhitespace(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) ++start;
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) --end;
    return s.substr(start, end - start);
}

bool equalsIgnoreCase(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::toupper(static_cast<unsigned char>(a[i])) !=
            std::toupper(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

bool hasRecognizedEnvelopePrefix(const std::string& s) {
    return s.rfind("enc:v4:", 0) == 0 ||
           s.rfind("enc:v3:", 0) == 0 ||
           s.rfind("enc:v2:", 0) == 0 ||
           s.rfind("enc:v1:", 0) == 0;
}

std::string base64EncodeRaw(const unsigned char* data, size_t len) {
    BIO* b64 = BIO_new(BIO_f_base64());
    BIO* mem = BIO_new(BIO_s_mem());
    if (!b64 || !mem) {
        if (b64) BIO_free(b64);
        if (mem) BIO_free(mem);
        throw domain::EcfSigningException("Error interno al inicializar codificador Base64.");
    }
    BIO_set_flags(b64, BIO_FLAGS_BASE64_NO_NL);
    BIO_push(b64, mem);
    if (len > 0) {
        BIO_write(b64, data, static_cast<int>(len));
    }
    (void)BIO_flush(b64);
    char* outPtr = nullptr;
    long outLen = BIO_get_mem_data(mem, &outPtr);
    std::string result = (outPtr && outLen > 0) ? std::string(outPtr, static_cast<size_t>(outLen)) : std::string();
    BIO_free_all(b64);
    return result;
}

bool deriveHkdfSha256(const std::string& secret, const std::string& info, unsigned char outKey[32]) {
    EVP_PKEY_CTX* pctx = EVP_PKEY_CTX_new_id(EVP_PKEY_HKDF, nullptr);
    if (!pctx) return false;
    size_t outLen = 32;
    bool ok = (EVP_PKEY_derive_init(pctx) > 0 &&
               EVP_PKEY_CTX_set_hkdf_md(pctx, EVP_sha256()) > 0 &&
               EVP_PKEY_CTX_set1_hkdf_salt(pctx, reinterpret_cast<const unsigned char*>(""), 0) > 0 &&
               EVP_PKEY_CTX_set1_hkdf_key(pctx, reinterpret_cast<const unsigned char*>(secret.data()), static_cast<int>(secret.size())) > 0 &&
               EVP_PKEY_CTX_add1_hkdf_info(pctx, reinterpret_cast<const unsigned char*>(info.data()), static_cast<int>(info.size())) > 0 &&
               EVP_PKEY_derive(pctx, outKey, &outLen) > 0 &&
               outLen == 32);
    EVP_PKEY_CTX_free(pctx);
    return ok;
}

bool aes256GcmEncrypt(const unsigned char key[32],
                      const unsigned char nonce[12],
                      const std::string& plainText,
                      const std::string& aad,
                      std::string& outCipher,
                      unsigned char outTag[16]) {
    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    if (!ctx) return false;

    outCipher.assign(plainText.size(), '\0');
    int len = 0;
    int cipherLen = 0;
    bool ok = false;

    do {
        if (EVP_EncryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, nullptr, nullptr) != 1) break;
        if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, 12, nullptr) != 1) break;
        if (EVP_EncryptInit_ex(ctx, nullptr, nullptr, key, nonce) != 1) break;
        if (!aad.empty()) {
            int aadLen = 0;
            if (EVP_EncryptUpdate(ctx, nullptr, &aadLen,
                                  reinterpret_cast<const unsigned char*>(aad.data()),
                                  static_cast<int>(aad.size())) != 1) {
                break;
            }
        }
        if (!plainText.empty()) {
            if (EVP_EncryptUpdate(ctx, reinterpret_cast<unsigned char*>(&outCipher[0]), &len,
                                  reinterpret_cast<const unsigned char*>(plainText.data()),
                                  static_cast<int>(plainText.size())) != 1) {
                break;
            }
            cipherLen = len;
        }
        if (EVP_EncryptFinal_ex(ctx, reinterpret_cast<unsigned char*>(&outCipher[0]) + cipherLen, &len) != 1) break;
        cipherLen += len;
        if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG, 16, outTag) != 1) break;
        outCipher.resize(static_cast<size_t>(cipherLen));
        ok = true;
    } while (false);

    EVP_CIPHER_CTX_free(ctx);
    return ok;
}

bool aes256GcmDecrypt(const unsigned char key[32],
                      const std::string& nonce,
                      const std::string& cipherBytes,
                      const std::string& tag,
                      const std::string& aad,
                      std::string& outPlain) {
    if (nonce.size() != 12 || tag.size() != 16) return false;
    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    if (!ctx) return false;

    outPlain.assign(cipherBytes.size(), '\0');
    int len = 0;
    int plainLen = 0;
    bool ok = false;

    do {
        if (EVP_DecryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, nullptr, nullptr) != 1) break;
        if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, static_cast<int>(nonce.size()), nullptr) != 1) break;
        if (EVP_DecryptInit_ex(ctx, nullptr, nullptr, key, reinterpret_cast<const unsigned char*>(nonce.data())) != 1) break;
        if (!aad.empty()) {
            int aadLen = 0;
            if (EVP_DecryptUpdate(ctx, nullptr, &aadLen,
                                  reinterpret_cast<const unsigned char*>(aad.data()),
                                  static_cast<int>(aad.size())) != 1) {
                break;
            }
        }
        if (!cipherBytes.empty()) {
            if (EVP_DecryptUpdate(ctx, reinterpret_cast<unsigned char*>(&outPlain[0]), &len,
                                  reinterpret_cast<const unsigned char*>(cipherBytes.data()),
                                  static_cast<int>(cipherBytes.size())) != 1) {
                break;
            }
            plainLen = len;
        }
        if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG, static_cast<int>(tag.size()), const_cast<char*>(tag.data())) != 1) break;
        if (EVP_DecryptFinal_ex(ctx, reinterpret_cast<unsigned char*>(&outPlain[0]) + plainLen, &len) != 1) break;
        plainLen += len;
        outPlain.resize(plainLen);
        ok = true;
    } while (false);

    EVP_CIPHER_CTX_free(ctx);
    return ok;
}

std::string normalizeTenantTag(const std::string& tenantCode) {
    std::string tag = trimWhitespace(tenantCode);
    if (tag.empty()) tag = "default";
    std::transform(tag.begin(), tag.end(), tag.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return tag;
}

std::vector<std::string> collectStorageSecrets(const std::string& primaryKey,
                                               const std::string& previousKey) {
    std::vector<std::string> candidateSecrets;
    auto pushSecret = [&](const std::string& s) {
        std::string trimmed = trimWhitespace(s);
        if (!trimmed.empty() && std::find(candidateSecrets.begin(), candidateSecrets.end(), trimmed) == candidateSecrets.end()) {
            candidateSecrets.push_back(trimmed);
        }
    };

    if (!primaryKey.empty()) pushSecret(primaryKey);
    if (!previousKey.empty()) pushSecret(previousKey);

    const char* envNames[] = {
        "STORAGE_ENCRYPTION_KEY",
        "StorageEncryption__Key",
        "STORAGE_ENCRYPTION_PREVIOUS_KEY",
        "StorageEncryption__PreviousKey",
        "CERT_ENCRYPTION_KEY",
        "Security__CertificateEncryptionKey"
    };
    for (const char* name : envNames) {
        const char* v = std::getenv(name);
        if (v && std::strlen(v) > 0) pushSecret(v);
    }
    return candidateSecrets;
}

}

std::string TenantSignerResolver::encryptPasswordV4(const std::string& plainText,
                                                    const std::string& storageKey,
                                                    const std::string& tenantCode) {
    if (plainText.empty()) return "";
    std::string trimmedKey = trimWhitespace(storageKey);
    if (trimmedKey.empty()) {
        throw domain::EcfSigningException("STORAGE_ENCRYPTION_KEY debe estar configurada para cifrar contraseñas de certificados.");
    }

    unsigned char hkdfKey[32];
    if (!deriveHkdfSha256(trimmedKey, "ecf:certificate-password:v4", hkdfKey)) {
        throw domain::EcfSigningException("Fallo al derivar clave HKDF-SHA256 para enc:v4.");
    }

    unsigned char nonce[12];
    if (RAND_bytes(nonce, sizeof(nonce)) != 1) {
        throw domain::EcfSigningException("Fallo al generar nonce criptográfico para enc:v4.");
    }

    std::string tenantTag = normalizeTenantTag(tenantCode);
    std::string aad = "tenant:" + tenantTag + "|field:CertificatePassword|v4";
    std::string cipherBytes;
    unsigned char tag[16];
    if (!aes256GcmEncrypt(hkdfKey, nonce, plainText, aad, cipherBytes, tag)) {
        throw domain::EcfSigningException("Fallo al cifrar contraseña de certificado con AES-256-GCM enc:v4.");
    }

    std::vector<unsigned char> combined(12 + 16 + cipherBytes.size());
    std::memcpy(combined.data(), nonce, 12);
    std::memcpy(combined.data() + 12, tag, 16);
    if (!cipherBytes.empty()) {
        std::memcpy(combined.data() + 28, cipherBytes.data(), cipherBytes.size());
    }

    return "enc:v4:" + base64EncodeRaw(combined.data(), combined.size());
}

std::string TenantSignerResolver::decryptPasswordStrict(const std::string& encryptedText,
                                                        const std::string& primaryKey,
                                                        const std::string& previousKey,
                                                        const std::string& tenantCode) {
    if (encryptedText.empty()) {
        return "";
    }

    bool isV4 = encryptedText.rfind("enc:v4:", 0) == 0;
    bool isV3 = !isV4 && encryptedText.rfind("enc:v3:", 0) == 0;
    bool isV2 = !isV4 && !isV3 && encryptedText.rfind("enc:v2:", 0) == 0;
    bool isV1 = !isV4 && !isV3 && !isV2 && encryptedText.rfind("enc:v1:", 0) == 0;
    if (!isV4 && !isV3 && !isV2 && !isV1) {
        throw domain::EcfSigningException("La contraseña del certificado no posee un prefijo de cifrado reconocido (enc:v1..v4).");
    }

    auto candidateSecrets = collectStorageSecrets(primaryKey, previousKey);
    if (candidateSecrets.empty()) {
        throw domain::EcfSigningException("STORAGE_ENCRYPTION_KEY debe configurarse explícitamente y no puede usar JWT_SECRET ni WORKER_SECRET_KEY.");
    }

    std::string payload = encryptedText.substr(7);
    std::vector<std::string> parts;
    size_t start = 0;
    while (true) {
        size_t pos = payload.find(':', start);
        if (pos == std::string::npos) {
            parts.push_back(payload.substr(start));
            break;
        }
        parts.push_back(payload.substr(start, pos - start));
        start = pos + 1;
    }

    std::string nonce;
    std::string cipherBytes;
    std::string tag;

    if (!isV4 && ((isV1 && parts.size() == 3) || (isV2 && parts.size() == 4))) {
        size_t offset = isV2 ? 1 : 0;
        nonce = drogon::utils::base64Decode(parts[offset]);
        cipherBytes = drogon::utils::base64Decode(parts[offset + 1]);
        tag = drogon::utils::base64Decode(parts[offset + 2]);
    } else if (parts.size() == 1 || (isV2 && parts.size() == 2)) {
        const std::string& combinedB64 = parts.back();
        std::string combined = drogon::utils::base64Decode(combinedB64);
        if (combined.size() < 28) {
            throw domain::EcfSigningException("El sobre cifrado de la contraseña del certificado está truncado.");
        }
        nonce = combined.substr(0, 12);
        tag = combined.substr(12, 16);
        cipherBytes = combined.substr(28);
    } else {
        throw domain::EcfSigningException("Formato inválido en el sobre cifrado de la contraseña del certificado.");
    }

    if (nonce.size() != 12 || tag.size() != 16) {
        throw domain::EcfSigningException("Dimensiones criptográficas inválidas en el sobre cifrado del certificado.");
    }

    std::string tenantTag = normalizeTenantTag(tenantCode);

    if (isV4) {
        std::string aadV4 = "tenant:" + tenantTag + "|field:CertificatePassword|v4";
        for (const auto& secret : candidateSecrets) {
            unsigned char hkdfKey[32];
            if (deriveHkdfSha256(secret, "ecf:certificate-password:v4", hkdfKey)) {
                std::string plainText;
                if (aes256GcmDecrypt(hkdfKey, nonce, cipherBytes, tag, aadV4, plainText)) {
                    return plainText;
                }
            }
        }
        throw domain::EcfSigningException("Fallo de autenticación criptográfica al descifrar certificado enc:v4.");
    }

    bool useHkdfCandidate = (isV2 || isV3);
    std::string aadV3 = isV3 ? ("tenant:" + tenantTag + "|field:CertificatePassword|v3") : "";

    for (const auto& secret : candidateSecrets) {
        std::string plainText;
        if (useHkdfCandidate) {
            unsigned char hkdfKey[32];
            if (deriveHkdfSha256(secret, "ecf:certificate-password:v1", hkdfKey)) {
                if (aes256GcmDecrypt(hkdfKey, nonce, cipherBytes, tag, aadV3, plainText)) {
                    return plainText;
                }
                if (isV3 && tenantTag != "default") {
                    std::string defaultAad = "tenant:default|field:CertificatePassword|v3";
                    if (aes256GcmDecrypt(hkdfKey, nonce, cipherBytes, tag, defaultAad, plainText)) {
                        return plainText;
                    }
                }
            }
        }

        if (!isV3) {
            unsigned char shaKey[SHA256_DIGEST_LENGTH];
            SHA256(reinterpret_cast<const unsigned char*>(secret.data()), secret.size(), shaKey);
            if (aes256GcmDecrypt(shaKey, nonce, cipherBytes, tag, "", plainText)) {
                return plainText;
            }
        }
    }

    throw domain::EcfSigningException("Fallo de autenticación criptográfica al descifrar contraseña de certificado.");
}

std::string TenantSignerResolver::decryptPasswordIfEncrypted(const std::string& encryptedText,
                                                             const std::string& masterKey,
                                                             const std::string& tenantCode) {
    if (encryptedText.empty()) {
        return "";
    }
    return decryptPasswordStrict(encryptedText, masterKey, "", tenantCode);
}

TenantSignerResolver::TenantSignerResolver(std::string connectionString,
                                           std::shared_ptr<domain::IEcfXmlSigner> defaultSigner,
                                           std::string masterKey,
                                           std::string previousMasterKey)
    : connectionString_(std::move(connectionString)),
      defaultSigner_(std::move(defaultSigner)),
      masterKey_(std::move(masterKey)),
      previousMasterKey_(std::move(previousMasterKey)) {}

std::shared_ptr<domain::IEcfXmlSigner> TenantSignerResolver::resolveTenantSignerOnly(const std::string& rnc, const std::string& tenantId) {
    if (rnc.empty()) {
        return nullptr;
    }

    std::string cleanRnc = extractDigits(rnc);
    if (cleanRnc.empty()) {
        return nullptr;
    }

    std::string cacheKey = cleanRnc + ":" + tenantId;
    auto now = std::chrono::system_clock::now();

    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = cache_.find(cacheKey);
        if (it != cache_.end() && it->second.expiresAt > now) {
            return it->second.signer;
        }
    }

    if (!connectionString_.empty() &&
        connectionString_ != "InMemory" &&
        connectionString_ != "inmemory") {
        try {
            pqxx::connection conn(connectionString_);
            pqxx::result r;
            {
                pqxx::nontransaction n(conn);
                if (!tenantId.empty() && tenantId != "default" && tenantId != "default-tenant") {
                    r = n.exec_params(
                        "SELECT \"Code\", \"CompanyName\", \"CertificateRawData\", \"CertificatePasswordEncrypted\", \"CertificateThumbprint\" "
                        "FROM \"Tenants\" "
                        "WHERE REPLACE(REPLACE(\"Rnc\", '-', ''), ' ', '') = $1 "
                        "  AND (\"Code\" = $2 OR \"Id\"::text = $2) "
                        "  AND \"IsActive\" = true "
                        "  AND COALESCE(\"IsDeleted\", false) = false "
                        "LIMIT 1;",
                        cleanRnc, tenantId);
                } else {
                    r = n.exec_params(
                        "SELECT \"Code\", \"CompanyName\", \"CertificateRawData\", \"CertificatePasswordEncrypted\", \"CertificateThumbprint\" "
                        "FROM \"Tenants\" "
                        "WHERE REPLACE(REPLACE(\"Rnc\", '-', ''), ' ', '') = $1 "
                        "  AND \"IsActive\" = true "
                        "  AND COALESCE(\"IsDeleted\", false) = false "
                        "LIMIT 1;",
                        cleanRnc);
                }
            }

            if (!r.empty() && !r[0]["CertificateRawData"].is_null()) {
                std::string code = r[0]["Code"].is_null() ? "" : r[0]["Code"].as<std::string>();
                std::string rawPassword = r[0]["CertificatePasswordEncrypted"].is_null() ? "" : r[0]["CertificatePasswordEncrypted"].as<std::string>();
                std::string expectedThumbprint = r[0]["CertificateThumbprint"].is_null() ? "" : trimWhitespace(r[0]["CertificateThumbprint"].as<std::string>());
                auto rawData = conn.unesc_bin(r[0]["CertificateRawData"].as<std::string_view>());

                if (!rawData.empty()) {
                    std::vector<unsigned char> bytes(rawData.size());
                    std::memcpy(bytes.data(), rawData.data(), rawData.size());

                    std::shared_ptr<EcfXmlSigner> signer;
                    if (!rawPassword.empty() && !hasRecognizedEnvelopePrefix(rawPassword)) {
                        signer = std::make_shared<EcfXmlSigner>(bytes, rawPassword, cleanRnc);
                        if (!signer->validateCertificateSn(cleanRnc)) {
                            throw domain::EcfSigningException("El certificado almacenado no corresponde al RNC del tenant activo.");
                        }
                        auto secrets = collectStorageSecrets(masterKey_, "");
                        if (!secrets.empty()) {
                            try {
                                std::string migrated = encryptPasswordV4(rawPassword, secrets.front(), code);
                                pqxx::work w(conn);
                                w.exec_params(
                                    "UPDATE \"Tenants\" SET \"CertificatePasswordEncrypted\" = $1 "
                                    "WHERE \"Code\" = $2 AND \"CertificatePasswordEncrypted\" = $3;",
                                    migrated, code, rawPassword);
                                w.commit();
                            } catch (const std::exception& mex) {
                                spdlog::warn("[TenantSignerResolver] No se pudo migrar contraseña heredada a enc:v4 para tenant {}: {}", code, mex.what());
                            }
                        }
                    } else {
                        std::string password = rawPassword.empty()
                            ? ""
                            : decryptPasswordStrict(rawPassword, masterKey_, previousMasterKey_, code);
                        signer = std::make_shared<EcfXmlSigner>(bytes, password, cleanRnc);
                        if (!signer->validateCertificateSn(cleanRnc)) {
                            throw domain::EcfSigningException("El certificado almacenado no corresponde al RNC del tenant activo.");
                        }
                    }

                    if (!expectedThumbprint.empty() && !signer->thumbprint().empty() &&
                        !equalsIgnoreCase(expectedThumbprint, signer->thumbprint())) {
                        throw domain::EcfSigningException("El thumbprint del certificado X.509 no coincide con el registrado para el tenant.");
                    }

                    std::lock_guard<std::mutex> lock(mutex_);
                    cache_[cacheKey] = CachedSigner{signer, now + std::chrono::minutes(5)};
                    return signer;
                }
            }
        } catch (const domain::EcfSigningException&) {
            throw;
        } catch (const std::exception& ex) {
            spdlog::warn("[TenantSignerResolver] Error consultando tabla Tenants en BD para RNC {}: {}", cleanRnc, ex.what());
        }
    }

    if (tenantId.empty() || tenantId == cleanRnc || tenantId == "default" || tenantId == "default-tenant") {
        const char* envPwd = std::getenv("ECF_CERTIFICATE_PASSWORD");
        std::string diskCertPassword = envPwd ? envPwd : "";

        std::vector<std::string> certDirs = {"/app/certificates", "certificates"};
        for (const auto& dir : certDirs) {
            std::string pfxPath = dir + "/" + cleanRnc + ".pfx";
            std::error_code ec;
            if (std::filesystem::exists(pfxPath, ec)) {
                try {
                    auto signer = std::make_shared<EcfXmlSigner>(pfxPath, diskCertPassword, cleanRnc);
                    std::lock_guard<std::mutex> lock(mutex_);
                    cache_[cacheKey] = CachedSigner{signer, now + std::chrono::minutes(5)};
                    return signer;
                } catch (const std::exception& ex) {
                    spdlog::warn("[TenantSignerResolver] Fallo al cargar certificado en disco {}: {}", pfxPath, ex.what());
                }
            }
        }
    }

    return nullptr;
}

std::shared_ptr<domain::IEcfXmlSigner> TenantSignerResolver::resolveSigner(const std::string& rnc) {
    auto signer = resolveTenantSignerOnly(rnc);
    return signer ? signer : defaultSigner_;
}

}
