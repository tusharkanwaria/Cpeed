// Tests for the order gateway: request signing, response parsing, rebalancing rules,
// fee accounting and the state file.
#include <cstdio>
#include <filesystem>
#include <fstream>
#include "cpeed/trading/executor.hpp"

using namespace cpeed;
namespace bn = cpeed::binance;
namespace tr = cpeed::trading;

static int failures = 0;
#define CHECK(c) \
    do { if (!(c)) { std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

static std::int64_t E8(const char* s) {
    std::int64_t v = 0;
    parse_e8(s, v);
    return v;
}

static void test_signing() {
    // Example from Binance's API documentation (SIGNED endpoint security, HMAC keys).
    const std::string secret = "NhqPtmdSJYdKjVHjA7PZj4Mge3R5YNiP1e3UZjInClVN65XAbvqqM6A7H5fATj0j";
    const std::string payload =
        "symbol=LTCBTC&side=BUY&type=LIMIT&timeInForce=GTC&quantity=1&price=0.1&recvWindow=5000&timestamp=1499827319559";
    CHECK(bn::hmac_sha256_hex(secret, payload) == "c8db56825ae71d6d79447849e617115f4a920fa2acdcab2b053c4b2838bd6b71");
    CHECK(bn::url_encode("cpeedt_1-2.3~x") == "cpeedt_1-2.3~x");
    CHECK(bn::url_encode("a b/c+d=") == "a%20b%2Fc%2Bd%3D");
    CHECK(bn::query_string({{"symbol", "BTCUSDT"}, {"quantity", "0.001"}}) == "symbol=BTCUSDT&quantity=0.001");
}

static const char* kExchangeInfo = R"({"timezone":"UTC","serverTime":1,"rateLimits":[],"symbols":[
 {"symbol":"ETHUSDT","status":"TRADING","baseAsset":"ETH","quoteAsset":"USDT","filters":[
   {"filterType":"PRICE_FILTER","minPrice":"0.01","maxPrice":"1000000.00","tickSize":"0.01"},
   {"filterType":"LOT_SIZE","minQty":"0.0001","maxQty":"9000.0","stepSize":"0.0001"}]},
 {"symbol":"BTCUSDT","status":"TRADING","baseAsset":"BTC","quoteAsset":"USDT","orderTypes":["LIMIT","MARKET"],
  "isSpotTradingAllowed":true,"filters":[
   {"filterType":"PRICE_FILTER","minPrice":"0.01000000","maxPrice":"1000000.00000000","tickSize":"0.01000000"},
   {"filterType":"LOT_SIZE","minQty":"0.00001000","maxQty":"9000.00000000","stepSize":"0.00001000"},
   {"filterType":"ICEBERG_PARTS","limit":10},
   {"filterType":"MARKET_LOT_SIZE","minQty":"0.00000000","maxQty":"80.0","stepSize":"0.00000000"},
   {"filterType":"NOTIONAL","minNotional":"5.00000000","applyMinToMarket":true,"maxNotional":"9000000.00000000","avgPriceMins":5},
   {"filterType":"MAX_NUM_ORDERS","maxNumOrders":200}]}]})";

