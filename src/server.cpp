// ============================================================
// SERVER.CPP — Browser HTTP/WebSocket server + broadcast
// ============================================================

#include "server.h"
#include "config.h"
#include "broker_adapters/fyers/config.h"
#include "broker_adapters/angelone/config.h"
#include "broker/limit_order.h"
#include "volume_profile.h"
#include "ws_handshake.h"
#include "core/json_parser.h"
#include "broker/data_historical.h"
#include "broker/data_live.h"
#include "broker/options_chain.h"
#include "historical_tick_fetcher.h"
#include "tick_processor.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <winhttp.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <string>
#include <thread>
#include <fstream>
#include <sstream>
#include <ctime>
#include <set>
#include <cwchar>
#include <cctype>
#include <utility>
#include <memory>
#include <unordered_map>

#pragma comment(lib, "ws2_32.lib")

static std::filesystem::path g_symbolCsvPath;
static std::mutex g_symbolCatalogMutex;
static std::mutex g_historyJobsMutex;
static std::set<std::string> g_historyJobs;
static std::mutex g_footprintHistoryJobsMutex;
static std::set<std::string> g_footprintHistoryJobs;
struct CompactHistoricalTrade {
    uint64_t time = 0;
    double price = 0.0;
    float quantity = 0.0f;
    int8_t side = -1; // 1 = aggressive buy, 0 = aggressive sell
};
static std::mutex g_historicalTradeCacheMutex;
static std::unordered_map<std::string, std::shared_ptr<const std::vector<CompactHistoricalTrade>>> g_historicalTradeCache;
static std::mutex g_bigTradeGenerationMutex;
static std::unordered_map<std::string, std::shared_ptr<std::atomic<uint64_t>>> g_bigTradeGenerations;
static bool sendToClient(SOCKET client, const std::string& payload);

static void sendHistoricalBigTrades(
    SOCKET client, const std::string& symbol,
    std::shared_ptr<const std::vector<CompactHistoricalTrade>> trades,
    std::shared_ptr<std::atomic<uint64_t>> generationToken, uint64_t generation,
    uint64_t requestId, double minSize, double maxSize, const std::string& inputType)
{
    std::thread([client, symbol, trades = std::move(trades), generationToken = std::move(generationToken),
                 generation, requestId, minSize, maxSize, inputType]() {
        struct Bubble { uint64_t time; double price; double size; int8_t side; };
        constexpr size_t kMaxHistoricalBubbles = 50000;
        std::vector<Bubble> selected;
        selected.reserve(std::min(kMaxHistoricalBubbles, trades->size()));
        size_t writeAt = 0;
        size_t scanned = 0;
        for (const CompactHistoricalTrade& trade : *trades) {
            if ((scanned++ & 1023U) == 0 && generationToken->load() != generation) return;
            if (trade.side < 0 || trade.quantity <= 0 || trade.price <= 0) continue;
            const double size = inputType == "notional"
                ? static_cast<double>(trade.quantity) * trade.price
                : static_cast<double>(trade.quantity);
            if (size < minSize || (maxSize > 0 && size > maxSize)) continue;
            const Bubble bubble{trade.time, trade.price, size, trade.side};
            if (selected.size() < kMaxHistoricalBubbles) selected.push_back(bubble);
            else { selected[writeAt] = bubble; writeAt = (writeAt + 1) % kMaxHistoricalBubbles; }
        }

        const size_t first = selected.size() == kMaxHistoricalBubbles ? writeAt : 0;
        constexpr size_t kChunkSize = 2000;
        for (size_t start = 0; start < selected.size() || start == 0; start += kChunkSize) {
            if (generationToken->load() != generation) return;
            const size_t end = std::min(selected.size(), start + kChunkSize);
            std::string json = "{\"type\":\"historical_big_trades\",\"symbol\":\"" + symbol
                + "\",\"request_id\":" + std::to_string(requestId)
                + ",\"final\":" + (end == selected.size() ? "true" : "false") + ",\"trades\":[";
            for (size_t i = start; i < end; ++i) {
                if (i > start) json += ',';
                const Bubble& bubble = selected[(first + i) % selected.size()];
                json += "{\"time\":" + std::to_string(bubble.time);
                json += ",\"price\":" + std::to_string(bubble.price);
                json += ",\"size\":" + std::to_string(bubble.size);
                json += std::string(",\"side\":\"") + (bubble.side == 1 ? "ask" : "bid") + "\",\"score\":0.65}";
            }
            json += "]}";
            sendToClient(client, json);
        }
        std::printf("[BIG TRADES] %s ready: %zu markers (request %llu)\n",
            symbol.c_str(), selected.size(), static_cast<unsigned long long>(requestId));
        std::fflush(stdout);
    }).detach();
}

static std::vector<std::string> recentTradingDates()
{
    SYSTEMTIME now{};
    GetLocalTime(&now);
    FILETIME fileTime{};
    if (!SystemTimeToFileTime(&now, &fileTime)) return {};
    ULARGE_INTEGER stamp{};
    stamp.LowPart = fileTime.dwLowDateTime;
    stamp.HighPart = fileTime.dwHighDateTime;

    std::vector<std::string> dates;
    for (int daysBack = 0; daysBack < 14 && dates.size() < HISTORY_DAYS; ++daysBack) {
        ULARGE_INTEGER dayStamp{};
        dayStamp.QuadPart = stamp.QuadPart - static_cast<ULONGLONG>(daysBack) * 864000000000ULL;
        FILETIME dayFile{};
        dayFile.dwLowDateTime = dayStamp.LowPart;
        dayFile.dwHighDateTime = dayStamp.HighPart;
        SYSTEMTIME day{};
        if (!FileTimeToSystemTime(&dayFile, &day) || day.wDayOfWeek == 0 || day.wDayOfWeek == 6) continue;
        char text[11]{};
        std::snprintf(text, sizeof(text), "%04u-%02u-%02u", day.wYear, day.wMonth, day.wDay);
        dates.emplace_back(text);
    }
    std::reverse(dates.begin(), dates.end());
    return dates;
}

