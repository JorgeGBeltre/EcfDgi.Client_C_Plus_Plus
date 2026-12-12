#pragma once

#include <string>
#include <vector>
#include <optional>
#include <sstream>

#include "Application/Ecf/CanonicalDocumentDto.h"
#include "Domain/Entities/EcfDocument.h"

namespace ecf::app {

struct ProcessedLineItem {
    int lineNumber = 0;
    std::string name;
    std::string description;
    double quantity = 1.0;
    double unitPrice = 0.0;
    double discountAmount = 0.0;
    double montoItem = 0.0;
    int indicadorFacturacion = 1;
    bool hasExplicitIndicador = false;
    double unitPriceDop = 0.0;
    double discountDop = 0.0;
    double montoItemDop = 0.0;
    double precioOtraMoneda = 0.0;
    double discountOtraMoneda = 0.0;
    double montoItemOtraMoneda = 0.0;
    std::optional<double> montoItbisRetenido;
    std::optional<double> montoIsrRetenido;
};

struct CanonicalCurrencyResolution {
    bool isForeign = false;
    std::string code = "DOP";
    double exchangeRate = 1.0;
    std::string validationError;
};

CanonicalCurrencyResolution resolveCanonicalCurrency(const std::optional<CanonicalCurrencyDto>& currency);

std::string normalizeNcfReference(const std::string& raw);

std::string escapeXml(const std::string& value);

std::string truncateUtf8(const std::string& str, size_t maxChars);

std::string normalizeFechaDgii(const std::string& value);

std::optional<std::string> resolveNoteModificationMetadata(
    CanonicalDocumentDto& dto,
    const std::string& modifiedDocumentXml = "",
    const std::optional<std::string>& modifiedReceiptDateIso = std::nullopt);

bool isDuplicateRule156RejectedRetry(
    const CanonicalDocumentDto& dto,
    const std::string& existingDgiiResponse,
    const std::string& previousXml);

std::vector<ProcessedLineItem> normalizeCanonicalLines(const std::vector<CanonicalLineDto>& lines, double defaultTotal = 0.0);

void appendRetencion(std::ostringstream& ss, const std::optional<CanonicalRetentionDto>& retention, const std::string& tipoEcf);

std::string buildXmlFromCanonical(const CanonicalDocumentDto& dto,
                                  const std::string& eNcf,
                                  const std::string& emisorRnc,
                                  const std::string& emisorRazonSocial);

std::string buildXmlFromCanonical(const CanonicalDocumentDto& dto,
                                  const std::string& eNcf,
                                  const std::string& emisorRnc,
                                  const std::string& emisorRazonSocial,
                                  double& computedTotalDop,
                                  double& computedItbisDop);

std::string buildRfceXml(const domain::EcfDocument& doc,
                         const CanonicalDocumentDto* dto,
                         const std::string& emisorRazonSocial);

}
