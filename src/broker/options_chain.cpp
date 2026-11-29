// ============================================================
// BROKER/OPTIONS_CHAIN.CPP — Dispatch shim (mirrors market_data.cpp)
// ============================================================
// server.cpp and main.cpp only ever include broker/options_chain.h.
// The broker-specific implementation is pulled in here and nowhere else.

#include "broker/options_chain.h"
#include "config.h"

#include "broker_adapters/fyers/options_chain.h"

void startOptionsChainPolling(int pollIntervalSeconds)
{
    if (ACTIVE_BROKER == "FYERS") providers::fyers::startOptionsChainLoop(pollIntervalSeconds);
}

void fetchAndBroadcastOptionsGex()
{
    if (ACTIVE_BROKER == "FYERS") providers::fyers::fetchAndBroadcastOptionsGex();
}

void fetchAndBroadcastOptionsGex(const std::string& symbol)
{
    if (ACTIVE_BROKER == "FYERS") providers::fyers::fetchAndBroadcastOptionsGex(symbol);
}