static std::string buildFootprintHistoryMessage(
    const std::string& symbol,
    const std::vector<tickhistory::HistoricalFootprintCandle>& candles)
{
    std::string json = "{\"type\":\"historical_footprint\",\"symbol\":\"" + symbol + "\",\"candles\":[";
    for (size_t i = 0; i < candles.size(); ++i) {
        if (i) json += ',';
        const auto& candle = candles[i];
        json += "{\"time\":" + std::to_string(candle.time);
        json += ",\"open\":" + std::to_string(candle.open);
        json += ",\"high\":" + std::to_string(candle.high);
        json += ",\"low\":" + std::to_string(candle.low);
        json += ",\"close\":" + std::to_string(candle.close);
        json += ",\"volume\":" + std::to_string(candle.volume);
        json += ",\"aggressive_buying\":" + std::to_string(candle.aggressiveBuying);
        json += ",\"aggressive_selling\":" + std::to_string(candle.aggressiveSelling);
        json += ",\"footprint_tick_size\":" + std::to_string(candle.footprintTickSize);
        json += ",\"footprint\":[";
        bool first = true;
        for (const auto& [key, level] : candle.footprint) {
            if (!first) json += ',';
            first = false;
            json += "{\"price\":" + std::to_string(static_cast<double>(key) / PRICE_SCALE);
            json += ",\"buy\":" + std::to_string(level.buy);
            json += ",\"sell\":" + std::to_string(level.sell);
            json += ",\"other\":" + std::to_string(level.other) + "}";
        }
        json += "]}";
    }
    json += "]}";
    return json;
}

static std::string withSymbol(std::string json, const std::string& symbol)
{
    if (!json.empty() && json.front() == '{')
        json.insert(1, "\"symbol\":\"" + symbol + "\",");
    return json;
}

bool prepareSymbolCatalog()
{
    std::lock_guard<std::mutex> catalogLock(g_symbolCatalogMutex);
    wchar_t tempPath[MAX_PATH]{};
    const DWORD n = GetTempPathW(MAX_PATH, tempPath);
    if (!n || n >= MAX_PATH) return false;
    SYSTEMTIME now{}; GetLocalTime(&now);
    wchar_t filename[64]{};
    swprintf_s(filename, sizeof(filename) / sizeof(filename[0]), L"TradingEngineVela_EQ_%04u%02u%02u.csv", now.wYear, now.wMonth, now.wDay);
    g_symbolCsvPath = std::filesystem::path(tempPath) / filename;
    std::error_code ec;
    if (std::filesystem::exists(g_symbolCsvPath, ec) && std::filesystem::file_size(g_symbolCsvPath, ec) > 0) {
        std::ifstream cached(g_symbolCsvPath, std::ios::binary);
        std::string header;
        std::getline(cached, header);
        if (header.find("SYMBOL") != std::string::npos && header.find("NAME OF COMPANY") != std::string::npos) return true;
    }

    HINTERNET session = WinHttpOpen(L"TradingEngineVela/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
        WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) return false;
    WinHttpSetTimeouts(session, 5000, 5000, 10000, 10000);
    DWORD protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
    WinHttpSetOption(session, WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof(protocols));
    HINTERNET connection = WinHttpConnect(session, L"archives.nseindia.com", INTERNET_DEFAULT_HTTPS_PORT, 0);
    HINTERNET request = connection ? WinHttpOpenRequest(connection, L"GET", L"/content/equities/EQUITY_L.csv",
        nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE) : nullptr;
    if (request) WinHttpAddRequestHeaders(request,
        L"User-Agent: Mozilla/5.0 TradingEngineVela\r\nAccept: text/csv,*/*\r\n",
        static_cast<DWORD>(-1), WINHTTP_ADDREQ_FLAG_ADD);
    bool ok = request && WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0)
        && WinHttpReceiveResponse(request, nullptr);
    DWORD status = 0, statusSize = sizeof(status);
    if (ok) ok = WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
        WINHTTP_HEADER_NAME_BY_INDEX, &status, &statusSize, WINHTTP_NO_HEADER_INDEX) && status == 200;
    std::string body;
    while (ok) {
        DWORD available = 0;
        if (!WinHttpQueryDataAvailable(request, &available)) { ok = false; break; }
        if (!available) break;
        const size_t old = body.size(); body.resize(old + available);
        DWORD read = 0;
        if (!WinHttpReadData(request, body.data() + old, available, &read)) { ok = false; break; }
        body.resize(old + read);
    }
    if (request) WinHttpCloseHandle(request);
    if (connection) WinHttpCloseHandle(connection);
    WinHttpCloseHandle(session);
    if (!ok || body.find("SYMBOL") == std::string::npos || body.find("NAME OF COMPANY") == std::string::npos) return false;
    auto partialPath = g_symbolCsvPath;
    partialPath += L".part-" + std::to_wstring(GetCurrentProcessId());
    std::ofstream output(partialPath, std::ios::binary | std::ios::trunc);
    output.write(body.data(), static_cast<std::streamsize>(body.size()));
    output.close();
    if (!output.good()) { std::filesystem::remove(partialPath, ec); return false; }
    return MoveFileExW(partialPath.c_str(), g_symbolCsvPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
}

