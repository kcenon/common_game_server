/// @file json_util.cpp
/// @brief Flat JSON object parser and escaper for CGS service adapters.

#include "cgs/service/json_util.hpp"

#include <cctype>
#include <cstdio>

namespace cgs::service::json {

namespace {

void skipWhitespace(std::string_view s, std::size_t& pos) noexcept {
    while (pos < s.size() && std::isspace(static_cast<unsigned char>(s[pos]))) {
        ++pos;
    }
}

std::optional<std::string> parseJsonString(std::string_view s, std::size_t& pos) {
    if (pos >= s.size() || s[pos] != '"') {
        return std::nullopt;
    }
    ++pos;
    std::string out;
    while (pos < s.size()) {
        const char ch = s[pos++];
        if (ch == '"') {
            return out;
        }
        if (ch == '\\') {
            if (pos >= s.size()) {
                return std::nullopt;
            }
            const char esc = s[pos++];
            switch (esc) {
                case '"':
                    out.push_back('"');
                    break;
                case '\\':
                    out.push_back('\\');
                    break;
                case '/':
                    out.push_back('/');
                    break;
                case 'b':
                    out.push_back('\b');
                    break;
                case 'f':
                    out.push_back('\f');
                    break;
                case 'n':
                    out.push_back('\n');
                    break;
                case 'r':
                    out.push_back('\r');
                    break;
                case 't':
                    out.push_back('\t');
                    break;
                default:
                    out.push_back(esc);
                    break;
            }
        } else {
            out.push_back(ch);
        }
    }
    return std::nullopt;
}

std::optional<std::string> parsePrimitiveToken(std::string_view s, std::size_t& pos) {
    const std::size_t start = pos;
    while (pos < s.size()) {
        const char ch = s[pos];
        if (ch == ',' || ch == '}' || std::isspace(static_cast<unsigned char>(ch))) {
            break;
        }
        ++pos;
    }
    if (pos == start) {
        return std::nullopt;
    }
    return std::string(s.substr(start, pos - start));
}

}  // namespace

std::string escape(std::string_view input) {
    std::string out;
    out.reserve(input.size() + 8);
    for (char ch : input) {
        switch (ch) {
            case '"':
                out += "\\\"";
                break;
            case '\\':
                out += "\\\\";
                break;
            case '\b':
                out += "\\b";
                break;
            case '\f':
                out += "\\f";
                break;
            case '\n':
                out += "\\n";
                break;
            case '\r':
                out += "\\r";
                break;
            case '\t':
                out += "\\t";
                break;
            default: {
                const auto uc = static_cast<unsigned char>(ch);
                if (uc < 0x20u) {
                    char buf[7];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned int>(uc));
                    out += buf;
                } else {
                    out.push_back(ch);
                }
                break;
            }
        }
    }
    return out;
}

std::optional<std::unordered_map<std::string, std::string>> parseFlatObject(std::string_view s) {
    std::size_t pos = 0;
    skipWhitespace(s, pos);
    if (pos >= s.size() || s[pos] != '{') {
        return std::nullopt;
    }
    ++pos;

    std::unordered_map<std::string, std::string> result;
    skipWhitespace(s, pos);
    if (pos < s.size() && s[pos] == '}') {
        ++pos;
        skipWhitespace(s, pos);
        return pos == s.size() ? std::optional(std::move(result)) : std::nullopt;
    }

    while (pos < s.size()) {
        skipWhitespace(s, pos);
        auto key = parseJsonString(s, pos);
        if (!key.has_value()) {
            return std::nullopt;
        }
        skipWhitespace(s, pos);
        if (pos >= s.size() || s[pos] != ':') {
            return std::nullopt;
        }
        ++pos;
        skipWhitespace(s, pos);
        if (pos >= s.size()) {
            return std::nullopt;
        }

        std::optional<std::string> val;
        if (s[pos] == '"') {
            val = parseJsonString(s, pos);
        } else {
            val = parsePrimitiveToken(s, pos);
        }
        if (!val.has_value()) {
            return std::nullopt;
        }
        result.insert_or_assign(std::move(*key), std::move(*val));

        skipWhitespace(s, pos);
        if (pos >= s.size()) {
            return std::nullopt;
        }
        if (s[pos] == '}') {
            ++pos;
            skipWhitespace(s, pos);
            return pos == s.size() ? std::optional(std::move(result)) : std::nullopt;
        }
        if (s[pos] != ',') {
            return std::nullopt;
        }
        ++pos;
    }
    return std::nullopt;
}

}  // namespace cgs::service::json
