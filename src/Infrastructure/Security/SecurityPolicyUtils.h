#pragma once

#include <algorithm>
#include <cctype>
#include <chrono>
#include <ctime>
#include <deque>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>

namespace ecf::infra::EcfSecurityUtils {

inline std::string urlEncode(const std::string& value) {
    static const char hex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(value.size() * 3);
    for (unsigned char c : value) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            out += static_cast<char>(c);
        } else {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 0x0F];
        }
    }
    return out;
}

inline std::string buildDgiiRfceConsultaUrl(const std::string& baseUrl,
                                            const std::string& rncEmisor,
                                            const std::string& eNcf,
                                            const std::string& codigoSeguridad) {
    return baseUrl + "/api/Consultas/Consulta?RNC_Emisor=" + urlEncode(rncEmisor) +
           "&ENCF=" + urlEncode(eNcf) +
           "&Cod_Seguridad_eCF=" + urlEncode(codigoSeguridad);
}

inline std::string formatDominicanIsoOffset(std::chrono::system_clock::time_point tp) {
    std::time_t tt = std::chrono::system_clock::to_time_t(tp);
    std::time_t domTt = tt - (4 * 3600);
    std::tm tm{};
#if defined(_WIN32)
    gmtime_s(&tm, &domTt);
#else
    gmtime_r(&domTt, &tm);
#endif
    char buf[64];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%S-04:00", &tm);
    return std::string(buf);
}

inline void validateDistinctProductionSecrets(const std::string& jwtSecret,
                                              const std::string& workerSecret,
                                              const std::string& storageKey) {
    auto trim = [](const std::string& s) {
        size_t a = 0;
        while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
        size_t b = s.size();
        while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
        return s.substr(a, b - a);
    };

    const std::string j = trim(jwtSecret);
    const std::string w = trim(workerSecret);
    const std::string s = trim(storageKey);

    if (j.size() < 32) {
        throw std::runtime_error("Seguridad: JWT_SECRET es obligatorio en produccion y debe tener al menos 32 caracteres.");
    }
    if (w.size() < 32) {
        throw std::runtime_error("Seguridad: WORKER_SECRET_KEY es obligatorio en produccion y debe tener al menos 32 caracteres.");
    }
    if (s.size() < 32) {
        throw std::runtime_error("Seguridad: STORAGE_ENCRYPTION_KEY es obligatorio en produccion y debe tener al menos 32 caracteres.");
    }
    if (j == w || j == s || w == s) {
        throw std::runtime_error("Seguridad: JWT_SECRET, WORKER_SECRET_KEY y STORAGE_ENCRYPTION_KEY deben ser criptograficamente distintos.");
    }
}

inline bool isWorkerRncListedInCsv(const std::string& allowedRncsCsv,
                                   const std::string& candidateRnc) {
    auto digitsOnly = [](const std::string& raw) {
        std::string out;
        for (char c : raw) {
            if (std::isdigit(static_cast<unsigned char>(c))) out.push_back(c);
        }
        return out;
    };

    std::string cleanCandidate = digitsOnly(candidateRnc);
    if (cleanCandidate.empty()) return false;

    std::string trimmedCsv = allowedRncsCsv;
    while (!trimmedCsv.empty() && std::isspace(static_cast<unsigned char>(trimmedCsv.front()))) trimmedCsv.erase(trimmedCsv.begin());
    while (!trimmedCsv.empty() && std::isspace(static_cast<unsigned char>(trimmedCsv.back()))) trimmedCsv.pop_back();
    if (trimmedCsv == "*") return true;

    std::string normalized = trimmedCsv;
    std::replace(normalized.begin(), normalized.end(), ';', ',');
    std::stringstream ss(normalized);
    std::string token;
    while (std::getline(ss, token, ',')) {
        if (digitsOnly(token) == cleanCandidate) {
            return true;
        }
    }
    return false;
}

inline bool checkPerIpRateLimit(const std::string& bucket,
                                const std::string& clientIp,
                                size_t maxRequests,
                                std::chrono::seconds window,
                                std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now()) {
    static std::mutex mtx;
    static std::unordered_map<std::string, std::deque<std::chrono::steady_clock::time_point>> hitsByKey;
    constexpr size_t kMaxTrackedKeys = 4096;

    std::string key = bucket + "|" + (clientIp.empty() ? "unknown" : clientIp);
    std::lock_guard<std::mutex> lock(mtx);

    auto cutoff = now - window;
    if (hitsByKey.find(key) == hitsByKey.end() && hitsByKey.size() >= kMaxTrackedKeys) {
        for (auto it = hitsByKey.begin(); it != hitsByKey.end();) {
            while (!it->second.empty() && it->second.front() <= cutoff) {
                it->second.pop_front();
            }
            if (it->second.empty()) {
                it = hitsByKey.erase(it);
            } else {
                ++it;
            }
        }
        if (hitsByKey.size() >= kMaxTrackedKeys) {
            auto oldest = hitsByKey.begin();
            for (auto it = hitsByKey.begin(); it != hitsByKey.end(); ++it) {
                if (!it->second.empty() && (oldest->second.empty() || it->second.back() < oldest->second.back())) {
                    oldest = it;
                }
            }
            if (oldest != hitsByKey.end()) {
                hitsByKey.erase(oldest);
            }
        }
    }

    auto& dq = hitsByKey[key];
    while (!dq.empty() && dq.front() <= cutoff) {
        dq.pop_front();
    }
    if (dq.size() >= maxRequests) {
        return false;
    }
    dq.push_back(now);
    return true;
}

}