static void test_parsers() {
    bn::SymbolRules r;
    CHECK(bn::parse_symbol_rules(kExchangeInfo, "BTCUSDT", r));
    CHECK(r.base == "BTC" && r.quote == "USDT" && r.status == "TRADING");
    CHECK(r.tick_e8 == 1'000'000 && r.step_e8 == 1000 && r.min_qty_e8 == 1000);
    CHECK(r.max_qty_e8 == E8("9000") && r.min_notional_e8 == E8("5"));
    CHECK(!bn::parse_symbol_rules(kExchangeInfo, "XRPUSDT", r));

    bn::BookTop t;
    CHECK(bn::parse_book_ticker(R"({"symbol":"BTCUSDT","bidPrice":"97000.01","bidQty":"1.5","askPrice":"97000.02","askQty":"0.2"})", t));
    CHECK(t.bid_e8 == E8("97000.01") && t.ask_e8 == E8("97000.02") && t.ask_qty_e8 == E8("0.2"));
    CHECK(!bn::parse_book_ticker(R"({"bidPrice":"2","bidQty":"1","askPrice":"1","askQty":"1"})", t));  // crossed

    std::vector<bn::Kline> k;
    CHECK(bn::parse_klines(R"([[1700000000000,"100.0","110.5","99.5","105.25","12.5",1700000899999,"1300.1",42,"6.0","630.0","0"],
                               [1700000900000,"105.25","106","104","104.5","3",1700001799999,"313",7,"1","104","0"]])", k));
    CHECK(k.size() == 2 && k[0].open_ms == 1700000000000 && k[0].close_ms == 1700000899999);
    CHECK(k[0].high_e8 == E8("110.5") && k[0].close_e8 == E8("105.25") && k[1].volume_e8 == E8("3"));

    bn::OrderReport o;
    CHECK(bn::parse_order(R"({"symbol":"BTCUSDT","orderId":28,"orderListId":-1,"clientOrderId":"cpeedt_1_5",
        "transactTime":1507725176595,"price":"97100.00","origQty":"0.002","executedQty":"0.0015",
        "cummulativeQuoteQty":"145.5","status":"EXPIRED","timeInForce":"IOC","type":"LIMIT","side":"BUY",
        "workingTime":1507725176595,"selfTradePreventionMode":"NONE","fills":[
        {"price":"97000.00","qty":"0.001","commission":"0.000001","commissionAsset":"BTC","tradeId":56},
        {"price":"97010.00","qty":"0.0005","commission":"0.0000005","commissionAsset":"BTC","tradeId":57}]})", o));
    CHECK(o.status == "EXPIRED" && o.client_id == "cpeedt_1_5" && o.order_id == 28);
    CHECK(o.executed_qty_e8 == E8("0.0015") && o.fills.size() == 2 && o.fills[1].commission_e8 == 50);

    std::map<std::string, bn::Balance> b;
    CHECK(bn::parse_account(R"({"makerCommission":10,"canTrade":true,"balances":[
        {"asset":"BTC","free":"1.00000000","locked":"0.50000000"},{"asset":"USDT","free":"10000.0","locked":"0"}],
        "permissions":["SPOT"]})", b));
    CHECK(b["BTC"].free_e8 == E8("1") && b["BTC"].locked_e8 == E8("0.5") && b["USDT"].free_e8 == E8("10000"));
}

static bn::SymbolRules btc_rules() {
    bn::SymbolRules r;
    bn::parse_symbol_rules(kExchangeInfo, "BTCUSDT", r);
    return r;
}

static void test_plan() {
    const bn::SymbolRules r = btc_rules();
    bn::BookTop top{E8("100000"), E8("1"), E8("100000.10"), E8("1")};
    tr::Limits lim;
    lim.max_position_value = 1000;
    lim.max_daily_turnover = 5000;
    lim.max_daily_orders = 10;
    lim.slippage_bps = 20;
    tr::State st;

    // Buy 0.005 BTC (~500 USDT): limit 20 bps through the ask, floored to the tick.
    tr::Plan p = tr::plan_rebalance(E8("0.005"), st, top, r, lim);
    CHECK(p.trade && p.side == Side::Buy && p.qty_e8 == E8("0.005"));
    CHECK(p.limit_e8 == E8("100200.10"));  // 100000.10 * 1.002 = 100200.1002, floored to the tick

    // The cap: a 0.02 BTC target (~2000 USDT) is cut to 1000 USDT worth, floored to the step.
    p = tr::plan_rebalance(E8("0.02"), st, top, r, lim);
    CHECK(p.trade && p.qty_e8 == E8("0.00999"));

    // Never short, never sell more than this program bought.
    st.managed_qty_e8 = E8("0.003");
    p = tr::plan_rebalance(-E8("0.01"), st, top, r, lim);
    CHECK(p.trade && p.side == Side::Sell && p.qty_e8 == E8("0.003"));
    CHECK(p.limit_e8 == E8("99800"));  // 100000 * 0.998, ceiled to the tick

    // Below the exchange's 5 USDT minimum order value: no order.
    p = tr::plan_rebalance(E8("0.00303"), st, top, r, lim);
    CHECK(!p.trade);

    // Tolerance skips small top-ups but never an exit.
    lim.tolerance_value = 50;
    p = tr::plan_rebalance(E8("0.0033"), st, top, r, lim);  // 30 USDT short of target
    CHECK(!p.trade && p.why == "within tolerance");
    p = tr::plan_rebalance(0, st, top, r, lim);
    CHECK(p.trade && p.qty_e8 == E8("0.003"));
    lim.tolerance_value = 0;

    // Daily limits.
    st.day_orders = 10;
    CHECK(!tr::plan_rebalance(E8("0.005"), st, top, r, lim).trade);
    st.day_orders = 0;
    st.day_turnover_e8 = E8("4900");
    CHECK(!tr::plan_rebalance(E8("0.005"), st, top, r, lim).trade);  // +200 would exceed 5000
    CHECK(tr::plan_rebalance(E8("0.0039"), st, top, r, lim).trade);  // +90 fits
}