bool sendAll(SOCKET s, const char* data, size_t len)
{
    while (len) {
        const int n = send(s, data, (int)std::min<size_t>(len, INT_MAX), 0);
        if (n <= 0) return false;
        data += n;
        len -= n;
    }
    return true;
}

bool sendWsText(SOCKET s, const std::string& payload)
{
    std::string frame;
    frame.reserve(payload.size() + 16);
    frame.push_back((char)0x81);
    const uint64_t n = payload.size();
    if (n < 126) {
        frame.push_back((char)n);
    } else if (n <= 0xFFFF) {
        frame.push_back(126);
        frame.push_back((char)(n >> 8));
        frame.push_back((char)n);
    } else {
        frame.push_back(127);
        for (int i = 7; i >= 0; --i) frame.push_back((char)(n >> (i * 8)));
    }
    frame.append(payload);
    return sendAll(s, frame.data(), frame.size());
}

static bool sendToClient(SOCKET client, const std::string& payload)
{
    std::lock_guard<std::mutex> lock(g_state.clientsMutex);
    if (std::find(g_state.clients.begin(), g_state.clients.end(), client) == g_state.clients.end()) return false;
    return sendWsText(client, payload);
}

void removeClient(SOCKET s)
{
    std::lock_guard<std::mutex> lock(g_state.clientsMutex);
    auto it = std::find(g_state.clients.begin(), g_state.clients.end(), s);
    if (it != g_state.clients.end()) g_state.clients.erase(it);
}

void broadcast(const std::string& payload)
{
    std::lock_guard<std::mutex> lock(g_state.clientsMutex);
    for (size_t i = 0; i < g_state.clients.size();) {
        if (!sendWsText(g_state.clients[i], payload)) {
            closesocket(g_state.clients[i]);
            g_state.clients.erase(g_state.clients.begin() + i);
        } else {
            ++i;
        }
    }
}

static bool headerContains(const std::string& request, const char* needle)
{
    std::string a = request;
    std::string b = needle;
    std::transform(a.begin(), a.end(), a.begin(), [](unsigned char c){ return (char)std::tolower(c); });
    std::transform(b.begin(), b.end(), b.begin(), [](unsigned char c){ return (char)std::tolower(c); });
    return a.find(b) != std::string::npos;
}

std::string readFile(const char* filename)
{
    FILE* f = nullptr;
    fopen_s(&f, filename, "rb");
    if (!f) return "";
    fseek(f, 0, SEEK_END);
    const long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    std::string content((size_t)size, '\0');
    if (size > 0) fread(content.data(), 1, (size_t)size, f);
    fclose(f);
    return content;
}

// Resolve frontend assets from the source project, not from a copied build
// directory or an unrelated parent directory. This lets app.js/frontend.html
// be edited and refreshed without rebuilding the C++ executable.
static std::filesystem::path frontendRoot()
{
    wchar_t executablePath[32768]{};
    const DWORD length = GetModuleFileNameW(nullptr, executablePath,
        static_cast<DWORD>(std::size(executablePath)));
    std::filesystem::path directory = (length > 0 && length < std::size(executablePath))
        ? std::filesystem::path(executablePath).parent_path()
        : std::filesystem::current_path();

    for (int depth = 0; depth < 5 && !directory.empty(); ++depth) {
        if (std::filesystem::exists(directory / "src" / "server.cpp") &&
            std::filesystem::exists(directory / "frontend.html")) {
            return directory;
        }
        const auto parent = directory.parent_path();
        if (parent == directory) break;
        directory = parent;
    }
    return std::filesystem::current_path();
}

static std::string readFrontendFile(const char* filename)
{
    const auto path = frontendRoot() / filename;
    const std::string nativePath = path.string();
    return readFile(nativePath.c_str());
}

void serveStaticFile(SOCKET client, const char* filename, const char* contentType)
{
    const std::string content = readFrontendFile(filename);

    if (content.empty()) {
        const std::string nr = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        sendAll(client, nr.data(), nr.size());
        return;
    }
    const std::string r = "HTTP/1.1 200 OK\r\nContent-Type: " + std::string(contentType)
        + "\r\nCache-Control: no-store\r\nContent-Length: " + std::to_string(content.size())
        + "\r\nConnection: close\r\n\r\n" + content;
    sendAll(client, r.data(), r.size());
}

std::string buildHistoryMessage(const std::string& symbol)
{
    std::vector<Candle> candles;
    { std::lock_guard<std::mutex> lock(g_state.marketMutex); const auto it = g_state.candlesBySymbol.find(symbol); if (it != g_state.candlesBySymbol.end()) candles = it->second; }
    std::string json = "{\"type\":\"history\",\"symbol\":\"" + symbol + "\",\"candles\":[";
    for (size_t i = 0; i < candles.size(); ++i) {
        if (i) json += ',';
        const Candle& c = candles[i];
        json += "{\"timestamp\":";
        json += std::to_string((uint64_t)c.time * 1000ULL);
        json += ",\"open\":"; json += std::to_string(c.open);
        json += ",\"high\":"; json += std::to_string(c.high);
        json += ",\"low\":"; json += std::to_string(c.low);
        json += ",\"close\":"; json += std::to_string(c.close);
        json += ",\"volume\":"; json += std::to_string(c.volume);
        json += '}';
    }
    json += "]}";
    return json;
}

