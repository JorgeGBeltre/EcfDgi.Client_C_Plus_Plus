#pragma once

#include <chrono>
#include <string>
#include <vector>

#include "Domain/Interfaces/IEcfXmlSigner.h"

namespace ecf::infra {

class EcfXmlSigner : public domain::IEcfXmlSigner {
public:
    EcfXmlSigner();
    EcfXmlSigner(const std::string& pfxPath, const std::string& pfxPassword, std::string boundTenantRnc = "");
    EcfXmlSigner(const std::vector<unsigned char>& pfxBytes, const std::string& pfxPassword, std::string boundTenantRnc = "");

    std::string signXml(const std::string& xmlContent, const std::string& rncEmisor) override;

    std::string extractSignatureValue(const std::string& signedXml) override;

    bool validateCertificateSn(const std::string& rncOCedula) const override;

    bool usesFallbackCertificate() const override { return usesFallbackCertificate_; }

    std::string thumbprint() const override { return usesFallbackCertificate_ ? "" : certThumbprint_; }

    std::chrono::system_clock::time_point notBefore() const { return notBefore_; }
    std::chrono::system_clock::time_point notAfter() const { return notAfter_; }

    static bool verifyEnvelopedXmlSignature(
        const std::string& xmlContent,
        const std::vector<std::string>& allowedRootNames,
        std::string& outSubject,
        std::string& outError);

private:
    std::vector<unsigned char> pfxBytes_;
    std::string pfxPassword_;
    std::string certSubject_;
    std::string certIssuer_;
    std::string certSan_;
    std::string certThumbprint_;
    std::string boundTenantRnc_;
    std::chrono::system_clock::time_point notBefore_{};
    std::chrono::system_clock::time_point notAfter_{};
    bool isSelfSigned_ = false;
    bool usesFallbackCertificate_ = false;
};

}
