// ============================================================
// OPTIONS_CHAIN.CPP — AngelOne Options Chain GEX Engine
// ============================================================
//
// GEX formula (identical to Fyers adapter):
//   gex = gamma × OI × lot_size × spot² × 0.01
//
// Call Wall = argmax_{K > spot} Σ_t gex_CE(K, t)
// Put  Wall = argmax_{K < spot} Σ_t gex_PE(K, t)
//
// For INDEX symbols (contains "-INDEX"):  use ALL expiries.
// For STOCK symbols:                      use first 3 expiries only.
//
// AngelOne option chain API:
//   GET https://apiconnect.angelone.in
//       /rest/secure/angelbroking/options/v1/getOptionChain
//       ?symbol=<underlying>&expiry=<YYYY-MM-DD>&type=<CE|PE>
//
// Note: AngelOne provides the options chain per expiry×type, so we make
// two calls per expiry (CE + PE) and accumulate GEX across all expiries.
//
// Lot sizes are fetched from the instrument master JSON (symbol_map.cpp)
// which carries a "lotsize" field for each F&O contract.
// ============================================================

#include "broker_adapters/angelone/options_chain.h"
#include "broker_adapters/angelone/config.h"
#include "broker_adapters/angelone/symbol_map.h"
#include "config.h"           // g_state
#include "core/json_parser.h"
#include "server.h"           // broadcast()

#include <windows.h>
#include <winhttp.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#pragma comment(lib, "winhttp.lib")

