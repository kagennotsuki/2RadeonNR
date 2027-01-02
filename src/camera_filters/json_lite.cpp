#include "json_lite.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace cfx {
namespace json {

const Value& Value::Get(const std::string& key) const
{
    static const Value kNull;
    if (type_ != Type::Object)
        return kNull;
    for (const auto& kv : object_) {
        if (kv.first == key)
            return kv.second;
    }
    return kNull;
}

const Value& Value::GetArray(const std::string& key) const
{
    const Value& v = Get(key);
    return v.IsArray() ? v : Get("__never_a_key__");
}

void Value::Set(const std::string& key, Value v)
{
    if (type_ != Type::Object) {
        type_ = Type::Object;
        object_.clear();
    }
    for (auto& kv : object_) {
        if (kv.first == key) {
            kv.second = std::move(v);
            return;
        }
    }
    object_.emplace_back(key, std::move(v));
}

namespace {

struct Parser {
    const std::string& text;
    size_t pos = 0;
    std::string error;

    explicit Parser(const std::string& t) : text(t) {}

    void SkipWs()
    {
        while (pos < text.size()) {
            const char c = text[pos];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
                ++pos;
            else
                break;
        }
    }
    bool Fail(const char* msg)
    {
        if (error.empty())
            error = msg;
        return false;
    }
    bool ParseValue(Value* out)
    {
        SkipWs();
        if (pos >= text.size())
            return Fail("unexpected end of input");
        const char c = text[pos];
        if (c == '{')
            return ParseObject(out);
        if (c == '[')
            return ParseArray(out);
        if (c == '"') {
            std::string s;
            if (!ParseString(&s))
                return false;
            *out = Value(std::move(s));
            return true;
        }
        if (c == 't') {
            if (text.compare(pos, 4, "true") == 0) {
                pos += 4;
                *out = Value(true);
                return true;
            }
            return Fail("invalid literal");
        }
        if (c == 'f') {
            if (text.compare(pos, 5, "false") == 0) {
                pos += 5;
                *out = Value(false);
                return true;
            }
            return Fail("invalid literal");
        }
        if (c == 'n') {
            if (text.compare(pos, 4, "null") == 0) {
                pos += 4;
                *out = Value();
                return true;
            }
            return Fail("invalid literal");
        }
        if (c == '-' || (c >= '0' && c <= '9'))
            return ParseNumber(out);
        return Fail("unexpected character");
    }
    bool ParseString(std::string* out)
    {
        if (pos >= text.size() || text[pos] != '"')
            return Fail("expected string");
        ++pos;
        std::string s;
        while (pos < text.size()) {
            char c = text[pos++];
            if (c == '"') {
                *out = std::move(s);
                return true;
            }
            if (c == '\\') {
                if (pos >= text.size())
                    return Fail("bad escape");
                char e = text[pos++];
                switch (e) {
                case '"': s.push_back('"'); break;
                case '\\': s.push_back('\\'); break;
                case '/': s.push_back('/'); break;
                case 'b': s.push_back('\b'); break;
                case 'f': s.push_back('\f'); break;
                case 'n': s.push_back('\n'); break;
                case 'r': s.push_back('\r'); break;
                case 't': s.push_back('\t'); break;
                case 'u': {
                    if (pos + 4 > text.size())
                        return Fail("bad unicode escape");
                    unsigned cp = 0;
                    for (int i = 0; i < 4; ++i) {
                        char h = text[pos++];
                        cp <<= 4;
                        if (h >= '0' && h <= '9')
                            cp |= static_cast<unsigned>(h - '0');
                        else if (h >= 'a' && h <= 'f')
                            cp |= static_cast<unsigned>(h - 'a' + 10);
                        else if (h >= 'A' && h <= 'F')
                            cp |= static_cast<unsigned>(h - 'A' + 10);
                        else
                            return Fail("bad unicode escape");
                    }
                    if (cp < 0x80) {
                        s.push_back(static_cast<char>(cp));
                    } else if (cp < 0x800) {
                        s.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                        s.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                    } else {
                        s.push_back(static_cast<char>(0xE0 | (cp >> 12)));
                        s.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                        s.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                    }
                    break;
                }
                default: return Fail("bad escape");
                }
            } else {
                s.push_back(c);
            }
        }
        return Fail("unterminated string");
    }
    bool ParseNumber(Value* out)
    {
        const size_t start = pos;
        if (text[pos] == '-')
            ++pos;
        while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9')
            ++pos;
        if (pos < text.size() && text[pos] == '.') {
            ++pos;
            while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9')
                ++pos;
        }
        if (pos < text.size() && (text[pos] == 'e' || text[pos] == 'E')) {
            ++pos;
            if (pos < text.size() && (text[pos] == '+' || text[pos] == '-'))
                ++pos;
            while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9')
                ++pos;
        }
        const std::string num = text.substr(start, pos - start);
        char* end = nullptr;
        const double v = std::strtod(num.c_str(), &end);
        if (!end || *end != '\0' || !std::isfinite(v))
            return Fail("invalid number");
        *out = Value(v);
        return true;
    }
    bool ParseArray(Value* out)
    {
        ++pos; // [
        Value arr = Value::Array();
        SkipWs();
        if (pos < text.size() && text[pos] == ']') {
            ++pos;
            *out = std::move(arr);
            return true;
        }
        while (pos < text.size()) {
            Value item;
            if (!ParseValue(&item))
                return false;
            arr.Push(std::move(item));
            SkipWs();
            if (pos >= text.size())
                return Fail("unterminated array");
            if (text[pos] == ',') {
                ++pos;
                continue;
            }
            if (text[pos] == ']') {
                ++pos;
                *out = std::move(arr);
                return true;
            }
            return Fail("expected , or ]");
        }
        return Fail("unterminated array");
    }
    bool ParseObject(Value* out)
    {
        ++pos; // {
        Value obj = Value::Object();
        SkipWs();
        if (pos < text.size() && text[pos] == '}') {
            ++pos;
            *out = std::move(obj);
            return true;
        }
        while (pos < text.size()) {
            SkipWs();
            std::string key;
            if (!ParseString(&key))
                return false;
            SkipWs();
            if (pos >= text.size() || text[pos] != ':')
                return Fail("expected :");
            ++pos;
            Value val;
            if (!ParseValue(&val))
                return false;
            obj.Set(key, std::move(val));
            SkipWs();
            if (pos >= text.size())
                return Fail("unterminated object");
            if (text[pos] == ',') {
                ++pos;
                continue;
            }
            if (text[pos] == '}') {
                ++pos;
                *out = std::move(obj);
                return true;
            }
            return Fail("expected , or }");
        }
        return Fail("unterminated object");
    }
};

std::string Escape(const std::string& s)
{
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) {
                char buf[8];
                std::snprintf(buf, sizeof(buf), "\\u%04X", c);
                out += buf;
            } else {
                out.push_back(static_cast<char>(c));
            }
            break;
        }
    }
    return out;
}

