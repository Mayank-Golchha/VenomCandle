#pragma once

// ============================================================
// CONFIG.H — AngelOne SmartAPI credentials (thread-safe accessors)
// ============================================================
// Set ANGELONE_API_KEY, ANGELONE_CLIENT_ID, and ANGELONE_ACCESS_TOKEN
// before the broker connection is requested. setAngelOneCredentials()
// is called by the credential handshake in server.cpp just like the
// Fyers equivalent.
// ============================================================

#include <mutex>
#include <string>
#include <utility>

inline std::mutex& angelOneCredentialsMutex() {
    static std::mutex mutex;
    return mutex;
}

// --- Raw mutable stores (access only through the public helpers below) ---
inline std::string& angelOneApiKeyValue()      { static std::string v = ""; return v; }
inline std::string& angelOneClientIdValue()    { static std::string v = ""; return v; }
inline std::string& angelOneAccessTokenValue() { static std::string v = ""; return v; }
inline std::string& angelOneFeedTokenValue()   { static std::string v = ""; return v; }

// --- Bulk setter (called once from the browser credential screen) ---
inline void setAngelOneCredentials(std::string apiKey,
                                   std::string clientId,
                                   std::string accessToken,
                                   std::string feedToken)
{
    std::lock_guard<std::mutex> lock(angelOneCredentialsMutex());
    angelOneApiKeyValue()      = std::move(apiKey);
    angelOneClientIdValue()    = std::move(clientId);
    angelOneAccessTokenValue() = std::move(accessToken);
    angelOneFeedTokenValue()   = std::move(feedToken);
}

// --- Thread-safe read accessors ---
inline std::string angelOneApiKey() {
    std::lock_guard<std::mutex> lock(angelOneCredentialsMutex());
    return angelOneApiKeyValue();
}
inline std::string angelOneClientId() {
    std::lock_guard<std::mutex> lock(angelOneCredentialsMutex());
    return angelOneClientIdValue();
}
inline std::string angelOneAccessToken() {
    std::lock_guard<std::mutex> lock(angelOneCredentialsMutex());
    return angelOneAccessTokenValue();
}
inline std::string angelOneFeedToken() {
    std::lock_guard<std::mutex> lock(angelOneCredentialsMutex());
    return angelOneFeedTokenValue();
}
