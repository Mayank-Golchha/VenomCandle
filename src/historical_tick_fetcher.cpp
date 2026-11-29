// ============================================================
// HISTORICAL_TICK_FETCHER.CPP - Historical tick downloader (REST)
// ============================================================
//
// Self-contained, cross-platform libcurl client for the tick-history API.
//
//   GET /healthz          reachability (no token, no quota)
//   GET /me               account / quota
//   GET /symbols          valid exchange:name symbols
//   GET /ticks/{symbol}   one day of JSON ticks, auto-paginated (numeric cursor)
//   GET /history/{symbol} CSV range, streamed straight to disk
//
// Design rules baked in here:
//   * Authorization: Bearer <token> on every request except /healthz.
//   * A shared token-bucket keeps the whole process under N requests/minute
//     (27 by default, 10% under the server's 30), even with parallel workers.
//   * Both https:// and http://host:port are supported.
//   * 401/402/403/404/422/429 become FetchStatus values with an actionable hint.
//   * A 401 triggers one token refresh through HttpOptions::tokenProvider.
//   * A daily-limit 429 is never retried (it resets at midnight IST).
//   * /history responses are streamed to a .part file and atomically moved
//     into place; a retry restarts the .part file so data is never duplicated.
//   * gzip/deflate responses are decompressed by libcurl.
//   * No OS-specific APIs: only libcurl and the C++17 standard library.
//
#include "historical_tick_fetcher.h"

#include <curl/curl.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace tickhistory {

// ============================================================
// STATUS TEXT
// ============================================================

const char* statusName(FetchStatus status)
{
    switch (status) {
    case FetchStatus::Ok:                 return "Ok";
    case FetchStatus::NotConfigured:      return "NotConfigured";
    case FetchStatus::InvalidParameter:   return "InvalidParameter";
    case FetchStatus::NetworkError:       return "NetworkError";
    case FetchStatus::Timeout:            return "Timeout";
    case FetchStatus::Unauthorized:       return "Unauthorized";
    case FetchStatus::SubscriptionExpired:return "SubscriptionExpired";
    case FetchStatus::NotFound:           return "NotFound";
    case FetchStatus::RateLimited:        return "RateLimited";
    case FetchStatus::ServerError:        return "ServerError";
    case FetchStatus::HttpError:          return "HttpError";
    case FetchStatus::ParseError:         return "ParseError";
    case FetchStatus::FileError:          return "FileError";
    case FetchStatus::Cancelled:          return "Cancelled";
    case FetchStatus::Forbidden:          return "Forbidden";
    }
    return "Unknown";
}

const char* statusHint(FetchStatus status)
{
    switch (status) {
    case FetchStatus::Ok:
        return "";
    case FetchStatus::NotConfigured:
        return "Set the API base URL and a fresh bearer token before fetching.";
    case FetchStatus::InvalidParameter:
        return "Use YYYY-MM-DD dates and HH:MM:SS times in IST, with from_time <= to_time.";
    case FetchStatus::NetworkError:
        return "Check the host, IP, port and network. The API may be unreachable.";
    case FetchStatus::Timeout:
        return "The request timed out. Retry later or raise the receive timeout.";
    case FetchStatus::Unauthorized:
        return "Bearer token missing, invalid or expired (1 hour lifetime). "
               "Ask for a fresh Firebase ID token and call setBearerToken(), "
               "or set HttpOptions::tokenProvider.";
    case FetchStatus::SubscriptionExpired:
        return "The subscription has expired (HTTP 402). Renew it to continue.";
    case FetchStatus::NotFound:
        return "Unknown symbol (HTTP 404). Check GET /symbols for a valid exchange:name.";
    case FetchStatus::RateLimited:
        return "Daily or per-minute limit reached (HTTP 429). Wait before retrying; "
               "do not loop requests. A daily limit resets at midnight IST.";
    case FetchStatus::ServerError:
        return "The API returned a server error. Retry later.";
    case FetchStatus::HttpError:
        return "Unexpected HTTP status. Check the API base URL and parameters.";
    case FetchStatus::ParseError:
        return "The response could not be parsed. Confirm the API returned JSON/CSV.";
    case FetchStatus::FileError:
        return "The CSV file could not be written or read. Check the path and permissions.";
    case FetchStatus::Cancelled:
        return "The operation was cancelled.";
    case FetchStatus::Forbidden:
        return "Access denied (HTTP 403): the account is disabled, the email is not "
               "verified, or anonymous sign-in was used.";
    }
    return "";
}

// ============================================================
// ANONYMOUS HELPERS
// ============================================================

namespace {

constexpr size_t  kMaxErrorBody = 64 * 1024;
constexpr size_t  kMaxPageRows  = 200000;

// ---------- string helpers ----------

std::string trimCopy(const std::string& text)
{
    size_t begin = 0;
    size_t end = text.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(text[begin]))) ++begin;
    while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1]))) --end;
    return text.substr(begin, end - begin);
}

std::string lowerCopy(const std::string& text)
{
    std::string out;
    out.reserve(text.size());
    for (char c : text)
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    return out;
}

bool isAllDigits(const std::string& text)
{
    if (text.empty()) return false;
    for (char c : text)
        if (c < '0' || c > '9') return false;
    return true;
}

bool parseDoubleText(const std::string& raw, double& out)
{
    const std::string text = trimCopy(raw);
    if (text.empty()) return false;
    char* end = nullptr;
    const double value = std::strtod(text.c_str(), &end);
    if (end == text.c_str()) return false;
    out = value;
    return true;
}

// Parses a number at p. p must be NUL- or comma-terminated (never runs past a cell).
inline double cellDouble(const char* p)
{
    char* end = nullptr;
    const double value = std::strtod(p, &end);
    return end == p ? 0.0 : value;
}

// Header values must not be able to inject extra lines.
std::string sanitizeHeaderValue(const std::string& text)
{
    std::string out;
    out.reserve(text.size());
    for (char c : text) {
        if (c == '\r' || c == '\n' || c == '\0') continue;
        out.push_back(c);
    }
    return trimCopy(out);
}

// ---------- UTF-8 paths / process id ----------

// UTF-8 text -> filesystem path (works for non-ASCII paths on every OS).
std::filesystem::path pathFromUtf8(const std::string& text)
{
#if defined(__cpp_lib_char8_t)
    return std::filesystem::path(std::u8string(text.begin(), text.end()));
#else
    return std::filesystem::u8path(text);
#endif
}

unsigned long currentProcessId()
{
#ifdef _WIN32
    return static_cast<unsigned long>(_getpid());
#else
    return static_cast<unsigned long>(getpid());
#endif
}

// ---------- base URL helpers ----------

bool allDigitsSlice(const std::string& text, size_t begin, size_t end)
{
    if (begin >= end || end > text.size()) return false;
    for (size_t i = begin; i < end; ++i)
        if (text[i] < '0' || text[i] > '9') return false;
    return true;
}

bool looksLikeIpv4(const std::string& host)
{
    int parts = 0;
    size_t begin = 0;
    while (begin <= host.size()) {
        const size_t dot = host.find('.', begin);
        const size_t end = (dot == std::string::npos) ? host.size() : dot;
        if (!allDigitsSlice(host, begin, end) || end - begin > 3) return false;
        const int value = std::atoi(host.substr(begin, end - begin).c_str());
        if (value < 0 || value > 255) return false;
        ++parts;
        if (dot == std::string::npos) break;
        begin = dot + 1;
    }
    return parts == 4;
}

// ---------- calendar helpers ----------

bool isLeapYear(int year)
{
    return (year % 4 == 0 && year % 100 != 0) || (year % 400 == 0);
}

int daysInMonth(int year, int month)
{
    static const int kDays[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    if (month < 1 || month > 12) return 0;
    if (month == 2 && isLeapYear(year)) return 29;
    return kDays[month - 1];
}

// Howard Hinnant's civil-date algorithm (days since 1970-01-01).
int64_t daysFromCivil(int year, int month, int day)
{
    int y = year;
    const unsigned m = static_cast<unsigned>(month);
    const unsigned d = static_cast<unsigned>(day);
    y -= m <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153u * (m + (m > 2 ? static_cast<unsigned>(-3) : 9u)) + 2u) / 5u
                       + d - 1u;
    const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return era * 146097LL + static_cast<int64_t>(doe) - 719468LL;
}

bool splitDateText(const std::string& text, int& year, int& month, int& day)
{
    if (text.size() != 10) return false;
    if (text[4] != '-' || text[7] != '-') return false;
    if (!allDigitsSlice(text, 0, 4) || !allDigitsSlice(text, 5, 7) || !allDigitsSlice(text, 8, 10))
        return false;
    year = std::atoi(text.substr(0, 4).c_str());
    month = std::atoi(text.substr(5, 2).c_str());
    day = std::atoi(text.substr(8, 2).c_str());
    if (year < 1970 || year > 9999) return false;
    if (month < 1 || month > 12) return false;
    return day >= 1 && day <= daysInMonth(year, month);
}

bool isValidDateText(const std::string& text)
{
    int y = 0, m = 0, d = 0;
    return splitDateText(trimCopy(text), y, m, d);
}

bool isValidTimeText(const std::string& text)
{
    const std::string t = trimCopy(text);
    if (t.size() != 8 || t[2] != ':' || t[5] != ':') return false;
    if (!allDigitsSlice(t, 0, 2) || !allDigitsSlice(t, 3, 5) || !allDigitsSlice(t, 6, 8))
        return false;
    const int hh = std::atoi(t.substr(0, 2).c_str());
    const int mm = std::atoi(t.substr(3, 2).c_str());
    const int ss = std::atoi(t.substr(6, 2).c_str());
    return hh <= 23 && mm <= 59 && ss <= 60;
}

struct ParsedTime {
    int year = 1970;
    int month = 1;
    int day = 1;
    int hour = 0;
    int minute = 0;
    int second = 0;
    int millis = 0;
    int offsetMinutes = 330; // IST unless the feed states a zone
    bool hasDate = false;
    bool hasTime = false;
    bool hasOffset = false;
};

bool parseClockText(const std::string& text, ParsedTime& out)
{
    // HH:MM[:SS[.fff]]
    if (text.size() < 5 || text[2] != ':') return false;
    if (!allDigitsSlice(text, 0, 2) || !allDigitsSlice(text, 3, 5)) return false;
    out.hour = std::atoi(text.substr(0, 2).c_str());
    out.minute = std::atoi(text.substr(3, 2).c_str());
    size_t index = 5;
    if (index < text.size() && text[index] == ':') {
        if (index + 3 > text.size()) return false;
        if (!allDigitsSlice(text, index + 1, index + 3)) return false;
        out.second = std::atoi(text.substr(index + 1, 2).c_str());
        index += 3;
    }
    if (index < text.size() && text[index] == '.') {
        ++index;
        int scale = 100;
        while (index < text.size() && text[index] >= '0' && text[index] <= '9') {
            out.millis += (text[index] - '0') * scale;
            scale /= 10;
            ++index;
        }
    }
    if (index != text.size()) return false;
    if (out.hour > 23 || out.minute > 59 || out.second > 60) return false;
    out.hasTime = true;
    return true;
}

