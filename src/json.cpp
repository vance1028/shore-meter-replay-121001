#include "json.hpp"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <sstream>

#include "common.hpp"

namespace shoremeter {

namespace {

class Parser {
public:
    Parser(const std::string& s) : s_(s) {}

    bool parse(JsonValue& out, std::string& error) {
        skipWs();
        if (!parseValue(out)) {
            if (error.empty()) error = "json parse failed at offset " + std::to_string(pos_);
            return false;
        }
        skipWs();
        if (pos_ != s_.size()) {
            error = "trailing data at offset " + std::to_string(pos_);
            return false;
        }
        return true;
    }

private:
    const std::string& s_;
    size_t pos_ = 0;

    void skipWs() {
        while (pos_ < s_.size()) {
            char c = s_[pos_];
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') ++pos_;
            else break;
        }
    }

    bool literal(const char* lit) {
        size_t n = std::strlen(lit);
        if (s_.compare(pos_, n, lit) == 0) { pos_ += n; return true; }
        return false;
    }

    bool parseValue(JsonValue& out) {
        skipWs();
        if (pos_ >= s_.size()) return false;
        char c = s_[pos_];
        if (c == '{') return parseObject(out);
        if (c == '[') return parseArray(out);
        if (c == '"') {
            std::string str;
            if (!parseString(str)) return false;
            out = JsonValue::makeString(std::move(str));
            return true;
        }
        if (c == 't') {
            if (!literal("true")) return false;
            out = JsonValue::makeBool(true);
            return true;
        }
        if (c == 'f') {
            if (!literal("false")) return false;
            out = JsonValue::makeBool(false);
            return true;
        }
        if (c == 'n') return literal("null");
        if (c == '-' || (c >= '0' && c <= '9')) return parseNumber(out);
        return false;
    }

    bool parseObject(JsonValue& out) {
        out = JsonValue::makeObject();
        ++pos_;  // {
        skipWs();
        if (pos_ < s_.size() && s_[pos_] == '}') { ++pos_; return true; }
        while (true) {
            skipWs();
            if (pos_ >= s_.size() || s_[pos_] != '"') return false;
            std::string key;
            if (!parseString(key)) return false;
            skipWs();
            if (pos_ >= s_.size() || s_[pos_] != ':') return false;
            ++pos_;
            JsonValue val;
            if (!parseValue(val)) return false;
            out.object.emplace_back(std::move(key), std::move(val));
            skipWs();
            if (pos_ >= s_.size()) return false;
            if (s_[pos_] == ',') { ++pos_; continue; }
            if (s_[pos_] == '}') { ++pos_; return true; }
            return false;
        }
    }

    bool parseArray(JsonValue& out) {
        out = JsonValue::makeArray();
        ++pos_;  // [
        skipWs();
        if (pos_ < s_.size() && s_[pos_] == ']') { ++pos_; return true; }
        while (true) {
            JsonValue val;
            if (!parseValue(val)) return false;
            out.array.push_back(std::move(val));
            skipWs();
            if (pos_ >= s_.size()) return false;
            if (s_[pos_] == ',') { ++pos_; continue; }
            if (s_[pos_] == ']') { ++pos_; return true; }
            return false;
        }
    }

