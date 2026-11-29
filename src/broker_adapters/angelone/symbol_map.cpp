// ============================================================
// SYMBOL_MAP.CPP — AngelOne instrument master downloader + token lookup
// ============================================================
// AngelOne publishes its full instrument master as a JSON array at:
//   https://margincalculator.angelbroking.com/OpenAPI_File/files/
//        OpenAPIScripMaster.json
//
// Each element has at minimum:
//   { "token": "2885",
//     "symbol": "RELIANCE-EQ",
//     "name":   "RELIANCE INDUSTRIES",
//     "expiry": "",
//     "strike": "-1.000000",
//     "lotsize": "1",
//     "instrumenttype": "EQ",
//     "exch_seg": "NSE",   ← "NSE" | "BSE" | "NFO" | "MCX" | "CDS"
//     "tick_size": "5.000000" }
//
// We build a map of  "NSE:RELIANCE-EQ" → "2885"  style keys so the
// rest of the AngelOne adapter can call tokenForSymbol() and get an
// instant lookup without any further HTTP traffic.
// ============================================================

#include "broker_adapters/angelone/symbol_map.h"
#include "core/json_parser.h"   // getString / findValue from the project

#include <windows.h>
#include <winhttp.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <mutex>
#include <string>
#include <unordered_map>

#pragma comment(lib, "winhttp.lib")

namespace providers::angelone {

namespace {

// -------------------------------------------------------
// Internal cache
// -------------------------------------------------------
std::mutex                               g_mapMutex;
std::mutex                               g_masterLoadMutex;
std::unordered_map<std::string, std::string> g_symbolToToken; // "NSE:RELIANCE-EQ" -> "2885"
bool                                     g_loaded = false;

// -------------------------------------------------------
// WinHTTP GET helper (HTTPS, no auth header needed for the public file)
// -------------------------------------------------------
static std::string httpsGet(const std::wstring& host, const std::wstring& path)
{
    HINTERNET session = WinHttpOpen(L"TradingEngine/1.0",
                                    WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                    WINHTTP_NO_PROXY_NAME,
                                    WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) return {};

    // Prefer TLS 1.2 / 1.3
    {
        DWORD protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2
#ifdef WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3
                         | WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3
#endif
                         ;
        WinHttpSetOption(session, WINHTTP_OPTION_SECURE_PROTOCOLS,
                         &protocols, sizeof(protocols));
    }

    HINTERNET connect = WinHttpConnect(session, host.c_str(),
                                       INTERNET_DEFAULT_HTTPS_PORT, 0);
    HINTERNET request = connect
        ? WinHttpOpenRequest(connect, L"GET", path.c_str(),
                             nullptr, WINHTTP_NO_REFERER,
                             WINHTTP_DEFAULT_ACCEPT_TYPES,
                             WINHTTP_FLAG_SECURE)
        : nullptr;

    std::string body;
    if (request &&
        WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                           WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
        WinHttpReceiveResponse(request, nullptr))
    {
        DWORD size = 0;
        do {
            if (!WinHttpQueryDataAvailable(request, &size)) break;
            if (!size) break;
            const size_t old = body.size();
            body.resize(old + size);
            DWORD read = 0;
            if (!WinHttpReadData(request, body.data() + old, size, &read)) break;
            body.resize(old + read);
        } while (size);
    }

    if (request) WinHttpCloseHandle(request);
    if (connect) WinHttpCloseHandle(connect);
    WinHttpCloseHandle(session);
    return body;
}

// -------------------------------------------------------
// Unescape a simple JSON string value (handles \" and \\)
// -------------------------------------------------------
static std::string unescape(const char* p, size_t len)
{
    std::string out;
    out.reserve(len);
    for (size_t i = 0; i < len; ++i) {
        if (p[i] == '\\' && i + 1 < len) {
            ++i;
            switch (p[i]) {
                case '"':  out += '"';  break;
                case '\\': out += '\\'; break;
                case 'n':  out += '\n'; break;
                case 'r':  out += '\r'; break;
                default:   out += p[i]; break;
            }
        } else {
            out += p[i];
        }
    }
    return out;
}

// -------------------------------------------------------
// Tiny hand-rolled JSON string field extractor.
// Looks for "key":"<value>" in the object starting at *pp.
// Returns true and advances *pp past the closing quote.
// -------------------------------------------------------
static bool extractField(const char* data, size_t dataLen,
                          const char* key, size_t& pos,
                          std::string& out)
{
    // Re-use the project's existing getString() from core/json_parser.h
    return getString(data, dataLen, key, pos, out);
}

// -------------------------------------------------------
// Build the map from the raw JSON instrument master
// -------------------------------------------------------
static void buildMap(const std::string& json)
{
    std::unordered_map<std::string, std::string> local;
    local.reserve(32768);

    const char* data = json.c_str();
    const size_t len  = json.size();
    size_t p = 0;

    // The JSON is a top-level array of objects: [{…},{…},…]
    // Scan object-by-object
    while (p < len) {
        // Find next '{'
        while (p < len && data[p] != '{') ++p;
        if (p >= len) break;

        // Find matching '}'
        const char* objStart = data + p;
        int depth = 0;
        size_t q = p;
        while (q < len) {
            if      (data[q] == '{') ++depth;
            else if (data[q] == '}') { if (--depth == 0) { ++q; break; } }
            else if (data[q] == '"') { // skip strings to avoid counting braces inside them
                ++q;
                while (q < len && data[q] != '"') {
                    if (data[q] == '\\') ++q; // escape
                    ++q;
                }
            }
            ++q;
        }
        const size_t objLen = q - p;

        // Extract key fields from this object
        std::string token, symbol, exchSeg;
        size_t fp = 0;
        extractField(objStart, objLen, "token",    fp, token);
        fp = 0;
        extractField(objStart, objLen, "symbol",   fp, symbol);
        fp = 0;
        extractField(objStart, objLen, "exch_seg", fp, exchSeg);

        if (!token.empty() && !symbol.empty() && !exchSeg.empty()) {
            // Normalise: uppercase exchange, uppercase symbol
            for (char& c : exchSeg) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            for (char& c : symbol)  c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));

            // Build key identical to what the engine uses internally:
            // "NSE:RELIANCE-EQ"
            const std::string key = exchSeg + ":" + symbol;
            local.emplace(key, token);

            // Also store without the exchange prefix as a fallback
            local.emplace(symbol, token);
        }