static void test_fills() {
    const bn::SymbolRules r = btc_rules();
    // Buy 0.002 at 100000, fee 0.1% in BTC: receive 0.001998, pay 200 USDT.
    tr::Execution e = tr::from_fills(Side::Buy, {{E8("100000"), E8("0.002"), E8("0.000002"), "BTC"}}, r);
    CHECK(e.kind == tr::Execution::Filled && e.base_e8 == E8("0.001998") && e.quote_e8 == -E8("200"));
    CHECK(e.fee_quote_e8 == E8("0.2") && e.traded_quote_e8 == E8("200"));
    // Sell at 101000, fee in USDT; and a fill charged in BNB (counted, not valued).
    tr::Execution s = tr::from_fills(Side::Sell, {{E8("101000"), E8("0.001"), E8("0.101"), "USDT"},
                                                  {E8("101000"), E8("0.000998"), E8("0.0002"), "BNB"}}, r);
    CHECK(s.base_e8 == -E8("0.001998") && s.quote_e8 == E8("101") - E8("0.101") + E8("100.798"));
    CHECK(s.fee_quote_e8 == E8("0.101") && s.fees_other == 1);
    CHECK(tr::from_fills(Side::Buy, {}, r).kind == tr::Execution::NotFilled);

    tr::State st;
    tr::apply(st, e);
    tr::apply(st, s);
    CHECK(st.managed_qty_e8 == 0);
    CHECK(std::abs(tr::pnl(st, 101000) - (201.697 - 200)) < 1e-9);
}

static void test_state_file() {
    const auto path = (std::filesystem::temp_directory_path() / "cpeed_test.state").string();
    std::filesystem::remove(path);
    tr::State a;
    CHECK(!tr::load_state(path, a));
    a.symbol = "BTCUSDT";
    a.mode = "testnet";
    a.managed_qty_e8 = 12345;
    a.cash_e8 = -987654321;
    a.next_seq = 7;
    a.pending_client_id = "cpeedt_6_123";
    a.pending_side = "SELL";
    a.halt("STOP file present");
    a.halt("second reason is not kept");
    CHECK(tr::save_state(path, a));
    tr::State b;
    CHECK(tr::load_state(path, b));
    CHECK(b.symbol == "BTCUSDT" && b.mode == "testnet" && b.managed_qty_e8 == 12345 && b.cash_e8 == -987654321);
    CHECK(b.next_seq == 7 && b.pending_client_id == "cpeedt_6_123" && b.pending_side == "SELL");
    CHECK(b.halted && b.halt_reason == "STOP file present");
    CHECK(!std::filesystem::exists(path + ".tmp"));
    // A damaged file is an error, not a fresh start.
    std::ofstream(path) << "version=1\nsymbol=BTCUSDT\n";
    bool threw = false;
    try {
        tr::load_state(path, b);
    } catch (const std::runtime_error&) {
        threw = true;
    }
    CHECK(threw);
    std::filesystem::remove(path);
}

int main() {
    test_signing();
    test_parsers();
    test_plan();
    test_fills();
    test_state_file();
    if (failures) {
        std::printf("%d trading test(s) failed\n", failures);
        return 1;
    }
    std::printf("all trading tests passed\n");
    return 0;
}