namespace providers::angelone {

// ============================================================
// INTERNAL TYPES (mirrors fyers/options_chain.cpp)
// ============================================================

namespace {

struct GEXEntry {
    double callGEX = 0.0;
    double putGEX  = 0.0;
    double callOI  = 0.0;
    double putOI   = 0.0;
};

static bool isIndexSymbol(const std::string& symbol) {
    return symbol.find("-INDEX") != std::string::npos;
}

// "NSE:NIFTY50-INDEX" → "NIFTY50"   "NSE:RELIANCE-EQ" → "RELIANCE"
static std::string extractUnderlying(const std::string& symbol) {
    std::string s = symbol;
    const size_t colon = s.find(':');
    if (colon != std::string::npos) s = s.substr(colon + 1);
    const size_t dash = s.find('-');
    if (dash != std::string::npos) s = s.substr(0, dash);
    return s;
}

// ============================================================
// LOT SIZE — from the instrument master (already cached in symbol_map.cpp)
// We download the master in symbol_map.cpp; here we look up the lot size
// for each underlying from a separate lightweight cache that maps
// "NIFTY" → 50, "RELIANCE" → 1, etc.
// ============================================================

static std::mutex                        g_lotMutex;
static std::unordered_map<std::string, int> g_lotCache;
static bool                              g_lotLoaded = false;

// AngelOne instrument master is served as a JSON array where each F&O
// entry has "lotsize" and "name" (underlying). We parse it once here.
static std::string httpsGetPlain(const std::wstring& host, const std::wstring& path)
{
    HINTERNET session = WinHttpOpen(L"TradingEngine/1.0",
                                    WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                    WINHTTP_NO_PROXY_NAME,
                                    WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) return {};
    {
        DWORD p = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2
#ifdef WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3
                 | WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3
#endif
                 ;
        WinHttpSetOption(session, WINHTTP_OPTION_SECURE_PROTOCOLS, &p, sizeof(p));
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
        DWORD sz = 0;
        do {
            if (!WinHttpQueryDataAvailable(request, &sz)) break;
            if (!sz) break;
            const size_t old = body.size();
            body.resize(old + sz);
            DWORD rd = 0;
            if (!WinHttpReadData(request, body.data() + old, sz, &rd)) break;
            body.resize(old + rd);
        } while (sz);
    }
    if (request) WinHttpCloseHandle(request);
    if (connect) WinHttpCloseHandle(connect);
    WinHttpCloseHandle(session);
    return body;
}

static void loadLotSizes()
{
    std::fprintf(stdout, "[ANGELONE][OPTIONS] Loading lot sizes from instrument master...\n");
    const std::string json = httpsGetPlain(
        L"margincalculator.angelbroking.com",
        L"/OpenAPI_File/files/OpenAPIScripMaster.json");
    if (json.empty()) {
        std::fprintf(stderr, "[ANGELONE][OPTIONS] Could not fetch instrument master.\n");
        return;
    }

    std::unordered_map<std::string, int> cache;
    const char* data = json.c_str();
    size_t len = json.size();
    size_t p = 0;

    while (p < len) {
        while (p < len && data[p] != '{') ++p;
        if (p >= len) break;

        const char* objStart = data + p;
        int depth = 0;
        size_t q = p;
        while (q < len) {
            if      (data[q] == '{') ++depth;
            else if (data[q] == '}') { if (--depth == 0) { ++q; break; } }
            else if (data[q] == '"') {
                ++q;
                while (q < len && data[q] != '"') {
                    if (data[q] == '\\') ++q;
                    ++q;
                }
            }
            ++q;
        }
        const size_t objLen = q - p;

        std::string instrType, name, lotsz, exchSeg;
        size_t fp = 0;
        getString(objStart, objLen, "instrumenttype", fp, instrType);
        fp = 0; getString(objStart, objLen, "name",           fp, name);
        fp = 0; getString(objStart, objLen, "lotsize",        fp, lotsz);
        fp = 0; getString(objStart, objLen, "exch_seg",       fp, exchSeg);

        // We want F&O entries (NFO, MCX-opt) that carry meaningful lot sizes
        if (!name.empty() && !lotsz.empty() &&
            (exchSeg == "NFO" || exchSeg == "CDS" || exchSeg == "MCX")) {
            char* eptr = nullptr;
            const long lot = std::strtol(lotsz.c_str(), &eptr, 10);
            if (eptr != lotsz.c_str() && lot > 0)
                cache.emplace(name, static_cast<int>(lot)); // first insertion wins
        }
        p = q;
    }

    {
        std::lock_guard<std::mutex> lk(g_lotMutex);
        g_lotCache  = std::move(cache);
        g_lotLoaded = true;
    }
    std::fprintf(stdout, "[ANGELONE][OPTIONS] Lot sizes loaded for %zu underlyings.\n",
                 g_lotCache.size());
}

static int getLotSize(const std::string& optSymbol)
{
    bool need = false;
    {
        std::lock_guard<std::mutex> lk(g_lotMutex);
        need = !g_lotLoaded;
    }
    if (need) loadLotSizes();

    const std::string underlying = extractUnderlying(optSymbol);
    std::lock_guard<std::mutex> lk(g_lotMutex);
    auto it = g_lotCache.find(underlying);
    if (it != g_lotCache.end()) return it->second;

    // Try stripping trailing digits ("NIFTY50" → "NIFTY")
    size_t pp = underlying.size();
    while (pp > 0 && std::isdigit(static_cast<unsigned char>(underlying[pp - 1]))) --pp;
    if (pp > 0 && pp < underlying.size()) {
        auto it2 = g_lotCache.find(underlying.substr(0, pp));
        if (it2 != g_lotCache.end()) return it2->second;
    }

    std::fprintf(stderr,
        "[ANGELONE][OPTIONS] Lot size not found for '%s'; defaulting to 0.\n",
        optSymbol.c_str());
    return 0;
}

// ============================================================
// HTTP GET (authenticated) — AngelOne REST API
// ============================================================

static std::string httpGet(const std::wstring& host,
                            const std::wstring& path,
                            const std::string&  authHeader)
{
    HINTERNET session = WinHttpOpen(L"TradingEngine/1.0",
                                    WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                    WINHTTP_NO_PROXY_NAME,
                                    WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) return {};
    {
        DWORD p = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2
#ifdef WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3
                 | WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3
#endif
                 ;
        WinHttpSetOption(session, WINHTTP_OPTION_SECURE_PROTOCOLS, &p, sizeof(p));
    }
    HINTERNET connect = WinHttpConnect(session, host.c_str(),
                                       INTERNET_DEFAULT_HTTPS_PORT, 0);
    HINTERNET request = connect
        ? WinHttpOpenRequest(connect, L"GET", path.c_str(),
                             nullptr, WINHTTP_NO_REFERER,
                             WINHTTP_DEFAULT_ACCEPT_TYPES,
                             WINHTTP_FLAG_SECURE)
        : nullptr;

    if (!request) {
        if (connect) WinHttpCloseHandle(connect);
        WinHttpCloseHandle(session);
        return {};
    }

    const std::wstring wAuth(authHeader.begin(), authHeader.end());
    WinHttpAddRequestHeaders(request, wAuth.c_str(),
                             static_cast<DWORD>(-1), WINHTTP_ADDREQ_FLAG_ADD);

    const std::string privKeyHdr = "X-PrivateKey: " + angelOneApiKey();
    const std::wstring wPriv(privKeyHdr.begin(), privKeyHdr.end());
    WinHttpAddRequestHeaders(request, wPriv.c_str(),
                             static_cast<DWORD>(-1), WINHTTP_ADDREQ_FLAG_ADD);

    auto addHdrLit = [&](const char* h) {
        const std::wstring wh(h, h + std::strlen(h));
        WinHttpAddRequestHeaders(request, wh.c_str(),
                                 static_cast<DWORD>(-1), WINHTTP_ADDREQ_FLAG_ADD);
    };
    addHdrLit("Accept: application/json");
    addHdrLit("X-UserType: USER");
    addHdrLit("X-SourceID: WEB");

    std::string body;
    if (WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                           WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
        WinHttpReceiveResponse(request, nullptr))
    {
        DWORD sz = 0;
        do {
            if (!WinHttpQueryDataAvailable(request, &sz)) break;
            if (!sz) break;
            const size_t old = body.size();
            body.resize(old + sz);
            DWORD rd = 0;
            if (!WinHttpReadData(request, body.data() + old, sz, &rd)) break;
            body.resize(old + rd);
        } while (sz);
    }
    WinHttpCloseHandle(request);
    WinHttpCloseHandle(connect);
    WinHttpCloseHandle(session);
    return body;
}

// ============================================================
// URL ENCODE helper
// ============================================================

static std::string urlEncode(const std::string& s)
{
    static const char hex[] = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : s) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.')
            out += static_cast<char>(c);
        else { out += '%'; out += hex[c >> 4]; out += hex[c & 0xF]; }
    }
    return out;
}

