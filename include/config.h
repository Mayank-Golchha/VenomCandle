#pragma once

// ============================================================
// CONFIG.H — Shared configuration, types, and global state
// ============================================================

#include <winsock2.h>
#include <windows.h>

#include <atomic>
#include <array>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>
#include <unordered_map>

// ============================================================
// CREDENTIALS & INSTRUMENT
// ============================================================


// Default broker shown by the web connector. Both adapters are built, and the
// actual broker is selected by the user when the web app opens.
// #define TRADING_BROKER_NAME "COINBASE" // "FYERS", "COINBASE", or "ANGELONE"
#define TRADING_BROKER_NAME "FYERS" // "FYERS", "COINBASE", or "ANGELONE"

inline std::string DEFAULT_SYMBOL = "NSE:RELIANCE-EQ";
inline std::string ACTIVE_BROKER = TRADING_BROKER_NAME;
// static const char* DEFAULT_SYMBOL = "NSE:NIFTY50-INDEX";
// static const char* DEFAULT_SYMBOL = "MCX:GOLDPETAL30OCT26FUT"; // issue is my backend rejecting bse/mcx

// static const char* DEFAULT_SYMBOL = "MCX:GOLDPETAL26OCTFUT";

// static const char* DEFAULT_SYMBOL = "MCX";
// static const char* DEFAULT_SYMBOL = "MCX:GOLDPETAL26OCTFUT";

static constexpr int HISTORY_DAYS = 5; // get 1min historical data for last n dats

// The browser connection screen releases market-data startup after credentials
// have been supplied for the chosen broker.
inline std::atomic<bool> brokerConnectionRequested{false};
inline std::atomic<bool> initialHistoryLoadComplete{false};

// Firebase ID token shared with the historical tick fetcher. The Electron
// main process refreshes it and streams updates to the backend over stdin.
inline std::mutex firebaseBearerTokenMutex;
inline std::string firebaseBearerToken;
inline void setFirebaseBearerToken(std::string token)
{
    std::lock_guard<std::mutex> lock(firebaseBearerTokenMutex);
    firebaseBearerToken = std::move(token);
}
inline std::string getFirebaseBearerToken()
{
    std::lock_guard<std::mutex> lock(firebaseBearerTokenMutex);
    return firebaseBearerToken;
}


// ============================================================
// TUNING CONSTANTS
// ============================================================

static constexpr int HTTP_PORT        = 8080;
static constexpr int AGGREGATION_MS   = 100;   // flow bucket width
static constexpr int MAX_CLIENTS      = 32;

// Volume Profile tick size: price * PRICE_SCALE gives the integer key.
// For 2-decimal instruments (e.g. INR) use 100.
static constexpr int64_t PRICE_SCALE  = 100;

// Value Area covers this percentage of total volume (standard = 70%)
static constexpr double VALUE_AREA_PCT = 0.70;

// Max dirty levels per VP broadcast batch (0 = send all dirty)
static constexpr int VP_BATCH_LIMIT   = 0;

// VP broadcast interval in milliseconds (0 = every flow broadcast)
static constexpr int VP_BROADCAST_MS  = 200;

// Maximum displayed footprint rows per candle. Trades in adjacent price
// levels are merged into evenly sized price bands; volume is preserved.
static constexpr int MAX_FOOTPRINT_LEVELS = 12;

// Maximum completed trades retained for the Time & Sales window.
static constexpr size_t MAX_TIME_SALES_ROWS = 2000;

// ============================================================
// DATA STRUCTURES
// ============================================================
struct Tick {
    std::string symbol;
    uint64_t time = 0;
    double   ltp  = 0.0;
    double   qty  = 0.0;
    uint64_t volumeTradedToday = 0;
    bool     hasCumulativeVolume = false;
    double   bid  = 0.0;
    double   ask  = 0.0;
};

struct TimeSalesTrade {
    uint64_t time = 0;
    double volume = 0.0; // positive = buy, negative = sell
    double price = 0.0;
    std::string symbol;
    uint64_t sequence = 0;
};

struct FlowFootprintLevel {
    double buy = 0.0;
    double sell = 0.0;
    double other = 0.0;
};

struct FlowPacket {
    uint64_t time             = 0;
    double   ltp              = 0.0;
    double aggressiveBuying  = 0.0;
    double aggressiveSelling = 0.0;
    double footprintTickSize = 0.0;
    // Keyed by PRICE_SCALE units so trade volume remains grouped by price.
    std::map<int64_t, FlowFootprintLevel> footprint;
};

struct Candle {
    int64_t time   = 0;
    double  open   = 0.0;
    double  high   = 0.0;
    double  low    = 0.0;
    double  close  = 0.0;
    double  volume = 0.0;
};

// ============================================================
// AGGRESSOR CLASSIFICATION
// ============================================================

enum class Side {
    Other,
    Buy,
    Sell
};

// ============================================================
// GLOBAL STATE
// ============================================================

struct State {
    std::mutex         clientsMutex;
    std::vector<SOCKET> clients;

    std::mutex         candleMutex;
    std::vector<Candle> candles;
    std::mutex marketMutex;
    std::string activeSymbol = DEFAULT_SYMBOL;
    std::unordered_map<std::string, std::vector<Candle>> candlesBySymbol;

    std::mutex flowMutex;

    std::atomic<bool> running{true};
};

// Single global state instance — declared in main.cpp, referenced everywhere.
extern State g_state;
