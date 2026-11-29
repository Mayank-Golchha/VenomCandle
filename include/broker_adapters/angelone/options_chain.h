#pragma once

// ============================================================
// OPTIONS_CHAIN.H — AngelOne Options Chain GEX Engine
// ============================================================
// Fetches the NSE index/stock options chain via AngelOne SmartAPI,
// computes GEX-based Call Wall and Put Wall across all expiries
// (all for index symbols, first 3 for stocks), and broadcasts the
// result to all connected WebSocket clients as a JSON "options_gex"
// message — identical message structure to the Fyers adapter so the
// frontend requires zero changes.
//
// GEX formula (same as Fyers adapter):
//   gex = gamma × OI × lot_size × spot² × 0.01
//
// Call Wall = argmax_{K > spot} Σ gex_CE(K)   (across expiries)
// Put  Wall = argmax_{K < spot} Σ gex_PE(K)
// ============================================================

#include <string>

namespace providers::angelone {

// Start the periodic options-chain polling loop in its own detached thread.
// pollIntervalSeconds == 0 → fetch once and stop.
void startOptionsChainLoop(int pollIntervalSeconds = 300);

// Fetch, compute, and broadcast a single GEX snapshot right now.
// Thread-safe; callable from the server WS handler on demand.
void fetchAndBroadcastOptionsGex();

// Fetch for an explicitly specified symbol.
void fetchAndBroadcastOptionsGex(const std::string& symbol);

} // namespace providers::angelone
