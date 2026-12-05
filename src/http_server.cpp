#include "http_server.h"

#include <new>

#include "httplite.h"
#include "jsonlite.h"

using namespace qindesign::network;

namespace http
{
namespace
{

constexpr uint8_t kSlots = 6;
constexpr size_t kRxCap = 3072;   // request head + body
constexpr size_t kMaxHead = 2048; // request line + headers
constexpr size_t kMaxBody = 1024;
constexpr size_t kTxCap = 2304;   // dynamic response body
constexpr size_t kHdrCap = 448;   // response head
constexpr uint32_t kRequestMs = 8000;    // first byte of a request -> complete request
constexpr uint32_t kIdleMs = 5000;       // open connection, nothing in flight
constexpr uint32_t kWriteStallMs = 5000; // no progress while sending
constexpr uint32_t kEvictIdleMs = 1000;  // an idle connection this old may be dropped for a newcomer
constexpr uint8_t kMaxRequestsPerConn = 100;

enum State : uint8_t
{
    FREE,
    READ,
    WRITE
};

struct Slot
{
    EthernetClient c;
    State st = FREE;
    uint32_t lastActive = 0; // last time bytes moved
    uint32_t reqStart = 0;   // first byte of the request being read
    uint16_t rxLen = 0;
    uint16_t searched = 0; // how much of rx was already searched for the end of the head
    int16_t headEnd = -1;  // index just past the blank line, once seen
    bool headParsed = false;
    bool sentContinue = false;
    bool expect100 = false;
    bool keepAlive = false; // the CURRENT request asked for keep-alive
    uint32_t contentLen = 0;
    uint8_t served = 0;
    // response state
    bool respKeepAlive = false;
    size_t hdrLen = 0, hdrOff = 0;
    const char *body = nullptr;
    size_t bodyLen = 0, bodyOff = 0;
    char rx[kRxCap];
    char hdr[kHdrCap];
    char tx[kTxCap];
};

EthernetServer sServer;
Slot *sSlots = nullptr;
const Route *sRoutes = nullptr;
size_t sRouteCount = 0;
Guard sGuard = nullptr;
bool sListening = false;
uint16_t sPort = 80;
bool sWanted = false; // begin() called and end() not: the self-healing retry in poll() only runs then
uint32_t sNextListenTry = 0;

// SO_REUSEADDR matters: connections we just closed (a re-address, a restart of the server) linger on
// port 80 for a while, and a plain listen() on a port that still has a closing connection fails.
bool startListening()
{
    sServer.end();
    sListening = sServer.beginWithReuse(sPort);
    return sListening;
}

const char *statusText(uint16_t s)
{
    switch (s)
    {
    case 200: return "OK";
    case 204: return "No Content";
    case 302: return "Found";
    case 400: return "Bad Request";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 408: return "Request Timeout";
    case 409: return "Conflict";
    case 411: return "Length Required";
    case 413: return "Payload Too Large";
    case 415: return "Unsupported Media Type";
    case 431: return "Request Header Fields Too Large";
    case 500: return "Internal Server Error";
    case 501: return "Not Implemented";
    case 503: return "Service Unavailable";
    default: return "OK";
    }
}

void release(Slot &s)
{
    if (s.c)
        s.c.close(); // never stop(): that waits (up to 1 s) for the TCP close to finish
    s.c = EthernetClient();
    s.st = FREE;
    s.rxLen = 0;
    s.searched = 0;
    s.headEnd = -1;
    s.headParsed = false;
    s.sentContinue = false;
    s.expect100 = false;
    s.served = 0;
}

void resetForNextRequest(Slot &s, uint32_t now)
{
    // keep any bytes of a pipelined next request
    const size_t used = (size_t)s.headEnd + s.contentLen;
    size_t left = (s.rxLen > used) ? (s.rxLen - used) : 0;
    if (left)
        memmove(s.rx, s.rx + used, left);
    s.rxLen = (uint16_t)left;
    s.searched = 0;
    s.headEnd = -1;
    s.headParsed = false;
    s.sentContinue = false;
    s.expect100 = false;
    s.contentLen = 0;
    s.lastActive = now;
    s.reqStart = now;
    s.st = READ;
}

// Builds the response head into s.hdr and arms the writer.
void startResponse(Slot &s, const Response &r, bool keepAlive, uint32_t now)
{
    const bool noBody = (r.status == 204);
    const char *body = r.staticBody ? r.staticBody : r.buf;
    const size_t blen = noBody ? 0 : (r.staticBody ? r.staticLen : r.len);

    char loc[128] = "";
    if (r.location)
        snprintf(loc, sizeof(loc), "Location: %s\r\n", r.location);

    const int n = snprintf(s.hdr, sizeof(s.hdr),
                           "HTTP/1.1 %u %s\r\n"
                           "Content-Type: %s\r\n"
                           "Content-Length: %u\r\n"
                           "Cache-Control: %s\r\n"
                           "X-Content-Type-Options: nosniff\r\n"
                           "X-Frame-Options: DENY\r\n"
                           "Referrer-Policy: no-referrer\r\n"
                           "Content-Security-Policy: default-src 'self'\r\n"
                           "%s"
                           "Connection: %s\r\n"
                           "%s"
                           "\r\n",
                           (unsigned)r.status, statusText(r.status), r.contentType, (unsigned)blen,
                           r.noStore ? "no-store" : "no-cache", loc, keepAlive ? "keep-alive" : "close",
                           keepAlive ? "Keep-Alive: timeout=5\r\n" : "");
    s.hdrLen = (n > 0 && (size_t)n < sizeof(s.hdr)) ? (size_t)n : 0;
    s.hdrOff = 0;
    s.body = body;
    s.bodyLen = blen;
    s.bodyOff = 0;
    s.respKeepAlive = keepAlive;
    s.st = WRITE;
    s.lastActive = now;
}

void respondError(Slot &s, uint16_t status, const char *msg, uint32_t now, bool closeAfter = true)
{
    Response r;
    r.buf = s.tx;
    r.cap = kTxCap;
    jsonError(r, status, msg);
    startResponse(s, r, !closeAfter, now);
}

const Route *findRoute(const char *path, Method m, bool &pathKnown)
{
    pathKnown = false;
    for (size_t i = 0; i < sRouteCount; ++i)
    {
        if (strcmp(sRoutes[i].path, path) == 0)
        {
            pathKnown = true;
            if (sRoutes[i].method == m)
                return &sRoutes[i];
        }
    }
    return nullptr;
}

// Head is complete: validate it and learn how much body to wait for. False = an error response was queued.
bool parseHead(Slot &s, uint32_t now)
{
    s.rx[s.rxLen] = '\0';
    const char *eol = (const char *)memchr(s.rx, '\n', (size_t)s.headEnd);
    if (!eol)
    {
        respondError(s, 400, "Malformed request", now);
        return false;
    }
    size_t lineLen = (size_t)(eol - s.rx);
    if (lineLen && s.rx[lineLen - 1] == '\r')
        --lineLen;

    hl::RequestLine rl;
    if (!hl::parseRequestLine(s.rx, lineLen, rl))
    {
        respondError(s, 400, "Malformed request line", now);
        return false;
    }

    const char *hdrs = eol + 1;
    const size_t hlen = (size_t)(s.rx + s.headEnd - hdrs);
    char v[64];

    if (hl::header(hdrs, hlen, "Transfer-Encoding", v, sizeof(v)))
    {
        respondError(s, 501, "Chunked requests are not supported", now);
        return false;
    }

    const bool isPost = (strcmp(rl.method, "POST") == 0);
    s.contentLen = 0;
    if (hl::header(hdrs, hlen, "Content-Length", v, sizeof(v)))
    {
        uint32_t cl = 0;
        if (!hl::parseUint(v, cl))
        {
            respondError(s, 400, "Bad Content-Length", now);
            return false;
        }
        if (cl > kMaxBody || (size_t)s.headEnd + cl > kRxCap - 1)
        {
            respondError(s, 413, "Request body too large", now);
            return false;
        }
        s.contentLen = cl;
    }
    else if (isPost)
    {
        respondError(s, 411, "Content-Length required", now);
        return false;
    }

    s.keepAlive = (rl.minor == 1) && s.served < kMaxRequestsPerConn;
    if (hl::header(hdrs, hlen, "Connection", v, sizeof(v)) && hl::ieq(v, "close"))
        s.keepAlive = false;
    s.expect100 = hl::header(hdrs, hlen, "Expect", v, sizeof(v)) && hl::ieq(v, "100-continue");

    s.headParsed = true;
    return true;
}

void dispatch(Slot &s, uint32_t now)
{
    // These live in static storage: dispatch is never re-entered and the Request only has to
    // outlive the handler call, so the slot (and the stack) stay small.
    static hl::RequestLine rl;
    static char host[64], origin[96], fsite[24], ctype[48];

    const char *eol = (const char *)memchr(s.rx, '\n', (size_t)s.headEnd);
    size_t lineLen = (size_t)(eol - s.rx);
    if (lineLen && s.rx[lineLen - 1] == '\r')
        --lineLen;
    hl::parseRequestLine(s.rx, lineLen, rl); // validated by parseHead
    const char *hdrs = eol + 1;
    const size_t hlen = (size_t)(s.rx + s.headEnd - hdrs);

    host[0] = origin[0] = fsite[0] = ctype[0] = '\0';
    hl::header(hdrs, hlen, "Host", host, sizeof(host));
    hl::header(hdrs, hlen, "Origin", origin, sizeof(origin));
    hl::header(hdrs, hlen, "Sec-Fetch-Site", fsite, sizeof(fsite));
    hl::header(hdrs, hlen, "Content-Type", ctype, sizeof(ctype));

    Request req;
    req.method = (strcmp(rl.method, "GET") == 0) ? GET : (strcmp(rl.method, "POST") == 0) ? POST : OTHER;
    req.path = rl.path;
    req.query = rl.query;
    req.host = host;
    req.origin = origin;
    req.fetchSite = fsite;
    req.json = hl::istarts(ctype, "application/json") && (ctype[16] == '\0' || ctype[16] == ';' || ctype[16] == ' ');
    req.body = s.rx + s.headEnd;
    req.bodyLen = s.contentLen;
    req.remote = s.c.remoteIP();

    // NUL-terminate the body in place, preserving the first byte of any pipelined next request
    const size_t endIdx = (size_t)s.headEnd + s.contentLen;
    const char saved = s.rx[endIdx];
    s.rx[endIdx] = '\0';

    Response res;
    res.buf = s.tx;
    res.cap = kTxCap;

    bool handled = false;
    if (sGuard && !sGuard(req, res))
    {
        handled = true; // the guard filled in the refusal
    }
    else
    {
        bool known = false;
        const Route *rt = findRoute(req.path, req.method, known);
        if (rt)
        {
            rt->fn(req, res);
            handled = true;
        }
        else
        {
            jsonError(res, known ? 405 : 404, known ? "Method not allowed" : "Not found");
            handled = true;
        }
    }
    (void)handled;

    s.rx[endIdx] = saved;
    ++s.served;
    startResponse(s, res, s.keepAlive && res.status != 413 && res.status != 501, now);
}

void stepRead(Slot &s, uint32_t now)
{
    // 1) take whatever bytes have arrived
    const int avail = s.c.available();
    if (avail > 0)
    {
        const size_t space = kRxCap - 1 - s.rxLen;
        if (space == 0)
        {
            respondError(s, 431, "Request too large", now);
            return;
        }
        const int n = s.c.read((uint8_t *)s.rx + s.rxLen, (size_t)avail < space ? (size_t)avail : space);
        if (n > 0)
        {
            if (s.rxLen == 0)
                s.reqStart = now;
            s.rxLen += (uint16_t)n;
            s.lastActive = now;
        }
    }
    else if (!s.c.connected() && s.rxLen == 0)
    {
        release(s); // the peer closed an idle connection
        return;
    }

    // 2) nothing in flight: idle timeout
    if (s.rxLen == 0)
    {
        if ((uint32_t)(now - s.lastActive) > kIdleMs)
            release(s);
        return;
    }

    // 3) request in progress
    if ((uint32_t)(now - s.reqStart) > kRequestMs)
    {
        release(s); // too slow
        return;
    }

    if (s.headEnd < 0)
    {
        s.headEnd = (int16_t)hl::findHeadEnd(s.rx, s.rxLen, s.searched);
        s.searched = s.rxLen;
        if (s.headEnd < 0)
        {
            if (s.rxLen > kMaxHead)
                respondError(s, 431, "Request headers too large", now);
            return;
        }
        if ((size_t)s.headEnd > kMaxHead)
        {
            respondError(s, 431, "Request headers too large", now);
            return;
        }
    }
    if (!s.headParsed && !parseHead(s, now))
        return;

    if ((size_t)s.rxLen < (size_t)s.headEnd + s.contentLen)
    {
        if (s.expect100 && !s.sentContinue)
        {
            s.sentContinue = true;
            static const char kCont[] = "HTTP/1.1 100 Continue\r\n\r\n";
            s.c.write((const uint8_t *)kCont, sizeof(kCont) - 1);
        }
        return; // wait for the rest of the body
    }
    dispatch(s, now);
}

void stepWrite(Slot &s, uint32_t now)
{
    bool progressed = false;

    if (s.hdrOff < s.hdrLen)
    {
        const int room = s.c.availableForWrite();
        if (room > 0)
        {
            const size_t w = (size_t)room < (s.hdrLen - s.hdrOff) ? (size_t)room : (s.hdrLen - s.hdrOff);
            const size_t done = s.c.write((const uint8_t *)s.hdr + s.hdrOff, w);
            s.hdrOff += done;
            progressed |= (done > 0);
        }
    }
    if (s.hdrOff >= s.hdrLen && s.bodyOff < s.bodyLen)
    {
        const int room = s.c.availableForWrite();
        if (room > 0)
        {
            const size_t w = (size_t)room < (s.bodyLen - s.bodyOff) ? (size_t)room : (s.bodyLen - s.bodyOff);
            const size_t done = s.c.write((const uint8_t *)s.body + s.bodyOff, w);
            s.bodyOff += done;
            progressed |= (done > 0);
        }
    }

    if (progressed)
        s.lastActive = now;

    if (s.hdrOff >= s.hdrLen && s.bodyOff >= s.bodyLen)
    {
        s.c.flush();
        if (s.respKeepAlive)
            resetForNextRequest(s, now);
        else
            release(s); // close() hands the rest of the send buffer to lwIP, which finishes it in the background
        return;
    }
    if ((uint32_t)(now - s.lastActive) > kWriteStallMs)
        release(s); // the client stopped reading
}

Slot *freeSlot(uint32_t now)
{
    Slot *oldest = nullptr;
    for (uint8_t i = 0; i < kSlots; ++i)
    {
        Slot &s = sSlots[i];
        if (s.st == FREE)
            return &s;
        // idle keep-alive / silent connection that nobody is waiting on
        if (s.st == READ && s.rxLen == 0 && (uint32_t)(now - s.lastActive) >= kEvictIdleMs)
            if (!oldest || (uint32_t)(now - s.lastActive) > (uint32_t)(now - oldest->lastActive))
                oldest = &s;
    }
    if (oldest)
        release(*oldest);
    return oldest;
}

} // namespace

// ------------------------------------------------------------------ public
void jsonError(Response &res, uint16_t status, const char *msg)
{
    res.status = status;
    res.contentType = "application/json";
    res.staticBody = nullptr;
    res.noStore = true;
    jl::Writer w(res.buf, res.cap);
    w.beginObject().boolean("ok", false).str("error", msg).endObject();
    res.len = w.ok() ? w.size() : 0;
}

void begin(uint16_t port, const Route *routes, size_t count, Guard guard)
{
    sRoutes = routes;
    sRouteCount = count;
    sGuard = guard;

    if (!sSlots)
        sSlots = new (std::nothrow) Slot[kSlots];
    if (!sSlots)
    {
        Serial.println("[Web] out of memory for the connection slots - web UI disabled");
        return;
    }
    for (uint8_t i = 0; i < kSlots; ++i)
        release(sSlots[i]); // the address may have changed: old connections are meaningless now

    sPort = port;
    sWanted = true;
    sNextListenTry = millis() + 1000;
    if (!startListening())
        Serial.println("[Web] could not listen on the HTTP port - will keep retrying");
}

void end()
{
    sWanted = false;
    sServer.end();
    sListening = false;
    if (sSlots)
        for (uint8_t i = 0; i < kSlots; ++i)
            release(sSlots[i]);
}

void poll()
{
    if (!sSlots || !sWanted)
        return;
    const uint32_t now = millis();
    if (!sListening)
    {
        if ((int32_t)(now - sNextListenTry) >= 0) // self-heal if listening ever failed
        {
            sNextListenTry = now + 1000;
            if (startListening())
                Serial.println("[Web] listening again");
        }
        return;
    }

    // New connections: only accept when a slot is available (accept() cannot hand one back)
    for (uint8_t guardLoop = 0; guardLoop < kSlots; ++guardLoop)
    {
        Slot *s = freeSlot(now);
        if (!s)
            break;
        EthernetClient c = sServer.accept();
        if (!c)
            break;
        c.setConnectionTimeoutEnabled(false);
        s->c = c;
        s->st = READ;
        s->rxLen = 0;
        s->searched = 0;
        s->headEnd = -1;
        s->headParsed = false;
        s->sentContinue = false;
        s->expect100 = false;
        s->contentLen = 0;
        s->served = 0;
        s->lastActive = now;
        s->reqStart = now;
    }

    for (uint8_t i = 0; i < kSlots; ++i)
    {
        Slot &s = sSlots[i];
        if (s.st == READ)
            stepRead(s, now);
        if (s.st == WRITE) // a request completed above is answered in the same pass
            stepWrite(s, now);
    }
}

} // namespace http