bool parseDateTimeText(std::string text, ParsedTime& out)
{
    out = ParsedTime{};
    text = trimCopy(text);
    if (text.empty()) return false;

    for (char& c : text)
        if (c == 'T') c = ' ';

    // Trailing Z means UTC.
    if (!text.empty() && (text.back() == 'Z' || text.back() == 'z')) {
        out.hasOffset = true;
        out.offsetMinutes = 0;
        text.pop_back();
        text = trimCopy(text);
    }

    // Explicit +HH:MM / -HH:MM suffix.
    if (text.size() >= 6) {
        const size_t zonePos = text.size() - 6;
        const char sign = text[zonePos];
        if ((sign == '+' || sign == '-') && text[zonePos + 3] == ':'
            && allDigitsSlice(text, zonePos + 1, zonePos + 3)
            && allDigitsSlice(text, zonePos + 4, zonePos + 6)) {
            const int oh = std::atoi(text.substr(zonePos + 1, 2).c_str());
            const int om = std::atoi(text.substr(zonePos + 4, 2).c_str());
            int minutes = oh * 60 + om;
            if (sign == '-') minutes = -minutes;
            out.offsetMinutes = minutes;
            out.hasOffset = true;
            text = trimCopy(text.substr(0, zonePos));
        }
    }

    const size_t space = text.find(' ');
    std::string datePart;
    std::string timePart;
    if (space == std::string::npos) {
        if (text.find(':') != std::string::npos) timePart = text;
        else datePart = text;
    } else {
        datePart = trimCopy(text.substr(0, space));
        timePart = trimCopy(text.substr(space + 1));
    }

    if (!datePart.empty()) {
        std::string normalized = datePart;
        for (char& c : normalized)
            if (c == '/') c = '-';
        if (!splitDateText(normalized, out.year, out.month, out.day)) return false;
        out.hasDate = true;
    }
    if (!timePart.empty()) {
        if (!parseClockText(timePart, out)) return false;
    }
    return out.hasDate || out.hasTime;
}

uint64_t epochMsFromParsed(const ParsedTime& parsed, const std::string& fallbackDate)
{
    int year = parsed.year;
    int month = parsed.month;
    int day = parsed.day;

    if (!parsed.hasDate) {
        int fy = 0, fm = 0, fd = 0;
        if (!splitDateText(trimCopy(fallbackDate), fy, fm, fd)) return 0;
        year = fy;
        month = fm;
        day = fd;
    }

    const int64_t days = daysFromCivil(year, month, day);
    const int64_t clockMs = (static_cast<int64_t>(parsed.hour) * 3600
                           + static_cast<int64_t>(parsed.minute) * 60
                           + parsed.second) * 1000LL + parsed.millis;
    const int64_t utcMs = days * 86400000LL + clockMs
                        - static_cast<int64_t>(parsed.offsetMinutes) * 60000LL;
    return utcMs > 0 ? static_cast<uint64_t>(utcMs) : 0;
}

// Fast path, no allocation: "YYYY-MM-DD HH:MM:SS[.fff]" read as IST wall clock.
// This is the exact shape of the 'time' column, so nearly every row takes it.
bool fastParseIstTimestamp(const char* s, size_t n, uint64_t& out)
{
    if (n < 19) return false;
    if (s[4] != '-' || s[7] != '-' || (s[10] != ' ' && s[10] != 'T')
        || s[13] != ':' || s[16] != ':') return false;
    static const int kDigitPos[] = { 0, 1, 2, 3, 5, 6, 8, 9, 11, 12, 14, 15, 17, 18 };
    for (int i : kDigitPos)
        if (s[i] < '0' || s[i] > '9') return false;

    const int year  = (s[0] - '0') * 1000 + (s[1] - '0') * 100 + (s[2] - '0') * 10 + (s[3] - '0');
    const int month = (s[5] - '0') * 10 + (s[6] - '0');
    const int day   = (s[8] - '0') * 10 + (s[9] - '0');
    const int hour  = (s[11] - '0') * 10 + (s[12] - '0');
    const int min   = (s[14] - '0') * 10 + (s[15] - '0');
    const int sec   = (s[17] - '0') * 10 + (s[18] - '0');
    if (year < 1970 || month < 1 || month > 12) return false;
    if (day < 1 || day > daysInMonth(year, month)) return false;
    if (hour > 23 || min > 59 || sec > 60) return false;

    int millis = 0;
    if (n > 19) {
        if (s[19] != '.') return false; // zone suffix etc. -> slow path
        int scale = 100;
        for (size_t i = 20; i < n; ++i) {
            if (s[i] < '0' || s[i] > '9') return false;
            if (scale > 0) { millis += (s[i] - '0') * scale; scale /= 10; }
        }
    }

    const int64_t days = daysFromCivil(year, month, day);
    const int64_t clockMs = (static_cast<int64_t>(hour) * 3600 + min * 60 + sec) * 1000LL + millis;
    const int64_t utcMs = days * 86400000LL + clockMs - 330LL * 60000LL; // IST -> UTC
    out = utcMs > 0 ? static_cast<uint64_t>(utcMs) : 0;
    return true;
}

// Normalize a feed timestamp into epoch milliseconds. Accepts:
//   epoch seconds (also with decimals, e.g. 1793763909.064) / ms / us / ns,
//   "YYYY-MM-DD HH:MM:SS[.fff]", ISO with T and zone,
//   "HH:MM:SS[.fff]" (combined with the row's date), "HHMMSS".
uint64_t normalizeTimestampMs(const std::string& raw, const std::string& fallbackDate)
{
    uint64_t fast = 0;
    if (fastParseIstTimestamp(raw.data(), raw.size(), fast)) return fast;

    const std::string text = trimCopy(raw);
    if (text.empty()) return 0;

    bool numeric = true;
    size_t dots = 0;
    for (char c : text) {
        if (c == '.') {
            if (++dots > 1) { numeric = false; break; }
        } else if (c < '0' || c > '9') {
            numeric = false;
            break;
        }
    }
    if (numeric && dots == text.size()) numeric = false; // just "."

    if (numeric) {
        if (dots == 0 && text.size() <= 2) return 0;
        const double value = std::strtod(text.c_str(), nullptr);
        if (value >= 1e16) return static_cast<uint64_t>(value / 1.0e6);  // nanoseconds
        if (value >= 1e13) return static_cast<uint64_t>(value / 1.0e3);  // microseconds
        if (value >= 1e11) return static_cast<uint64_t>(value);          // milliseconds
        if (value >= 1e8)
            return static_cast<uint64_t>(std::llround(value * 1000.0));  // seconds (+ fraction)
        if (dots == 0 && (text.size() == 6 || text.size() == 5)) {
            const int hh = text.size() == 6 ? (text[0] - '0') * 10 + (text[1] - '0')
                                            : (text[0] - '0');
            const int mm = text.size() == 6 ? (text[2] - '0') * 10 + (text[3] - '0')
                                            : (text[1] - '0') * 10 + (text[2] - '0');
            const int ss = text.size() == 6 ? (text[4] - '0') * 10 + (text[5] - '0')
                                            : (text[3] - '0') * 10 + (text[4] - '0');
            ParsedTime parsed;
            parsed.hasTime = true;
            parsed.hour = hh;
            parsed.minute = mm;
            parsed.second = ss;
            return epochMsFromParsed(parsed, fallbackDate);
        }
        return 0;
    }

    ParsedTime parsed;
    if (!parseDateTimeText(text, parsed)) return 0;
    return epochMsFromParsed(parsed, fallbackDate);
}

// ---------- percent encoding ----------

} // namespace

