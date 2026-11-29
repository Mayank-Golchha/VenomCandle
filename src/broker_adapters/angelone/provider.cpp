// ============================================================
// PROVIDER.CPP — AngelOne broker adapter entry point
// ============================================================
// This is the top-level wiring that connects the AngelOne adapters
// to the engine's provider interface (same role as fyers/provider.cpp).
//
// Call providers::angelone::runMarketData() from a dedicated std::thread
// (same pattern as the Fyers adapter in main.cpp / server.cpp).
// ============================================================

#include "broker_adapters/angelone/config.h"
#include "broker_adapters/angelone/data_live.h"
#include "broker_adapters/angelone/symbol_map.h"
#include "config.h"  // g_state

#include <cstdio>

namespace providers::angelone {

// runMarketData() lives in data_live.cpp — re-exported here so the
// engine's dispatch code can call providers::angelone::runMarketData()
// from a single include of this translation unit's header, just like Fyers.
// (No additional code needed — the function is already in the namespace.)

// selectDepthSymbol and latestDepthSnapshot are no-ops for AngelOne
// because AngelOne's SmartStream Quote mode (feedtype=2) delivers
// best-5 bid/ask on every tick, so there is no separate TBT-style
// depth subscription needed.  Stub implementations satisfy any call sites
// that dispatch generically.

void selectDepthSymbol(const std::string& /*symbol*/) {
    // AngelOne depth is embedded in the live tick feed — no action needed.
}

std::string latestDepthSnapshot(const std::string& /*symbol*/) {
    // No cached snapshot; the live tick stream delivers depth inline.
    return {};
}

} // namespace providers::angelone
