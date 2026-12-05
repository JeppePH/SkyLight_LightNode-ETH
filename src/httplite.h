#pragma once
// Pure HTTP/1.1 request parsing helpers (no Arduino / lwIP dependencies, unit-tested on the PC in
// tools/host_tests/web_logic_test.cpp). The server in http_server.cpp feeds them whatever bytes
// have arrived so far and acts on the result.

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace hl
{

inline char lower(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }

// Case-insensitive equality of two NUL-terminated strings.
inline bool ieq(const char *a, const char *b)
{
    while (*a && *b)
    {
        if (lower(*a) != lower(*b))
            return false;
        ++a;
        ++b;
    }
    return *a == *b;
}

// Case-insensitive: does `s` start with the NUL-terminated `prefix`?
inline bool istarts(const char *s, const char *prefix)
{
    while (*prefix)
    {
        if (lower(*s) != lower(*prefix))
            return false;
        ++s;
        ++prefix;
    }
    return true;
}

// Index just past the "\r\n\r\n" that ends the header block, or -1 if it has not arrived yet.
// `from` lets the caller resume the search where the previous call stopped.
inline int findHeadEnd(const char *buf, size_t len, size_t from = 0)
{
    if (len < 4)
        return -1;
    for (size_t i = (from > 3 ? from - 3 : 0); i + 3 < len; ++i)
        if (buf[i] == '\r' && buf[i + 1] == '\n' && buf[i + 2] == '\r' && buf[i + 3] == '\n')
            return (int)(i + 4);
    return -1;
}

struct RequestLine
{
    char method[8];
    char path[80];  // without the query
    char query[96]; // without the '?'
    uint8_t minor;  // HTTP/1.<minor>
};

// Parses "GET /path?query HTTP/1.1" (without the line ending). False if malformed or too long.
inline bool parseRequestLine(const char *line, size_t len, RequestLine &out)
{
    memset(&out, 0, sizeof(out));
    size_t i = 0;
    size_t m = 0;
    while (i < len && line[i] != ' ')
    {
        if (m + 1 >= sizeof(out.method))
            return false;
        out.method[m++] = line[i++];
    }
    if (m == 0 || i >= len)
        return false;
    ++i; // space

    size_t p = 0;
    size_t q = 0;
    bool inQuery = false;
    while (i < len && line[i] != ' ')
    {
        const char c = line[i++];
        if ((unsigned char)c <= 0x20 || (unsigned char)c >= 0x7F)
            return false;
        if (!inQuery && c == '?')
        {
            inQuery = true;
            continue;
        }
        if (inQuery)
        {
            if (q + 1 >= sizeof(out.query))
                return false;
            out.query[q++] = c;
        }
        else
        {
            if (p + 1 >= sizeof(out.path))
                return false;
            out.path[p++] = c;
        }
    }
    if (p == 0 || out.path[0] != '/' || i >= len)
        return false;
    ++i; // space

    // "HTTP/1.0" or "HTTP/1.1"
    if (len - i != 8 || memcmp(line + i, "HTTP/1.", 7) != 0)
        return false;
    const char v = line[i + 7];
    if (v != '0' && v != '1')
        return false;
    out.minor = (uint8_t)(v - '0');
    return true;
}

// Finds header `name` (without the colon) in the block of header lines `h[0..len)` (the part after the
// request line, up to and including the blank line). Copies the trimmed value to `out`. Returns false
// if the header is absent; a value longer than `cap-1` is truncated.
inline bool header(const char *h, size_t len, const char *name, char *out, size_t cap)
{
    const size_t nl = strlen(name);
    size_t i = 0;
    while (i < len)
    {
        size_t e = i;
        while (e < len && h[e] != '\n')
            ++e;
        size_t lineEnd = e;
        if (lineEnd > i && h[lineEnd - 1] == '\r')
            --lineEnd;
        if (lineEnd == i)
            break; // blank line = end of headers
        if (lineEnd - i > nl && h[i + nl] == ':')
        {
            bool match = true;
            for (size_t k = 0; k < nl; ++k)
                if (lower(h[i + k]) != lower(name[k]))
                {
                    match = false;
                    break;
                }
            if (match)
            {
                size_t s = i + nl + 1;
                while (s < lineEnd && (h[s] == ' ' || h[s] == '\t'))
                    ++s;
                size_t t = lineEnd;
                while (t > s && (h[t - 1] == ' ' || h[t - 1] == '\t'))
                    --t;
                size_t n = t - s;
                if (cap == 0)
                    return true;
                if (n >= cap)
                    n = cap - 1;
                memcpy(out, h + s, n);
                out[n] = '\0';
                return true;
            }
        }
        i = e + 1;
    }
    return false;
}

// Strict unsigned decimal (digits only, at most 9). False for anything else.
inline bool parseUint(const char *s, uint32_t &v)
{
    if (!*s)
        return false;
    uint32_t r = 0;
    int digits = 0;
    for (; *s; ++s)
    {
        if (*s < '0' || *s > '9' || ++digits > 9)
            return false;
        r = r * 10 + (uint32_t)(*s - '0');
    }
    v = r;
    return true;
}

// Does the Host header name this node? Accepts an IPv4 literal, "localhost", or the node's own mDNS
// name (with or without ".local"); an optional ":port" is ignored. Anything else (e.g. an attacker's
// domain that has been re-pointed at this IP, "DNS rebinding") is refused.
inline bool hostAllowed(const char *host, const char *hostname)
{
    if (!host || !*host)
        return true; // HTTP/1.0 client without Host: nothing to check
    char h[64];
    size_t n = 0;
    while (host[n] && host[n] != ':' && n + 1 < sizeof(h))
    {
        h[n] = lower(host[n]);
        ++n;
    }
    if (host[n] && host[n] != ':')
        return false; // too long
    h[n] = '\0';
    if (n == 0)
        return false;

    bool ipv4 = true;
    int dots = 0;
    for (size_t i = 0; i < n; ++i)
    {
        if (h[i] == '.')
            ++dots;
        else if (h[i] < '0' || h[i] > '9')
            ipv4 = false;
    }
    if (ipv4 && dots == 3)
        return true;
    if (strcmp(h, "localhost") == 0)
        return true;
    if (hostname && *hostname)
    {
        const size_t hl = strlen(hostname);
        if (n == hl && memcmp(h, hostname, hl) == 0)
            return true;
        if (n == hl + 6 && memcmp(h, hostname, hl) == 0 && strcmp(h + hl, ".local") == 0)
            return true;
    }
    return false;
}

// Is an Origin header (e.g. "http://2.0.0.101") the same site as the Host header (e.g. "2.0.0.101")?
inline bool originMatchesHost(const char *origin, const char *host)
{
    if (!origin || !*origin)
        return true; // no Origin header (curl, same-origin GET): nothing to compare
    if (!istarts(origin, "http://"))
        return false; // "null", https://..., chrome-extension://...
    return ieq(origin + 7, host ? host : "");
}

} // namespace hl
