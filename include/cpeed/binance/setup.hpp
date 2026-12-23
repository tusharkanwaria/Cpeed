#pragma once
#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <string>
#include <vector>
#include "../config.hpp"
#include "messages.hpp"

namespace cpeed::binance {

// PnL is kept as an integer number of pico units of the quote currency.
inline constexpr double kPnlUnit = 1e-12;

struct Symbol {
    SymbolInfo info;
    Scale scale;
    std::string lower;            // stream name prefix, e.g. "btcusdt"
    std::int64_t ref_price_e8{};  // price used to size orders
};

// Order sizes and limits in the quote currency, turned into lots and ticks per symbol.
struct Sizing {
    double quote_value = 20;          // per order
    double max_position_value = 200;
    double max_loss = 5;              // kill switch, net of fees
    double collar_bps = 50;
    double skew_ticks = 1;            // market maker: quote shift per order's worth of inventory
    double maker_fee_bps = 10;        // Binance spot, regular user
    double taker_fee_bps = 10;
};

inline EngineConfig build_config(const std::vector<Symbol>& syms, const Sizing& z, const StrategyParams& sp) {
    if (syms.empty() || syms.size() > kMaxInstruments) throw std::invalid_argument("need 1 to 16 symbols");
    if (z.quote_value <= 0 || z.max_position_value < z.quote_value || z.max_loss <= 0)
        throw std::invalid_argument("bad sizing");
    EngineConfig cfg;
    cfg.instruments = static_cast<InstrumentId>(syms.size());
    cfg.strategy = sp;
    cfg.risk.max_notional = INT64_MAX;
    cfg.risk.max_orders_per_window = 50;
    cfg.risk.rate_window = 1'000'000'000;
    // In pico units; clamp so a huge limit cannot overflow (~9.2 million in the quote currency).
    cfg.risk.max_loss = std::llround(std::min(z.max_loss / kPnlUnit, 9.0e18));
    for (std::size_t i = 0; i < syms.size(); ++i) {
        const Symbol& s = syms[i];
        if (s.info.quote_asset != syms[0].info.quote_asset)
            throw std::invalid_argument("all symbols must share one quote currency (PnL is summed)");
        const double price = static_cast<double>(s.ref_price_e8) / 1e8;
        const double tick = static_cast<double>(s.info.tick_e8) / 1e8;
        const double step = static_cast<double>(s.info.step_e8) / 1e8;
        if (price <= 0 || tick <= 0 || step <= 0) throw std::invalid_argument("bad symbol data for " + s.info.symbol);
        if ((s.info.tick_e8 * s.info.step_e8) % 10'000 != 0)
            throw std::invalid_argument(s.info.symbol + ": tick * step is too small for the PnL unit");
        InstrumentConfig& ic = cfg.per_instrument[i];
        ic.unit_value = s.info.tick_e8 * s.info.step_e8 / 10'000;
        ic.quote_size = std::max<Qty>(1, std::llround(z.quote_value / (price * step)));
        ic.max_order_qty = ic.quote_size * 5;
        ic.max_position = std::max<Qty>(ic.quote_size, std::llround(z.max_position_value / (price * step)));
        ic.price_collar = std::max<Price>(5, std::llround(price * z.collar_bps / 1e4 / tick));
        if (z.skew_ticks <= 0) throw std::invalid_argument("skew_ticks must be positive");
        ic.skew_per = std::max<Qty>(1, std::llround(static_cast<double>(ic.quote_size) / z.skew_ticks));
        ic.quote_notional = static_cast<double>(ic.quote_size) * static_cast<double>(s.ref_price_e8 / s.info.tick_e8);
        ic.maker_fee_bps = z.maker_fee_bps;
        ic.taker_fee_bps = z.taker_fee_bps;
    }
    return cfg;
}

// Symbol metadata stored at the start of a recording, one line per symbol:
// "BTCUSDT BTC USDT <tick_e8> <step_e8> <ref_price_e8>".
inline std::string encode_meta(const std::vector<Symbol>& syms) {
    std::string out;
    for (const Symbol& s : syms)
        out += s.info.symbol + " " + s.info.base_asset + " " + s.info.quote_asset + " " +
               std::to_string(s.info.tick_e8) + " " + std::to_string(s.info.step_e8) + " " +
               std::to_string(s.ref_price_e8) + "\n";
    return out;
}

inline std::vector<Symbol> decode_meta(std::string_view text) {
    std::vector<Symbol> out;
    std::size_t pos = 0;
    while (pos < text.size()) {
        auto end = text.find('\n', pos);
        if (end == std::string_view::npos) end = text.size();
        std::string line(text.substr(pos, end - pos));
        pos = end + 1;
        if (line.empty()) continue;
        Symbol s;
        char sym[64], base[32], quote[32];
        long long tick, step, ref;
        if (std::sscanf(line.c_str(), "%63s %31s %31s %lld %lld %lld", sym, base, quote, &tick, &step, &ref) != 6)
            throw std::runtime_error("bad recording metadata: " + line);
        s.info = {sym, base, quote, tick, step};
        s.scale = {tick, step};
        s.ref_price_e8 = ref;
        s.lower = sym;
        for (char& c : s.lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        out.push_back(std::move(s));
    }
    return out;
}

}  // namespace cpeed::binance
