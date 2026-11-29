#pragma once

// ============================================================
// DATA_HISTORICAL.H — AngelOne REST adapter for 1-min candle history
// ============================================================
// Mirrors the interface exposed by broker_adapters/fyers/data_historical.h
// so the engine's symbol-catalog loading loop can call either adapter
// without knowing which broker is active.
//
// AngelOne Historical Data endpoint:
//   POST https://apiconnect.angelone.in
//        /rest/secure/angelbroking/historical/v1/getCandleData
//
// Request body (JSON):
//   { "exchange": "NSE",
//     "symboltoken": "<token>",
//     "interval": "ONE_MINUTE",
//     "fromdate": "YYYY-MM-DD HH:MM",
//     "todate":   "YYYY-MM-DD HH:MM" }
//
// Response body key of interest: data[][0..5] = [datetime, o, h, l, c, v]
// ============================================================

#include <string>
#include <winsock2.h>
#include <windows.h>

namespace providers::angelone {

// POST the candle-history request to AngelOne.
// Returns true when the HTTP transport succeeded (body in `response`).
// `outStatus` receives the HTTP status code (0 on transport failure).
bool httpGetHistory(const std::string& symbol,
                    std::string&       response,
                    DWORD&             outStatus);

// Parse the JSON response and populate g_state.candlesBySymbol / g_state.candles.
// Returns true only when actual candles were written into state.
bool parseHistory(const std::string& symbol,
                  const std::string& json,
                  DWORD              httpStatus);

} // namespace providers::angelone
