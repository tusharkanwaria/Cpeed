#pragma once
#include <cstdint>
#include <string_view>

namespace cpeed {

// Minimal pull parser over a JSON text. No allocation: strings come back as views into
// the input, without unescaping (callers compare keys and parse numbers, so that is
// enough). Any syntax error sets a sticky error flag and makes every call return false.
//
//   r.begin_object();
//   for (std::string_view key; r.next_key(key);) { if (key == "u") r.integer(u); else r.skip(); }
class JsonReader {
public:
    explicit JsonReader(std::string_view s) : s_(s) {}

    bool ok() const { return !err_; }
    // Offset of the next unread character, after skipping whitespace.
    std::size_t position() {
        ws();
        return i_;
    }

    bool begin_object() { return open('{'); }
    bool begin_array() { return open('['); }

    // Returns false at the closing '}' (consumed) or on error.
    bool next_key(std::string_view& key) {
        if (!more('}')) return false;
        if (!string(key)) return false;
        return expect(':');
    }

    // Returns false at the closing ']' (consumed) or on error.
    bool next_element() { return more(']'); }

    bool string(std::string_view& out) {
        ws();
        if (err_ || i_ >= s_.size() || s_[i_] != '"') return fail();
        const std::size_t start = ++i_;
        while (i_ < s_.size() && s_[i_] != '"') {
            if (s_[i_] == '\\') ++i_;  // skip the escaped character
            ++i_;
        }
        if (i_ >= s_.size()) return fail();
        out = s_.substr(start, i_ - start);
        ++i_;
        return true;
    }

    bool integer(std::int64_t& out) {
        std::uint64_t v = 0;
        bool neg = false;
        if (!number_digits(v, neg)) return false;
        if (v > (neg ? 9223372036854775808ull : 9223372036854775807ull)) return fail();
        out = neg ? static_cast<std::int64_t>(0 - v) : static_cast<std::int64_t>(v);
        return true;
    }

    bool unsigned_integer(std::uint64_t& out) {
        bool neg = false;
        if (!number_digits(out, neg)) return false;
        return neg ? fail() : true;
    }

    bool boolean(bool& out) {
        ws();
        if (s_.substr(i_, 4) == "true") {
            i_ += 4;
            out = true;
            return true;
        }
        if (s_.substr(i_, 5) == "false") {
            i_ += 5;
            out = false;
            return true;
        }
        return fail();
    }

    // Skip one value of any type, including nested objects and arrays.
    bool skip() {
        ws();
        if (err_ || i_ >= s_.size()) return fail();
        const char c = s_[i_];
        if (c == '"') {
            std::string_view v;
            return string(v);
        }
        if (c == '{') {
            open('{');
            for (std::string_view k; next_key(k);)
                if (!skip()) return false;
            return ok();
        }
        if (c == '[') {
            open('[');
            while (next_element())
                if (!skip()) return false;
            return ok();
        }
        // number, true, false, null
        const std::size_t start = i_;
        while (i_ < s_.size() && s_[i_] != ',' && s_[i_] != '}' && s_[i_] != ']' && s_[i_] != ' ' &&
               s_[i_] != '\n' && s_[i_] != '\r' && s_[i_] != '\t')
            ++i_;
        return i_ > start ? true : fail();
    }

private:
    bool fail() {
        err_ = true;
        return false;
    }

    void ws() {
        while (i_ < s_.size() && (s_[i_] == ' ' || s_[i_] == '\n' || s_[i_] == '\r' || s_[i_] == '\t')) ++i_;
    }

    bool expect(char c) {
        ws();
        if (err_ || i_ >= s_.size() || s_[i_] != c) return fail();
        ++i_;
        return true;
    }

    bool open(char c) {
        if (!expect(c)) return false;
        first_ = true;
        return true;
    }

    // Handles the separator between members. `first_` is reset whenever a container
    // opens and set false after each member, so a leading comma is rejected.
    bool more(char close) {
        ws();
        if (err_ || i_ >= s_.size()) return fail();
        if (s_[i_] == close) {
            ++i_;
            first_ = false;
            return false;
        }
        if (!first_) {
            if (s_[i_] != ',') return fail();
            ++i_;
        }
        first_ = false;
        return true;
    }

    bool number_digits(std::uint64_t& v, bool& neg) {
        ws();
        if (err_) return false;
        if (i_ < s_.size() && s_[i_] == '-') {
            neg = true;
            ++i_;
        }
        const std::size_t start = i_;
        v = 0;
        while (i_ < s_.size() && s_[i_] >= '0' && s_[i_] <= '9') {
            const auto d = static_cast<std::uint64_t>(s_[i_] - '0');
            if (v > (UINT64_MAX - d) / 10) return fail();
            v = v * 10 + d;
            ++i_;
        }
        if (i_ == start) return fail();
        if (i_ < s_.size() && (s_[i_] == '.' || s_[i_] == 'e' || s_[i_] == 'E')) return fail();
        return true;
    }

    std::string_view s_;
    std::size_t i_{0};
    bool err_{false};
    bool first_{true};
};

}  // namespace cpeed