    bool parseString(std::string& out) {
        ++pos_;  // opening quote
        while (pos_ < s_.size()) {
            char c = s_[pos_++];
            if (c == '"') return true;
            if (c == '\\') {
                if (pos_ >= s_.size()) return false;
                char e = s_[pos_++];
                switch (e) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u': {
                        if (pos_ + 4 > s_.size()) return false;
                        unsigned code = 0;
                        for (int i = 0; i < 4; ++i) {
                            char h = s_[pos_++];
                            code <<= 4;
                            if (h >= '0' && h <= '9') code |= unsigned(h - '0');
                            else if (h >= 'a' && h <= 'f') code |= unsigned(h - 'a' + 10);
                            else if (h >= 'A' && h <= 'F') code |= unsigned(h - 'A' + 10);
                            else return false;
                        }
                        // 简化处理：仅支持 BMP，夹具输出为 ASCII，足够使用。
                        if (code < 0x80) out.push_back(char(code));
                        else if (code < 0x800) {
                            out.push_back(char(0xc0 | (code >> 6)));
                            out.push_back(char(0x80 | (code & 0x3f)));
                        } else {
                            out.push_back(char(0xe0 | (code >> 12)));
                            out.push_back(char(0x80 | ((code >> 6) & 0x3f)));
                            out.push_back(char(0x80 | (code & 0x3f)));
                        }
                        break;
                    }
                    default: return false;
                }
            } else {
                out.push_back(c);
            }
        }
        return false;
    }

    bool parseNumber(JsonValue& out) {
        size_t start = pos_;
        if (s_[pos_] == '-') ++pos_;
        while (pos_ < s_.size()) {
            char c = s_[pos_];
            if ((c >= '0' && c <= '9') || c == '.' || c == 'e' || c == 'E' ||
                c == '+' || c == '-')
                ++pos_;
            else break;
        }
        if (pos_ == start) return false;
        try {
            out = JsonValue::makeNumber(std::stod(s_.substr(start, pos_ - start)));
        } catch (...) {
            return false;
        }
        return true;
    }
};

void dumpString(const std::string& s, std::string& out) {
    out.push_back('"');
    out += jsonEscape(s);
    out.push_back('"');
}

void dumpValue(const JsonValue& v, std::string& out, bool pretty, int indent) {
    auto pad = [&](int n) {
        if (pretty) out.append(static_cast<size_t>(n) * 2, ' ');
    };
    switch (v.type) {
        case JsonValue::Type::Null: out += "null"; break;
        case JsonValue::Type::Bool: out += v.boolean ? "true" : "false"; break;
        case JsonValue::Type::Number: {
            if (std::floor(v.number) == v.number && std::fabs(v.number) < 1e15) {
                char buf[32];
                std::snprintf(buf, sizeof(buf), "%lld",
                              static_cast<long long>(v.number));
                out += buf;
            } else {
                char buf[32];
                std::snprintf(buf, sizeof(buf), "%.17g", v.number);
                out += buf;
            }
            break;
        }
        case JsonValue::Type::String: dumpString(v.string, out); break;
        case JsonValue::Type::Array: {
            if (v.array.empty()) { out += "[]"; break; }
            out.push_back('[');
            for (size_t i = 0; i < v.array.size(); ++i) {
                if (pretty) { out.push_back('\n'); pad(indent + 1); }
                dumpValue(v.array[i], out, pretty, indent + 1);
                if (i + 1 < v.array.size()) out.push_back(',');
            }
            if (pretty) { out.push_back('\n'); pad(indent); }
            out.push_back(']');
            break;
        }
        case JsonValue::Type::Object: {
            if (v.object.empty()) { out += "{}"; break; }
            out.push_back('{');
            for (size_t i = 0; i < v.object.size(); ++i) {
                if (pretty) { out.push_back('\n'); pad(indent + 1); }
                dumpString(v.object[i].first, out);
                out.push_back(pretty ? ':' : ':');
                if (pretty) out.push_back(' ');
                dumpValue(v.object[i].second, out, pretty, indent + 1);
                if (i + 1 < v.object.size()) out.push_back(',');
            }
            if (pretty) { out.push_back('\n'); pad(indent); }
            out.push_back('}');
            break;
        }
    }
}

}  // namespace

bool jsonParse(const std::string& text, JsonValue& out, std::string& error) {
    Parser p(text);
    return p.parse(out, error);
}

std::string jsonDump(const JsonValue& v, bool pretty) {
    std::string out;
    dumpValue(v, out, pretty, 0);
    return out;
}

}  // namespace shoremeter
