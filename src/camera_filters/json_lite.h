// CameraFilters - small self-contained JSON value/parser/writer used by the
// Game HDR profile system (profile.json, settings.json, upstream manifests).
// No external dependency; strings are UTF-8.
#pragma once

#include <string>
#include <utility>
#include <vector>

namespace cfx {
namespace json {

class Value {
public:
    enum class Type { Null, Bool, Number, String, Array, Object };

    Value() = default;
    Value(std::nullptr_t) {}
    Value(bool b) : type_(Type::Bool), bool_(b) {}
    Value(int n) : type_(Type::Number), number_(static_cast<double>(n)) {}
    Value(unsigned n) : type_(Type::Number), number_(static_cast<double>(n)) {}
    Value(double n) : type_(Type::Number), number_(n) {}
    Value(const char* s) : type_(Type::String), string_(s ? s : "") {}
    Value(std::string s) : type_(Type::String), string_(std::move(s)) {}

    static Value Array() { Value v; v.type_ = Type::Array; return v; }
    static Value Object() { Value v; v.type_ = Type::Object; return v; }

    Type GetType() const { return type_; }
    bool IsNull() const { return type_ == Type::Null; }
    bool IsBool() const { return type_ == Type::Bool; }
    bool IsNumber() const { return type_ == Type::Number; }
    bool IsString() const { return type_ == Type::String; }
    bool IsArray() const { return type_ == Type::Array; }
    bool IsObject() const { return type_ == Type::Object; }

    bool AsBool(bool fallback = false) const { return type_ == Type::Bool ? bool_ : fallback; }
    double AsNumber(double fallback = 0.0) const { return type_ == Type::Number ? number_ : fallback; }
    int AsInt(int fallback = 0) const { return type_ == Type::Number ? static_cast<int>(number_) : fallback; }
    float AsFloat(float fallback = 0.0f) const
    {
        return type_ == Type::Number ? static_cast<float>(number_) : fallback;
    }
    const std::string& AsString() const
    {
        static const std::string kEmpty;
        return type_ == Type::String ? string_ : kEmpty;
    }

    // Array / object access. Returns null value when missing.
    size_t Size() const { return type_ == Type::Array ? array_.size() : (type_ == Type::Object ? object_.size() : 0); }
    const Value& At(size_t i) const
    {
        static const Value kNull;
        return (type_ == Type::Array && i < array_.size()) ? array_[i] : kNull;
    }
    void Push(Value v)
    {
        if (type_ != Type::Array) {
            type_ = Type::Array;
            array_.clear();
        }
        array_.push_back(std::move(v));
    }
    const Value& Get(const std::string& key) const;
    bool Has(const std::string& key) const { return Get(key).GetType() != Type::Null; }
    std::string GetString(const std::string& key, const std::string& fallback = "") const
    {
        const Value& v = Get(key);
        return v.IsString() ? v.AsString() : fallback;
    }
    double GetNumber(const std::string& key, double fallback = 0.0) const
    {
        const Value& v = Get(key);
        return v.IsNumber() ? v.AsNumber() : fallback;
    }
    int GetInt(const std::string& key, int fallback = 0) const
    {
        const Value& v = Get(key);
        return v.IsNumber() ? v.AsInt() : fallback;
    }
    bool GetBool(const std::string& key, bool fallback = false) const
    {
        const Value& v = Get(key);
        return v.IsBool() ? v.AsBool() : fallback;
    }
    const Value& GetArray(const std::string& key) const;
    const std::vector<std::pair<std::string, Value>>& Members() const { return object_; }
    void Set(const std::string& key, Value v);

    // Parses `text`. Returns true on success; on failure fills error (if non-null)
    // with a short message and line/column.
    static bool Parse(const std::string& text, Value* out, std::string* error = nullptr);
    // Pretty-prints with two-space indentation.
    std::string Dump(int indent = 0) const;

private:
    Type type_ = Type::Null;
    bool bool_ = false;
    double number_ = 0.0;
    std::string string_;
    std::vector<Value> array_;
    std::vector<std::pair<std::string, Value>> object_; // preserves insertion order
};

} // namespace json
} // namespace cfx
