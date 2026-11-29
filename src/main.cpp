// ============================================================
// MAIN.CPP — TradingEngine Orchestrator
// ============================================================
//
// This is the entry point that wires together:
//   - Historical candle fetch  (data_historical.h)
//   - Live tick feed           (data_live.h)
//   - Tick processing + flow   (tick_processor.h)
//   - Volume Profile engine    (volume_profile.h)
//   - Browser HTTP/WS server   (server.h)

#include "config.h"
#include "broker/data_historical.h"
#include "broker/provider.h"
#include "server.h"
#include "volume_profile.h"
#include "tick_processor.h"
#include "broker/limit_order.h"
#include "broker/options_chain.h"

#include <cstdio>
#include <iostream>
#include <thread>

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "winhttp.lib")

// ============================================================
// GLOBAL STATE DEFINITION
// ============================================================

State g_state;

// ============================================================
// MAIN
// ============================================================

int main()
{
    std::printf("=== TradingEngine ===\n");
    std::printf("Aggregation: %d ms\n", AGGREGATION_MS);

    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        std::fprintf(stderr, "WSAStartup failed.\n");
        return 1;
    }

    // Receive refreshed Firebase ID tokens from Electron without exposing
    // them to the renderer or writing them to a plaintext file.
    std::thread([] {
        std::string line;
        constexpr const char* prefix = "FIREBASE_BEARER_TOKEN ";
        while (std::getline(std::cin, line)) {
            if (line.rfind(prefix, 0) == 0)
                setFirebaseBearerToken(line.substr(std::char_traits<char>::length(prefix)));
        }
    }).detach();

    // Serve the broker connection screen before starting provider requests.
    std::thread(browserServer).detach();
    startTimeSalesPublisher();
    std::printf("[READY] Open http://localhost:%d to connect a broker\n", HTTP_PORT);
    while (g_state.running.load() && !brokerConnectionRequested.load())
        Sleep(100);
    if (!g_state.running.load()) { WSACleanup(); return 0; }
    std::printf("[BROKER] %s · %s\n", ACTIVE_BROKER.c_str(), DEFAULT_SYMBOL.c_str());

    // 1. Get the session's 1-minute history before live flow starts.
    std::string historyJson;
    DWORD historyStatus = 0;
    if (httpGetHistory(DEFAULT_SYMBOL, historyJson, historyStatus)) {
        if (parseHistory(DEFAULT_SYMBOL, historyJson, historyStatus)) {
            broadcast(buildHistoryMessage(DEFAULT_SYMBOL));
        } else {
            std::fprintf(stderr, "[HISTORY] Chart will start empty and only fill in as live "
                                  "ticks arrive, until this is resolved.\n");
        }
    } else {
        std::fprintf(stderr, "[HISTORY] HTTP request itself failed (see WinHTTP error above). "
                              "Check network and provider availability.\n");
    }
    initialHistoryLoadComplete.store(true);

    // 2. Refresh the NSE symbol list for providers that use the NSE catalog.
    if (ACTIVE_BROKER == "FYERS" && !prepareSymbolCatalog())
        std::fprintf(stderr, "[SYMBOLS] NSE list unavailable; symbol search will be empty until it can be fetched.\n");

    // 2b. Start options GEX polling (NIFTY50, refreshes every 5 minutes).
    startOptionsChainPolling(300);

    std::printf("[READY] Waiting for broker market data...\n");
    std::printf("[VP] Volume Profile engine active (PRICE_SCALE=%lld, broadcast every %d ms)\n",
                (long long)PRICE_SCALE, VP_BROADCAST_MS);

    runBrokerMarketData();

    g_state.running.store(false);

    WSACleanup();
    return 0;
}
