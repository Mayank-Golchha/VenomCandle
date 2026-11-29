#pragma once

// ============================================================
// SYMBOL_MAP.H — AngelOne instrument token lookup
// ============================================================
// AngelOne's historical and live-feed APIs require a numeric
// "symboltoken" instead of the human-readable ticker that Fyers uses.
//
// This helper downloads the instrument master JSON from AngelOne
// (https://margincalculator.angelbroking.com/OpenAPI_File/files/
//  OpenAPIScripMaster.json) and provides a fast lookup by symbol name.
//
// Usage:
//   const std::string token = providers::angelone::tokenForSymbol("NSE:RELIANCE-EQ");
//   // returns "2885" (or empty string on miss)
// ============================================================

#include <string>

namespace providers::angelone {

// Fetch/parse the instrument master on first call; subsequent calls
// return the cached result. Thread-safe.
// Returns the integer token string for `symbol` (e.g. "2885"),
// or an empty string if the symbol is not found.
std::string tokenForSymbol(const std::string& symbol);

// Force a refresh of the instrument master (e.g. on a new session).
void refreshInstrumentMaster();

} // namespace providers::angelone
