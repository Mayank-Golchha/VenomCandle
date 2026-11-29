// ============================================================
// DATA_LIVE.CPP — AngelOne SmartStream WebSocket live tick feed
// ============================================================
// AngelOne SmartStream 2.0:
//   WSS wss://smartapisocket.angelone.in/smart-stream
//
// Connection flow:
//   1. Open WSS connection (port 443, path /smart-stream)
//   2. Immediately after connect, send the subscription JSON:
//        { "action": 1,
//          "params": {
//            "clientcode": "<CLIENT_ID>",
//            "feedtype": <FEED_TYPE>,
//            "token": "<JSON-ENCODED array of {exchangeType, tokens}>" } }
//      where feedtype: 1=LTP, 2=Quote (has bid/ask), 3=SnapQuote (order book)
//   3. Incoming frames are JSON when feedtype=2 (Quote mode):
//        { "type": "sf",
//          "token": "2885",
//          "ltp": 2802.50,
//          "open": ..., "high": ..., "low": ..., "close": ...,
//          "volume": ...,
//          "best_5_buy_data":  [ {"price":..., "quantity":...}, ... ],
//          "best_5_sell_data": [ {"price":..., "quantity":...}, ... ],
//          "exchange": "NSE",
//          "trading_symbol": "RELIANCE-EQ",
//          "exchange_timestamp": 1700000000 }
//
// We use WinHTTP WebSocket APIs (Win8+) so there are NO new dependencies.
// Thread model: runMarketData() blocks on the event loop. Call it from
// its own std::thread (same as providers::fyers::runMarketData).
// ============================================================

#include "broker_adapters/angelone/data_live.h"
#include "broker_adapters/angelone/config.h"
#include "broker_adapters/angelone/symbol_map.h"
#include "config.h"           // g_state, Tick, DEFAULT_SYMBOL
#include "core/json_parser.h" // getString / getDouble / getUInt64
#include "tick_processor.h"   // processTick()

#include <windows.h>
#include <winhttp.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "winhttp.lib")

