#pragma once

// ============================================================
// HISTORICAL_TICK_FETCHER.H - Historical tick downloader (REST)
// ============================================================
//
// Standalone, cross-platform (Windows / Linux / macOS) client for the
// tick-history REST API. HTTP is done with libcurl, so there is no dependency on
// any OS-specific networking library. It needs no changes to the live broker
// adapters: construct one client, point it at the API and ask for ticks per day
// or a CSV range. Requests can run in parallel and are throttled below the
// server's 30 requests/minute.
//
// Endpoints used
//   GET /healthz              - reachability probe (no token, no quota)
//   GET /me                   - quota / subscription info
//   GET /symbols              - list of valid exchange:name symbols
//   GET /ticks/{symbol}       - one day of ticks as JSON (auto-paginated)
//   GET /history/{symbol}     - raw CSV history, streamed straight to disk
//
// Usage
//   tickhistory::TickHistoryClient client;            // or pass HttpOptions
//   client.setBaseUrl("https://api.yourdomain.com");  // or "http://10.0.0.4:9000"
//   client.setBearerToken(token);                     // Firebase ID token, 1h lifetime
//
//   // Optional: refresh automatically after a 401 (called at most once per request,
//   // possibly from several worker threads, so it must be thread-safe and should
//   // return a fresh Firebase ID token, e.g. from a cache).
//   auto opts = client.snapshot();
//   opts.tokenProvider = [] { return fetchFreshFirebaseToken(); };
//   client.setOptions(opts);
//
//   std::vector<tickhistory::TicksRequest> days{
//       {"NSE:SBIN-EQ", "2026-11-04"},
//       {"NSE:RELIANCE-EQ", "2026-11-04"},
//   };
//   for (auto& batch : client.ticksParallel(days, 4)) {
//       if (!batch.result) { log(batch.result.hint); continue; }
//       auto ticks = tickhistory::TickHistoryClient::toEngineTicks(batch.records);
//   }
//
//   tickhistory::HistoryRequest range;
//   range.symbol = "NSE:SBIN-EQ";
//   range.fromDate = "2026-10-01";
//   range.toDate = "2026-10-31";
//   range.outputFile = "data/SBIN_2026-10.csv";
//   client.history(range);
//
// Build
//   Link against libcurl (needs libcurl >= 7.32), e.g.
//     g++ -std=c++17 -O2 historical_tick_fetcher.cpp test_historical_fetch.cpp \
//         -lcurl -pthread -o test_fetch
//   or with CMake:  find_package(CURL REQUIRED)  +  target_link_libraries(x CURL::libcurl)
//   Windows: install libcurl via vcpkg (vcpkg install curl) and link CURL::libcurl.
//
// Notes
//  - Times are IST. CSV / JSON times become epoch milliseconds in Tick::time.
//  - 401/402/403/404/422/429 map to FetchStatus values with a hint string.
//  - On 429 the client waits only when retries are enabled; by default it
//    returns RateLimited and lets the caller decide, so no retry loops.
//    A "daily limit" 429 is never retried, because it resets at midnight IST.
//  - Every request except /healthz counts against the daily quota.
//  - /ticks pages are chained with a numeric byte-offset cursor (next_cursor).
//  - libcurl handles https:// and http://host:port, gzip/deflate decoding and
//    proxy settings from the standard environment variables (https_proxy, ...).
//
// This file is standalone: it only reads config.h for the Tick struct.

#include "config.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace tickhistory {

// ============================================================
// STATUS
// ============================================================

// New values are appended at the end so existing numeric values never change.
enum class FetchStatus {
    Ok = 0,
    NotConfigured,      // base URL or bearer token missing
    InvalidParameter,   // rejected locally (same cases the server 422s)
    NetworkError,       // DNS / connect / TLS / socket failure
    Timeout,
    Unauthorized,       // 401 - token missing, invalid or expired
    SubscriptionExpired,// 402
    NotFound,           // 404 - unknown symbol
    RateLimited,        // 429 - daily or per-minute limit
    ServerError,        // 5xx
    HttpError,          // any other non-2xx
    ParseError,         // response body was not usable
    FileError,          // CSV could not be written / read
    Cancelled,          // cancelFlag was raised
    Forbidden           // 403 - account disabled, email not verified, anonymous login
};

const char* statusName(FetchStatus status);

// Human readable, actionable next step (safe to show in the UI).
const char* statusHint(FetchStatus status);