        p = q;
    }

    std::fprintf(stdout, "[ANGELONE] Instrument master loaded: %zu symbols.\n",
                 local.size());

    std::lock_guard<std::mutex> lock(g_mapMutex);
    g_symbolToToken = std::move(local);
    g_loaded = true;
}

// -------------------------------------------------------
// Fetch & parse the instrument master (runs once)
// -------------------------------------------------------
static void loadMaster()
{
    std::fprintf(stdout,
        "[ANGELONE] Fetching instrument master from margincalculator.angelbroking.com...\n");

    const std::string json = httpsGet(
        L"margincalculator.angelbroking.com",
        L"/OpenAPI_File/files/OpenAPIScripMaster.json");

    if (json.empty()) {
        std::fprintf(stderr, "[ANGELONE] Failed to download instrument master.\n");
        return;
    }

    buildMap(json);
}

} // anonymous namespace

// ============================================================
// PUBLIC API
// ============================================================

std::string tokenForSymbol(const std::string& symbol)
{
    std::lock_guard<std::mutex> loadLock(g_masterLoadMutex);
    // Ensure the master is loaded (lazy, once per process)
    bool needLoad = false;
    {
        std::lock_guard<std::mutex> lock(g_mapMutex);
        needLoad = !g_loaded;
    }
    if (needLoad) loadMaster();

    std::lock_guard<std::mutex> lock(g_mapMutex);

    // Exact match first (e.g. "NSE:RELIANCE-EQ")
    {
        auto it = g_symbolToToken.find(symbol);
        if (it != g_symbolToToken.end()) return it->second;
    }

    // Strip exchange prefix and retry (e.g. "RELIANCE-EQ" → check bare key)
    {
        const size_t colon = symbol.find(':');
        if (colon != std::string::npos) {
            std::string bare = symbol.substr(colon + 1);
            for (char& c : bare)
                c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            auto it = g_symbolToToken.find(bare);
            if (it != g_symbolToToken.end()) return it->second;
        }
    }

    std::fprintf(stderr, "[ANGELONE] Token not found for symbol '%s'.\n", symbol.c_str());
    return {};
}

void refreshInstrumentMaster()
{
    std::lock_guard<std::mutex> loadLock(g_masterLoadMutex);
    {
        std::lock_guard<std::mutex> lock(g_mapMutex);
        g_loaded = false;
        g_symbolToToken.clear();
    }
    loadMaster();
}

} // namespace providers::angelone