struct WsFrame {
    bool final = false;
    uint8_t opcode = 0;
    size_t consumed = 0;
    std::string payload;
};

enum class WsFrameStatus { Incomplete, Ready, Invalid };

// A TCP read can contain half a WebSocket frame or several frames at once.
// Decode only one complete frame and let the caller retain any trailing bytes.
static WsFrameStatus decodeWsFrame(const char* data, size_t len, WsFrame& frame)
{
    constexpr uint64_t kMaxWsPayload = 64ULL * 1024ULL * 1024ULL;
    if (len < 2) return WsFrameStatus::Incomplete;
    const auto* bytes = reinterpret_cast<const unsigned char*>(data);
    if (bytes[0] & 0x70) return WsFrameStatus::Invalid; // no extensions were negotiated

    frame.final = (bytes[0] & 0x80) != 0;
    frame.opcode = bytes[0] & 0x0f;
    const bool masked = (bytes[1] & 0x80) != 0;
    uint64_t payloadLen = bytes[1] & 0x7f;
    size_t offset = 2;
    if (payloadLen == 126) {
        if (len < 4) return WsFrameStatus::Incomplete;
        payloadLen = (static_cast<uint64_t>(bytes[2]) << 8) | bytes[3];
        offset = 4;
    } else if (payloadLen == 127) {
        if (len < 10) return WsFrameStatus::Incomplete;
        payloadLen = 0;
        for (size_t i = 0; i < 8; ++i) payloadLen = (payloadLen << 8) | bytes[2 + i];
        if (payloadLen & (1ULL << 63)) return WsFrameStatus::Invalid;
        offset = 10;
    }
    if (payloadLen > kMaxWsPayload) return WsFrameStatus::Invalid;
    if (masked && len < offset + 4) return WsFrameStatus::Incomplete;
    const unsigned char* maskKey = masked ? bytes + offset : nullptr;
    if (masked) offset += 4;
    if (payloadLen > static_cast<uint64_t>(len - offset)) return WsFrameStatus::Incomplete;
    if ((frame.opcode & 0x08) && (!frame.final || payloadLen > 125)) return WsFrameStatus::Invalid;

    frame.payload.resize(static_cast<size_t>(payloadLen));
    for (size_t i = 0; i < frame.payload.size(); ++i)
        frame.payload[i] = static_cast<char>(bytes[offset + i] ^ (masked ? maskKey[i % 4] : 0));
    frame.consumed = offset + static_cast<size_t>(payloadLen);
    return WsFrameStatus::Ready;
}

static bool sendWsControlFrame(SOCKET client, uint8_t opcode, const std::string& payload)
{
    if (payload.size() > 125) return false;
    const char header[2] = {
        static_cast<char>(0x80 | (opcode & 0x0f)),
        static_cast<char>(payload.size())
    };
    return sendAll(client, header, sizeof(header))
        && (payload.empty() || sendAll(client, payload.data(), payload.size()));
}

