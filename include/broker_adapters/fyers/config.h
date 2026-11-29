#pragma once

#include <string>
#include <utility>

#include <mutex>

inline std::mutex& fyersCredentialsMutex() {
    static std::mutex mutex;
    return mutex;
}
inline std::string& fyersAppIdValue() { static std::string value = "BGKT3357Z1-100"; return value; }
inline std::string& fyersAccessTokenValue() { static std::string value = "eyJhbGciOiJIUzI1NiIsInR5cCI6IkpXVCJ9.eyJhdWQiOlsiZDoxIiwiZDoyIiwieDowIiwieDoxIl0sImF0X2hhc2giOiJnQUFBQUFCcTJaWDNOZFJvLW9FX2lUTDREY2ZaeG5pb0FiclZGTVdwNDZqTDNiM01xWmFRMExzakRwbkFzbHlBdUozNnNOTC1sZmltN1FSTE10a0Jya2RNTmo0VlBfZ3k5dktEVHUzYVpRWmoxQVJ2ZE5hZmZrST0iLCJkaXNwbGF5X25hbWUiOiIiLCJvbXMiOiJLMSIsImhzbV9rZXkiOiI1N2QzNmEzOWMzMjQyZmU2ZjNlMDliNGVmMzVkZTUyMjgzMzAwOWMwMTY5NjE5OTVhNDRkMTQ0YSIsImlzRGRwaUVuYWJsZWQiOiJOIiwiaXNNdGZFbmFibGVkIjoiTiIsImZ5X2lkIjoiRkFLNzIzNTYiLCJhcHBUeXBlIjoxMDAsImV4cCI6MTc5MjcxNTQwMCwiaWF0IjoxNzkyNjQ0NTk5LCJpc3MiOiJhcGkuZnllcnMuaW4iLCJuYmYiOjE3OTI2NDQ1OTksInN1YiI6ImFjY2Vzc190b2tlbiJ9.oZlLmXmIeVWXNl8wK9ZM3NdacoMXSSPK6u1pHHElw-4"; return value; }
inline void setFyersCredentials(std::string appId, std::string accessToken) {
    std::lock_guard<std::mutex> lock(fyersCredentialsMutex());
    fyersAppIdValue() = std::move(appId);
    fyersAccessTokenValue() = std::move(accessToken);
}
inline std::string fyersAppId() {
    std::lock_guard<std::mutex> lock(fyersCredentialsMutex());
    return fyersAppIdValue();
}
inline std::string fyersAccessToken() {
    std::lock_guard<std::mutex> lock(fyersCredentialsMutex());
    return fyersAccessTokenValue();
}