// ============================================================
// EXPIRY LIST PARSER
// AngelOne returns expiry dates in "data":[{"expiry":"2025-01-30",...}]
// ============================================================

static std::vector<std::string> parseExpiryList(const std::string& json)
{
    std::vector<std::string> list;
    const char* data = json.c_str();
    const size_t len  = json.size();

    // Find "data" array
    size_t pos = 0;
    const char* val = nullptr;
    if (!findValue(data, len, "data", pos, val)) return list;

    const char* p = val;
    while (p < data + len && *p != '[') ++p;
    if (p >= data + len) return list;
    ++p;

    while (p < data + len) {
        while (p < data + len && *p != '{' && *p != ']') ++p;
        if (p >= data + len || *p == ']') break;

        const char* objStart = p;
        int depth = 0;
        while (p < data + len) {
            if      (*p == '{') ++depth;
            else if (*p == '}') { if (--depth == 0) { ++p; break; } }
            ++p;
        }
        const size_t objLen = static_cast<size_t>(p - objStart);

        std::string expiry;
        size_t fp = 0;
        getString(objStart, objLen, "expiry", fp, expiry);
        if (!expiry.empty()) list.push_back(expiry);
    }
    return list;
}

// ============================================================
// GEX ACCUMULATOR
// Parses one AngelOne option-chain response (single expiry, single type):
//   { "data": [ { "strikePrice": 22000, "openInterest": 12345,
//                 "gamma": 0.0012, "lastPrice": 150.5, ... }, ... ] }
// ============================================================

