#pragma once
#include <cstdint>
#include <string>
#include <string_view>

namespace cpeed {

inline constexpr int kDecimalScale = 8;               // Binance quotes up to 8 decimals
inline constexpr std::int64_t kDecimalOne = 100'000'000;

// Exact decimal string -> integer scaled by 1e8 ("97123.45" -> 9712345000000).
// Rejects signs other than a leading '-', exponents, empty input, more than 8
// non-zero decimals, and values that do not fit.
inline bool parse_e8(std::string_view s, std::int64_t& out) {
    bool neg = false;
    if (!s.empty() && s[0] == '-') {
        neg = true;
        s.remove_prefix(1);
    }
    if (s.empty()) return false;
    std::int64_t whole = 0, frac = 0;
    int frac_digits = 0;
    bool seen_dot = false, any_digit = false;
    for (const char c : s) {
        if (c == '.') {
            if (seen_dot) return false;
            seen_dot = true;
            continue;
        }
        if (c < '0' || c > '9') return false;
        any_digit = true;
        const int d = c - '0';
        if (!seen_dot) {
            if (whole > (INT64_MAX / kDecimalOne - d) / 10) return false;
            whole = whole * 10 + d;
        } else if (frac_digits < kDecimalScale) {
            frac = frac * 10 + d;
            ++frac_digits;
        } else if (d != 0) {
            return false;  // more precision than we can represent exactly
        }
    }
    if (!any_digit) return false;
    for (; frac_digits < kDecimalScale; ++frac_digits) frac *= 10;
    out = whole * kDecimalOne + frac;
    if (neg) out = -out;
    return true;
}

// Integer scaled by 1e8 -> shortest exact decimal string ("9712345000000" -> "97123.45").
inline std::string format_e8(std::int64_t v) {
    std::string s;
    if (v < 0) {
        s = "-";
        v = -v;
    }
    s += std::to_string(v / kDecimalOne);
    std::int64_t frac = v % kDecimalOne;
    if (frac) {
        std::string f = std::to_string(frac);
        f.insert(0, kDecimalScale - f.size(), '0');
        while (f.back() == '0') f.pop_back();
        s += "." + f;
    }
    return s;
}

}  // namespace cpeed
