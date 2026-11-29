// ============================================================
// DATA_HISTORICAL.CPP — AngelOne SmartAPI historical candle fetcher
// ============================================================
// Endpoint:
//   POST https://apiconnect.angelone.in
//        /rest/secure/angelbroking/historical/v1/getCandleData
//
// Required headers:
//   Authorization: Bearer <ACCESS_TOKEN>
//   Content-Type:  application/json
//   Accept:        application/json
//   X-UserType:    USER
//   X-SourceID:    WEB
//   X-PrivateKey:  <API_KEY>
//   X-ClientLocalIP:  <any non-empty string>
//   X-ClientPublicIP: <any non-empty string>
//   X-MACAddress:     <any non-empty string>
//
// POST body (JSON):
//   { "exchange":    "NSE",
//     "symboltoken": "2885",
//     "interval":    "ONE_MINUTE",
//     "fromdate":    "2024-01-15 09:15",
//     "todate":      "2024-01-15 15:30" }
//
// Response (on success):
//   { "status": true,
//     "message": "SUCCESS",
//     "data": [
//       ["2024-01-15T09:15:00+05:30", 2800.0, 2805.0, 2798.0, 2802.0, 12345],
//       ...
//     ]
//   }
// Each inner array: [datetime_str, open, high, low, close, volume]
// The datetime string can be ISO 8601 with timezone or a plain epoch long —
// we convert it to a Unix epoch int64 for the Candle struct.
// ============================================================

#include "broker_adapters/angelone/data_historical.h"
#include "broker_adapters/angelone/config.h"
#include "broker_adapters/angelone/symbol_map.h"
#include "config.h"           // g_state, Candle, HISTORY_DAYS
#include "core/json_parser.h" // getString / getDouble / getUInt64

#include <windows.h>
#include <winhttp.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

#pragma comment(lib, "winhttp.lib")