static void accumulateGEX(const std::string& json,
                           const std::string& optType, // "CE" or "PE"
                           std::vector<std::pair<double, GEXEntry>>& gexMap,
                           int   lotSize,
                           double& spotOut)
{
    const char* data = json.c_str();
    const size_t len  = json.size();

    size_t chainPos = 0;
    const char* chainVal = nullptr;
    if (!findValue(data, len, "data", chainPos, chainVal)) return;

    const char* p = chainVal;
    while (p < data + len && *p != '[') ++p;
    if (p >= data + len) return;
    ++p;

    while (p < data + len) {
        while (p < data + len && *p != '{' && *p != ']') ++p;
        if (p >= data + len || *p == ']') break;

        const char* objStart = p;
        int depth = 0;
        while (p < data + len) {
            if      (*p == '{') ++depth;
            else if (*p == '}') { if (--depth == 0) { ++p; break; } }
            ++p;
        }
        const size_t objLen = static_cast<size_t>(p - objStart);

        double   strike = 0.0, gamma = 0.0, ltp = 0.0;
        uint64_t oi = 0;

        size_t pos = 0;
        getDouble (objStart, objLen, "strikePrice",   pos, strike);
        pos = 0; getDouble (objStart, objLen, "gamma",         pos, gamma);
        pos = 0; getDouble (objStart, objLen, "lastPrice",     pos, ltp);
        pos = 0; getUInt64 (objStart, objLen, "openInterest",  pos, oi);

        // The underlying LTP is in a separate "underlyingValue" field at the top level
        if (ltp > 0.0 && strike <= 0.0) { spotOut = ltp; continue; }
        if (strike <= 0.0) continue;

        const double s   = (spotOut > 0.0) ? spotOut : 1.0;
        const double oiD = static_cast<double>(oi);
        const double gex = gamma * oiD * static_cast<double>(lotSize) * s * s * 0.01;

        bool found = false;
        for (auto& kv : gexMap) {
            if (kv.first == strike) {
                if (optType == "CE") { kv.second.callGEX += gex; kv.second.callOI += oiD; }
                else                 { kv.second.putGEX  += gex; kv.second.putOI  += oiD; }
                found = true;
                break;
            }
        }
        if (!found) {
            GEXEntry e;
            if (optType == "CE") { e.callGEX = gex; e.callOI = oiD; }
            else                 { e.putGEX  = gex; e.putOI  = oiD; }
            gexMap.push_back({strike, e});
        }
    }

    // Also read top-level "underlyingValue" for spot price
    {
        size_t uPos = 0;
        double uvVal = 0.0;
        if (getDouble(data, len, "underlyingValue", uPos, uvVal) && uvVal > 0.0)
            spotOut = uvVal;
    }
}

// ============================================================
// JSON BROADCASTER (identical structure to fyers adapter)
// ============================================================

