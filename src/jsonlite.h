#pragma once
// Tiny JSON helpers for the web API. No Arduino / lwIP dependencies, so they are unit-tested on the
// PC (tools/host_tests/web_logic_test.cpp) as well as used by the firmware.
//
//   jl::Writer       builds JSON into a caller-owned buffer. It never overflows: when the buffer is
//                    too small ok() turns false and the output must be discarded.
//   jl::parseObject  parses ONE flat object ({"key": "string" | integer | true | false | null, ...})
//                    in place. Nested objects/arrays, fractions and non-ASCII text are rejected, which
//                    is all the config API needs and keeps the parser tiny and strict.

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

namespace jl
{

// ------------------------------------------------------------------ writer
class Writer
{
public:
    Writer(char *buf, size_t cap) : b_(buf), cap_(cap)
    {
        if (cap_)
            b_[0] = '\0';
    }

    bool ok() const { return !over_ && cap_ > 0; }
    size_t size() const { return len_; }
    const char *c_str() const { return b_; }

    // key == nullptr for array elements and for the top-level value
    Writer &beginObject(const char *key = nullptr)
    {
        prefix(key);
        put('{');
        first_ = true;
        return *this;
    }
    Writer &endObject()
    {
        put('}');
        first_ = false;
        return *this;
    }
    Writer &beginArray(const char *key = nullptr)
    {
        prefix(key);
        put('[');
        first_ = true;
        return *this;
    }
    Writer &endArray()
    {
        put(']');
        first_ = false;
        return *this;
    }

    Writer &str(const char *key, const char *v)
    {
        prefix(key);
        quoted(v ? v : "");
        return *this;
    }
    Writer &num(const char *key, long v)
    {
        char t[16];
        snprintf(t, sizeof(t), "%ld", v);
        prefix(key);
        raw(t);
        return *this;
    }
    Writer &unum(const char *key, unsigned long v)
    {
        char t[16];
        snprintf(t, sizeof(t), "%lu", v);
        prefix(key);
        raw(t);
        return *this;
    }
    // value given in hundredths, written with two decimals (no floating point needed)
    Writer &fixed2(const char *key, long hundredths)
    {
        char t[20];
        const bool neg = hundredths < 0;
        const unsigned long a = (unsigned long)(neg ? -hundredths : hundredths);
        snprintf(t, sizeof(t), "%s%lu.%02lu", neg ? "-" : "", a / 100, a % 100);
        prefix(key);
        raw(t);
        return *this;
    }
    Writer &boolean(const char *key, bool v)
    {
        prefix(key);
        raw(v ? "true" : "false");
        return *this;
    }
    Writer &null(const char *key)
    {
        prefix(key);
        raw("null");
        return *this;
    }

private:
    void put(char c)
    {
        if (len_ + 1 < cap_)
        {
            b_[len_++] = c;
            b_[len_] = '\0';
        }
        else
        {
            over_ = true;
        }
    }
    void raw(const char *s)
    {
        while (*s)
            put(*s++);
    }
    void prefix(const char *key)
    {
        if (!first_)
            put(',');
        first_ = false;
        if (key)
        {
            quoted(key);
            put(':');
        }
    }
    void quoted(const char *s)
    {
        put('"');
        for (; *s; ++s)
        {
            const unsigned char c = (unsigned char)*s;
            if (c == '"' || c == '\\')
            {
                put('\\');
                put((char)c);
            }
            else if (c < 0x20)
            {
                char t[8];
                snprintf(t, sizeof(t), "\\u%04x", (unsigned)c);
                raw(t);
            }
            else if (c >= 0x7F)
            {
                put('?'); // never emit invalid UTF-8; names are validated ASCII anyway
            }
            else
            {
                put((char)c);
            }
        }
        put('"');
    }