static void handleWsMessage(SOCKET client, const std::string& payload)
{
    const char* d = payload.c_str();
    const size_t l = payload.size();
    size_t pos = 0;
    std::string type;
    if (!getString(d, l, "type", pos, type)) return;
    if (type == "time_sales_request") {
        std::string symbol;
        size_t p = 0;
        if (!getString(d, l, "symbol", p, symbol) || symbol.empty() || symbol.size() > 48) return;
        sendToClient(client, buildTimeSalesSnapshot(symbol));
    } else if (type == "historical_big_trades_request") {
        size_t p = 0;
        std::string symbol, inputType = "quantity";
        if (!getString(d, l, "symbol", p, symbol)) return;
        if (symbol.empty() || symbol.size() > 48) return;
        for (char c : symbol)
            if (!(std::isalnum(static_cast<unsigned char>(c)) || c == ':' || c == '-' || c == '&' || c == '.')) return;
        p = 0;
        double requestNumber = 0, minSize = 0, maxSize = 0;
        getDouble(d, l, "request_id", p, requestNumber);
        p = 0; getDouble(d, l, "min_size", p, minSize);
        p = 0; getDouble(d, l, "max_size", p, maxSize);
        p = 0; getString(d, l, "input_type", p, inputType);

        std::shared_ptr<const std::vector<CompactHistoricalTrade>> trades;
        {
            std::lock_guard<std::mutex> lock(g_historicalTradeCacheMutex);
            const auto found = g_historicalTradeCache.find(symbol);
            if (found != g_historicalTradeCache.end()) trades = found->second;
        }
        if (!trades) {
            std::printf("[BIG TRADES] Historical ticks are not cached for %s yet\n", symbol.c_str());
            std::fflush(stdout);
            sendToClient(client, "{\"type\":\"historical_big_trades_unavailable\",\"symbol\":\""
                + symbol + "\",\"request_id\":" + std::to_string(static_cast<uint64_t>(std::max(0.0, requestNumber))) + "}");
            return;
        }
        const uint64_t requestId = requestNumber > 0
            ? static_cast<uint64_t>(requestNumber) : 0;
        std::printf("[BIG TRADES] Filtering %zu time-ordered ticks for %s (request %llu)\n",
            trades->size(), symbol.c_str(), static_cast<unsigned long long>(requestId));
        std::fflush(stdout);
        std::shared_ptr<std::atomic<uint64_t>> generationToken;
        uint64_t generation = 0;
        {
            std::lock_guard<std::mutex> lock(g_bigTradeGenerationMutex);
            auto& token = g_bigTradeGenerations[symbol];
            if (!token) token = std::make_shared<std::atomic<uint64_t>>(0);
            generationToken = token;
            generation = token->fetch_add(1) + 1;
        }
        sendHistoricalBigTrades(client, symbol, std::move(trades), std::move(generationToken), generation, requestId,
            std::max(0.0, minSize), std::max(0.0, maxSize), inputType);
    } else if (type == "footprint_history_request") {
        size_t p = 0;
        std::string symbol;
        if (!getString(d, l, "symbol", p, symbol)) return;
        if (ACTIVE_BROKER == "COINBASE") {
            if (symbol.size() > 32) return;
            for (char c : symbol) if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '.')) return;
        } else {
            if (symbol.find(':') == std::string::npos) symbol = "NSE:" + symbol;
            if ((symbol.rfind("NSE:", 0) != 0 && symbol.rfind("BSE:", 0) != 0 && symbol.rfind("MCX:", 0) != 0 && symbol.rfind("CDS:", 0) != 0) || symbol.size() > 48) return;
            for (char c : symbol) if (!(std::isalnum(static_cast<unsigned char>(c)) || c == ':' || c == '-' || c == '&' || c == '.')) return;
        }

        bool startJob = false;
        {
            std::lock_guard<std::mutex> lock(g_footprintHistoryJobsMutex);
            startJob = g_footprintHistoryJobs.insert(symbol).second;
        }
        if (!startJob) {
            std::printf("[FOOTPRINT] Fetch already running for %s\n", symbol.c_str());
            std::fflush(stdout);
            return;
        }
        std::printf("[FOOTPRINT] Fetching historical ticks for %s\n", symbol.c_str());
        std::fflush(stdout);
        std::thread([client, symbol]() {
            tickhistory::TickHistoryClient historyClient;
            char configuredBase[1024]{};
            const DWORD baseLength = GetEnvironmentVariableA("TICK_HISTORY_API_BASE_URL", configuredBase, sizeof(configuredBase));
            historyClient.setBaseUrl(baseLength > 0 && baseLength < sizeof(configuredBase)
                ? std::string(configuredBase) : "http://34.47.174.91");

            const std::vector<std::string> dates = recentTradingDates();
            std::vector<tickhistory::TicksRequest> requests;
            requests.reserve(dates.size());
            for (const std::string& date : dates) requests.push_back({symbol, date});
            std::printf("[FOOTPRINT] Requesting %zu trading days for %s\n", requests.size(), symbol.c_str());
            std::fflush(stdout);
            std::vector<tickhistory::TicksFetch> fetched = historyClient.ticksParallel(requests, 2);
            std::vector<tickhistory::TickRecord> records;
            for (auto& batch : fetched) {
                if (!batch.result) {
                    std::printf("[FOOTPRINT] %s %s failed: %s\n", symbol.c_str(), batch.request.date.c_str(), batch.result.hint.c_str());
                    continue;
                }
                std::printf("[FOOTPRINT] %s %s fetched %zu ticks\n", symbol.c_str(), batch.request.date.c_str(), batch.records.size());
                std::fflush(stdout);
                records.insert(records.end(),
                    std::make_move_iterator(batch.records.begin()),
                    std::make_move_iterator(batch.records.end()));
            }
            // The requests are ordered oldest-first and each API page is
            // time-ordered, so preserve arrival order without an O(N log N) sort.
            const auto candles = tickhistory::TickHistoryClient::toFootprintCandles(records);
            auto compactTrades = std::make_shared<std::vector<CompactHistoricalTrade>>();
            compactTrades->reserve(records.size());
            for (const tickhistory::TickRecord& record : records) {
                if (record.timeMs == 0 || record.ltp <= 0 || record.tradeQty <= 0) continue;
                const std::string side = record.tradeType;
                const int8_t aggressor = side == "1" ? 1 : side == "0" ? 0 : -1;
                compactTrades->push_back({record.timeMs, record.ltp,
                    static_cast<float>(record.tradeQty), aggressor});
            }
            {
                std::lock_guard<std::mutex> lock(g_historicalTradeCacheMutex);
                g_historicalTradeCache[symbol] = compactTrades;
                while (g_historicalTradeCache.size() > 4) {
                    auto oldest = g_historicalTradeCache.begin();
                    if (oldest->first == symbol && g_historicalTradeCache.size() > 1) ++oldest;
                    if (oldest->first == symbol) break;
                    g_historicalTradeCache.erase(oldest);
                }
            }
            std::printf("[FOOTPRINT] Ready for %s: %zu ticks -> %zu footprint candles\n",
                symbol.c_str(), records.size(), candles.size());
            std::fflush(stdout);
            sendToClient(client, buildFootprintHistoryMessage(symbol, candles));
            {
                std::lock_guard<std::mutex> lock(g_footprintHistoryJobsMutex);
                g_footprintHistoryJobs.erase(symbol);
            }
        }).detach();
    } else if (type == "select_symbol") {
        size_t p = 0; std::string symbol;
        if (!getString(d, l, "symbol", p, symbol)) return;
        if (ACTIVE_BROKER == "COINBASE") {
            if (symbol.size() > 32) return;
            for (char c : symbol) if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '.')) return;
        } else {
            if (symbol.find(':') == std::string::npos) symbol = "NSE:" + symbol;
            if ((symbol.rfind("NSE:", 0) != 0 && symbol.rfind("BSE:", 0) != 0 && symbol.rfind("MCX:", 0) != 0 && symbol.rfind("CDS:", 0) != 0) || symbol.size() > 48) return;
            for (char c : symbol) if (!(std::isalnum(static_cast<unsigned char>(c)) || c == ':' || c == '-' || c == '&' || c == '.')) return;
        }
        requestSymbolSubscription(symbol);
        bool cached = false;
        { std::lock_guard<std::mutex> lock(g_state.marketMutex); auto it = g_state.candlesBySymbol.find(symbol); cached = it != g_state.candlesBySymbol.end() && !it->second.empty(); }
        {
            std::scoped_lock lock(g_state.marketMutex, g_volumeProfileMutex);
            g_state.activeSymbol = symbol;
            auto it = g_state.candlesBySymbol.find(symbol);
            std::lock_guard<std::mutex> candlesLock(g_state.candleMutex);
            g_state.candles = it == g_state.candlesBySymbol.end() ? std::vector<Candle>{} : it->second;
        }
        sendToClient(client, buildHistoryMessage(symbol));
        std::string vpSnapshot;
        { std::lock_guard<std::mutex> lock(g_volumeProfileMutex); auto& profile = volumeProfileForSymbol(symbol); profile.recomputeIfDirty(); vpSnapshot = profile.buildFullSnapshot(); }
        broadcast(withSymbol(std::move(vpSnapshot), symbol));
        selectDepthSymbol(symbol);
        const std::string depthSnapshot = latestDepthSnapshot(symbol);
        if (!depthSnapshot.empty()) sendToClient(client, depthSnapshot);
        if (!cached) {
            bool startJob = false;
            { std::lock_guard<std::mutex> lock(g_historyJobsMutex); startJob = g_historyJobs.insert(symbol).second; }
            if (startJob) std::thread([symbol]() {
                // Startup already fetches the default symbol's history. Wait
                // for it and reuse its result; do not immediately repeat a
                // broker request that just failed (commonly due to rate limits).
                if (symbol == DEFAULT_SYMBOL) {
                    while (!initialHistoryLoadComplete.load() && g_state.running.load()) Sleep(50);
                    bool cachedNow = false;
                    { std::lock_guard<std::mutex> lock(g_state.marketMutex); auto it = g_state.candlesBySymbol.find(symbol); cachedNow = it != g_state.candlesBySymbol.end() && !it->second.empty(); }
                    if (cachedNow) {
                        std::lock_guard<std::mutex> lock(g_historyJobsMutex); g_historyJobs.erase(symbol);
                        return;
                    }
                    std::fprintf(stderr, "[HISTORY] Skipping duplicate startup request for %s; initial history request already failed.\n", symbol.c_str());
                    std::lock_guard<std::mutex> lock(g_historyJobsMutex); g_historyJobs.erase(symbol);
                    return;
                }
                std::string history; DWORD status = 0;
                if (httpGetHistory(symbol, history, status) && parseHistory(symbol, history, status))
                    broadcast(buildHistoryMessage(symbol));
                std::lock_guard<std::mutex> lock(g_historyJobsMutex); g_historyJobs.erase(symbol);
            }).detach();
        }
    } else if (type == "vp_fixed_range") {
        size_t p1 = 0, p2 = 0; double s = 0, e = 0;
        if (!getDouble(d, l, "start", p1, s)) return;
        if (!getDouble(d, l, "end", p2, e)) return;
        std::string active; { std::lock_guard<std::mutex> lock(g_state.marketMutex); active = g_state.activeSymbol; }
        sendToClient(client, withSymbol(VolumeProfileEngine::computeFixedRange((int)s, (int)e), active));
    } else if (type == "vp_request") {
        std::string active; { std::lock_guard<std::mutex> lock(g_state.marketMutex); active = g_state.activeSymbol; }
        { std::lock_guard<std::mutex> lock(g_volumeProfileMutex); sendToClient(client, withSymbol(volumeProfileForSymbol(active).buildFullSnapshot(), active)); }
    } else if (type == "depth_request") {
        std::string active;
        { std::lock_guard<std::mutex> lock(g_state.marketMutex); active = g_state.activeSymbol; }
        const std::string snapshot = latestDepthSnapshot(active);
        if (!snapshot.empty()) sendToClient(client, snapshot);
    } else if (type == "options_request") {
        // Client explicitly asks for a fresh GEX snapshot for its selected symbol.
        // Runs in its own thread so the WS reader is not blocked.
        size_t p = 0;
        std::string symbol;
        if (getString(d, l, "symbol", p, symbol)) {
            if (symbol.find(':') == std::string::npos) symbol = "NSE:" + symbol;
            std::thread([symbol]() { fetchAndBroadcastOptionsGex(symbol); }).detach();
        } else {
            std::thread([]() { fetchAndBroadcastOptionsGex(); }).detach();
        }
    }
}