static std::string buildOptionsGexJson(
    const std::string& symbol,
    double spot,
    double callWall, double callGEX,
    double putWall,  double putGEX,
    int    lotSize,
    size_t expiryCount,
    size_t contractsUsed,
    const std::vector<std::pair<double, GEXEntry>>& gexMap,
    const std::vector<std::pair<double, GEXEntry>>& oiMap,
    const std::string& oiExpiry)
{
    auto fmt = [](double v) -> std::string {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%.4f", v);
        std::string s(buf);
        if (s.find('.') != std::string::npos) {
            size_t last = s.find_last_not_of('0');
            if (last != std::string::npos && s[last] == '.') ++last;
            s.erase(last + 1);
        }
        return s;
    };
    auto fmtInt = [](double v) -> std::string {
        char buf[32]; std::snprintf(buf, sizeof(buf), "%.0f", v); return buf;
    };

    std::string json;
    json.reserve(512 + gexMap.size() * 80);
    json  = "{\"type\":\"options_gex\"";
    json += ",\"symbol\":\"";    json += symbol;                   json += "\"";
    json += ",\"spot\":";        json += fmtInt(spot);
    json += ",\"callWall\":";    json += fmtInt(callWall);
    json += ",\"putWall\":";     json += fmtInt(putWall);
    json += ",\"callGEX\":";     json += fmt(callGEX);
    json += ",\"putGEX\":";      json += fmt(putGEX);
    json += ",\"lotSize\":";     json += std::to_string(lotSize);
    json += ",\"expiryCount\":"; json += std::to_string(expiryCount);
    json += ",\"contractsUsed\":"; json += std::to_string(contractsUsed);

    auto sorted = gexMap;
    std::sort(sorted.begin(), sorted.end(),
              [](const auto& a, const auto& b){ return a.first < b.first; });

    json += ",\"gexLevels\":[";
    bool first = true;
    for (const auto& kv : sorted) {
        if (!first) json += ',';
        first = false;
        json += "{\"strike\":";  json += fmtInt(kv.first);
        json += ",\"callGEX\":"; json += fmt(kv.second.callGEX);
        json += ",\"putGEX\":";  json += fmt(kv.second.putGEX);
        json += "}";
    }
    json += "]";

    auto oiSorted = oiMap;
    std::sort(oiSorted.begin(), oiSorted.end(),
              [](const auto& a, const auto& b){ return a.first < b.first; });

    json += ",\"oiExpiry\":\""; json += oiExpiry;  json += "\"";
    json += ",\"oiLevels\":[";
    bool firstOi = true;
    for (const auto& kv : oiSorted) {
        if (!firstOi) json += ',';
        firstOi = false;
        json += "{\"strike\":"; json += fmtInt(kv.first);
        json += ",\"callOI\":"; json += fmtInt(kv.second.callOI);
        json += ",\"putOI\":";  json += fmtInt(kv.second.putOI);
        json += "}";
    }
    json += "]}";
    return json;
}

// ============================================================
// CORE FETCH + COMPUTE
// ============================================================

static void doFetchAndBroadcast(const std::string& optSymbol)
{
    const std::wstring host  = L"apiconnect.angelone.in";
    const std::string  token = angelOneAccessToken();
    const std::string  auth  = "Authorization: Bearer " + token;

    const bool isIndex = isIndexSymbol(optSymbol);
    const int  lotSize = getLotSize(optSymbol);

    const std::string underlying = extractUnderlying(optSymbol);
    const std::string encUnderlying = urlEncode(underlying);

    // ---- Phase 1: Fetch expiry list ----
    // AngelOne: GET /rest/secure/angelbroking/derivatives/v1/getCandleData?symbol=<u>
    // Actually, the correct endpoint for options chain/expiry is:
    //   /rest/secure/angelbroking/options/v1/getOptionChain?symbol=<u>&expiry=&type=
    // With an empty expiry returns available expiries in "data".
    const std::wstring expiryPath =
        L"/rest/secure/angelbroking/options/v1/getOptionChain"
        L"?symbol=" + std::wstring(encUnderlying.begin(), encUnderlying.end()) +
        L"&expiry=&type=CE";

    const std::string masterJson = httpGet(host, expiryPath, auth);
    if (masterJson.empty()) {
        std::fprintf(stderr, "[ANGELONE][OPTIONS] Failed to fetch expiry list.\n");
        return;
    }

    std::vector<std::string> expiries = parseExpiryList(masterJson);
    if (expiries.empty()) {
        std::fprintf(stderr, "[ANGELONE][OPTIONS] No expiries found.\n");
        return;
    }

    const size_t maxContracts = isIndex
        ? expiries.size()
        : std::min<size_t>(expiries.size(), 3);

    std::fprintf(stdout, "[ANGELONE][OPTIONS] %s — %zu expir%s, using %zu, lot=%d\n",
                 optSymbol.c_str(), expiries.size(),
                 expiries.size() == 1 ? "y" : "ies",
                 maxContracts, lotSize);

    // ---- Phase 2: Accumulate GEX across expiries ----
    std::vector<std::pair<double, GEXEntry>> gexMap;
    std::vector<std::pair<double, GEXEntry>> oiMap;
    std::string oiExpiry;

    double spot = 0.0;

    for (size_t i = 0; i < maxContracts; ++i) {
        const std::string& expiry = expiries[i];
        const std::string  encExp = urlEncode(expiry);

        for (const char* optType : { "CE", "PE" }) {
            const std::wstring chainPath =
                L"/rest/secure/angelbroking/options/v1/getOptionChain"
                L"?symbol=" + std::wstring(encUnderlying.begin(), encUnderlying.end()) +
                L"&expiry=" + std::wstring(encExp.begin(), encExp.end()) +
                L"&type="   + std::wstring(optType, optType + 2);

            const std::string chainJson = httpGet(host, chainPath, auth);
            if (chainJson.empty()) {
                std::fprintf(stderr,
                    "[ANGELONE][OPTIONS] Expiry %zu (%s %s) fetch failed.\n",
                    i + 1, expiry.c_str(), optType);
                continue;
            }

            accumulateGEX(chainJson, optType, gexMap, lotSize, spot);
            if (oiExpiry.empty()) {
                accumulateGEX(chainJson, optType, oiMap, lotSize, spot);
                if (std::strcmp(optType, "PE") == 0)
                    oiExpiry = expiry;
            }
        }
    }

    if (gexMap.empty() || spot <= 0.0) {
        std::fprintf(stderr, "[ANGELONE][OPTIONS] No GEX data — nothing to broadcast.\n");
        return;
    }

    // ---- Phase 3: Resolve walls ----
    double callWall = 0.0, callGEXmax = 0.0;
    double putWall  = 0.0, putGEXmax  = 0.0;

    for (const auto& kv : gexMap) {
        const double K = kv.first;
        if (K > spot && kv.second.callGEX > callGEXmax) {
            callGEXmax = kv.second.callGEX;
            callWall   = K;
        }
        if (K < spot && kv.second.putGEX > putGEXmax) {
            putGEXmax = kv.second.putGEX;
            putWall   = K;
        }
    }

    // ---- Phase 4: Broadcast ----
    const std::string msg = buildOptionsGexJson(
        optSymbol, spot,
        callWall, callGEXmax,
        putWall,  putGEXmax,
        lotSize,
        expiries.size(), maxContracts,
        gexMap, oiMap, oiExpiry);

    broadcast(msg);
}