struct FetchResult {
    FetchStatus status = FetchStatus::Ok;
    int httpStatus = 0;
    std::string message;
    std::string hint;
    uint32_t requestsUsed = 0;  // calls that actually counted against the quota
    int retryAfterSeconds = 0;  // from the Retry-After header, when present

    bool ok() const noexcept { return status == FetchStatus::Ok; }
    explicit operator bool() const noexcept { return ok(); }
};

// ============================================================
// BASE URL
// ============================================================

struct BaseUrl {
    std::string scheme = "https"; // "http" or "https"
    std::string host;             // "api.yourdomain.com" or "10.0.0.4"
    int port = 443;
    std::string pathPrefix;       // "" or "/api" (no trailing slash)

    bool secure() const noexcept { return scheme == "https"; }
};

// ============================================================
// OPTIONS
// ============================================================

struct HttpOptions {
    // Either "https://api.yourdomain.com" or "http://1.2.3.4:8080".
    // A trailing slash and an optional path prefix are accepted.
    std::string baseUrl = "https://api.yourdomain.com";

    // Firebase ID token. Sent as "Authorization: Bearer <token>".
    // Rotate it with setBearerToken() when the API answers 401, or let
    // tokenProvider (below) do it automatically.
    std::string bearerToken;

    // Optional. Called after a 401 (once per request) and when bearerToken is
    // empty; must return a fresh Firebase ID token, or "" if none is available.
    // May be called from several threads at once: keep it thread-safe.
    std::function<std::string()> tokenProvider;

    std::string userAgent = "TradingEngine/1.0 (historical tick fetcher)";

    // connectTimeoutMs: time allowed to establish the TCP/TLS connection.
    // sendTimeoutMs:    kept for API compatibility; libcurl has no separate
    //                   send timeout (a stalled upload/request is covered by
    //                   receiveTimeoutMs).
    // receiveTimeoutMs: the transfer is aborted when no data arrives for this
    //                   long (an inactivity timeout, not a total time limit, so
    //                   large CSV downloads are not cut off).
    int connectTimeoutMs = 10000;
    int sendTimeoutMs = 15000;
    int receiveTimeoutMs = 60000;

    // Server allows 30 requests per minute. The default stays a little below
    // that so network jitter cannot trigger a 429. This limit is shared by every
    // client instance in the process, so parallel workers cannot exceed it.
    int maxRequestsPerMinute = 27;

    // Retries for network failures and 5xx responses (exponential backoff).
    int networkRetries = 2;

    // Retries after a 429. Default 0: return RateLimited instead of looping,
    // exactly as the API documentation asks. When > 0 the client honours
    // Retry-After and waits before the next attempt (never for a daily limit).
    int rateLimitRetries = 0;

    // Rows per /ticks page (server range is 1..50000).
    int requestPageLimit = 50000;

    // Hard stop for pagination, in case a server keeps returning cursors.
    int maxPaginationPages = 10000;

    // Worker count used by ticksParallel()/historyParallel() when the caller
    // passes 0. Keep it low: 4 workers stay well inside 30 requests/minute.
    unsigned maxParallelRequests = 4;

    // Set to stop in-flight work (for example when the app is closing).
    // Checked before each request, while waiting for a rate-limit slot and
    // continuously during a transfer.
    std::shared_ptr<std::atomic<bool>> cancelFlag;
};

struct AccountInfo {
    std::string email;
    std::string paidUntil;
    int64_t dailyLimit = 0;
    int64_t callsUsedToday = 0;
    int64_t callsRemainingToday = 0;
    std::string rawJson;
};

// ============================================================
// DATA
// ============================================================

// One row of /ticks or one line of the /history CSV.
struct TickRecord {
    std::string symbol;
    std::string date;      // YYYY-MM-DD in IST
    std::string timeText;  // original text from the feed
    uint64_t timeMs = 0;   // epoch milliseconds (IST wall clock -> UTC epoch)
    double ltp = 0.0;
    double topBid = 0.0;
    double topAsk = 0.0;
    double askVolume = 0.0;
    double bidVolume = 0.0;
    // API trade-flow columns. Missing values remain zero.
    double aggressiveBuying = 0.0;
    double aggressiveSelling = 0.0;
    std::string tradeType; // "trade", "quote", ...
    double tradeQty = 0.0;
    // uint64_t receivedMs = 0; // recv_ts column, epoch milliseconds (UTC)

    // Convert to the engine's Tick (used by the live pipeline / VP engine).
    Tick toTick() const;
};

struct TicksRequest {
    std::string symbol;                  // "NSE:SBIN-EQ"
    std::string date;                    // "YYYY-MM-DD"
    std::string fromTime = "00:00:00";   // "HH:MM:SS"
    std::string toTime = "23:59:59";     // "HH:MM:SS"
};