    char *b_;
    size_t cap_;
    size_t len_ = 0;
    bool first_ = true;
    bool over_ = false;
};

// ------------------------------------------------------------------ parser
enum class Type : uint8_t
{
    Str,
    Int,
    Bool,
    Null
};

struct Field
{
    char *key;     // NUL-terminated, points into the parsed buffer
    Type type;
    char *str;     // Type::Str  (NUL-terminated, points into the parsed buffer)
    long num;      // Type::Int
    bool flag;     // Type::Bool
};

namespace detail
{
inline void skipWs(char *&p, const char *end)
{
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n'))
        ++p;
}

inline int hexv(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

// Parses a string literal starting at the opening quote. Decodes IN PLACE (the decoded text is never
// longer than the source), NUL-terminates it and returns a pointer to its first character.
inline char *parseString(char *&p, char *end, const char **err)
{
    if (p >= end || *p != '"')
    {
        *err = "expected a string";
        return nullptr;
    }
    ++p;
    char *start = p;
    char *w = p;
    while (p < end && *p != '"')
    {
        unsigned char c = (unsigned char)*p;
        if (c < 0x20)
        {
            *err = "control character inside a string";
            return nullptr;
        }
        if (c >= 0x80)
        {
            *err = "only plain ASCII text is accepted";
            return nullptr;
        }
        if (c == '\\')
        {
            if (p + 1 >= end)
            {
                *err = "bad escape at the end of the text";
                return nullptr;
            }
            const char e = p[1];
            p += 2;
            switch (e)
            {
            case '"':
                *w++ = '"';
                break;
            case '\\':
                *w++ = '\\';
                break;
            case '/':
                *w++ = '/';
                break;
            case 'b':
                *w++ = '\b';
                break;
            case 'f':
                *w++ = '\f';
                break;
            case 'n':
                *w++ = '\n';
                break;
            case 'r':
                *w++ = '\r';
                break;
            case 't':
                *w++ = '\t';
                break;
            case 'u':
            {
                if (p + 4 > end)
                {
                    *err = "bad \\u escape";
                    return nullptr;
                }
                int v = 0;
                for (int i = 0; i < 4; ++i)
                {
                    const int h = hexv(p[i]);
                    if (h < 0)
                    {
                        *err = "bad \\u escape";
                        return nullptr;
                    }
                    v = (v << 4) | h;
                }
                p += 4;
                if (v >= 0x80)
                {
                    *err = "only plain ASCII text is accepted";
                    return nullptr;
                }
                *w++ = (char)v;
                break;
            }
            default:
                *err = "unknown escape";
                return nullptr;
            }
            continue;
        }
        *w++ = (char)c;
        ++p;
    }
    if (p >= end)
    {
        *err = "unterminated string";
        return nullptr;
    }
    ++p; // closing quote (w <= p-1 here, so writing the terminator below cannot clobber unread input)
    *w = '\0';
    return start;
}
} // namespace detail

// Parses `text[0..len)` (modified in place). Returns the number of fields (>= 0), or -1 with *err set.
inline int parseObject(char *text, size_t len, Field *out, int maxFields, const char **err)
{
    const char *dummy = nullptr;
    if (!err)
        err = &dummy;
    char *p = text;
    char *end = text + len;

    detail::skipWs(p, end);
    if (p >= end || *p != '{')
    {
        *err = "expected a JSON object";
        return -1;
    }
    ++p;
    int n = 0;
    detail::skipWs(p, end);
    if (p < end && *p == '}')
    {
        ++p;
    }
    else
    {
        for (;;)
        {
            detail::skipWs(p, end);
            if (n >= maxFields)
            {
                *err = "too many fields";
                return -1;
            }
            Field &f = out[n];
            f.key = detail::parseString(p, end, err);
            if (!f.key)
                return -1;
            for (int i = 0; i < n; ++i) // a repeated key is ambiguous: refuse rather than guess which one wins
            {
                if (!strcmp(out[i].key, f.key))
                {
                    *err = "duplicate key";
                    return -1;
                }
            }
            detail::skipWs(p, end);
            if (p >= end || *p != ':')
            {
                *err = "expected ':' after a key";
                return -1;
            }
            ++p;
            detail::skipWs(p, end);
            if (p >= end)
            {
                *err = "missing value";
                return -1;
            }

            f.str = nullptr;
            f.num = 0;
            f.flag = false;
            const char c = *p;
            if (c == '"')
            {
                f.type = Type::Str;
                f.str = detail::parseString(p, end, err);
                if (!f.str)
                    return -1;
            }
            else if (c == '-' || (c >= '0' && c <= '9'))
            {
                f.type = Type::Int;
                bool neg = false;
                if (*p == '-')
                {
                    neg = true;
                    ++p;
                }
                if (p >= end || *p < '0' || *p > '9')
                {
                    *err = "bad number";
                    return -1;
                }
                long v = 0;
                int digits = 0;
                while (p < end && *p >= '0' && *p <= '9')
                {
                    if (++digits > 9)
                    {
                        *err = "number too large";
                        return -1;
                    }
                    v = v * 10 + (*p - '0');
                    ++p;
                }
                if (p < end && (*p == '.' || *p == 'e' || *p == 'E'))
                {
                    *err = "only whole numbers are accepted";
                    return -1;
                }
                f.num = neg ? -v : v;
            }
            else if (end - p >= 4 && memcmp(p, "true", 4) == 0)
            {
                f.type = Type::Bool;
                f.flag = true;
                p += 4;
            }
            else if (end - p >= 5 && memcmp(p, "false", 5) == 0)
            {
                f.type = Type::Bool;
                f.flag = false;
                p += 5;
            }
            else if (end - p >= 4 && memcmp(p, "null", 4) == 0)
            {
                f.type = Type::Null;
                p += 4;
            }
            else
            {
                *err = (c == '{' || c == '[') ? "nested objects/arrays are not accepted" : "bad value";
                return -1;
            }
            ++n;

            detail::skipWs(p, end);
            if (p < end && *p == ',')
            {
                ++p;
                continue;
            }
            if (p < end && *p == '}')
            {
                ++p;
                break;
            }
            *err = "expected ',' or '}'";
            return -1;
        }
    }
    detail::skipWs(p, end);
    if (p != end)
    {
        *err = "unexpected text after the object";
        return -1;
    }
    return n;
}

inline const Field *find(const Field *f, int n, const char *key)
{
    for (int i = 0; i < n; ++i)
        if (strcmp(f[i].key, key) == 0)
            return &f[i];
    return nullptr;
}

} // namespace jl
