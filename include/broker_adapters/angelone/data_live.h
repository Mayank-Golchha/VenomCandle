#pragma once

// ============================================================
// DATA_LIVE.H — AngelOne SmartStream WebSocket live-tick adapter
// ============================================================
// AngelOne's live feed runs over:
//   wss://smartapisocket.angelone.in/smart-stream
//
// Subscription JSON frame sent after connection (mode 1 = LTP):
//   { "action": 1,
//     "params": {
//       "clientcode": "<CLIENT_ID>",
//       "feedtype": <1|2|3>,
//       "token": "{ \"exchangeType\": 1, \"tokens\": [\"<SYMBOL_TOKEN>\"] }"
//     } }
//
// Incoming ticks are binary packets or JSON depending on feed mode.
// This adapter subscribes in JSON / Quote mode (mode 2) which delivers
// a human-readable JSON payload on every tick.
// ============================================================

#include <string>

namespace providers::angelone {

// Start the WebSocket live-feed loop.
// Blocks until the connection closes; call from a dedicated thread.
void runMarketData();

// Request subscription for an additional symbol while the feed is live.
// Thread-safe. Can be called before runMarketData() is entered —
// symbols are queued and replayed on connect (same pattern as Fyers).
void requestSymbolSubscription(const std::string& symbol);

// AngelOne publishes quote depth in the live feed; these satisfy the shared facade.
void selectDepthSymbol(const std::string& symbol);
std::string latestDepthSnapshot(const std::string& symbol);

} // namespace providers::angelone