namespace providers::angelone {

// ============================================================
// DATE HELPERS (SYSTEMTIME → "YYYY-MM-DD HH:MM" strings)
// ============================================================

static std::string formatDateTime(const SYSTEMTIME& st, bool isOpen)
{
    // Market open 09:15, close 15:30 IST (we always request the full day)
    char buf[32];
    if (isOpen)
        std::snprintf(buf, sizeof(buf), "%04u-%02u-%02u 09:15",
                      st.wYear, st.wMonth, st.wDay);
    else
        std::snprintf(buf, sizeof(buf), "%04u-%02u-%02u 15:30",
                      st.wYear, st.wMonth, st.wDay);
    return buf;
}

static SYSTEMTIME daysAgoSystemTime(int daysAgo)
{
    SYSTEMTIME st{};
    GetLocalTime(&st);
    FILETIME ft{};
    SystemTimeToFileTime(&st, &ft);
    ULARGE_INTEGER val{};
    val.LowPart  = ft.dwLowDateTime;
    val.HighPart = ft.dwHighDateTime;
    val.QuadPart -= static_cast<ULONGLONG>(daysAgo) * 24ULL * 60ULL * 60ULL * 10000000ULL;
    ft.dwLowDateTime  = val.LowPart;
    ft.dwHighDateTime = val.HighPart;
    FileTimeToSystemTime(&ft, &st);
    return st;
}

// ============================================================
// EXCHANGE EXTRACTION
// Helper: "NSE:RELIANCE-EQ" → { exchange="NSE", bareSymbol="RELIANCE-EQ" }
// ============================================================

static void splitExchange(const std::string& symbol,
                           std::string& exchange,
                           std::string& bare)
{
    const size_t colon = symbol.find(':');
    if (colon != std::string::npos) {
        exchange = symbol.substr(0, colon);
        bare     = symbol.substr(colon + 1);
    } else {
        exchange = "NSE";
        bare     = symbol;
    }
}

// ============================================================
// HTTP POST (WinHTTP) — AngelOne requires POST for history
// ============================================================

bool httpGetHistory(const std::string& symbol,
                    std::string&       response,
                    DWORD&             outStatus)
{
    outStatus = 0;
    response.clear();

    // ---- Resolve symbol token ----
    const std::string token = tokenForSymbol(symbol);
    if (token.empty()) {
        std::fprintf(stderr,
            "[ANGELONE][HISTORY] Cannot find token for '%s'; skipping.\n",
            symbol.c_str());
        return false;
    }

    // ---- Build date range (last HISTORY_DAYS trading days) ----
    const SYSTEMTIME stFrom = daysAgoSystemTime(HISTORY_DAYS - 1);
    const SYSTEMTIME stTo   = daysAgoSystemTime(0);
    const std::string fromDate = formatDateTime(stFrom, /*isOpen=*/true);
    const std::string toDate   = formatDateTime(stTo,   /*isOpen=*/false);

    // ---- Determine exchange prefix ----
    std::string exchange, bare;
    splitExchange(symbol, exchange, bare);
    // AngelOne accepts "NSE", "BSE", "NFO", "MCX", "CDS"
    // Map Fyers-style to AngelOne convention
    if (exchange == "NSE" && bare.find("-INDEX") != std::string::npos)
        exchange = "NSE"; // indices still served from NSE segment

    // ---- Build POST body ----
    const std::string body =
        "{\"exchange\":\"" + exchange + "\","
         "\"symboltoken\":\"" + token + "\","
         "\"interval\":\"ONE_MINUTE\","
         "\"fromdate\":\"" + fromDate + "\","
         "\"todate\":\""   + toDate   + "\"}";

    // ---- Build auth strings ----
    const std::string accessToken = angelOneAccessToken();
    const std::string apiKey      = angelOneApiKey();
    if (accessToken.empty() || apiKey.empty()) {
        std::fprintf(stderr, "[ANGELONE][HISTORY] Credentials not set.\n");
        return false;
    }

    // ---- WinHTTP session ----
    const std::wstring host = L"apiconnect.angelone.in";
    const std::wstring path = L"/rest/secure/angelbroking/historical/v1/getCandleData";

    HINTERNET session = WinHttpOpen(L"TradingEngine/1.0",
                                    WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                    WINHTTP_NO_PROXY_NAME,
                                    WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) {
        std::fprintf(stderr, "[ANGELONE][HISTORY] WinHttpOpen failed: %lu\n",
                     GetLastError());
        return false;
    }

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
    if (!connect) {
        std::fprintf(stderr, "[ANGELONE][HISTORY] WinHttpConnect failed: %lu\n",
                     GetLastError());
        WinHttpCloseHandle(session);
        return false;
    }

    HINTERNET request = WinHttpOpenRequest(connect, L"POST", path.c_str(),
                                           nullptr, WINHTTP_NO_REFERER,
                                           WINHTTP_DEFAULT_ACCEPT_TYPES,
                                           WINHTTP_FLAG_SECURE);
    if (!request) {
        std::fprintf(stderr, "[ANGELONE][HISTORY] WinHttpOpenRequest failed: %lu\n",
                     GetLastError());
        WinHttpCloseHandle(connect);
        WinHttpCloseHandle(session);
        return false;
    }

    // Build header block (each header added separately for clarity)
    const std::string authHdr      = "Authorization: Bearer " + accessToken;
    const std::string privKeyHdr   = "X-PrivateKey: "         + apiKey;
    const std::string contentHdr   = "Content-Type: application/json";
    const std::string acceptHdr    = "Accept: application/json";
    const std::string userTypeHdr  = "X-UserType: USER";
    const std::string sourceHdr    = "X-SourceID: WEB";
    const std::string localIpHdr   = "X-ClientLocalIP: 127.0.0.1";
    const std::string publicIpHdr  = "X-ClientPublicIP: 127.0.0.1";
    const std::string macAddrHdr   = "X-MACAddress: 00:00:00:00:00:00";

    auto addHdr = [&](const std::string& h) {
        const std::wstring wh(h.begin(), h.end());
        WinHttpAddRequestHeaders(request, wh.c_str(), (DWORD)-1L,
                                 WINHTTP_ADDREQ_FLAG_ADD);
    };
    addHdr(authHdr);
    addHdr(privKeyHdr);
    addHdr(contentHdr);
    addHdr(acceptHdr);
    addHdr(userTypeHdr);
    addHdr(sourceHdr);
    addHdr(localIpHdr);
    addHdr(publicIpHdr);
    addHdr(macAddrHdr);

    // Send POST with JSON body
    bool transportOk = false;
    if (WinHttpSendRequest(request,
                           WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                           const_cast<char*>(body.c_str()),
                           static_cast<DWORD>(body.size()),
                           static_cast<DWORD>(body.size()),
                           0) &&
        WinHttpReceiveResponse(request, nullptr))
    {
        transportOk = true;

        DWORD status = 0, statusSz = sizeof(status);
        WinHttpQueryHeaders(request,
                            WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX,
                            &status, &statusSz,
                            WINHTTP_NO_HEADER_INDEX);
        outStatus = status;

        DWORD size = 0;
        do {
            if (!WinHttpQueryDataAvailable(request, &size)) break;
            if (!size) break;
            const size_t old = response.size();
            response.resize(old + size);
            DWORD read = 0;
            if (!WinHttpReadData(request, response.data() + old, size, &read)) break;
            response.resize(old + read);
        } while (size);
    } else {
        std::fprintf(stderr,
            "[ANGELONE][HISTORY] WinHttpSendRequest/ReceiveResponse failed: %lu\n",
            GetLastError());
    }

    WinHttpCloseHandle(request);
    WinHttpCloseHandle(connect);
    WinHttpCloseHandle(session);
    return transportOk;
}

// ============================================================
// ISO 8601 → Unix epoch
// "2024-01-15T09:15:00+05:30" → int64 epoch seconds
// ============================================================

static int64_t iso8601ToEpoch(const char* s)
{
    // Parse: YYYY-MM-DDTHH:MM:SS±HH:MM
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, sec = 0;
    int tzH = 0, tzM = 0, tzSign = 1;

    if (std::sscanf(s, "%d-%d-%dT%d:%d:%d", &y, &mo, &d, &h, &mi, &sec) < 6) {
        // Try without T (space separator)
        if (std::sscanf(s, "%d-%d-%d %d:%d:%d", &y, &mo, &d, &h, &mi, &sec) < 6)
            return 0;
    }

    // Timezone offset
    const char* tzPtr = s + 19; // skip "YYYY-MM-DDTHH:MM:SS"
    while (*tzPtr && *tzPtr != '+' && *tzPtr != '-') ++tzPtr;
    if (*tzPtr == '+') { tzSign = 1; ++tzPtr; }
    else if (*tzPtr == '-') { tzSign = -1; ++tzPtr; }
    std::sscanf(tzPtr, "%d:%d", &tzH, &tzM);

    // Build struct tm in UTC
    struct tm t{};
    t.tm_year = y - 1900;
    t.tm_mon  = mo - 1;
    t.tm_mday = d;
    t.tm_hour = h;
    t.tm_min  = mi;
    t.tm_sec  = sec;
    t.tm_isdst = 0;

    // _mkgmtime converts UTC tm to epoch — Windows std lib provides this
    int64_t epoch = static_cast<int64_t>(_mkgmtime(&t));
    // Subtract timezone offset to convert local time→UTC
    epoch -= tzSign * (tzH * 3600 + tzM * 60);
    return epoch;
}

// ============================================================
// PARSE HISTORY JSON
// ============================================================

bool parseHistory(const std::string& symbol,
                  const std::string& json,
                  DWORD              httpStatus)
{
    // Check AngelOne error envelope
    {
        size_t pos = 0;
        std::string statusVal;
        // AngelOne uses "status": true/false (boolean, not string)
        // Quick text scan for "status":false
        if (json.find("\"status\":false") != std::string::npos ||
            json.find("\"status\": false") != std::string::npos) {
            size_t p2 = 0;
            std::string msg;
            getString(json.c_str(), json.size(), "message", p2, msg);
            std::fprintf(stderr,
                "[ANGELONE][HISTORY] API error (HTTP %lu): %s\n",
                httpStatus, msg.c_str());
            return false;
        }
    }

    // AngelOne wraps candles in "data": [ [...], [...] ]
    const size_t dataPos = json.find("\"data\"");
    if (dataPos == std::string::npos) {
        std::fprintf(stderr,
            "[ANGELONE][HISTORY] No \"data\" field (HTTP %lu). Raw: %.500s\n",
            httpStatus, json.c_str());
        return false;
    }

    // Find the outer '['
    size_t p = json.find('[', dataPos);
    if (p == std::string::npos) return false;

    std::vector<Candle> candles;

    // Iterate inner arrays:  ["2024-01-15T09:15:00+05:30", o, h, l, c, v]
    while (p < json.size()) {
        // Find next inner '['
        p = json.find('[', p + 1);
        if (p == std::string::npos) break;

        ++p; // skip '['

        // First element: datetime string (quoted)
        while (p < json.size() && (json[p] == ' ' || json[p] == '\t')) ++p;
        if (p >= json.size()) break;

        int64_t ts = 0;
        if (json[p] == '"') {
            // ISO 8601 string
            ++p;
            const size_t dtStart = p;
            while (p < json.size() && json[p] != '"') ++p;
            const std::string dtStr = json.substr(dtStart, p - dtStart);
            if (p < json.size()) ++p; // skip closing '"'
            ts = iso8601ToEpoch(dtStr.c_str());
        } else {
            // Numeric epoch (milliseconds or seconds)
            char* end = nullptr;
            int64_t raw = std::strtoll(json.c_str() + p, &end, 10);
            if (end == json.c_str() + p) continue;
            p = static_cast<size_t>(end - json.c_str());
            // Heuristic: if > 1e12 it's milliseconds
            ts = (raw > 1000000000000LL) ? raw / 1000LL : raw;
        }

        // skip ','
        while (p < json.size() && json[p] != ',' && json[p] != ']') ++p;
        if (p >= json.size() || json[p] == ']') continue;
        ++p;

        char* end = nullptr;
        const double open = std::strtod(json.c_str() + p, &end);
        if (end == json.c_str() + p) continue;
        p = static_cast<size_t>(end - json.c_str());
        while (p < json.size() && json[p] != ',' && json[p] != ']') ++p;
        if (p >= json.size() || json[p] == ']') continue; ++p;

        const double high = std::strtod(json.c_str() + p, &end);
        if (end == json.c_str() + p) continue;
        p = static_cast<size_t>(end - json.c_str());
        while (p < json.size() && json[p] != ',' && json[p] != ']') ++p;
        if (p >= json.size() || json[p] == ']') continue; ++p;

        const double low = std::strtod(json.c_str() + p, &end);
        if (end == json.c_str() + p) continue;
        p = static_cast<size_t>(end - json.c_str());
        while (p < json.size() && json[p] != ',' && json[p] != ']') ++p;
        if (p >= json.size() || json[p] == ']') continue; ++p;

        const double close = std::strtod(json.c_str() + p, &end);
        if (end == json.c_str() + p) continue;
        p = static_cast<size_t>(end - json.c_str());
        while (p < json.size() && json[p] != ',' && json[p] != ']') ++p;
        if (p >= json.size() || json[p] == ']') continue; ++p;

        const double volume = std::strtod(json.c_str() + p, &end);
        if (end == json.c_str() + p) continue;
        p = static_cast<size_t>(end - json.c_str());

        if (ts > 0)
            candles.push_back({ts, open, high, low, close, volume});
    }

    if (candles.empty()) {
        std::fprintf(stderr,
            "[ANGELONE][HISTORY] \"data\" array empty (HTTP %lu). "
            "Market may be closed.\n", httpStatus);
        return false;
    }

    const size_t n = candles.size();
    {
        std::lock_guard<std::mutex> lock(g_state.marketMutex);
        g_state.candlesBySymbol[symbol] = candles;
        if (symbol == g_state.activeSymbol) {
            std::lock_guard<std::mutex> cl(g_state.candleMutex);
            g_state.candles = std::move(candles);
        }
    }

    std::printf("[ANGELONE][HISTORY] Loaded %zu one-minute candles for %s.\n",
                n, symbol.c_str());
    return true;
}

} // namespace providers::angelone