std::string TickHistoryClient::urlEncode(const std::string& text)
{
    static const char* kHex = "0123456789ABCDEF";
    std::string out;
    out.reserve(text.size() * 3);
    for (unsigned char c : text) {
        const bool unreserved = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')
                             || (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_'
                             || c == '~';
        if (unreserved) {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    return out;
}

namespace {

// ============================================================
// RATE LIMITER (shared by every client in the process)
// ============================================================

class RateLimiter {
public:
    bool acquire(int perMinute, const std::shared_ptr<std::atomic<bool>>& cancel)
    {
        if (perMinute <= 0) perMinute = 27;
        if (perMinute > 6000) perMinute = 6000;

        const auto window = std::chrono::seconds(60);
        const auto minGap = std::chrono::milliseconds(60000 / perMinute);

        std::unique_lock<std::mutex> lock(mutex_);
        for (;;) {
            if (cancel && cancel->load()) return false;
            const auto now = std::chrono::steady_clock::now();
            while (!stamps_.empty() && now - stamps_.front() >= window) stamps_.pop_front();

            auto wake = now + std::chrono::milliseconds(50);
            bool ready = true;
            if (static_cast<int>(stamps_.size()) >= perMinute) {
                ready = false;
                wake = stamps_.front() + window;
            } else if (!stamps_.empty() && now - stamps_.back() < minGap) {
                ready = false;
                wake = stamps_.back() + minGap;
            }
            if (ready) {
                stamps_.push_back(now);
                return true;
            }
            // Wake at least every 100 ms so a raised cancel flag is noticed quickly.
            const auto cap = now + std::chrono::milliseconds(100);
            if (wake > cap) wake = cap;
            condition_.wait_until(lock, wake);
        }
    }

private:
    std::mutex mutex_;
    std::condition_variable condition_;
    std::deque<std::chrono::steady_clock::time_point> stamps_;
};

RateLimiter& globalLimiter()
{
    static RateLimiter limiter;
    return limiter;
}

bool isCancelled(const HttpOptions& options)
{
    return options.cancelFlag && options.cancelFlag->load();
}

// Sleep that wakes up early when the caller cancels.
bool sleepMs(int milliseconds, const std::shared_ptr<std::atomic<bool>>& cancel)
{
    if (milliseconds <= 0) return !(cancel && cancel->load());
    const auto deadline = std::chrono::steady_clock::now()
                        + std::chrono::milliseconds(milliseconds);
    while (std::chrono::steady_clock::now() < deadline) {
        if (cancel && cancel->load()) return false;
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now()).count();
        const auto slice = remaining < 50 ? remaining : 50;
        if (slice > 0) std::this_thread::sleep_for(std::chrono::milliseconds(slice));
    }
    return !(cancel && cancel->load());
}

// ============================================================
// JSON SCANNER
// ============================================================

struct JsonScanner {
    const char* begin = nullptr;
    const char* p = nullptr;
    const char* end = nullptr;
};

void skipWs(JsonScanner& s)
{
    while (s.p < s.end && (*s.p == ' ' || *s.p == '\t' || *s.p == '\n' || *s.p == '\r'))
        ++s.p;
}

bool readHex4(JsonScanner& s, unsigned int& out)
{
    if (s.end - s.p < 4) return false;
    unsigned int value = 0;
    for (int i = 0; i < 4; ++i) {
        const char c = s.p[i];
        int digit = 0;
        if (c >= '0' && c <= '9') digit = c - '0';
        else if (c >= 'a' && c <= 'f') digit = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') digit = c - 'A' + 10;
        else return false;
        value = (value << 4) | static_cast<unsigned int>(digit);
    }
    s.p += 4;
    out = value;
    return true;
}

void appendUtf8(std::string& out, unsigned int code)
{
    if (code <= 0x7F) {
        out.push_back(static_cast<char>(code));
    } else if (code <= 0x7FF) {
        out.push_back(static_cast<char>(0xC0 | (code >> 6)));
        out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
    } else if (code <= 0xFFFF) {
        out.push_back(static_cast<char>(0xE0 | (code >> 12)));
        out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (code >> 18)));
        out.push_back(static_cast<char>(0x80 | ((code >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
    }
}

bool parseJsonString(JsonScanner& s, std::string& out)
{
    out.clear();
    skipWs(s);
    if (s.p >= s.end || *s.p != '"') return false;
    ++s.p;
    while (s.p < s.end) {
        const unsigned char c = static_cast<unsigned char>(*s.p++);
        if (c == '"') return true;
        if (c != '\\') {
            out.push_back(static_cast<char>(c));
            continue;
        }
        if (s.p >= s.end) return false;
        const char escape = *s.p++;
        switch (escape) {
        case '"': out.push_back('"'); break;
        case '\\': out.push_back('\\'); break;
        case '/': out.push_back('/'); break;
        case 'b': out.push_back('\b'); break;
        case 'f': out.push_back('\f'); break;
        case 'n': out.push_back('\n'); break;
        case 'r': out.push_back('\r'); break;
        case 't': out.push_back('\t'); break;
        case 'u': {
            unsigned int code = 0;
            if (!readHex4(s, code)) return false;
            if (code >= 0xD800 && code <= 0xDBFF) {
                if (s.end - s.p >= 6 && s.p[0] == '\\' && s.p[1] == 'u') {
                    JsonScanner probe = s;
                    probe.p += 2;
                    unsigned int low = 0;
                    if (readHex4(probe, low) && low >= 0xDC00 && low <= 0xDFFF) {
                        s = probe;
                        code = 0x10000u + ((code - 0xD800u) << 10) + (low - 0xDC00u);
                    } else {
                        code = 0xFFFD;
                    }
                } else {
                    code = 0xFFFD;
                }
            }
            appendUtf8(out, code);
            break;
        }
        default:
            out.push_back(escape);
            break;
        }
    }
    return false;
}

bool parseJsonScalar(JsonScanner& s, std::string& text, bool& quoted)
{
    skipWs(s);
    if (s.p >= s.end) return false;
    if (*s.p == '"') {
        quoted = true;
        return parseJsonString(s, text);
    }
    quoted = false;
    const char* start = s.p;
    while (s.p < s.end && *s.p != ',' && *s.p != ']' && *s.p != '}'
           && !std::isspace(static_cast<unsigned char>(*s.p))) {
        ++s.p;
    }
    if (s.p == start) return false;
    text.assign(start, static_cast<size_t>(s.p - start));
    return true;
}

bool findKeyOffset(const std::string& json, const char* key, size_t& offset)
{
    JsonScanner s{json.data(), json.data(), json.data() + json.size()};
    while (s.p < s.end) {
        if (*s.p != '"') {
            ++s.p;
            continue;
        }
        std::string name;
        JsonScanner probe = s;
        if (!parseJsonString(probe, name)) return false;
        s = probe;
        if (name != key) continue;
        skipWs(s);
        if (s.p < s.end && *s.p == ':') {
            ++s.p;
            offset = static_cast<size_t>(s.p - json.data());
            return true;
        }
    }
    return false;
}

bool jsonStringField(const std::string& json, const char* key, std::string& out)
{
    size_t offset = 0;
    if (!findKeyOffset(json, key, offset)) return false;
    JsonScanner s{json.data() + offset, json.data() + offset, json.data() + json.size()};
    skipWs(s);
    if (s.p >= s.end || *s.p != '"') return false;
    std::string value;
    if (!parseJsonString(s, value)) return false;
    out = std::move(value);
    return true;
}

bool jsonNumberField(const std::string& json, const char* key, double& out)
{
    size_t offset = 0;
    if (!findKeyOffset(json, key, offset)) return false;
    JsonScanner s{json.data() + offset, json.data() + offset, json.data() + json.size()};
    std::string text;
    bool quoted = false;
    if (!parseJsonScalar(s, text, quoted)) return false;
    return parseDoubleText(text, out);
}

// next_cursor is the LAST key of a /ticks page, so search from the end (fast on
// multi-MB bodies). The server sends a NUMBER (byte offset) or null; a quoted
// string is accepted too. Returns "" when there is no next page.
std::string parseNextCursor(const std::string& json)
{
    static const char kKey[] = "\"next_cursor\"";
    const size_t pos = json.rfind(kKey);
    if (pos == std::string::npos) return std::string();

    JsonScanner s{json.data(), json.data() + pos + (sizeof(kKey) - 1),
                  json.data() + json.size()};
    skipWs(s);
    if (s.p >= s.end || *s.p != ':') return std::string();
    ++s.p;

    std::string text;
    bool quoted = false;
    if (!parseJsonScalar(s, text, quoted)) return std::string();
    if (!quoted && text == "null") return std::string();
    return text;
}

// ============================================================
// COLUMN MAPPING
// ============================================================

enum ColumnField {
    ColTime = 0,
    ColLtp,
    ColTopBid,
    ColTopAsk,
    ColAskVolume,
    ColBidVolume,
    ColType,
    ColTradeQty,
    ColRecvTs,
    ColAggressiveBuying,
    ColAggressiveSelling,
    ColUnknown = -1
};

int columnFieldForName(const std::string& raw)
{
    const std::string name = lowerCopy(trimCopy(raw));
    if (name == "time" || name == "timestamp" || name == "ts" || name == "tick_time")
        return ColTime;
    if (name == "ltp" || name == "last" || name == "last_price" || name == "price")
        return ColLtp;
    if (name == "top_bid" || name == "bid" || name == "best_bid" || name == "bid_price")
        return ColTopBid;
    if (name == "top_ask" || name == "ask" || name == "best_ask" || name == "ask_price")
        return ColTopAsk;
    if (name == "ask_vol" || name == "ask_qty" || name == "ask_volume")
        return ColAskVolume;
    if (name == "bid_vol" || name == "bid_qty" || name == "bid_volume")
        return ColBidVolume;
    if (name == "type" || name == "tick_type" || name == "side")
        return ColType;
    if (name == "trade_qty" || name == "qty" || name == "quantity" || name == "volume"
        || name == "last_qty")
        return ColTradeQty;
    if (name == "aggressive_buying" || name == "aggressive_buy" || name == "buy_volume"
        || name == "buy_qty")
        return ColAggressiveBuying;
    if (name == "aggressive_selling" || name == "aggressive_sell" || name == "sell_volume"
        || name == "sell_qty")
        return ColAggressiveSelling;
    if (name == "recv_ts" || name == "recv_time" || name == "received_ts"
        || name == "receive_time")
        return ColRecvTs;
    return ColUnknown;
}

// p: start of the cell, n: its length. Numbers are parsed in place with strtod,
// which stops at the next ',' or the terminating NUL, so no substring is copied.
void assignCellRaw(TickRecord& record, int field, const char* p, size_t n)
{
    switch (field) {
    case ColTime:
        record.timeText.assign(p, n);
        record.timeMs = normalizeTimestampMs(record.timeText, record.date);
        break;
    case ColLtp:        record.ltp = cellDouble(p); break;
    case ColTopBid:     record.topBid = cellDouble(p); break;
    case ColTopAsk:     record.topAsk = cellDouble(p); break;
    case ColAskVolume:  record.askVolume = cellDouble(p); break;
    case ColBidVolume:  record.bidVolume = cellDouble(p); break;
    case ColType:       record.tradeType.assign(p, n); break;
    case ColTradeQty:   record.tradeQty = cellDouble(p); break;
    case ColAggressiveBuying: record.aggressiveBuying = cellDouble(p); break;
    case ColAggressiveSelling: record.aggressiveSelling = cellDouble(p); break;
    case ColRecvTs: {
        const std::string text(p, n);
        // record.receivedMs = normalizeTimestampMs(text, record.date);
        break;
    }
    default: break;
    }
}

void assignCell(TickRecord& record, int field, const std::string& text)
{
    assignCellRaw(record, field, text.c_str(), text.size());
}

// ============================================================
// CSV HELPERS
// ============================================================

std::vector<std::string> splitCsvLine(const std::string& line)
{
    std::vector<std::string> fields;
    std::string current;
    bool quoted = false;
    for (size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];
        if (quoted) {
            if (c == '"') {
                if (i + 1 < line.size() && line[i + 1] == '"') {
                    current.push_back('"');
                    ++i;
                } else {
                    quoted = false;
                }
            } else {
                current.push_back(c);
            }
            continue;
        }
        if (c == '"') {
            quoted = true;
        } else if (c == ',') {
            fields.push_back(current);
            current.clear();
        } else if (c != '\r') {
            current.push_back(c);
        }
    }
    fields.push_back(current);
    return fields;
}

// Quote-free line: split on ',' in place and parse each cell straight from the line.
void parseCsvRowFast(const std::string& line, const std::vector<int>& fields,
                     TickRecord& record)
{
    const char* p = line.c_str();
    const char* end = p + line.size();
    size_t column = 0;
    for (;;) {
        const char* comma = static_cast<const char*>(
            std::memchr(p, ',', static_cast<size_t>(end - p)));
        const char* cellEnd = comma ? comma : end;
        if (column < fields.size())
            assignCellRaw(record, fields[column], p, static_cast<size_t>(cellEnd - p));
        ++column;
        if (!comma) break;
        p = comma + 1;
    }
}

// ============================================================
// LIBCURL TRANSPORT
// ============================================================

struct RawResponse {
    long status = 0;
    std::string body;
    int retryAfter = 0;
    bool fileWriteFailed = false;
};

struct HttpAttempt {
    bool transportOk = false;
    bool timedOut = false;
    bool fileFailed = false;
    bool cancelled = false;
    long error = 0;          // CURLcode
    std::string stage;
    std::string detail;      // libcurl's human readable error text
    RawResponse response;
};

using BodySink = std::function<bool(const char*, size_t)>;

// curl_global_init() exactly once per process (thread-safe static init).
bool curlReady()
{
    static const bool ok = (curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK);
    return ok;
}

// One easy handle per thread, reused (curl_easy_reset) so keep-alive connections
// and TLS sessions survive between requests of the same worker.
struct ThreadEasy {
    CURL* handle = nullptr;
    ~ThreadEasy() { if (handle) curl_easy_cleanup(handle); }
};

CURL* threadEasyHandle()
{
    thread_local ThreadEasy holder;
    if (!holder.handle) holder.handle = curl_easy_init();
    else curl_easy_reset(holder.handle);
    return holder.handle;
}

struct HeaderList {
    curl_slist* list = nullptr;
    ~HeaderList() { if (list) curl_slist_free_all(list); }
    void add(const std::string& line)
    {
        curl_slist* next = curl_slist_append(list, line.c_str());
        if (next) list = next;
    }
};

// State shared with the libcurl callbacks of one transfer.
struct TransferContext {
    CURL* easy = nullptr;
    const BodySink* sink = nullptr;
    const std::shared_ptr<std::atomic<bool>>* cancel = nullptr;

    bool statusKnown = false;
    long status = 0;
    bool success = false;
    bool stream = false;

    std::string collected;
    bool fileFailed = false;
    bool cancelled = false;
    bool stoppedEarly = false; // error body cap reached on purpose
    int retryAfter = 0;
};

size_t writeCallback(char* data, size_t size, size_t count, void* userData)
{
    TransferContext* ctx = static_cast<TransferContext*>(userData);
    const size_t length = size * count;

    if (!ctx->statusKnown) {
        long code = 0;
        curl_easy_getinfo(ctx->easy, CURLINFO_RESPONSE_CODE, &code);
        ctx->status = code;
        ctx->statusKnown = true;
        ctx->success = code >= 200 && code < 300;
        ctx->stream = ctx->success && ctx->sink && static_cast<bool>(*ctx->sink);
    }

    if (ctx->stream) {
        if (!(*ctx->sink)(data, length)) {
            ctx->fileFailed = true;
            return 0; // abort the transfer
        }
    } else if (ctx->success) {
        ctx->collected.append(data, length);
    } else {
        const size_t room = kMaxErrorBody - ctx->collected.size();
        ctx->collected.append(data, length < room ? length : room);
        if (ctx->collected.size() >= kMaxErrorBody) {
            ctx->stoppedEarly = true; // enough to build an error message
            return 0;
        }
    }
    return length;
}

size_t headerCallback(char* buffer, size_t size, size_t count, void* userData)
{
    TransferContext* ctx = static_cast<TransferContext*>(userData);
    const size_t length = size * count;
    const std::string line(buffer, length);

    if (line.compare(0, 5, "HTTP/") == 0) {
        ctx->retryAfter = 0; // new response (e.g. after a redirect)
        return length;
    }
    static const char kName[] = "retry-after:";
    if (length > sizeof(kName) - 1 && lowerCopy(line.substr(0, sizeof(kName) - 1)) == kName) {
        const std::string value = trimCopy(line.substr(sizeof(kName) - 1));
        int seconds = 0;
        for (char c : value) {
            if (c < '0' || c > '9') break;
            seconds = seconds * 10 + (c - '0');
            if (seconds > 3600) { seconds = 3600; break; }
        }
        ctx->retryAfter = seconds;
    }
    return length;
}

int progressCallback(void* userData, curl_off_t, curl_off_t, curl_off_t, curl_off_t)
{
    TransferContext* ctx = static_cast<TransferContext*>(userData);
    if (ctx->cancel && *ctx->cancel && (*ctx->cancel)->load()) {
        ctx->cancelled = true;
        return 1; // abort
    }
    return 0;
}

std::string buildRequestUrl(const BaseUrl& base, const std::string& pathAndQuery)
{
    std::string url = base.scheme + "://";
    if (base.host.find(':') != std::string::npos) url += "[" + base.host + "]"; // IPv6
    else url += base.host;
    url += ":" + std::to_string(base.port);
    url += pathAndQuery;
    return url;
}

HttpAttempt performGet(const BaseUrl& base, const HttpOptions& options,
                       const std::string& pathAndQuery, const std::string& accept,
                       const BodySink& sink)
{
    HttpAttempt attempt;

    if (!curlReady()) {
        attempt.stage = "init";
        attempt.error = CURLE_FAILED_INIT;
        attempt.detail = "curl_global_init failed";
        return attempt;
    }

    CURL* easy = threadEasyHandle();
    if (!easy) {
        attempt.stage = "session";
        attempt.error = CURLE_FAILED_INIT;
        attempt.detail = "curl_easy_init failed";
        return attempt;
    }

    const std::string url = buildRequestUrl(base, pathAndQuery);
    const std::string token = sanitizeHeaderValue(options.bearerToken);
    const std::string userAgent = sanitizeHeaderValue(options.userAgent);

    HeaderList headers;
    if (!token.empty()) headers.add("Authorization: Bearer " + token);
    headers.add("Accept: " + sanitizeHeaderValue(accept));

    char errorBuffer[CURL_ERROR_SIZE];
    errorBuffer[0] = '\0';

    TransferContext ctx;
    ctx.easy = easy;
    ctx.sink = &sink;
    ctx.cancel = &options.cancelFlag;

    curl_easy_setopt(easy, CURLOPT_URL, url.c_str());
    curl_easy_setopt(easy, CURLOPT_HTTPGET, 1L);
    curl_easy_setopt(easy, CURLOPT_HTTPHEADER, headers.list);
    if (!userAgent.empty()) curl_easy_setopt(easy, CURLOPT_USERAGENT, userAgent.c_str());
    curl_easy_setopt(easy, CURLOPT_ERRORBUFFER, errorBuffer);
    curl_easy_setopt(easy, CURLOPT_NOSIGNAL, 1L);              // required for threads
    curl_easy_setopt(easy, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(easy, CURLOPT_MAXREDIRS, 10L);

    // Let libcurl send Accept-Encoding and decompress gzip/deflate transparently.
    curl_easy_setopt(easy, CURLOPT_ACCEPT_ENCODING, "");

    // TLS 1.2 or newer.
    curl_easy_setopt(easy, CURLOPT_SSLVERSION, static_cast<long>(CURL_SSLVERSION_TLSv1_2));
#ifdef CURLSSLOPT_NATIVE_CA
    // Windows: also trust the OS certificate store (libcurl >= 7.71).
    curl_easy_setopt(easy, CURLOPT_SSL_OPTIONS, static_cast<long>(CURLSSLOPT_NATIVE_CA));
#endif

    // Timeouts. connect = connection setup. The receive timeout is an inactivity
    // timeout (abort when fewer than 1 byte/s arrive for that long), like the
    // per-read receive timeout of other HTTP stacks, so long downloads survive.
    if (options.connectTimeoutMs > 0)
        curl_easy_setopt(easy, CURLOPT_CONNECTTIMEOUT_MS,
                         static_cast<long>(options.connectTimeoutMs));
    if (options.receiveTimeoutMs > 0) {
        long seconds = (static_cast<long>(options.receiveTimeoutMs) + 999L) / 1000L;
        if (seconds < 1) seconds = 1;
        curl_easy_setopt(easy, CURLOPT_LOW_SPEED_LIMIT, 1L);
        curl_easy_setopt(easy, CURLOPT_LOW_SPEED_TIME, seconds);
    }

    curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, writeCallback);
    curl_easy_setopt(easy, CURLOPT_WRITEDATA, &ctx);
    curl_easy_setopt(easy, CURLOPT_HEADERFUNCTION, headerCallback);
    curl_easy_setopt(easy, CURLOPT_HEADERDATA, &ctx);
    curl_easy_setopt(easy, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(easy, CURLOPT_XFERINFOFUNCTION, progressCallback);
    curl_easy_setopt(easy, CURLOPT_XFERINFODATA, &ctx);

    const CURLcode code = curl_easy_perform(easy);

    if (ctx.fileFailed) {
        attempt.stage = "file";
        attempt.fileFailed = true;
        attempt.response.fileWriteFailed = true;
        return attempt;
    }

    if (ctx.cancelled || isCancelled(options)) {
        attempt.stage = "cancelled";
        attempt.cancelled = true;
        return attempt;
    }

    const bool benignAbort = (code == CURLE_WRITE_ERROR && ctx.stoppedEarly);
    if (code != CURLE_OK && !benignAbort) {
        attempt.stage = "transfer";
        attempt.error = static_cast<long>(code);
        attempt.timedOut = (code == CURLE_OPERATION_TIMEDOUT);
        attempt.detail = errorBuffer[0] ? errorBuffer : curl_easy_strerror(code);
        return attempt;
    }

    long status = 0;
    if (curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &status) != CURLE_OK) {
        attempt.stage = "status";
        attempt.error = static_cast<long>(CURLE_FAILED_INIT);
        attempt.detail = "could not read the HTTP status";
        return attempt;
    }

    attempt.response.status = status;
    attempt.response.retryAfter = ctx.retryAfter;
    attempt.response.body = std::move(ctx.collected);
    attempt.transportOk = true;
    return attempt;
}

// ============================================================
// RESPONSE MAPPING
// ============================================================

FetchStatus statusFromHttp(long status)
{
    if (status >= 200 && status < 300) return FetchStatus::Ok;
    switch (status) {
    case 401: return FetchStatus::Unauthorized;
    case 402: return FetchStatus::SubscriptionExpired;
    case 403: return FetchStatus::Forbidden;
    case 404: return FetchStatus::NotFound;
    case 408: return FetchStatus::Timeout;
    case 422: return FetchStatus::InvalidParameter;
    case 429: return FetchStatus::RateLimited;
    default: break;
    }
    if (status >= 500) return FetchStatus::ServerError;
    return FetchStatus::HttpError;
}

std::string extractErrorMessage(const std::string& body, long status)
{
    const std::string prefix = "HTTP " + std::to_string(static_cast<int>(status));
    std::string detail;
    if (!jsonStringField(body, "detail", detail)
        && !jsonStringField(body, "message", detail)
        && !jsonStringField(body, "error", detail)) {
        const std::string trimmed = trimCopy(body);
        if (!trimmed.empty() && trimmed.size() <= 300) detail = trimmed;
    }
    if (detail.empty()) return prefix;
    if (detail.size() > 300) detail.resize(300);
    return prefix + ": " + detail;
}

struct FetchOutcome {
    FetchResult result;
    RawResponse response;
};

FetchResult makeError(FetchStatus status, const std::string& message)
{
    FetchResult result;
    result.status = status;
    result.message = message;
    result.hint = statusHint(status);
    return result;
}

// The daily limit resets at midnight IST: retrying inside a run can never help.
bool isDailyLimitBody(const std::string& body)
{
    return lowerCopy(body).find("daily") != std::string::npos;
}

// Asks HttpOptions::tokenProvider for a new token after a 401 (at most once per
// request). If another thread already refreshed the client's token, reuse it.
std::mutex g_refreshMutex;

bool refreshToken(TickHistoryClient* owner, HttpOptions& options)
{
    if (!owner || !options.tokenProvider) return false;
    std::lock_guard<std::mutex> lock(g_refreshMutex);

    const std::string failed = options.bearerToken;
    const HttpOptions current = owner->snapshot();
    if (!trimCopy(current.bearerToken).empty() && current.bearerToken != failed) {
        options.bearerToken = current.bearerToken;
        return true;
    }

    std::string fresh;
    try {
        fresh = trimCopy(options.tokenProvider());
    } catch (...) {
        return false;
    }
    if (fresh.empty() || fresh == failed) return false;

    owner->setBearerToken(fresh);
    options.bearerToken = fresh;
    return true;
}

// Performs one GET with throttling and bounded retries. 'requestsUsed' counts
// every request actually sent, since each one counts against quota.
// 'resetSink' (optional) is called before every retry so a streaming consumer can
// discard partial data from a failed attempt.
FetchOutcome requestGet(HttpOptions& options, TickHistoryClient* owner,
                        const BaseUrl& base, const std::string& pathAndQuery,
                        const std::string& accept, const BodySink& sink,
                        const std::function<void()>& resetSink = nullptr)
{
    FetchOutcome outcome;
    uint32_t callsUsed = 0;
    int networkFailures = 0;
    int rateFailures = 0;
    bool tokenRefreshed = false;

    auto cancelled = [&](const char* message) {
        outcome.result.status = FetchStatus::Cancelled;
        outcome.result.message = message;
        outcome.result.hint = statusHint(FetchStatus::Cancelled);
        outcome.result.requestsUsed = callsUsed;
    };

    for (;;) {
        if (isCancelled(options)) {
            cancelled("Cancelled before the request was sent.");
            return outcome;
        }

        if (!globalLimiter().acquire(options.maxRequestsPerMinute, options.cancelFlag)) {
            cancelled("Cancelled while waiting for a request slot.");
            return outcome;
        }

        if (callsUsed > 0 && resetSink) resetSink(); // retry: drop partial data

        ++callsUsed;
        HttpAttempt attempt = performGet(base, options, pathAndQuery, accept, sink);

        if (attempt.cancelled) {
            cancelled("Cancelled during the request.");
            return outcome;
        }

        if (attempt.fileFailed) {
            outcome.result.status = FetchStatus::FileError;
            outcome.result.message = "Could not write the downloaded data to disk.";
            outcome.result.hint = statusHint(FetchStatus::FileError);
            outcome.result.requestsUsed = callsUsed;
            outcome.response = std::move(attempt.response);
            return outcome;
        }

        if (!attempt.transportOk) {
            const bool canRetry = networkFailures < options.networkRetries;
            if (canRetry) {
                ++networkFailures;
                sleepMs(500 * (1 << networkFailures), options.cancelFlag);
                continue;
            }
            outcome.result.status = attempt.timedOut ? FetchStatus::Timeout
                                                     : FetchStatus::NetworkError;
            outcome.result.message = "Request failed during " + attempt.stage
                                   + " (curl error "
                                   + std::to_string(attempt.error)
                                   + (attempt.detail.empty() ? std::string()
                                                             : ": " + attempt.detail)
                                   + ").";
            outcome.result.hint = statusHint(outcome.result.status);
            outcome.result.requestsUsed = callsUsed;
            return outcome;
        }

        outcome.response = std::move(attempt.response);
        outcome.result.requestsUsed = callsUsed;
        outcome.result.httpStatus = static_cast<int>(outcome.response.status);
        outcome.result.retryAfterSeconds = outcome.response.retryAfter;

        const FetchStatus status = statusFromHttp(outcome.response.status);

        if (status == FetchStatus::Unauthorized && !tokenRefreshed) {
            tokenRefreshed = true;
            if (refreshToken(owner, options)) continue;
        }

        if (status == FetchStatus::RateLimited && rateFailures < options.rateLimitRetries
            && !isDailyLimitBody(outcome.response.body)) {
            ++rateFailures;
            int waitSeconds = outcome.response.retryAfter;
            if (waitSeconds <= 0) waitSeconds = 60;
            if (waitSeconds > 300) waitSeconds = 300;
            sleepMs(waitSeconds * 1000, options.cancelFlag);
            continue;
        }

        if (status == FetchStatus::ServerError && networkFailures < options.networkRetries) {
            ++networkFailures;
            sleepMs(500 * (1 << networkFailures), options.cancelFlag);
            continue;
        }

        outcome.result.status = status;
        if (status != FetchStatus::Ok) {
            outcome.result.message = extractErrorMessage(outcome.response.body,
                                                         outcome.response.status);
            outcome.result.hint = statusHint(status);
        }
        return outcome;
    }
}

// ============================================================
// PARSERS
// ============================================================

FetchResult parseRowsArray(const std::string& json, size_t rowsOffset,
                           const std::vector<int>& columnFields,
                           const std::string& symbol, const std::string& date,
                           std::vector<TickRecord>& out)
{
    JsonScanner s{json.data() + rowsOffset, json.data() + rowsOffset,
                  json.data() + json.size()};
    skipWs(s);
    if (s.p >= s.end || *s.p != '[')
        return makeError(FetchStatus::ParseError, "The response has no rows array.");
    ++s.p;

    out.clear();
    std::string text; // reused for every cell
    while (true) {
        skipWs(s);
        if (s.p >= s.end)
            return makeError(FetchStatus::ParseError, "Truncated rows array.");
        if (*s.p == ']') { ++s.p; break; }
        if (*s.p == ',') { ++s.p; continue; }
        if (*s.p != '[')
            return makeError(FetchStatus::ParseError, "Unexpected token inside rows.");
        ++s.p;

        TickRecord record;
        record.symbol = symbol;
        record.date = date;

        int column = 0;
        while (true) {
            skipWs(s);
            if (s.p >= s.end)
                return makeError(FetchStatus::ParseError, "Truncated row.");
            if (*s.p == ']') { ++s.p; break; }
            if (*s.p == ',') { ++s.p; continue; }

            bool quoted = false;
            if (!parseJsonScalar(s, text, quoted))
                return makeError(FetchStatus::ParseError, "Bad cell inside rows.");
            if (static_cast<size_t>(column) < columnFields.size())
                assignCell(record, columnFields[static_cast<size_t>(column)], text);
            ++column;

            skipWs(s);
            if (s.p < s.end && *s.p == ',') { ++s.p; continue; }
        }

        // if (record.timeMs == 0) record.timeMs = record.receivedMs;
        out.push_back(std::move(record));

        if (out.size() > kMaxPageRows)
            return makeError(FetchStatus::ParseError, "Page contains too many rows.");

        skipWs(s);
        if (s.p < s.end && *s.p == ',') { ++s.p; continue; }
    }
    return FetchResult{};
}

bool parseStringArrayField(const std::string& json, const char* key,
                           std::vector<std::string>& out)
{
    out.clear();
    size_t offset = 0;
    if (!findKeyOffset(json, key, offset)) return false;
    JsonScanner s{json.data() + offset, json.data() + offset, json.data() + json.size()};
    skipWs(s);
    if (s.p >= s.end || *s.p != '[') return false;
    ++s.p;
    while (true) {
        skipWs(s);
        if (s.p >= s.end) return false;
        if (*s.p == ']') { ++s.p; return true; }
        if (*s.p == ',') { ++s.p; continue; }
        if (*s.p == '"') {
            std::string value;
            if (!parseJsonString(s, value)) return false;
            out.push_back(std::move(value));
            continue;
        }
        std::string text;
        bool quoted = false;
        if (!parseJsonScalar(s, text, quoted)) return false;
    }
}

// ============================================================
// PARALLEL WORKER POOL
// ============================================================

template <typename Job>
void runParallel(size_t count, unsigned workers, Job job)
{
    if (count == 0) return;
    if (workers == 0) workers = 1;
    if (workers > count) workers = static_cast<unsigned>(count);
    if (workers <= 1) {
        for (size_t i = 0; i < count; ++i) job(i);
        return;
    }
    std::atomic<size_t> next{0};
    std::vector<std::thread> threads;
    threads.reserve(workers);
    for (unsigned w = 0; w < workers; ++w) {
        threads.emplace_back([&]() {
            for (;;) {
                const size_t index = next.fetch_add(1);
                if (index >= count) return;
                job(index);
            }
        });
    }
    for (auto& thread : threads) thread.join();
}

// Reads the first JSON array in the body. Elements may be strings or objects
// containing a symbol-like key, which covers every /symbols shape we expect.
bool parseSymbolsBody(const std::string& body, std::vector<std::string>& out)
{
    const size_t bracket = body.find('[');
    if (bracket == std::string::npos) return false;

    JsonScanner s{body.data() + bracket, body.data() + bracket, body.data() + body.size()};
    skipWs(s);
    if (s.p >= s.end || *s.p != '[') return false;
    ++s.p;

    while (true) {
        skipWs(s);
        if (s.p >= s.end) return false;
        if (*s.p == ']') return true;
        if (*s.p == ',') { ++s.p; continue; }

        if (*s.p == '"') {
            std::string value;
            if (!parseJsonString(s, value)) return false;
            out.push_back(std::move(value));
            continue;
        }

        if (*s.p == '{') {
            const size_t begin = static_cast<size_t>(s.p - body.data());
            JsonScanner walk = s;
            int depth = 0;
            bool closed = false;
            while (walk.p < walk.end) {
                if (*walk.p == '"') {
                    std::string ignored;
                    if (!parseJsonString(walk, ignored)) break;
                    continue;
                }
                if (*walk.p == '{') {
                    ++depth;
                } else if (*walk.p == '}') {
                    --depth;
                    if (depth == 0) {
                        ++walk.p;
                        closed = true;
                        break;
                    }
                }
                ++walk.p;
            }
            if (!closed) return false;

            const size_t finish = static_cast<size_t>(walk.p - body.data());
            const std::string objectText = body.substr(begin, finish - begin);
            std::string name;
            if (jsonStringField(objectText, "symbol", name)
                || jsonStringField(objectText, "ticker", name)
                || jsonStringField(objectText, "name", name)
                || jsonStringField(objectText, "id", name)) {
                out.push_back(std::move(name));
            }
            s = walk;
            continue;
        }

        std::string text;
        bool quoted = false;
        if (!parseJsonScalar(s, text, quoted)) return false;
    }
}

std::string sanitizeFileToken(const std::string& text)
{
    std::string out;
    out.reserve(text.size());
    for (char c : text) {
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')
                     || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
        out.push_back(ok ? c : '_');
    }
    return out;
}

std::atomic<unsigned> g_partCounter{0};

bool isLikelyJsonBody(const std::string& head)
{
    size_t index = 0;
    if (head.size() >= 3
        && static_cast<unsigned char>(head[0]) == 0xEF
        && static_cast<unsigned char>(head[1]) == 0xBB
        && static_cast<unsigned char>(head[2]) == 0xBF) {
        index = 3;
    }
    while (index < head.size()
           && std::isspace(static_cast<unsigned char>(head[index]))) ++index;
    return index < head.size() && head[index] == '{';
}

} // namespace

// ============================================================
// BASE URL PARSING
// ============================================================

bool TickHistoryClient::parseBaseUrl(const std::string& url, BaseUrl& out,
                                     std::string* error)
{
    out = BaseUrl{};
    const std::string text = trimCopy(url);
    if (text.empty()) {
        if (error) *error = "Base URL is empty. Use https://host or http://ip:port.";
        return false;
    }

    std::string scheme;
    std::string rest = text;
    const size_t schemeEnd = text.find("://");
    if (schemeEnd != std::string::npos) {
        scheme = lowerCopy(text.substr(0, schemeEnd));
        rest = text.substr(schemeEnd + 3);
        if (scheme != "http" && scheme != "https") {
            if (error) *error = "Unsupported scheme '" + scheme + "'. Use http or https.";
            return false;
        }
    }

    // Drop any user:password@ prefix.
    const size_t slash = rest.find('/');
    const size_t at = rest.find('@');
    if (at != std::string::npos && (slash == std::string::npos || at < slash))
        rest.erase(0, at + 1);

    std::string authority = rest;
    std::string path;
    const size_t pathStart = rest.find('/');
    if (pathStart != std::string::npos) {
        authority = rest.substr(0, pathStart);
        path = rest.substr(pathStart);
    }

    if (authority.empty()) {
        if (error) *error = "Base URL has no host.";
        return false;
    }

    std::string host;
    int port = 0;
    bool explicitPort = false;

    if (authority.front() == '[') {
        const size_t close = authority.find(']');
        if (close == std::string::npos) {
            if (error) *error = "Malformed IPv6 host in the base URL.";
            return false;
        }
        host = authority.substr(1, close - 1);
        if (close + 1 < authority.size() && authority[close + 1] == ':') {
            const std::string portText = authority.substr(close + 2);
            if (!isAllDigits(portText)) {
                if (error) *error = "Malformed port in the base URL.";
                return false;
            }
            port = std::atoi(portText.c_str());
            explicitPort = true;
        }
    } else {
        const size_t colon = authority.rfind(':');
        if (colon != std::string::npos && colon + 1 < authority.size()
            && isAllDigits(authority.substr(colon + 1))) {
            host = authority.substr(0, colon);
            port = std::atoi(authority.substr(colon + 1).c_str());
            explicitPort = true;
        } else {
            host = authority;
        }
    }

    if (host.empty()) {
        if (error) *error = "Base URL has no host.";
        return false;
    }

    if (scheme.empty()) {
        // https for host names, http for bare IPs / explicit ports.
        scheme = (explicitPort || looksLikeIpv4(host)) ? "http" : "https";
    }
    if (!explicitPort) port = (scheme == "https") ? 443 : 80;
    if (port < 1 || port > 65535) {
        if (error) *error = "Base URL port must be between 1 and 65535.";
        return false;
    }

    if (!path.empty()) {
        const size_t query = path.find_first_of("?#");
        if (query != std::string::npos) path.erase(query);
        while (!path.empty() && path.back() == '/') path.pop_back();
        if (!path.empty() && path.front() != '/') path.insert(path.begin(), '/');
    }

    out.scheme = scheme;
    out.host = host;
    out.port = port;
    out.pathPrefix = path;
    return true;
}

// ============================================================
// VALIDATION
// ============================================================

bool TickHistoryClient::validateTicksRequest(const TicksRequest& request,
                                             std::string* error)
{
    const std::string symbol = trimCopy(request.symbol);
    if (symbol.empty()) {
        if (error) *error = "Symbol is empty. Use EXCHANGE:NAME, e.g. NSE:SBIN-EQ.";
        return false;
    }
    if (symbol.find(':') == std::string::npos) {
        if (error) *error = "Symbol must look like EXCHANGE:NAME, e.g. NSE:SBIN-EQ.";
        return false;
    }
    if (!isValidDateText(request.date)) {
        if (error) *error = "date must be YYYY-MM-DD, e.g. 2026-11-04.";
        return false;
    }
    if (!request.fromTime.empty() && !isValidTimeText(request.fromTime)) {
        if (error) *error = "from_time must be HH:MM:SS.";
        return false;
    }
    if (!request.toTime.empty() && !isValidTimeText(request.toTime)) {
        if (error) *error = "to_time must be HH:MM:SS.";
        return false;
    }
    if (!request.fromTime.empty() && !request.toTime.empty()
        && request.fromTime > request.toTime) {
        if (error) *error = "from_time must not be after to_time.";
        return false;
    }
    return true;
}

bool TickHistoryClient::validateHistoryRequest(const HistoryRequest& request,
                                               std::string* error)
{
    const std::string symbol = trimCopy(request.symbol);
    if (symbol.empty()) {
        if (error) *error = "Symbol is empty. Use EXCHANGE:NAME, e.g. NSE:SBIN-EQ.";
        return false;
    }
    if (symbol.find(':') == std::string::npos) {
        if (error) *error = "Symbol must look like EXCHANGE:NAME, e.g. NSE:SBIN-EQ.";
        return false;
    }
    if (!request.fromDate.empty() && !isValidDateText(request.fromDate)) {
        if (error) *error = "from_date must be YYYY-MM-DD.";
        return false;
    }
    if (!request.toDate.empty() && !isValidDateText(request.toDate)) {
        if (error) *error = "to_date must be YYYY-MM-DD.";
        return false;
    }
    if (!request.fromDate.empty() && !request.toDate.empty()
        && request.fromDate > request.toDate) {
        if (error) *error = "from_date must not be after to_date.";
        return false;
    }
    return true;
}

// ============================================================
// CLIENT LIFECYCLE
// ============================================================

TickHistoryClient::TickHistoryClient()
{
    options_.tokenProvider = [] { return getFirebaseBearerToken(); };
}

TickHistoryClient::TickHistoryClient(HttpOptions options)
    : options_(std::move(options))
{
    if (!options_.tokenProvider)
        options_.tokenProvider = [] { return getFirebaseBearerToken(); };
}

HttpOptions TickHistoryClient::snapshot() const
{
    std::lock_guard<std::mutex> lock(optionsMutex_);
    return options_;
}

void TickHistoryClient::setOptions(HttpOptions options)
{
    std::lock_guard<std::mutex> lock(optionsMutex_);
    options_ = std::move(options);
}

void TickHistoryClient::setBaseUrl(std::string baseUrl)
{
    std::lock_guard<std::mutex> lock(optionsMutex_);
    options_.baseUrl = std::move(baseUrl);
}

void TickHistoryClient::setBearerToken(std::string token)
{
    std::lock_guard<std::mutex> lock(optionsMutex_);
    options_.bearerToken = std::move(token);
}

bool TickHistoryClient::isConfigured(std::string* reason) const
{
    const HttpOptions options = snapshot();
    BaseUrl base;
    std::string baseError;
    if (!parseBaseUrl(options.baseUrl, base, &baseError)) {
        if (reason) *reason = baseError;
        return false;
    }
    if (trimCopy(options.bearerToken).empty() && !options.tokenProvider) {
        if (reason)
            *reason = "Bearer token is empty. Set a fresh Firebase ID token "
                      "(it expires after 1 hour) or a tokenProvider.";
        return false;
    }
    return true;
}

// ============================================================
// ENDPOINTS
// ============================================================

namespace {

// Makes sure options carries a token, asking the provider once if it is empty.
// Returns false (and fills 'error') when there is none.
bool ensureToken(TickHistoryClient* owner, HttpOptions& options, FetchResult& error)
{
    if (!trimCopy(options.bearerToken).empty()) return true;
    if (options.tokenProvider && refreshToken(owner, options)) return true;
    std::string reason;
    owner->isConfigured(&reason);
    if (reason.empty())
        reason = "Bearer token is empty. Set a fresh Firebase ID token.";
    error = makeError(FetchStatus::NotConfigured, reason);
    return false;
}

} // namespace

FetchResult TickHistoryClient::health()
{
    HttpOptions options = snapshot();

    BaseUrl base;
    std::string error;
    if (!parseBaseUrl(options.baseUrl, base, &error))
        return makeError(FetchStatus::NotConfigured, error);

    const std::string path = base.pathPrefix + "/healthz";
    FetchOutcome outcome = requestGet(options, this, base, path, "application/json", nullptr);
    outcome.result.requestsUsed = 0; // /healthz does not consume quota
    if (outcome.result.ok() && trimCopy(outcome.response.body).empty())
        outcome.result.message = "Health endpoint responded 200 with an empty body.";
    return outcome.result;
}

FetchResult TickHistoryClient::account(AccountInfo& out)
{
    out = AccountInfo{};
    HttpOptions options = snapshot();

    FetchResult tokenError;
    if (!ensureToken(this, options, tokenError)) return tokenError;

    BaseUrl base;
    std::string error;
    if (!parseBaseUrl(options.baseUrl, base, &error))
        return makeError(FetchStatus::NotConfigured, error);

    const std::string path = base.pathPrefix + "/me";
    FetchOutcome outcome = requestGet(options, this, base, path, "application/json", nullptr);
    if (!outcome.result.ok()) return outcome.result;

    const std::string& body = outcome.response.body;
    out.rawJson = body;
    jsonStringField(body, "email", out.email);
    if (!jsonStringField(body, "paid_until", out.paidUntil))
        jsonStringField(body, "paidUntil", out.paidUntil);

    double number = 0.0;
    if (jsonNumberField(body, "daily_limit", number))
        out.dailyLimit = static_cast<int64_t>(number);
    if (jsonNumberField(body, "calls_used_today", number))
        out.callsUsedToday = static_cast<int64_t>(number);
    if (jsonNumberField(body, "calls_remaining_today", number))
        out.callsRemainingToday = static_cast<int64_t>(number);

    outcome.result.message = "Account loaded.";
    return outcome.result;
}

FetchResult TickHistoryClient::symbols(std::vector<std::string>& out)
{
    out.clear();
    HttpOptions options = snapshot();

    FetchResult tokenError;
    if (!ensureToken(this, options, tokenError)) return tokenError;

    BaseUrl base;
    std::string error;
    if (!parseBaseUrl(options.baseUrl, base, &error))
        return makeError(FetchStatus::NotConfigured, error);

    const std::string path = base.pathPrefix + "/symbols";
    FetchOutcome outcome = requestGet(options, this, base, path, "application/json", nullptr);
    if (!outcome.result.ok()) return outcome.result;

    const std::string& body = outcome.response.body;
    if (!parseSymbolsBody(body, out)) {
        return makeError(FetchStatus::ParseError,
                         "The symbols response is not a JSON array.");
    }

    if (out.empty()) {
        outcome.result.message = "The symbols endpoint returned no symbols.";
    } else {
        outcome.result.message = "Loaded " + std::to_string(out.size()) + " symbols.";
    }
    return outcome.result;
}

FetchResult TickHistoryClient::ticks(const TicksRequest& request,
                                     std::vector<TickRecord>& out,
                                     size_t* pageCount)
{
    out.clear();
    if (pageCount) *pageCount = 0;

    std::string error;
    if (!validateTicksRequest(request, &error))
        return makeError(FetchStatus::InvalidParameter, error);

    HttpOptions options = snapshot();
    FetchResult tokenError;
    if (!ensureToken(this, options, tokenError)) return tokenError;

    BaseUrl base;
    if (!parseBaseUrl(options.baseUrl, base, &error))
        return makeError(FetchStatus::NotConfigured, error);

    const std::string symbol = trimCopy(request.symbol);
    const int limit = options.requestPageLimit < 1 ? 1
                    : (options.requestPageLimit > 50000 ? 50000 : options.requestPageLimit);
    const int maxPages = options.maxPaginationPages < 1 ? 1 : options.maxPaginationPages;

    std::string cursor;
    uint32_t totalCalls = 0;
    size_t pages = 0;
    FetchResult finalResult;

    do {
        std::string path = base.pathPrefix + "/ticks/" + urlEncode(symbol);
        path += "?date=" + urlEncode(request.date);
        if (!request.fromTime.empty()) path += "&from_time=" + urlEncode(request.fromTime);
        if (!request.toTime.empty()) path += "&to_time=" + urlEncode(request.toTime);
        path += "&limit=" + std::to_string(limit);
        if (!cursor.empty()) path += "&cursor=" + urlEncode(cursor);

        // 'options' is reused across pages, so a refreshed token carries over.
        FetchOutcome outcome = requestGet(options, this, base, path, "application/json", nullptr);
        totalCalls += outcome.result.requestsUsed;
        if (!outcome.result.ok()) {
            outcome.result.requestsUsed = totalCalls;
            if (!out.empty()) {
                outcome.result.message += " (" + std::to_string(out.size())
                                       + " rows were already collected before this page failed)";
            }
            return outcome.result;
        }

        std::string nextCursor;
        std::vector<TickRecord> pageRecords;
        FetchResult parsed = parseTicksJson(outcome.response.body, symbol, request.date,
                                            pageRecords, &nextCursor);
        if (!parsed) {
            parsed.requestsUsed = totalCalls;
            return parsed;
        }

        out.insert(out.end(),
                   std::make_move_iterator(pageRecords.begin()),
                   std::make_move_iterator(pageRecords.end()));

        ++pages;
        if (pageCount) *pageCount = pages;

        if (nextCursor.empty()) {
            finalResult.status = FetchStatus::Ok;
            finalResult.httpStatus = outcome.result.httpStatus;
            finalResult.retryAfterSeconds = outcome.result.retryAfterSeconds;
            finalResult.message = "Loaded " + std::to_string(out.size()) + " ticks in "
                                + std::to_string(pages) + " page(s).";
        } else if (nextCursor == cursor) {
            finalResult.status = FetchStatus::ParseError;
            finalResult.message = "The cursor did not advance; stopping to avoid an endless loop.";
            finalResult.hint = statusHint(FetchStatus::ParseError);
            finalResult.requestsUsed = totalCalls;
            return finalResult;
        } else if (pages >= static_cast<size_t>(maxPages)) {
            finalResult.status = FetchStatus::HttpError;
            finalResult.message = "Stopped after " + std::to_string(maxPages)
                                + " pages; more data may be available.";
            finalResult.hint = "Raise HttpOptions::maxPaginationPages and fetch again.";
            finalResult.requestsUsed = totalCalls;
            return finalResult;
        }

        cursor = std::move(nextCursor);
    } while (!cursor.empty());

    finalResult.requestsUsed = totalCalls;
    return finalResult;
}

FetchResult TickHistoryClient::history(const HistoryRequest& request,
                                       uint64_t* bytesWritten)
{
    if (bytesWritten) *bytesWritten = 0;

    std::string error;
    if (!validateHistoryRequest(request, &error))
        return makeError(FetchStatus::InvalidParameter, error);

    HttpOptions options = snapshot();
    FetchResult tokenError;
    if (!ensureToken(this, options, tokenError)) return tokenError;

    BaseUrl base;
    if (!parseBaseUrl(options.baseUrl, base, &error))
        return makeError(FetchStatus::NotConfigured, error);

    if (trimCopy(request.outputFile).empty())
        return makeError(FetchStatus::FileError, "outputFile is empty.");

    std::error_code ec;
    const std::filesystem::path target = pathFromUtf8(request.outputFile);
    if (target.has_parent_path())
        std::filesystem::create_directories(target.parent_path(), ec);
    if (!request.overwrite && std::filesystem::exists(target, ec)) {
        return makeError(FetchStatus::FileError,
                         "Output file already exists: " + request.outputFile);
    }

    std::filesystem::path partial = target;
    partial += ".part-" + std::to_string(currentProcessId()) + "-"
             + std::to_string(g_partCounter.fetch_add(1));

    std::ofstream file(partial, std::ios::binary | std::ios::trunc);
    if (!file)
        return makeError(FetchStatus::FileError,
                         "Could not create " + request.outputFile + ".part");

    struct CsvSinkState {
        std::ofstream& stream;
        uint64_t bytes = 0;
        uint64_t lines = 0;
        bool firstChunk = true;
        bool failed = false;
        std::string head;

        void clear()
        {
            bytes = 0;
            lines = 0;
            firstChunk = true;
            failed = false;
            head.clear();
        }

        bool write(const char* data, size_t length)
        {
            if (firstChunk) {
                firstChunk = false;
                if (length >= 3
                    && static_cast<unsigned char>(data[0]) == 0xEF
                    && static_cast<unsigned char>(data[1]) == 0xBB
                    && static_cast<unsigned char>(data[2]) == 0xBF) {
                    data += 3;
                    length -= 3;
                }
            }
            if (length == 0) return true;
            if (head.size() < 64) {
                const size_t take = length < (64 - head.size()) ? length : (64 - head.size());
                head.append(data, take);
            }
            stream.write(data, static_cast<std::streamsize>(length));
            if (!stream.good()) {
                failed = true;
                return false;
            }
            bytes += length;
            lines += static_cast<uint64_t>(std::count(data, data + length, '\n'));
            return true;
        }
    };

    CsvSinkState sinkState{file, 0, 0, true, false, std::string()};

    std::string path = base.pathPrefix + "/history/" + urlEncode(trimCopy(request.symbol));
    std::string query;
    if (!request.fromDate.empty()) query += "&from_date=" + urlEncode(request.fromDate);
    if (!request.toDate.empty()) query += "&to_date=" + urlEncode(request.toDate);
    if (!query.empty()) path += "?" + query.substr(1);

    BodySink sink = [&sinkState](const char* data, size_t length) {
        return sinkState.write(data, length);
    };

    // A retry must start the file over, otherwise the CSV would hold a partial
    // download followed by the full one (duplicated rows and a second header).
    std::function<void()> resetSink = [&]() {
        file.close();
        file.clear();
        file.open(partial, std::ios::binary | std::ios::trunc);
        sinkState.clear();
    };

    FetchOutcome outcome = requestGet(options, this, base, path, "text/csv,*/*",
                                      sink, resetSink);

    file.flush();
    const bool streamGood = file.good() && !sinkState.failed;
    file.close();

    if (!outcome.result.ok()) {
        std::filesystem::remove(partial, ec);
        return outcome.result;
    }
    if (!streamGood) {
        std::filesystem::remove(partial, ec);
        return makeError(FetchStatus::FileError,
                         "Writing " + request.outputFile + " failed.");
    }
    if (isLikelyJsonBody(sinkState.head)) {
        std::filesystem::remove(partial, ec);
        return makeError(FetchStatus::ParseError,
                         "The history endpoint returned JSON instead of CSV. "
                         "Check the date range and the bearer token.");
    }

    // Move the finished .part file into place (replaces an existing file).
    std::filesystem::rename(partial, target, ec);
    if (ec) {
        std::filesystem::copy_file(partial, target,
                                   request.overwrite
                                       ? std::filesystem::copy_options::overwrite_existing
                                       : std::filesystem::copy_options::none,
                                   ec);
        if (ec) {
            std::error_code ignored;
            std::filesystem::remove(partial, ignored);
            return makeError(FetchStatus::FileError,
                             "Could not move the CSV into place: " + ec.message());
        }
        std::filesystem::remove(partial, ec);
    }

    if (bytesWritten) *bytesWritten = sinkState.bytes;
    if (sinkState.lines <= 1) {
        outcome.result.message = "Downloaded an empty CSV (header only).";
    } else {
        outcome.result.message = "Saved " + std::to_string(sinkState.lines - 1)
                               + " rows to " + request.outputFile;
    }
    return outcome.result;
}

// ============================================================
// PARALLEL
// ============================================================

std::vector<TicksFetch> TickHistoryClient::ticksParallel(
    const std::vector<TicksRequest>& requests, unsigned parallelism)
{
    std::vector<TicksFetch> results(requests.size());
    for (size_t i = 0; i < requests.size(); ++i)
        results[i].request = requests[i];

    const HttpOptions options = snapshot();
    const unsigned workers = parallelism > 0 ? parallelism
                                             : options.maxParallelRequests;

    runParallel(requests.size(), workers, [&](size_t index) {
        results[index].result = ticks(requests[index], results[index].records,
                                      &results[index].pages);
    });
    return results;
}

std::vector<HistoryFetch> TickHistoryClient::historyParallel(
    const std::vector<HistoryRequest>& requests, unsigned parallelism)
{
    std::vector<HistoryFetch> results(requests.size());
    for (size_t i = 0; i < requests.size(); ++i)
        results[i].request = requests[i];

    const HttpOptions options = snapshot();
    const unsigned workers = parallelism > 0 ? parallelism
                                             : options.maxParallelRequests;

    runParallel(requests.size(), workers, [&](size_t index) {
        HistoryRequest request = results[index].request;
        if (trimCopy(request.outputFile).empty())
            request.outputFile = suggestCsvFileName(request);
        results[index].request = request;
        results[index].result = history(request, &results[index].bytesWritten);
    });
    return results;
}

// ============================================================
// PARSING ENTRY POINTS
// ============================================================

FetchResult TickHistoryClient::parseTicksJson(const std::string& json,
                                              const std::string& fallbackSymbol,
                                              const std::string& fallbackDate,
                                              std::vector<TickRecord>& out,
                                              std::string* nextCursor)
{
    out.clear();
    if (nextCursor) nextCursor->clear();

    if (trimCopy(json).empty())
        return makeError(FetchStatus::ParseError, "The response body is empty.");

    std::string symbol = fallbackSymbol;
    std::string date = fallbackDate;
    jsonStringField(json, "symbol", symbol);
    jsonStringField(json, "date", date);

    std::vector<std::string> columns;
    const bool hasColumns = parseStringArrayField(json, "columns", columns);

    std::vector<int> columnFields;
    if (hasColumns && !columns.empty()) {
        columnFields.reserve(columns.size());
        for (const std::string& name : columns)
            columnFields.push_back(columnFieldForName(name));
    } else {
        for (int field = ColTime; field <= ColRecvTs; ++field)
            columnFields.push_back(field);
    }

    size_t rowsOffset = 0;
    if (!findKeyOffset(json, "rows", rowsOffset))
        return makeError(FetchStatus::ParseError, "The response has no 'rows' field.");

    FetchResult parsed = parseRowsArray(json, rowsOffset, columnFields, symbol, date, out);
    if (!parsed) return parsed;

    // The server sends next_cursor as a number (byte offset) or null.
    if (nextCursor) *nextCursor = parseNextCursor(json);

    parsed.message = "Parsed " + std::to_string(out.size()) + " ticks.";
    return parsed;
}

FetchResult TickHistoryClient::readHistoryCsv(const std::string& path,
                                              std::vector<TickRecord>& out)
{
    out.clear();

    std::ifstream file(pathFromUtf8(path), std::ios::binary);
    if (!file)
        return makeError(FetchStatus::FileError, "Could not open " + path);

    // Roughly 72 bytes per row; reserving avoids repeated reallocations.
    {
        std::error_code sizeEc;
        const auto bytes = std::filesystem::file_size(pathFromUtf8(path), sizeEc);
        if (!sizeEc && bytes > 0) {
            const uintmax_t estimate = bytes / 72 + 16;
            if (estimate < 200000000ULL) out.reserve(static_cast<size_t>(estimate));
        }
    }

    std::string line;
    if (!std::getline(file, line))
        return makeError(FetchStatus::FileError, "The CSV file is empty: " + path);

    if (line.size() >= 3
        && static_cast<unsigned char>(line[0]) == 0xEF
        && static_cast<unsigned char>(line[1]) == 0xBB
        && static_cast<unsigned char>(line[2]) == 0xBF) {
        line.erase(0, 3);
    }
    if (!line.empty() && line.back() == '\r') line.pop_back();

    std::vector<int> columnFields;
    const std::vector<std::string> header = splitCsvLine(line);
    bool headerIsKnown = false;
    for (const std::string& cell : header) {
        if (columnFieldForName(cell) != ColUnknown) headerIsKnown = true;
    }
    if (headerIsKnown) {
        columnFields.reserve(header.size());
        for (const std::string& cell : header)
            columnFields.push_back(columnFieldForName(cell));
    } else {
        for (int field = ColTime; field <= ColRecvTs; ++field)
            columnFields.push_back(field);
    }

    auto parseLine = [&](const std::string& text) {
        TickRecord record;
        if (text.find('"') == std::string::npos) {
            parseCsvRowFast(text, columnFields, record);
        } else {
            const std::vector<std::string> cells = splitCsvLine(text);
            for (size_t i = 0; i < cells.size() && i < columnFields.size(); ++i)
                assignCell(record, columnFields[i], cells[i]);
        }
        // if (record.timeMs == 0) record.timeMs = record.receivedMs;
        out.push_back(std::move(record));
    };

    if (!headerIsKnown) parseLine(line); // the first line was data, not a header

    while (std::getline(file, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        if (line.find_first_not_of(" \t") == std::string::npos) continue;
        parseLine(line);
    }

    FetchResult result;
    result.message = "Parsed " + std::to_string(out.size()) + " rows from " + path;
    return result;
}

// ============================================================
// CONVERSION / UTILITIES
// ============================================================

Tick TickRecord::toTick() const
{
    Tick tick;
    tick.symbol = symbol;
    tick.time = timeMs;
    tick.ltp = ltp;
    tick.qty = tradeQty;
    tick.bid = topBid;
    tick.ask = topAsk;
    return tick;
}

std::vector<Tick> TickHistoryClient::toEngineTicks(const std::vector<TickRecord>& records)
{
    std::vector<Tick> ticks;
    ticks.reserve(records.size());
    for (const TickRecord& record : records)
        ticks.push_back(record.toTick());
    return ticks;
}

std::vector<HistoricalFootprintCandle> TickHistoryClient::toFootprintCandles(
    const std::vector<TickRecord>& records)
{
    const auto byTime = [](const TickRecord& a, const TickRecord& b) {
        return a.timeMs < b.timeMs;
    };
    const bool alreadyTimeOrdered = std::is_sorted(records.begin(), records.end(), byTime);
    std::vector<const TickRecord*> ordered;
    if (!alreadyTimeOrdered) {
        ordered.reserve(records.size());
        for (const TickRecord& record : records) ordered.push_back(&record);
        std::stable_sort(ordered.begin(), ordered.end(), [](const TickRecord* a, const TickRecord* b) {
            return a->timeMs < b->timeMs;
        });
    }

    std::vector<HistoricalFootprintCandle> candles;
    auto addTick = [&](const TickRecord& tick) {
        if (tick.timeMs == 0) return;
        uint64_t timestampMs = tick.timeMs;
        if (timestampMs < 100000000000ULL) timestampMs *= 1000ULL;
        const uint64_t time = (timestampMs / 60000ULL) * 60000ULL;
        if (candles.empty() || candles.back().time != time) {
            HistoricalFootprintCandle candle{};
            candle.time = time;
            candle.footprintTickSize = 1.0 / static_cast<double>(PRICE_SCALE);
            candles.push_back(std::move(candle));
        }

        HistoricalFootprintCandle& candle = candles.back();
        if (tick.ltp > 0.0) {
            if (candle.open == 0.0) candle.open = tick.ltp;
            candle.high = std::max(candle.high, tick.ltp);
            candle.low = candle.low == 0.0 ? tick.ltp : std::min(candle.low, tick.ltp);
            candle.close = tick.ltp;
        }
        const double qty = std::max(0.0, tick.tradeQty);
        candle.volume += qty;

        double buy = std::max(0.0, tick.aggressiveBuying);
        double sell = std::max(0.0, tick.aggressiveSelling);
        // The current cloud API uses type=1 for aggressive buying and type=0
        // for aggressive selling; trade_qty is the traded volume. Quote depth
        // (ask_vol / bid_vol) is not used as traded volume.
        if (buy == 0.0 && sell == 0.0 && qty > 0.0) {
            const std::string type = trimCopy(tick.tradeType);
            if (type == "1") buy = qty;
            else if (type == "0") sell = qty;
        }
        candle.aggressiveBuying += buy;
        candle.aggressiveSelling += sell;

        if (tick.ltp > 0.0) {
            const int64_t key = static_cast<int64_t>(std::llround(tick.ltp * PRICE_SCALE));
            FlowFootprintLevel& level = candle.footprint[key];
            level.buy += buy;
            level.sell += sell;
            level.other += std::max(0.0, qty - buy - sell);
        }
    };
    if (alreadyTimeOrdered) {
        for (const TickRecord& tick : records) addTick(tick);
    } else {
        for (const TickRecord* tick : ordered) addTick(*tick);
    }

    for (HistoricalFootprintCandle& candle : candles) {
        if (candle.footprint.empty() || MAX_FOOTPRINT_LEVELS <= 0) continue;

        const int64_t low = candle.footprint.begin()->first;
        const int64_t high = candle.footprint.rbegin()->first;
        const uint64_t span = static_cast<uint64_t>(high - low) + 1;
        const uint64_t maxLevels = static_cast<uint64_t>(MAX_FOOTPRINT_LEVELS);
        // Use whole PRICE_SCALE keys per band so the reported row height
        // matches the distance between band centers. Always emit every band,
        // including empty ones, to keep historical rows on a dense grid.
        const uint64_t keysPerBand = std::max<uint64_t>(1, (span + maxLevels - 1) / maxLevels);
        const size_t count = static_cast<size_t>((span + keysPerBand - 1) / keysPerBand);
        candle.footprintTickSize = static_cast<double>(keysPerBand) / static_cast<double>(PRICE_SCALE);
        std::vector<FlowFootprintLevel> merged(count);
        for (const auto& [key, level] : candle.footprint) {
            const size_t bin = std::min(count - 1, static_cast<size_t>(
                static_cast<uint64_t>(key - low) / keysPerBand));
            merged[bin].buy += level.buy;
            merged[bin].sell += level.sell;
            merged[bin].other += level.other;
        }

        candle.footprint.clear();
        for (size_t i = 0; i < count; ++i) {
            const int64_t centerKey = low + static_cast<int64_t>(i * keysPerBand
                + (keysPerBand - 1) / 2);
            candle.footprint[centerKey] = merged[i];
        }
    }
    return candles;
}

void TickHistoryClient::mergeAndSort(std::vector<TickRecord>& records,
                                     bool removeDuplicates)
{
    auto less = [](const TickRecord& a, const TickRecord& b) {
        if (a.timeMs != b.timeMs) return a.timeMs < b.timeMs;
        // if (a.receivedMs != b.receivedMs) return a.receivedMs < b.receivedMs;
        if (a.ltp != b.ltp) return a.ltp < b.ltp;
        return a.tradeQty < b.tradeQty;
    };
    std::stable_sort(records.begin(), records.end(), less);

    if (!removeDuplicates) return;

    auto same = [](const TickRecord& a, const TickRecord& b) {
        // return a.timeMs == b.timeMs && a.receivedMs == b.receivedMs
        return a.timeMs == b.timeMs
            && a.ltp == b.ltp && a.tradeQty == b.tradeQty
            && a.topBid == b.topBid && a.topAsk == b.topAsk;
    };
    records.erase(std::unique(records.begin(), records.end(), same), records.end());
}

std::string TickHistoryClient::suggestCsvFileName(const HistoryRequest& request)
{
    std::string name = sanitizeFileToken(trimCopy(request.symbol));
    if (name.empty()) name = "ticks";
    std::string suffix;
    if (!request.fromDate.empty() && !request.toDate.empty())
        suffix = request.fromDate + "_to_" + request.toDate;
    else if (!request.fromDate.empty())
        suffix = "from_" + request.fromDate;
    else if (!request.toDate.empty())
        suffix = "to_" + request.toDate;
    else
        suffix = "history";
    return name + "_" + suffix + ".csv";
}

} // namespace tickhistory









// #include <iostream>

// int main(int argc, char* argv[])
// {
//     if (argc != 5) {
//         std::cerr << "Usage: ./tick_fetcher <base_url> <bearer_token> <symbol> <date>\n";
//         return 1;
//     }

//     tickhistory::TickHistoryClient client;
//     client.setBaseUrl(argv[1]);
//     client.setBearerToken(argv[2]);

//     tickhistory::FetchResult health = client.health();
//     if (!health) {
//         std::cerr << "API Error: " << health.message << '\n';
//         return 1;
//     }

//     tickhistory::TicksRequest request;
//     request.symbol = argv[3];
//     request.date = argv[4];
//     request.fromTime = "09:15:00";
//     request.toTime = "15:30:00";

//     std::vector<tickhistory::TickRecord> records;
//     size_t pages = 0;

//     tickhistory::FetchResult result = client.ticks(request, records, &pages);

//     if (!result) {
//         std::cerr << "Fetch failed: " << result.message << '\n';
//         std::cerr << "Hint: " << result.hint << '\n';
//         return 1;
//     }

//     std::cout << "Symbol: " << request.symbol << '\n';
//     std::cout << "Date: " << request.date << '\n';
//     std::cout << "Total ticks: " << records.size() << '\n';
//     std::cout << "Pages fetched: " << pages << "\n\n";

//     for (const auto& tick : records) {
//         std::cout << tick.timeMs << ','
//                   << tick.ltp << ','
//                   << tick.tradeQty << ','
//                   << tick.topBid << ','
//                   << tick.topAsk << '\n';
//     }

//     return 0;

// }

// // eyJhbGciOiJSUzI1NiIsImtpZCI6IjkwNGIwZjkxYmU2ZWIwODY3ZGFiYmFhYjU4N2RmYzJlMzNmMDBhMjQiLCJ0eXAiOiJKV1QifQ.eyJuYW1lIjoiTmlnaHRTa3kiLCJwaWN0dXJlIjoiaHR0cHM6Ly9saDMuZ29vZ2xldXNlcmNvbnRlbnQuY29tL2EvQUNnOG9jSklRNXFDWlZXSW0zU1lnMXFJOGZzWGZvbkZya3MwU3QyLWFsSzU0NTc2d1NwQVRWaz1zOTYtYyIsImlzcyI6Imh0dHBzOi8vc2VjdXJldG9rZW4uZ29vZ2xlLmNvbS92ZW5vbWNhbmRsZS1jMGMwNiIsImF1ZCI6InZlbm9tY2FuZGxlLWMwYzA2IiwiYXV0aF90aW1lIjoxNzkzOTgyODczLCJ1c2VyX2lkIjoiRFBib2dUTWdwYlJEVVJnRTNsb3hJckg1VzcyMiIsInN1YiI6IkRQYm9nVE1ncGJSRFVSZ0UzbG94SXJINVc3MjIiLCJpYXQiOjE3OTM5ODI4NzMsImV4cCI6MTc5Mzk4NjQ3MywiZW1haWwiOiJtYXlhbmsyMDA0NDAwMkBnbWFpbC5jb20iLCJlbWFpbF92ZXJpZmllZCI6dHJ1ZSwiZmlyZWJhc2UiOnsiaWRlbnRpdGllcyI6eyJnb29nbGUuY29tIjpbIjExMjU0NDM5NDU2NDM2NDI3NjcwNCJdLCJlbWFpbCI6WyJtYXlhbmsyMDA0NDAwMkBnbWFpbC5jb20iXX0sInNpZ25faW5fcHJvdmlkZXIiOiJnb29nbGUuY29tIn19.PRFw7O1i68O3JyRA_8hYRcRj2swjev540QzXAADK9nnlvTG8wqRSZbXZhwljou79aSCYAybShJNtxpPnguwXxgifPRRG6RNpYxL4ZMnR6q-0zEiHnvgRmtTDdEDVj64c4H5yfgGfOCaE_Hf_wCd-20gBS2haBFq2huSqADBvxQ5r9bdzCxYhC_shYTeE7eOpW1p3RD-MUsykhuPYoMWARXHUW2RqvYYU4WOIRKzdWplhWTNUyyVD3amDvkua9-m01wcdcMDEEgB5qpPrwA0IuNHTf8FPhiNOv7tI52e19NDvuvWObt-xNM9w1QubiOedhePtaX09T4busO3K1v4pqg
// // .\historical_tick_fetcher.exe "http://34.47.174.91/" "eyJhbGciOiJSUzI1NiIsImtpZCI6IjkwNGIwZjkxYmU2ZWIwODY3ZGFiYmFhYjU4N2RmYzJlMzNmMDBhMjQiLCJ0eXAiOiJKV1QifQ.eyJuYW1lIjoiTmlnaHRTa3kiLCJwaWN0dXJlIjoiaHR0cHM6Ly9saDMuZ29vZ2xldXNlcmNvbnRlbnQuY29tL2EvQUNnOG9jSklRNXFDWlZXSW0zU1lnMXFJOGZzWGZvbkZya3MwU3QyLWFsSzU0NTc2d1NwQVRWaz1zOTYtYyIsImlzcyI6Imh0dHBzOi8vc2VjdXJldG9rZW4uZ29vZ2xlLmNvbS92ZW5vbWNhbmRsZS1jMGMwNiIsImF1ZCI6InZlbm9tY2FuZGxlLWMwYzA2IiwiYXV0aF90aW1lIjoxNzkzOTgyODczLCJ1c2VyX2lkIjoiRFBib2dUTWdwYlJEVVJnRTNsb3hJckg1VzcyMiIsInN1YiI6IkRQYm9nVE1ncGJSRFVSZ0UzbG94SXJINVc3MjIiLCJpYXQiOjE3OTM5ODI4NzMsImV4cCI6MTc5Mzk4NjQ3MywiZW1haWwiOiJtYXlhbmsyMDA0NDAwMkBnbWFpbC5jb20iLCJlbWFpbF92ZXJpZmllZCI6dHJ1ZSwiZmlyZWJhc2UiOnsiaWRlbnRpdGllcyI6eyJnb29nbGUuY29tIjpbIjExMjU0NDM5NDU2NDM2NDI3NjcwNCJdLCJlbWFpbCI6WyJtYXlhbmsyMDA0NDAwMkBnbWFpbC5jb20iXX0sInNpZ25faW5fcHJvdmlkZXIiOiJnb29nbGUuY29tIn19.PRFw7O1i68O3JyRA_8hYRcRj2swjev540QzXAADK9nnlvTG8wqRSZbXZhwljou79aSCYAybShJNtxpPnguwXxgifPRRG6RNpYxL4ZMnR6q-0zEiHnvgRmtTDdEDVj64c4H5yfgGfOCaE_Hf_wCd-20gBS2haBFq2huSqADBvxQ5r9bdzCxYhC_shYTeE7eOpW1p3RD-MUsykhuPYoMWARXHUW2RqvYYU4WOIRKzdWplhWTNUyyVD3amDvkua9-m01wcdcMDEEgB5qpPrwA0IuNHTf8FPhiNOv7tI52e19NDvuvWObt-xNM9w1QubiOedhePtaX09T4busO3K1v4pqg" "NSE:RELIANCE-EQ" "2026-11-05"