struct HistoryRequest {
    std::string symbol;
    std::string fromDate;   // empty = whole history
    std::string toDate;     // empty = latest available
    std::string outputFile; // CSV destination
    bool overwrite = true;
};

struct TicksFetch {
    TicksRequest request;
    FetchResult result;
    std::vector<TickRecord> records;
    size_t pages = 0;
};

struct HistoryFetch {
    HistoryRequest request;
    FetchResult result;
    uint64_t bytesWritten = 0;
};

// One historical chart candle with price-level trade flow. Empty fields are
// represented as zero, matching the live flow payload.
struct HistoricalFootprintCandle {
    uint64_t time = 0;
    double open = 0.0;
    double high = 0.0;
    double low = 0.0;
    double close = 0.0;
    double volume = 0.0;
    double aggressiveBuying = 0.0;
    double aggressiveSelling = 0.0;
    double footprintTickSize = 0.0;
    std::map<int64_t, FlowFootprintLevel> footprint;
};

// ============================================================
// CLIENT
// ============================================================

class TickHistoryClient {
public:
    TickHistoryClient();
    explicit TickHistoryClient(HttpOptions options);

    HttpOptions snapshot() const;
    void setOptions(HttpOptions options);
    void setBaseUrl(std::string baseUrl);
    void setBearerToken(std::string token);

    // True when a usable base URL and (for quota endpoints) a token or a
    // tokenProvider is set.
    bool isConfigured(std::string* reason = nullptr) const;

    // GET /healthz - no token, no quota.
    FetchResult health();

    // GET /me
    FetchResult account(AccountInfo& out);

    // GET /symbols
    FetchResult symbols(std::vector<std::string>& out);

    // GET /ticks/{symbol} for one day, following next_cursor until null.
    // Records are appended to 'out' in arrival order. 'pageCount' is optional.
    FetchResult ticks(const TicksRequest& request,
                      std::vector<TickRecord>& out,
                      size_t* pageCount = nullptr);

    // GET /history/{symbol}, streamed to request.outputFile. The file is
    // written to a .part file first and only then moved into place.
    FetchResult history(const HistoryRequest& request,
                        uint64_t* bytesWritten = nullptr);

    // Parallel versions. Results keep the same order as the request vector.
    std::vector<TicksFetch> ticksParallel(const std::vector<TicksRequest>& requests,
                                          unsigned parallelism = 0);
    std::vector<HistoryFetch> historyParallel(const std::vector<HistoryRequest>& requests,
                                              unsigned parallelism = 0);

    // ========================================================
    // STATIC HELPERS
    // ========================================================

    static bool parseBaseUrl(const std::string& url, BaseUrl& out, std::string* error = nullptr);

    static bool validateTicksRequest(const TicksRequest& request, std::string* error = nullptr);
    static bool validateHistoryRequest(const HistoryRequest& request, std::string* error = nullptr);

    // Parse one /ticks page. fallbackSymbol/fallbackDate fill in fields the
    // server omits. nextCursor is empty when there is no next page; otherwise it
    // holds the cursor as text (the server sends a number).
    static FetchResult parseTicksJson(const std::string& json,
                                      const std::string& fallbackSymbol,
                                      const std::string& fallbackDate,
                                      std::vector<TickRecord>& out,
                                      std::string* nextCursor = nullptr);

    // Parse a CSV written by history() (or fetched by any other means).
    static FetchResult readHistoryCsv(const std::string& path,
                                      std::vector<TickRecord>& out);

    // Map records onto the engine Tick struct.
    static std::vector<Tick> toEngineTicks(const std::vector<TickRecord>& records);

    // Aggregate sorted or unsorted tick records into one-minute footprint
    // candles, merging adjacent price rows evenly when they exceed the shared
    // MAX_FOOTPRINT_LEVELS limit. All buy/sell/other volume is preserved.
    static std::vector<HistoricalFootprintCandle> toFootprintCandles(
        const std::vector<TickRecord>& records);

    // Sort by time and optionally drop exact duplicate rows.
    static void mergeAndSort(std::vector<TickRecord>& records, bool removeDuplicates = true);

    // Percent-encode everything except A-Z a-z 0-9 - . _ ~
    static std::string urlEncode(const std::string& text);

    // Build a sensible CSV file name for a symbol / date range.
    static std::string suggestCsvFileName(const HistoryRequest& request);

private:
    mutable std::mutex optionsMutex_;
    HttpOptions options_;
};

} // namespace tickhistory