// ============================================================
// GUARD: only NSE symbols with option chains
// ============================================================

static bool hasOptionsChain(const std::string& sym) {
    if (sym.rfind("NSE:", 0) != 0) return false;
    if (sym.find("FUT") != std::string::npos) return false;
    return true;
}

} // anonymous namespace

// ============================================================
// PUBLIC API
// ============================================================

void fetchAndBroadcastOptionsGex()
{
    std::string sym;
    { std::lock_guard<std::mutex> lk(g_state.marketMutex); sym = g_state.activeSymbol; }
    fetchAndBroadcastOptionsGex(sym);
}

void fetchAndBroadcastOptionsGex(const std::string& symbol)
{
    if (!hasOptionsChain(symbol)) {
        std::fprintf(stdout,
            "[ANGELONE][OPTIONS] Skipping '%s' (no NSE options chain).\n",
            symbol.c_str());
        return;
    }
    doFetchAndBroadcast(symbol);
}

void startOptionsChainLoop(int pollIntervalSeconds)
{
    std::thread([pollIntervalSeconds]() {
        std::fprintf(stdout,
            "[ANGELONE][OPTIONS] Chain loop started (interval=%ds).\n",
            pollIntervalSeconds);
        while (true) {
            std::string sym;
            { std::lock_guard<std::mutex> lk(g_state.marketMutex); sym = g_state.activeSymbol; }
            if (hasOptionsChain(sym))
                doFetchAndBroadcast(sym);
            else
                std::fprintf(stdout,
                    "[ANGELONE][OPTIONS] Skipping '%s' (no NSE options chain).\n",
                    sym.c_str());
            if (pollIntervalSeconds <= 0) break;
            std::this_thread::sleep_for(std::chrono::seconds(pollIntervalSeconds));
        }
    }).detach();
}

} // namespace providers::angelone