namespace providers::angelone {

// ============================================================
// MODULE-LEVEL STATE
// ============================================================

static std::mutex              g_subscriptionsMutex;
static std::set<std::string>   g_subscribedSymbols; // engine-format "NSE:RELIANCE-EQ"
// SnapQuote packets repeat the day's cumulative volume on quote updates.
// Track the last value so only newly traded quantity enters the footprint.
static std::mutex              g_volumeMutex;
static std::map<std::string, uint64_t> g_volumeBySymbol;

// WinHTTP WebSocket handle — set once the connection is established
static HINTERNET               g_wsHandle       = nullptr;
static std::atomic<bool>       g_connected{false};
static std::atomic<bool>       g_stopRequested{false};
static std::atomic<bool>       g_firstTickLogged{false};
static std::atomic<bool>       g_unmappedTokenLogged{false};
static std::atomic<bool>       g_staleTimestampLogged{false};
static std::atomic<unsigned>   g_loggedFrameCount{0};
static std::mutex              g_wsSendMutex;

// ============================================================
// SYMBOL HELPERS
// ============================================================

// Convert engine symbol to AngelOne exchange-type integer
// 1=NSE, 2=NFO, 3=BSE, 4=BSE-FO, 5=MCX, 13=CDS
static bool hasSuffix(const std::string& value, const char* suffix)
{
    const size_t suffixLength = std::strlen(suffix);
    return value.size() >= suffixLength &&
        value.compare(value.size() - suffixLength, suffixLength, suffix) == 0;
}

static int exchangeTypeFromSymbol(const std::string& sym)
{
    if (sym.rfind("NSE:", 0) == 0) {
        // Check cash instruments first: company names such as RELIANCE
        // contain "CE" internally, which must not route them to NFO.
        if (hasSuffix(sym, "-EQ") || hasSuffix(sym, "-INDEX"))
            return 1; // NSE cash/index
        if (hasSuffix(sym, "FUT") || hasSuffix(sym, "CE") || hasSuffix(sym, "PE"))
            return 2; // NFO
        return 1; // NSE cash/index
    }
    if (sym.rfind("BSE:", 0) == 0) return 3;
    if (sym.rfind("MCX:", 0) == 0) return 5;
    if (sym.rfind("CDS:", 0) == 0) return 13;
    return 1; // default NSE
}

static std::string normalizeSymbol(std::string s)
{
    if (s.find(':') == std::string::npos) s = "NSE:" + s;
    return s;
}

// ============================================================
// BUILD SUBSCRIPTION JSON
// Produces the JSON frame AngelOne expects.
// feedtype 2 = Quote (LTP + bid/ask prices, volume, timestamp)
// ============================================================

static std::string buildSubscribeJson(const std::set<std::string>& symbols)
{
    std::map<int, std::vector<std::string>> byExch;
    for (const auto& sym : symbols) {
        const std::string token = tokenForSymbol(sym);
        if (!token.empty()) byExch[exchangeTypeFromSymbol(sym)].push_back(token);
        else std::fprintf(stderr, "[ANGELONE][LIVE] No token for '%s' — skipped.\n", sym.c_str());
    }
    std::string msg = "{\"correlationID\":\"venomcandle\",\"action\":1,\"params\":{\"mode\":3,\"tokenList\":[";
    bool firstExch = true;
    for (const auto& kv : byExch) {
        if (!firstExch) msg += ',';
        firstExch = false;
        msg += "{\"exchangeType\":" + std::to_string(kv.first) + ",\"tokens\":[";
        for (size_t i = 0; i < kv.second.size(); ++i) {
            if (i) msg += ',';
            msg += "\"" + kv.second[i] + "\"";
        }
        msg += "]}";
    }
    msg += "]}}";
    return msg;
}
// SEND BUFFER OVER WinHTTP WebSocket
// ============================================================

static bool wsSendText(HINTERNET hWs, const std::string& text)
{
    std::lock_guard<std::mutex> sendLock(g_wsSendMutex);
    const DWORD len = static_cast<DWORD>(text.size());
    const DWORD err = WinHttpWebSocketSend(
        hWs,
        WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE,
        const_cast<PVOID>(static_cast<const void*>(text.data())),
        len);
    if (err != ERROR_SUCCESS) {
        std::fprintf(stderr, "[ANGELONE][LIVE] Send failed: %lu\n", err);
        return false;
    }
    return true;
}

// ============================================================
// TICK PARSER
// Parses the JSON Quote frame emitted by AngelOne SmartStream.
// ============================================================

static uint64_t readLittleEndian(const char* data, size_t offset, size_t width)
{
    uint64_t value = 0;
    for (size_t i = 0; i < width; ++i)
        value |= static_cast<uint64_t>(static_cast<unsigned char>(data[offset + i])) << (8 * i);
    return value;
}

static void handleIncomingFrame(const char* data, size_t len)
{
    // SmartAPI v2 sends binary Quote/SnapQuote packets, not JSON.
    if (data && len > 0) {
        const unsigned frameNumber = ++g_loggedFrameCount;
        if (frameNumber <= 5)
            std::printf("[ANGELONE][LIVE] Frame %u received: mode=%u, bytes=%zu.\n",
                        frameNumber, static_cast<unsigned char>(data[0]), len);
    }
    if (!data || len < 379 || static_cast<unsigned char>(data[0]) != 3) return;
    const int exchangeType = static_cast<unsigned char>(data[1]);
    std::string token(data + 2, data + 27);
    const size_t nul = token.find('\0');
    if (nul != std::string::npos) token.resize(nul);

    std::string exchange;
    switch (exchangeType) {
        case 1: exchange = "NSE"; break;
        case 2: exchange = "NSE"; break;
        case 3: exchange = "BSE"; break;
        case 4: exchange = "BSE"; break;
        case 5: exchange = "MCX"; break;
        case 13: exchange = "CDS"; break;
        default: return;
    }
    std::string symbol;
    {
        std::lock_guard<std::mutex> lock(g_subscriptionsMutex);
        for (const auto& candidate : g_subscribedSymbols) {
            if (exchangeTypeFromSymbol(candidate) == exchangeType && tokenForSymbol(candidate) == token) {
                symbol = candidate;
                break;
            }
        }
    }
    if (symbol.empty()) {
        if (!g_unmappedTokenLogged.exchange(true))
            std::fprintf(stderr, "[ANGELONE][LIVE] Received an unmapped token (exchangeType=%d, token=%s).\n",
                         exchangeType, token.c_str());
        return;
    }

    Tick tick{};
    tick.symbol = symbol;
    tick.time = readLittleEndian(data, 35, 8);
    if (tick.time > 1000000000000ULL) tick.time /= 1000ULL;
    tick.ltp = static_cast<double>(readLittleEndian(data, 43, 8)) / 100.0;
    if (tick.ltp <= 0.0) return;
    if (len >= 75) {
        tick.hasCumulativeVolume = true;
        tick.volumeTradedToday = readLittleEndian(data, 67, 8);
        {
            std::lock_guard<std::mutex> lock(g_volumeMutex);
            auto [prior, inserted] = g_volumeBySymbol.emplace(tick.symbol, tick.volumeTradedToday);
            if (!inserted) {
                if (tick.volumeTradedToday >= prior->second)
                    tick.qty = static_cast<double>(tick.volumeTradedToday - prior->second);
                // A lower cumulative value indicates a session reset; establish
                // the new baseline without counting the day's volume as a trade.
                prior->second = tick.volumeTradedToday;
            }
        }
    }
    // SnapQuote contains five levels per side starting at byte 147.
    if (len >= 347) {
        for (size_t i = 0; i < 10; ++i) {
            const size_t offset = 147 + i * 20;
            const uint16_t side = static_cast<uint16_t>(readLittleEndian(data, offset, 2));
            const double price = static_cast<double>(readLittleEndian(data, offset + 10, 8)) / 100.0;
            if (price <= 0.0) continue;
            // AngelOne flags 1 as buy (bid) and 0 as sell (ask).
            if (side == 1 && tick.bid == 0.0) tick.bid = price;
            if (side == 0 && tick.ask == 0.0) tick.ask = price;
        }
    }
    if (!g_firstTickLogged.exchange(true))
        std::printf("[ANGELONE][LIVE] First tick: %s LTP=%.2f time=%llu exchangeTimestampRaw=%llu lastTradedTimestampRaw=%llu volume=%llu.\n",
                    tick.symbol.c_str(), tick.ltp,
                    static_cast<unsigned long long>(tick.time),
                    static_cast<unsigned long long>(readLittleEndian(data, 35, 8)),
                    static_cast<unsigned long long>(readLittleEndian(data, 123, 8)),
                    static_cast<unsigned long long>(tick.volumeTradedToday));
    const int64_t ageSeconds = static_cast<int64_t>(std::time(nullptr)) - static_cast<int64_t>(tick.time);
    if ((ageSeconds > 90 || ageSeconds < -10) && !g_staleTimestampLogged.exchange(true))
        std::fprintf(stderr, "[ANGELONE][LIVE] Tick timestamp is %lld seconds from this PC's clock; the engine freshness filter will discard it.\n",
                     static_cast<long long>(ageSeconds));
    processTick(tick);
}
// PUBLIC: requestSymbolSubscription
// ============================================================

void requestSymbolSubscription(const std::string& rawSymbol)
{
    const std::string symbol = normalizeSymbol(rawSymbol);
    std::lock_guard<std::mutex> lock(g_subscriptionsMutex);
    const bool added = g_subscribedSymbols.insert(symbol).second;
    if (!added) return; // already subscribed

    if (!g_connected.load() || !g_wsHandle) return; // queued, replayed on connect

    // Resend the full subscription list (AngelOne accepts full re-subscribe)
    const std::string subMsg = buildSubscribeJson(g_subscribedSymbols);
    wsSendText(g_wsHandle, subMsg);
    std::printf("[ANGELONE][LIVE] Subscription updated (%zu symbols).\n",
                g_subscribedSymbols.size());
}

// ============================================================
// PUBLIC: runMarketData  (blocks until disconnect)
// ============================================================

void runMarketData()
{
    g_stopRequested.store(false);

    const std::string feedToken   = angelOneFeedToken();
    const std::string clientId    = angelOneClientId();
    if (feedToken.empty() || clientId.empty()) {
        std::fprintf(stderr,
            "[ANGELONE][LIVE] feedToken or clientId not set — aborting.\n");
        g_state.running.store(false);
        return;
    }

    // Seed with the default symbol
    {
        std::lock_guard<std::mutex> lk(g_subscriptionsMutex);
        g_subscribedSymbols.insert(normalizeSymbol(DEFAULT_SYMBOL));
    }

    const std::wstring host = L"smartapisocket.angelone.in";
    const std::wstring path = L"/smart-stream";

    HINTERNET session = WinHttpOpen(L"TradingEngine/1.0",
                                    WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                    WINHTTP_NO_PROXY_NAME,
                                    WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) {
        std::fprintf(stderr,
            "[ANGELONE][LIVE] WinHttpOpen failed: %lu\n", GetLastError());
        g_state.running.store(false);
        return;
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
        std::fprintf(stderr,
            "[ANGELONE][LIVE] WinHttpConnect failed: %lu\n", GetLastError());
        WinHttpCloseHandle(session);
        g_state.running.store(false);
        return;
    }

    // Open an HTTP request to upgrade to WebSocket
    HINTERNET request = WinHttpOpenRequest(connect, L"GET", path.c_str(),
                                           nullptr, WINHTTP_NO_REFERER,
                                           WINHTTP_DEFAULT_ACCEPT_TYPES,
                                           WINHTTP_FLAG_SECURE);
    if (!request) {
        std::fprintf(stderr,
            "[ANGELONE][LIVE] WinHttpOpenRequest failed: %lu\n", GetLastError());
        WinHttpCloseHandle(connect);
        WinHttpCloseHandle(session);
        g_state.running.store(false);
        return;
    }

    // AngelOne SmartStream requires auth headers during the HTTP Upgrade
    {
        std::string jwt = angelOneAccessToken();
        if (jwt.rfind("Bearer ", 0) != 0) jwt = "Bearer " + jwt;
        const std::string authHdr = "Authorization: " + jwt;
        const std::wstring wAuth(authHdr.begin(), authHdr.end());
        WinHttpAddRequestHeaders(request, wAuth.c_str(), (DWORD)-1L,
                                 WINHTTP_ADDREQ_FLAG_ADD);

        const std::string xKey = "x-api-key: " + angelOneApiKey();
        const std::wstring wKey(xKey.begin(), xKey.end());
        WinHttpAddRequestHeaders(request, wKey.c_str(), (DWORD)-1L,
                                 WINHTTP_ADDREQ_FLAG_ADD);

        const std::string clientCodeHdr = "x-client-code: " + clientId;
        const std::wstring wClientCode(clientCodeHdr.begin(), clientCodeHdr.end());
        WinHttpAddRequestHeaders(request, wClientCode.c_str(), (DWORD)-1L,
                                 WINHTTP_ADDREQ_FLAG_ADD);

        const std::string feedTokenHdr = "x-feed-token: " + feedToken;
        const std::wstring wFeedToken(feedTokenHdr.begin(), feedTokenHdr.end());
        WinHttpAddRequestHeaders(request, wFeedToken.c_str(), (DWORD)-1L,
                                 WINHTTP_ADDREQ_FLAG_ADD);

        const std::string clientHdr = "client-public-ip: 127.0.0.1";
        const std::wstring wClient(clientHdr.begin(), clientHdr.end());
        WinHttpAddRequestHeaders(request, wClient.c_str(), (DWORD)-1L,
                                 WINHTTP_ADDREQ_FLAG_ADD);
    }

    // Signal WinHTTP that we intend to upgrade to WebSocket
    WinHttpSetOption(request, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET,
                     nullptr, 0);

    if (!WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                            WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(request, nullptr))
    {
        std::fprintf(stderr,
            "[ANGELONE][LIVE] WebSocket upgrade HTTP request failed: %lu\n",
            GetLastError());
        WinHttpCloseHandle(request);
        WinHttpCloseHandle(connect);
        WinHttpCloseHandle(session);
        g_state.running.store(false);
        return;
    }

    // Perform the WebSocket upgrade
    HINTERNET hWs = WinHttpWebSocketCompleteUpgrade(request, 0);
    if (!hWs) {
        DWORD statusCode = 0;
        DWORD statusSize = sizeof(statusCode);
        const BOOL hasStatus = WinHttpQueryHeaders(
            request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &statusSize,
            WINHTTP_NO_HEADER_INDEX);
        wchar_t errorHeader[512]{};
        DWORD errorSize = sizeof(errorHeader);
        const BOOL hasError = WinHttpQueryHeaders(
            request, WINHTTP_QUERY_CUSTOM, L"x-error-message",
            errorHeader, &errorSize, WINHTTP_NO_HEADER_INDEX);
        std::fprintf(stderr, "[ANGELONE][LIVE] WebSocket upgrade failed: %lu (HTTP %lu)%ls%ls\n",
                     GetLastError(), hasStatus ? statusCode : 0,
                     hasError ? L" — " : L"",
                     hasError ? errorHeader : L"");
        WinHttpCloseHandle(request);
        WinHttpCloseHandle(connect);
        WinHttpCloseHandle(session);
        g_state.running.store(false);
        return;
    }
    WinHttpCloseHandle(request); // HTTP request handle no longer needed after upgrade

    g_wsHandle = hWs;
    g_connected.store(true);
    std::printf("[ANGELONE][LIVE] Connected to SmartStream.\n");

    std::thread heartbeat([hWs]() {
        while (!g_stopRequested.load() && g_connected.load()) {
            std::this_thread::sleep_for(std::chrono::seconds(25));
            if (!g_stopRequested.load() && g_connected.load())
                wsSendText(hWs, "ping");
        }
    });

    // Send initial subscription
    {
        std::lock_guard<std::mutex> lk(g_subscriptionsMutex);
        const std::string subMsg = buildSubscribeJson(g_subscribedSymbols);
        if (wsSendText(hWs, subMsg))
            std::printf("[ANGELONE][LIVE] Initial subscription sent (%zu symbols).\n",
                        g_subscribedSymbols.size());
    }

    // ---- Receive loop ----
    constexpr size_t kBufSize = 256 * 1024; // 256 KB per frame chunk
    std::vector<char> buf(kBufSize);
    std::string frameBuf; // accumulates partial frames

    while (!g_stopRequested.load() && g_state.running.load()) {
        DWORD bytesRead = 0;
        WINHTTP_WEB_SOCKET_BUFFER_TYPE bufType{};

        const DWORD err = WinHttpWebSocketReceive(
            hWs,
            buf.data(), static_cast<DWORD>(buf.size()),
            &bytesRead, &bufType);

        if (err != ERROR_SUCCESS) {
            if (err == ERROR_WINHTTP_OPERATION_CANCELLED ||
                err == ERROR_WINHTTP_CONNECTION_ERROR) {
                std::printf("[ANGELONE][LIVE] WebSocket receive ended (%lu).\n", err);
            } else {
                std::fprintf(stderr,
                    "[ANGELONE][LIVE] Receive error: %lu\n", err);
            }
            break;
        }

        // Accumulate partial frames (AngelOne rarely fragments, but be safe)
        frameBuf.append(buf.data(), bytesRead);

        const bool isFinalFragment =
            (bufType == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE ||
             bufType == WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE ||
             bufType == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE);

        if (!isFinalFragment) continue; // gather more fragments

        if (bufType == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE) {
            std::printf("[ANGELONE][LIVE] Server sent close frame.\n");
            // Echo close
            WinHttpWebSocketClose(hWs, WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS,
                                  nullptr, 0);
            break;
        }

        // Process the complete text frame
        if (bufType == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE ||
            bufType == WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE) {
            handleIncomingFrame(frameBuf.c_str(), frameBuf.size());
        }
        // Binary mode ticks (feedtype=3 SnapQuote) are not used here

        frameBuf.clear();
    }

    // Cleanup
    g_stopRequested.store(true);
    if (heartbeat.joinable()) heartbeat.join();
    g_connected.store(false);
    g_wsHandle = nullptr;
    WinHttpCloseHandle(hWs);
    WinHttpCloseHandle(connect);
    WinHttpCloseHandle(session);

    std::printf("[ANGELONE][LIVE] Disconnected.\n");
    g_state.running.store(false);
}

} // namespace providers::angelone
