#include "broker/data_live.h"
#include "broker/limit_order.h"
#include "config.h"

#include "broker_adapters/coinbase/data_live.h"
#include "broker_adapters/coinbase/limit_order.h"
#include "broker_adapters/fyers/data_live.h"
#include "broker_adapters/fyers/limit_order_adapter.h"
#include "broker_adapters/angelone/data_live.h"

void requestSymbolSubscription(const std::string& symbol)
{
    if (ACTIVE_BROKER == "COINBASE") providers::coinbase::requestSymbolSubscription(symbol);
    else if (ACTIVE_BROKER == "ANGELONE") providers::angelone::requestSymbolSubscription(symbol);
    else providers::fyers::requestSymbolSubscription(symbol);
}

void runBrokerMarketData()
{
    if (ACTIVE_BROKER == "COINBASE") providers::coinbase::runMarketData();
    else if (ACTIVE_BROKER == "ANGELONE") providers::angelone::runMarketData();
    else providers::fyers::runMarketData();
}

void selectDepthSymbol(const std::string& symbol)
{
    if (ACTIVE_BROKER == "COINBASE") providers::coinbase::selectDepthSymbol(symbol);
    else if (ACTIVE_BROKER == "ANGELONE") providers::angelone::selectDepthSymbol(symbol);
    else providers::fyers::selectDepthSymbol(symbol);
}

std::string latestDepthSnapshot(const std::string& symbol)
{
    if (ACTIVE_BROKER == "COINBASE") return providers::coinbase::latestDepthSnapshot(symbol);
    if (ACTIVE_BROKER == "ANGELONE") return providers::angelone::latestDepthSnapshot(symbol);
    return providers::fyers::latestDepthSnapshot(symbol);
}
