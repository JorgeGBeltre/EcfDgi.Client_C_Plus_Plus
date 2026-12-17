#pragma once

#include <optional>
#include <string>

#include "Domain/Entities/ResponseModels.h"
#include "Infrastructure/Security/SecurityPolicyUtils.h"

namespace ecf::infra::EcfSecurityUtils {

std::string calcularCodigoSeguridad(const std::string& signedXml);

std::string extractSignatureValue(const std::string& signedXml);

std::optional<std::string> extractFechaHoraFirma(const std::string& signedXml);

std::string extractEmbeddedCertThumbprint(const std::string& signedXml);

bool hasMismatchedEmbeddedCertificate(const std::string& signedXml,
                                      const std::string& expectedThumbprint);

std::string stripXmlSignature(const std::string& signedXml);

std::string updateRfceSecurityCode(const std::string& unsignedRfceXml,
                                   const std::string& newSecurityCode);

std::string buildTimbreUrl(const std::string& baseUrl,
                           const domain::TimbreEcfRequest& req);
std::string buildTimbreFcUrl(const std::string& baseUrl,
                             const domain::TimbreFcRequest& req);

}
