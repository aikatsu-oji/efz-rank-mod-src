#include "ranked/json_lite.h"

#include <cstdlib>
#include <cstring>

namespace ranked::json
{
namespace
{
constexpr int kMaxDepth = 32;

struct Parser
{
    const char* p;
    const char* end;

    void SkipWs()
    {
        while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) { ++p; }
    }
    bool Eat(char c)
    {
        SkipWs();
        if (p < end && *p == c) { ++p; return true; }
        return false;
    }
    static void AppendUtf8(std::string* s, uint32_t cp)
    {
        if (cp < 0x80) { s->push_back(static_cast<char>(cp)); }
        else if (cp < 0x800)
        {
            s->push_back(static_cast<char>(0xC0 | (cp >> 6)));
            s->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
        else if (cp < 0x10000)
        {
            s->push_back(static_cast<char>(0xE0 | (cp >> 12)));
            s->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            s->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
        else
        {
            s->push_back(static_cast<char>(0xF0 | (cp >> 18)));
            s->push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            s->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            s->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }
    bool Hex4(uint32_t* out)
    {
        if (end - p < 4) { return false; }
        uint32_t v = 0;
        for (int i = 0; i < 4; ++i)
        {
            const char c = p[i];
            v <<= 4;
            if (c >= '0' && c <= '9') { v |= static_cast<uint32_t>(c - '0'); }
            else if (c >= 'a' && c <= 'f') { v |= static_cast<uint32_t>(c - 'a' + 10); }
            else if (c >= 'A' && c <= 'F') { v |= static_cast<uint32_t>(c - 'A' + 10); }
            else { return false; }
        }
        p += 4;
        *out = v;
        return true;
    }
    bool ParseString(std::string* out)
    {
        if (p >= end || *p != '"') { return false; }
        ++p;
        out->clear();
        while (p < end)
        {
            const unsigned char c = static_cast<unsigned char>(*p++);
            if (c == '"') { return true; }
            if (c < 0x20) { return false; }
            if (c != '\\') { out->push_back(static_cast<char>(c)); continue; }
            if (p >= end) { return false; }
            const char e = *p++;
            switch (e)
            {
            case '"': out->push_back('"'); break;
            case '\\': out->push_back('\\'); break;
            case '/': out->push_back('/'); break;
            case 'b': out->push_back('\b'); break;
            case 'f': out->push_back('\f'); break;
            case 'n': out->push_back('\n'); break;
            case 'r': out->push_back('\r'); break;
            case 't': out->push_back('\t'); break;
            case 'u':
            {
                uint32_t cp = 0;
                if (!Hex4(&cp)) { return false; }
                if (cp >= 0xD800 && cp <= 0xDBFF)
                {
                    uint32_t lo = 0;
                    if (end - p < 2 || p[0] != '\\' || p[1] != 'u') { return false; }
                    p += 2;
                    if (!Hex4(&lo) || lo < 0xDC00 || lo > 0xDFFF) { return false; }
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                }
                else if (cp >= 0xDC00 && cp <= 0xDFFF) { return false; }
                AppendUtf8(out, cp);
                break;
            }
            default: return false;
            }
        }
        return false;
    }
    bool ParseValue(Value* out, int depth)
    {
        if (depth > kMaxDepth) { return false; }
        SkipWs();
        if (p >= end) { return false; }
        const char c = *p;
        if (c == '{')
        {
            ++p;
            out->type = Value::Type::Object;
            if (Eat('}')) { return true; }
            for (;;)
            {
                SkipWs();
                std::string key;
                if (!ParseString(&key) || !Eat(':')) { return false; }
                Value v;
                if (!ParseValue(&v, depth + 1)) { return false; }
                out->object[key] = std::move(v);
                if (Eat(',')) { continue; }
                return Eat('}');
            }
        }
        if (c == '[')
        {
            ++p;
            out->type = Value::Type::Array;
            if (Eat(']')) { return true; }
            for (;;)
            {
                Value v;
                if (!ParseValue(&v, depth + 1)) { return false; }
                out->array.push_back(std::move(v));
                if (Eat(',')) { continue; }
                return Eat(']');
            }
        }
        if (c == '"')
        {
            out->type = Value::Type::String;
            return ParseString(&out->string);
        }
        if (p + 4 <= end && !std::strncmp(p, "true", 4))
        {
            p += 4; out->type = Value::Type::Bool; out->boolean = true; return true;
        }
        if (p + 5 <= end && !std::strncmp(p, "false", 5))
        {
            p += 5; out->type = Value::Type::Bool; out->boolean = false; return true;
        }
        if (p + 4 <= end && !std::strncmp(p, "null", 4))
        {
            p += 4; out->type = Value::Type::Null; return true;
        }
        if (c == '-' || (c >= '0' && c <= '9'))
        {
            const char* q = p;
            if (*q == '-') { ++q; }
            if (q >= end || !(*q >= '0' && *q <= '9')) { return false; }
            while (q < end && ((*q >= '0' && *q <= '9') || *q == '.' || *q == 'e' || *q == 'E' || *q == '+' || *q == '-')) { ++q; }
            const std::string num(p, q);
            char* stop = nullptr;
            const double d = std::strtod(num.c_str(), &stop);
            if (stop == nullptr || *stop != 0) { return false; }
            p = q;
            out->type = Value::Type::Number;
            out->number = d;
            return true;
        }
        return false;
    }
};
}

const Value* Value::Find(const std::string& key) const
{
    if (type != Type::Object) { return nullptr; }
    const auto it = object.find(key);
    return it == object.end() ? nullptr : &it->second;
}
std::string Value::StringOr(const std::string& key, const std::string& fallback) const
{
    const Value* v = Find(key);
    return (v != nullptr && v->type == Type::String) ? v->string : fallback;
}
double Value::NumberOr(const std::string& key, double fallback) const
{
    const Value* v = Find(key);
    return (v != nullptr && v->type == Type::Number) ? v->number : fallback;
}
bool Value::BoolOr(const std::string& key, bool fallback) const
{
    const Value* v = Find(key);
    return (v != nullptr && v->type == Type::Bool) ? v->boolean : fallback;
}

bool Parse(const std::string& text, Value* out)
{
    if (out == nullptr) { return false; }
    // UTF-8 の BOM を許す
    size_t start = (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF
        && static_cast<unsigned char>(text[1]) == 0xBB && static_cast<unsigned char>(text[2]) == 0xBF) ? 3 : 0;
    Parser ps{text.data() + start, text.data() + text.size()};
    Value v;
    if (!ps.ParseValue(&v, 0)) { return false; }
    ps.SkipWs();
    if (ps.p != ps.end) { return false; }
    *out = std::move(v);
    return true;
}
}