static void handleBrowser(SOCKET client)
{
    char buffer[8192];
    const int n = recv(client, buffer, sizeof(buffer) - 1, 0);
    if (n <= 0) { closesocket(client); return; }
    buffer[n] = 0;
    const std::string request(buffer, (size_t)n);

    if (headerContains(request, "Upgrade: websocket")) {
        const std::string keyName = "Sec-WebSocket-Key:";
        size_t p = request.find(keyName);
        if (p == std::string::npos) { closesocket(client); return; }
        p += keyName.size();
        while (p < request.size() && (request[p] == ' ' || request[p] == '\t')) ++p;
        size_t end = request.find("\r\n", p);
        if (end == std::string::npos) { closesocket(client); return; }
        const std::string key = request.substr(p, end - p);
        const std::string accept = sha1Base64(key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11");
        const std::string resp = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: " + accept + "\r\n\r\n";
        if (!sendAll(client, resp.data(), resp.size())) { closesocket(client); return; }
        {
            std::lock_guard<std::mutex> lock(g_state.clientsMutex);
            if ((int)g_state.clients.size() >= MAX_CLIENTS) { closesocket(client); return; }
            g_state.clients.push_back(client);
        }
        std::string active; { std::lock_guard<std::mutex> lock(g_state.marketMutex); active = g_state.activeSymbol; }
        sendToClient(client, buildHistoryMessage(active));
        { std::lock_guard<std::mutex> lock(g_volumeProfileMutex); auto& profile = volumeProfileForSymbol(active); profile.recomputeIfDirty(); sendToClient(client, withSymbol(profile.buildFullSnapshot(), active)); }
        const std::string snapshot = latestDepthSnapshot(active);
        if (!snapshot.empty()) sendToClient(client, snapshot);
        char recvBuf[4096];
        std::string pendingFrames;
        std::string fragmentedText;
        bool assemblingText = false;
        bool keepConnection = true;
        while (g_state.running.load()) {
            const int r = recv(client, recvBuf, sizeof(recvBuf), 0);
            if (r <= 0) break;
            pendingFrames.append(recvBuf, static_cast<size_t>(r));
            size_t consumed = 0;
            while (consumed < pendingFrames.size()) {
                WsFrame frame;
                const WsFrameStatus status = decodeWsFrame(
                    pendingFrames.data() + consumed, pendingFrames.size() - consumed, frame);
                if (status == WsFrameStatus::Incomplete) break;
                if (status == WsFrameStatus::Invalid) {
                    keepConnection = false;
                    break;
                }
                consumed += frame.consumed;
                if (frame.opcode == 0x8) {
                    keepConnection = false;
                    break;
                }
                if (frame.opcode == 0x9) {
                    if (!sendWsControlFrame(client, 0xA, frame.payload)) keepConnection = false;
                    if (!keepConnection) break;
                    continue;
                }
                if (frame.opcode == 0x1) {
                    if (assemblingText) {
                        keepConnection = false;
                        break;
                    }
                    if (frame.final) handleWsMessage(client, frame.payload);
                    else {
                        fragmentedText = std::move(frame.payload);
                        assemblingText = true;
                    }
                } else if (frame.opcode == 0x0 && assemblingText) {
                    fragmentedText += frame.payload;
                    if (frame.final) {
                        handleWsMessage(client, fragmentedText);
                        fragmentedText.clear();
                        assemblingText = false;
                    }
                }
            }
            if (consumed) pendingFrames.erase(0, consumed);
            if (!keepConnection || pendingFrames.size() > 64ULL * 1024ULL * 1024ULL) break;
        }
        removeClient(client);
        closesocket(client);
        return;
    }

    // HTTP routing
    std::string path = "/";
    size_t ps = request.find(' ');
    if (ps != std::string::npos) { size_t pe = request.find(' ', ps + 1); if (pe != std::string::npos) path = request.substr(ps + 1, pe - ps - 1); }
    const size_t queryStart = path.find('?');
    if (queryStart != std::string::npos) path.resize(queryStart);

    if (path == "/symbols.csv") {
        std::error_code catalogError;
        if (g_symbolCsvPath.empty() || !std::filesystem::exists(g_symbolCsvPath, catalogError) || std::filesystem::file_size(g_symbolCsvPath, catalogError) == 0)
            prepareSymbolCatalog();
        if (g_symbolCsvPath.empty() || !std::filesystem::exists(g_symbolCsvPath, catalogError)) {
            const std::string unavailable = "HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            sendAll(client, unavailable.data(), unavailable.size());
            closesocket(client);
            return;
        }
        std::ifstream input(g_symbolCsvPath, std::ios::binary);
        std::string body((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
        if (body.empty()) {
            const std::string unavailable = "HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            sendAll(client, unavailable.data(), unavailable.size());
            closesocket(client);
            return;
        }
        const std::string resp = "HTTP/1.1 200 OK\r\nContent-Type: text/csv; charset=utf-8\r\nCache-Control: no-store\r\nContent-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
        sendAll(client, resp.data(), resp.size());
    }
    else if (path == "/api/connect" && request.rfind("POST ", 0) == 0) {
        const size_t bodyStart = request.find("\r\n\r\n");
        const std::string payload = bodyStart == std::string::npos ? "" : request.substr(bodyStart + 4);
        size_t pos = 0;
        std::string broker;
        bool valid = getString(payload.c_str(), payload.size(), "broker", pos, broker)
            && (broker == "FYERS" || broker == "COINBASE" || broker == "ANGELONE");
        std::string appId, accessToken;
        if (valid && broker == "FYERS") {
            size_t appPos = 0, tokenPos = 0;
            valid = getString(payload.c_str(), payload.size(), "appId", appPos, appId)
                && getString(payload.c_str(), payload.size(), "accessToken", tokenPos, accessToken)
                && !appId.empty() && !accessToken.empty() && appId.size() <= 256 && accessToken.size() <= 4096;
            if (valid) setFyersCredentials(std::move(appId), std::move(accessToken));
        }
        std::string apiKey, clientId, feedToken;
        if (valid && broker == "ANGELONE") {
            size_t apiPos = 0, clientPos = 0, tokenPos = 0, feedPos = 0;
            valid = getString(payload.c_str(), payload.size(), "apiKey", apiPos, apiKey)
                && getString(payload.c_str(), payload.size(), "clientId", clientPos, clientId)
                && getString(payload.c_str(), payload.size(), "accessToken", tokenPos, accessToken)
                && getString(payload.c_str(), payload.size(), "feedToken", feedPos, feedToken)
                && !apiKey.empty() && !clientId.empty() && !accessToken.empty() && !feedToken.empty()
                && apiKey.size() <= 256 && clientId.size() <= 256
                && accessToken.size() <= 4096 && feedToken.size() <= 4096;
            if (valid) setAngelOneCredentials(std::move(apiKey), std::move(clientId), std::move(accessToken), std::move(feedToken));
        }
        if (valid) {
            ACTIVE_BROKER = broker;
            DEFAULT_SYMBOL = broker == "COINBASE" ? "BTC-USD" : "NSE:RELIANCE-EQ";
            { std::lock_guard<std::mutex> lock(g_state.marketMutex); g_state.activeSymbol = DEFAULT_SYMBOL; }
        }
        const std::string body = valid
            ? "{\"ok\":true,\"broker\":\"" + broker + "\",\"defaultSymbol\":\"" + DEFAULT_SYMBOL + "\"}"
            : "{\"ok\":false,\"error\":\"Choose a supported broker and provide the required credentials.\"}";
        const std::string response = std::string("HTTP/1.1 ") + (valid ? "200 OK" : "400 Bad Request")
            + "\r\nContent-Type: application/json\r\nCache-Control: no-store\r\nContent-Length: "
            + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
        sendAll(client, response.data(), response.size());
        if (valid) brokerConnectionRequested.store(true);
    }
    else if (path == "/favicon.png") { serveStaticFile(client, "favicon.png", "image/png"); }
    else if (path == "/favicon2.png") { serveStaticFile(client, "favicon2.png", "image/png"); }
    else if (path == "/images/fyers_icon.jpg") { serveStaticFile(client, "images/fyers_icon.jpg", "image/jpeg"); }
    else if (path == "/images/coinbase_icon.png") { serveStaticFile(client, "images/coinbase_icon.png", "image/png"); }
    else if (path == "/images/angelone.png") { serveStaticFile(client, "images/angelone.png", "image/png"); }
    else if (path == "/app.js") { serveStaticFile(client, "app.js", "application/javascript; charset=utf-8"); }
    else if (path == "/indicators.js" || path == "/indicator.js") { serveStaticFile(client, "indicator.js", "application/javascript; charset=utf-8"); }
    else if (path.size() > 3 && path.compare(path.size() - 3, 3, ".js") == 0
            && path.find("..") == std::string::npos
            && path.find('/', 1) == std::string::npos
            && path.find('\\') == std::string::npos) {
        serveStaticFile(client, path.c_str() + 1, "application/javascript; charset=utf-8");
    }
    else {
        std::string html = readFrontendFile("frontend.html");
        std::string body = html.empty() ? "<h1>frontend.html not found</h1>" : html;
        const std::string defaultSymbolToken = "__BACKEND_DEFAULT_SYMBOL__";
        const size_t defaultSymbolPosition = body.find(defaultSymbolToken);
        if (defaultSymbolPosition != std::string::npos)
            body.replace(defaultSymbolPosition, defaultSymbolToken.size(), DEFAULT_SYMBOL);
        const std::string brokerToken = "__BACKEND_BROKER__";
        const size_t brokerPosition = body.find(brokerToken);
        if (brokerPosition != std::string::npos)
            body.replace(brokerPosition, brokerToken.size(), ACTIVE_BROKER);
        const std::string resp = "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nCache-Control: no-store\r\nContent-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
        sendAll(client, resp.data(), resp.size());
    }
    closesocket(client);
}

void browserServer()
{
    SOCKET server = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (server == INVALID_SOCKET) { std::fprintf(stderr, "Cannot create HTTP socket: %d\n", WSAGetLastError()); return; }
    BOOL yes = TRUE;
    setsockopt(server, SOL_SOCKET, SO_REUSEADDR, (const char*)&yes, sizeof(yes));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(HTTP_PORT);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(server, (sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR || listen(server, 16) == SOCKET_ERROR) {
        std::fprintf(stderr, "HTTP server bind/listen failed: %d\n", WSAGetLastError());
        closesocket(server); return;
    }
    std::printf("[HTTP] http://localhost:%d\n", HTTP_PORT);
    while (g_state.running.load()) {
        sockaddr_in ca{}; int cl = sizeof(ca);
        SOCKET c = accept(server, (sockaddr*)&ca, &cl);
        if (c == INVALID_SOCKET) { if (!g_state.running.load()) break; continue; }
        std::thread(handleBrowser, c).detach();
    }
    closesocket(server);
}
