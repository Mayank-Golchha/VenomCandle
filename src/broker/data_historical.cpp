#include "broker/data_historical.h"
#include "config.h"

#include "broker_adapters/coinbase/data_historical.h"
#include "broker_adapters/fyers/data_historical.h"
#include "broker_adapters/angelone/data_historical.h"

bool httpGetHistory(const std::string& symbol, std::string& response, DWORD& outStatus)
{
    if (ACTIVE_BROKER == "COINBASE")
        return providers::coinbase::httpGetHistory(symbol, response, outStatus);
    if (ACTIVE_BROKER == "ANGELONE")
        return providers::angelone::httpGetHistory(symbol, response, outStatus);
    return providers::fyers::httpGetHistory(symbol, response, outStatus);
}

bool parseHistory(const std::string& symbol, const std::string& json, DWORD httpStatus)
{
    if (ACTIVE_BROKER == "COINBASE")
        return providers::coinbase::parseHistory(symbol, json, httpStatus);
    if (ACTIVE_BROKER == "ANGELONE")
        return providers::angelone::parseHistory(symbol, json, httpStatus);
    return providers::fyers::parseHistory(symbol, json, httpStatus);
}
