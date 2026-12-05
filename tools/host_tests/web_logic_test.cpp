// Host (PC) unit tests for the pure logic headers: src/jsonlite.h, src/httplite.h (web) and
// src/artpages.h (which universes the ArtPollReply advertises).
//
//   g++ -std=c++17 -Wall -Wextra -I src tools/host_tests/web_logic_test.cpp -o web_logic_test && ./web_logic_test
//   (or run tools/host_tests/run.sh)
//
// The same headers are compiled into the firmware, so what passes here is what runs on the node.

#include <stdio.h>
#include <string.h>
#include <string>

#include "artpages.h"
#include "httplite.h"
#include "jsonlite.h"

static int g_fail = 0;
static int g_checks = 0;
#define CHECK(cond)                                                              \
    do                                                                           \
    {                                                                            \
        ++g_checks;                                                              \
        if (!(cond))                                                             \
        {                                                                        \
            ++g_fail;                                                            \
            printf("FAIL line %d: %s\n", __LINE__, #cond);                       \
        }                                                                        \
    } while (0)

// ---- helpers ------------------------------------------------------------
static int parse(const char *json, jl::Field *f, int max, const char **err, std::string &storage)
{
    storage = json; // the parser edits in place
    return jl::parseObject(&storage[0], storage.size(), f, max, err);
}

static void testWriter()
{
    char b[256];
    {
        jl::Writer w(b, sizeof(b));
        w.beginObject().str("a", "x").num("n", -5).unum("u", 4000000000UL).boolean("t", true).null("z").endObject();
        CHECK(w.ok());
        CHECK(strcmp(b, "{\"a\":\"x\",\"n\":-5,\"u\":4000000000,\"t\":true,\"z\":null}") == 0);
    }
    {
        jl::Writer w(b, sizeof(b));
        w.beginObject().beginObject("o").str("k", "v").endObject().beginArray("l").num(nullptr, 1).num(nullptr, 2).endArray().endObject();
        CHECK(strcmp(b, "{\"o\":{\"k\":\"v\"},\"l\":[1,2]}") == 0);
    }
    {
        jl::Writer w(b, sizeof(b));
        w.beginObject().beginArray("a").beginObject().num("i", 0).endObject().beginObject().num("i", 1).endObject().endArray().endObject();
        CHECK(strcmp(b, "{\"a\":[{\"i\":0},{\"i\":1}]}") == 0);
    }
    {
        jl::Writer w(b, sizeof(b));
        w.beginObject().str("q", "he said \"hi\" \\ \n\t\x01 end").endObject();
        CHECK(strcmp(b, "{\"q\":\"he said \\\"hi\\\" \\\\ \\u000a\\u0009\\u0001 end\"}") == 0);
    }
    {
        jl::Writer w(b, sizeof(b));
        w.beginObject().str("hi", "caf\xc3\xa9").endObject(); // non-ASCII never produces invalid UTF-8
        CHECK(strcmp(b, "{\"hi\":\"caf??\"}") == 0);
    }
    {
        jl::Writer w(b, sizeof(b));
        w.beginObject().fixed2("a", 4800).fixed2("b", 5).fixed2("c", -250).fixed2("d", 0).endObject();
        CHECK(strcmp(b, "{\"a\":48.00,\"b\":0.05,\"c\":-2.50,\"d\":0.00}") == 0);
    }
    {
        char tiny[10];
        jl::Writer w(tiny, sizeof(tiny));
        w.beginObject().str("key", "a value that does not fit").endObject();
        CHECK(!w.ok()); // overflow is reported, never written past the buffer
        CHECK(strlen(tiny) < sizeof(tiny));
    }
    {
        jl::Writer w(b, 0);
        CHECK(!w.ok());
    }
}

static void testParser()
{
    jl::Field f[16];
    const char *err = nullptr;
    std::string s;

    int n = parse("{\"ipbase\":\"2.0.0.100\",\"updateSpeed\":60,\"remoteprog\":true,\"gateway\":\"\",\"x\":null,\"neg\":-12}", f, 16, &err, s);
    CHECK(n == 6);
    CHECK(jl::find(f, n, "ipbase") && jl::find(f, n, "ipbase")->type == jl::Type::Str && strcmp(jl::find(f, n, "ipbase")->str, "2.0.0.100") == 0);
    CHECK(jl::find(f, n, "updateSpeed")->type == jl::Type::Int && jl::find(f, n, "updateSpeed")->num == 60);
    CHECK(jl::find(f, n, "remoteprog")->type == jl::Type::Bool && jl::find(f, n, "remoteprog")->flag);
    CHECK(strcmp(jl::find(f, n, "gateway")->str, "") == 0);
    CHECK(jl::find(f, n, "x")->type == jl::Type::Null);
    CHECK(jl::find(f, n, "neg")->num == -12);
    CHECK(jl::find(f, n, "missing") == nullptr);

    // whitespace everywhere, empty object, false
    n = parse(" \r\n{ \"a\" : 1 ,\t\"b\" :false }\n ", f, 16, &err, s);
    CHECK(n == 2 && jl::find(f, n, "b")->type == jl::Type::Bool && !jl::find(f, n, "b")->flag);
    CHECK(parse("{}", f, 16, &err, s) == 0);
    CHECK(parse("  { }  ", f, 16, &err, s) == 0);

    // escapes decode in place
    n = parse("{\"s\":\"a\\\"b\\\\c\\/d\\n\\u0041\"}", f, 16, &err, s);
    CHECK(n == 1 && strcmp(f[0].str, "a\"b\\c/d\nA") == 0);
    // key with escape
    n = parse("{\"k\\u0031\":1}", f, 16, &err, s);
    CHECK(n == 1 && strcmp(f[0].key, "k1") == 0);

    // rejects (each must fail, with a reason)
    const char *bad[] = {
        "",
        "[]",
        "{",
        "{\"a\"}",
        "{\"a\":}",
        "{\"a\":1,}",
        "{\"a\":1 \"b\":2}",
        "{\"a\":1}x",
        "{\"a\":{\"b\":1}}",
        "{\"a\":[1]}",
        "{\"a\":1.5}",
        "{\"a\":1e3}",
        "{\"a\":1234567890}",
        "{\"a\":-}",
        "{\"a\":\"unterminated}",
        "{\"a\":\"bad\\q\"}",
        "{\"a\":\"\\u00e9\"}",
        "{\"a\":\"caf\xc3\xa9\"}",
        "{\"a\":\"tab\there\"}",
        "{a:1}",
        "{\"a\":tru}",
        "{\"a\":nul}",
        "{'a':1}",
    };
    for (const char *b : bad)
    {
        err = nullptr;
        const int r = parse(b, f, 16, &err, s);
        if (r != -1 || !err)
            printf("   not rejected: %s (r=%d)\n", b, r);
        CHECK(r == -1 && err);
    }

    // too many fields
    err = nullptr;
    CHECK(parse("{\"a\":1,\"b\":2,\"c\":3}", f, 2, &err, s) == -1);

    // a repeated key is refused, whatever the values are
    err = nullptr;
    CHECK(parse("{\"a\":1,\"a\":2}", f, 16, &err, s) == -1 && err && !strcmp(err, "duplicate key"));
    CHECK(parse("{\"a\":1,\"b\":2,\"a\":1}", f, 16, &err, s) == -1);
    CHECK(parse("{\"a\":1,\"A\":2}", f, 16, &err, s) == 2); // keys are case-sensitive

    // a NUL-terminated copy must still be parseable when the buffer is exactly len bytes
    char exact[] = {'{', '"', 'a', '"', ':', '1', '}'};
    n = jl::parseObject(exact, sizeof(exact), f, 16, &err);
    CHECK(n == 1 && f[0].num == 1);
}

static void testHttp()
{
    // --- header end
    const char *req = "GET / HTTP/1.1\r\nHost: a\r\n\r\nBODY";
    CHECK(hl::findHeadEnd(req, strlen(req)) == (int)(strlen(req) - 4));
    CHECK(hl::findHeadEnd("GET / HTTP/1.1\r\nHost: a\r\n", 25) == -1);
    CHECK(hl::findHeadEnd("", 0) == -1);
    // resuming mid-terminator: the \r\n\r\n straddles two reads
    const char *two = "GET / HTTP/1.1\r\nHost: a\r\n\r\n";
    const size_t L = strlen(two);
    CHECK(hl::findHeadEnd(two, L - 2, 0) == -1);
    CHECK(hl::findHeadEnd(two, L, L - 2) == (int)L);

    // --- request line
    hl::RequestLine rl;
    const char *l1 = "GET /api/status?x=1&y=2 HTTP/1.1";
    CHECK(hl::parseRequestLine(l1, strlen(l1), rl));
    CHECK(strcmp(rl.method, "GET") == 0 && strcmp(rl.path, "/api/status") == 0 && strcmp(rl.query, "x=1&y=2") == 0 && rl.minor == 1);
    const char *l2 = "POST /api/config HTTP/1.0";
    CHECK(hl::parseRequestLine(l2, strlen(l2), rl) && rl.minor == 0 && rl.query[0] == '\0');
    const char *badl[] = {"GET", "GET /", "GET / HTTP/2.0", "GET / HTTP/1.2", "GET x HTTP/1.1", " / HTTP/1.1", "GET / HTTP/1.1 extra",
                          "GET /a\x01 HTTP/1.1", "GET /a\xff HTTP/1.1", "GET  HTTP/1.1"};
    for (const char *b : badl)
    {
        const bool ok = hl::parseRequestLine(b, strlen(b), rl);
        if (ok)
            printf("   request line accepted: %s\n", b);
        CHECK(!ok);
    }
    // overlong path / method
    std::string longPath = "GET /" + std::string(200, 'a') + " HTTP/1.1";
    CHECK(!hl::parseRequestLine(longPath.c_str(), longPath.size(), rl));
    std::string longMethod = std::string(20, 'G') + " / HTTP/1.1";
    CHECK(!hl::parseRequestLine(longMethod.c_str(), longMethod.size(), rl));

    // --- headers
    const char *hd = "Host: 2.0.0.101\r\ncontent-LENGTH:  42 \r\nContent-Type: application/json; charset=utf-8\r\nX-Empty:\r\n\r\n";
    char v[64];
    CHECK(hl::header(hd, strlen(hd), "Host", v, sizeof(v)) && strcmp(v, "2.0.0.101") == 0);
    CHECK(hl::header(hd, strlen(hd), "Content-Length", v, sizeof(v)) && strcmp(v, "42") == 0);
    CHECK(hl::header(hd, strlen(hd), "content-type", v, sizeof(v)) && strcmp(v, "application/json; charset=utf-8") == 0);
    CHECK(hl::header(hd, strlen(hd), "X-Empty", v, sizeof(v)) && strcmp(v, "") == 0);
    CHECK(!hl::header(hd, strlen(hd), "Origin", v, sizeof(v)));
    CHECK(!hl::header(hd, strlen(hd), "Hos", v, sizeof(v)));      // prefix of a name is not a match
    CHECK(!hl::header(hd, strlen(hd), "Host2", v, sizeof(v)));
    char small[6];
    CHECK(hl::header(hd, strlen(hd), "Host", small, sizeof(small)) && strcmp(small, "2.0.0") == 0); // truncated, terminated
    // a header named like the end of another must not match ("X-Host" vs "Host")
    const char *hd2 = "X-Host: evil\r\nHost: good\r\n\r\n";
    CHECK(hl::header(hd2, strlen(hd2), "Host", v, sizeof(v)) && strcmp(v, "good") == 0);
    // nothing after the blank line is read
    const char *hd3 = "A: 1\r\n\r\nHost: sneaky\r\n";
    CHECK(!hl::header(hd3, strlen(hd3), "Host", v, sizeof(v)));

    // --- numbers
    uint32_t u = 0;
    CHECK(hl::parseUint("0", u) && u == 0);
    CHECK(hl::parseUint("123456789", u) && u == 123456789);
    CHECK(!hl::parseUint("", u) && !hl::parseUint("-1", u) && !hl::parseUint("12a", u) && !hl::parseUint("1234567890", u) && !hl::parseUint(" 1", u));

    // --- Host header policy (DNS-rebinding guard)
    CHECK(hl::hostAllowed("2.0.0.101", "skyled-18a1"));
    CHECK(hl::hostAllowed("2.0.0.101:80", "skyled-18a1"));
    CHECK(hl::hostAllowed("192.168.1.5", "skyled-18a1"));
    CHECK(hl::hostAllowed("localhost", "skyled-18a1"));
    CHECK(hl::hostAllowed("skyled-18a1", "skyled-18a1"));
    CHECK(hl::hostAllowed("SkyLED-18A1.LOCAL", "skyled-18a1"));
    CHECK(hl::hostAllowed("skyled-18a1.local:80", "skyled-18a1"));
    CHECK(hl::hostAllowed("", "skyled-18a1")); // HTTP/1.0 client
    CHECK(!hl::hostAllowed("evil.example.com", "skyled-18a1"));
    CHECK(!hl::hostAllowed("evil.example.com:80", "skyled-18a1"));
    CHECK(!hl::hostAllowed("2.0.0.101.evil.com", "skyled-18a1"));
    CHECK(!hl::hostAllowed("skyled-18a1.evil.com", "skyled-18a1"));
    CHECK(!hl::hostAllowed("skyled-18a1.localx", "skyled-18a1"));
    CHECK(!hl::hostAllowed("skyled-18a2.local", "skyled-18a1"));
    CHECK(!hl::hostAllowed(":80", "skyled-18a1"));
    CHECK(!hl::hostAllowed("1.2.3", "skyled-18a1"));   // not a full dotted quad
    std::string longHost(100, 'a');
    CHECK(!hl::hostAllowed(longHost.c_str(), "skyled-18a1"));

    // --- Origin policy (CSRF guard)
    CHECK(hl::originMatchesHost("", "2.0.0.101"));                     // header absent
    CHECK(hl::originMatchesHost("http://2.0.0.101", "2.0.0.101"));
    CHECK(hl::originMatchesHost("HTTP://2.0.0.101", "2.0.0.101"));
    CHECK(hl::originMatchesHost("http://skyled-18a1.local", "skyled-18a1.local"));
    CHECK(!hl::originMatchesHost("http://evil.com", "2.0.0.101"));
    CHECK(!hl::originMatchesHost("null", "2.0.0.101"));
    CHECK(!hl::originMatchesHost("https://2.0.0.101", "2.0.0.101"));
    CHECK(!hl::originMatchesHost("http://2.0.0.101:8080", "2.0.0.101"));
    CHECK(!hl::originMatchesHost("http://2.0.0.1011", "2.0.0.101"));
}

// ---- ArtPollReply universe pages ---------------------------------------------
static void testArtPages()
{
    using namespace artpages;
    Page pages[kMaxUniverses];

    // Whatever the universes-per-output and first universe: every universe is listed exactly once,
    // in order, at most 4 to a page, and a page never crosses a 16-universe (sub-net) boundary.
    const uint16_t starts[] = {0, 1, 3, 4, 13, 14, 15, 16, 17, 28, 31, 32, 100, 255, 256, 32736, 32760, 32767};
    for (uint8_t upo = 1; upo <= 4; ++upo)
    {
        for (uint16_t start : starts)
        {
            const uint8_t total = universeCount(upo);
            CHECK(total == 8 * upo);
            const uint8_t n = build(start, upo, pages);
            CHECK(n >= (total + 3) / 4 && n <= kMaxUniverses);
            uint8_t covered = 0;
            bool ok = true;
            for (uint8_t p = 0; p < n; ++p)
            {
                const Page &pg = pages[p];
                ok = ok && pg.count >= 1 && pg.count <= kPortsPerPage && pg.firstUni == covered;
                for (uint8_t j = 0; j < pg.count; ++j)
                {
                    ok = ok && (address(start, pg.firstUni + j) >> 4) == (address(start, pg.firstUni) >> 4);
                    ok = ok && address(start, pg.firstUni + j) == (uint16_t)(address(start, pg.firstUni) + j);
                }
                covered = (uint8_t)(covered + pg.count);
            }
            CHECK(ok);
            CHECK(covered == total);
        }
    }

    // The common case: first universe 0, so every page is a clean group of four
    const uint8_t expectPages[5] = {0, 2, 4, 6, 8};
    for (uint8_t upo = 1; upo <= 4; ++upo)
    {
        const uint8_t n = build(0, upo, pages);
        CHECK(n == expectPages[upo]);
        bool four = true;
        for (uint8_t p = 0; p < n; ++p)
            four = four && pages[p].count == 4;
        CHECK(four);
    }

    // UPO 4 from universe 0 is universes 0..31 in 8 pages: the node lists them all
    build(0, 4, pages);
    CHECK(pages[0].firstUni == 0 && pages[7].firstUni == 28 && pages[7].count == 4);
    CHECK(address(0, 31) == 31);

    // Starting at 14 the 16-universe boundary splits a page: 14-15 | 16-19 | 20-21
    CHECK(build(14, 1, pages) == 3);
    CHECK(pages[0].firstUni == 0 && pages[0].count == 2);
    CHECK(pages[1].firstUni == 2 && pages[1].count == 4);
    CHECK(pages[2].firstUni == 6 && pages[2].count == 2);

    // Low nibble of the address is what a page carries per port (SwOut)
    CHECK((address(14, 0) & 0x0F) == 14 && (address(14, 2) & 0x0F) == 0);

    // The 15-bit Port-Address wraps instead of overflowing, and a page never holds the wrap
    CHECK(address(32767, 1) == 0);
    CHECK(build(32767, 1, pages) >= 3);
    CHECK(pages[0].count == 1);

    // Targeted ArtPoll: does a page overlap [bottom..top]? (bounds may arrive swapped)
    build(0, 4, pages);
    CHECK(inRange(0, pages[1], 5, 5));
    CHECK(inRange(0, pages[1], 7, 4));
    CHECK(inRange(0, pages[1], 0, 100));
    CHECK(!inRange(0, pages[1], 8, 100));
    CHECK(!inRange(0, pages[1], 0, 3));
    CHECK(inRange(0, pages[0], 0, 0) && !inRange(0, pages[1], 0, 0));
    CHECK(inRange(0, pages[7], 31, 31) && !inRange(0, pages[7], 32, 40));

    // Universes per output outside 1..4 is clamped, never overflows the page array
    CHECK(universeCount(0) == 8 && universeCount(9) == 32);
}

int main()
{
    testWriter();
    testParser();
    testHttp();
    testArtPages();
    printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