void DumpInto(const Value& v, int indent, std::string& out)
{
    const std::string pad(static_cast<size_t>(indent) * 2, ' ');
    const std::string padIn(static_cast<size_t>(indent + 1) * 2, ' ');
    const Value::Type t = v.IsNull() ? Value::Type::Null : (v.IsBool() ? Value::Type::Bool : (v.IsNumber() ? Value::Type::Number : (v.IsString() ? Value::Type::String : (v.IsArray() ? Value::Type::Array : Value::Type::Object))));
    switch (t) {
    case Value::Type::Null:
        out += "null";
        break;
    case Value::Type::Bool:
        out += v.AsBool() ? "true" : "false";
        break;
    case Value::Type::Number: {
        char buf[64];
        const double n = v.AsNumber();
        if (std::fabs(n - static_cast<double>(static_cast<long long>(n))) < 1e-9 && std::fabs(n) < 1e15)
            std::snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(n));
        else
            std::snprintf(buf, sizeof(buf), "%.6g", n);
        out += buf;
        break;
    }
    case Value::Type::String:
        out += '"';
        out += Escape(v.AsString());
        out += '"';
        break;
    case Value::Type::Array:
        if (v.Size() == 0) {
            out += "[]";
            break;
        }
        // Keep short scalar arrays on one line (labels, exe names, hashes).
        {
            bool allScalars = true;
            for (size_t i = 0; i < v.Size(); ++i) {
                const auto& it = v.At(i);
                if (it.IsArray() || it.IsObject()) {
                    allScalars = false;
                    break;
                }
            }
            if (allScalars) {
                out += '[';
                for (size_t i = 0; i < v.Size(); ++i) {
                    if (i)
                        out += ", ";
                    DumpInto(v.At(i), 0, out);
                }
                out += ']';
                break;
            }
        }
        out += "[\n";
        for (size_t i = 0; i < v.Size(); ++i) {
            out += padIn;
            DumpInto(v.At(i), indent + 1, out);
            if (i + 1 < v.Size())
                out += ',';
            out += '\n';
        }
        out += pad + "]";
        break;
    case Value::Type::Object: {
        if (v.Size() == 0) {
            out += "{}";
            break;
        }
        out += "{\n";
        const auto& members = v.Members();
        for (size_t i = 0; i < members.size(); ++i) {
            out += padIn;
            out += '"';
            out += Escape(members[i].first);
            out += "\": ";
            DumpInto(members[i].second, indent + 1, out);
            if (i + 1 < members.size())
                out += ',';
            out += '\n';
        }
        out += pad + "}";
        break;
    }
    }
}

} // namespace

bool Value::Parse(const std::string& text, Value* out, std::string* error)
{
    if (!out)
        return false;
    Parser p(text);
    // Skip a UTF-8 BOM if present.
    if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF &&
        static_cast<unsigned char>(text[1]) == 0xBB && static_cast<unsigned char>(text[2]) == 0xBF)
        p.pos = 3;
    Value v;
    if (!p.ParseValue(&v)) {
        if (error)
            *error = p.error + " at offset " + std::to_string(p.pos);
        return false;
    }
    p.SkipWs();
    if (p.pos != text.size()) {
        if (error)
            *error = "trailing characters at offset " + std::to_string(p.pos);
        return false;
    }
    *out = std::move(v);
    return true;
}

std::string Value::Dump(int indent) const
{
    std::string out;
    DumpInto(*this, indent, out);
    return out;
}

} // namespace json
} // namespace cfx
