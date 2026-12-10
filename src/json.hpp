#ifndef SHOREMETER_JSON_HPP
#define SHOREMETER_JSON_HPP

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace shoremeter {

// 最小 JSON DOM，仅覆盖回放记录所需类型。键保持插入顺序以便复核 diff。
class JsonValue {
public:
    enum class Type { Null, Bool, Number, String, Array, Object };

    using Array = std::vector<JsonValue>;
    // vector<pair> 保序；查找走线性扫描，记录规模下足够。
    using Object = std::vector<std::pair<std::string, JsonValue>>;

    Type type = Type::Null;
    bool boolean = false;
    double number = 0;
    std::string string;
    Array array;
    Object object;

    static JsonValue makeBool(bool b) { JsonValue v; v.type = Type::Bool; v.boolean = b; return v; }
    static JsonValue makeNumber(double n) { JsonValue v; v.type = Type::Number; v.number = n; return v; }
    static JsonValue makeString(std::string s) { JsonValue v; v.type = Type::String; v.string = std::move(s); return v; }
    static JsonValue makeArray() { JsonValue v; v.type = Type::Array; return v; }
    static JsonValue makeObject() { JsonValue v; v.type = Type::Object; return v; }

    void set(const std::string& key, JsonValue v) {
        for (auto& kv : object) {
            if (kv.first == key) { kv.second = std::move(v); return; }
        }
        object.emplace_back(key, std::move(v));
    }
    const JsonValue* get(const std::string& key) const {
        for (const auto& kv : object)
            if (kv.first == key) return &kv.second;
        return nullptr;
    }
    std::string asString(const std::string& def = "") const {
        return type == Type::String ? string : def;
    }
    long long asInt(long long def = 0) const {
        return type == Type::Number ? static_cast<long long>(number) : def;
    }
    bool asBool(bool def = false) const {
        return type == Type::Bool ? boolean : def;
    }
};

bool jsonParse(const std::string& text, JsonValue& out, std::string& error);
std::string jsonDump(const JsonValue& v, bool pretty = false);

}  // namespace shoremeter

#endif
