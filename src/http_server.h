#pragma once
// Small NON-BLOCKING HTTP/1.1 server for the node's web UI and JSON API.
//
//  * poll() is called once per main-loop pass and only does what is ready: it never waits for a
//    slow client, so a half-open browser connection can no longer stall Art-Net / LED output
//    (the old server blocked up to 250 ms per read and up to 1 s in stop()).
//  * Up to kSlots connections at once; keep-alive is supported (the dashboard polls /api/status
//    over one connection instead of opening a new one per request).
//  * Requests: GET and POST with Content-Length (no chunked bodies); head <= 2 KB, body <= 1 KB.
//  * Idle / stalled connections are dropped on timeouts; the least-recently-used idle keep-alive
//    connection is evicted when a new client arrives and every slot is taken.
//
// The request parsing rules themselves live in httplite.h (unit-tested on the PC).

#include <Arduino.h>
#include <QNEthernet.h>

namespace http
{

enum Method : uint8_t
{
    GET,
    POST,
    OTHER
};

struct Request
{
    Method method;
    const char *path;      // "/api/status"
    const char *query;     // "" when absent
    const char *host;      // Host header, "" when absent
    const char *origin;    // Origin header, "" when absent
    const char *fetchSite; // Sec-Fetch-Site header, "" when absent
    bool json;             // Content-Type is application/json
    char *body;            // NUL-terminated and writable (the JSON parser edits it in place)
    size_t bodyLen;
    IPAddress remote;
};

struct Response
{
    uint16_t status = 200;
    const char *contentType = "application/json";
    const char *location = nullptr; // for 3xx
    bool noStore = true;            // Cache-Control: no-store (false = no-cache, for the static assets)

    // The body is EITHER a static (flash) block ...
    const char *staticBody = nullptr;
    size_t staticLen = 0;
    // ... OR built by the handler into this buffer (len bytes used, cap available)
    char *buf = nullptr;
    size_t cap = 0;
    size_t len = 0;
};

using Handler = void (*)(const Request &, Response &);

struct Route
{
    Method method;
    const char *path;
    Handler fn;
};

// Called before routing. Return false after filling `res` to refuse the request.
using Guard = bool (*)(const Request &, Response &);

// (Re)starts listening; drops every open connection (the address may have changed).
void begin(uint16_t port, const Route *routes, size_t count, Guard guard);
void end();
void poll(); // call every loop pass

// Convenience for handlers: {"ok":false,"error":"<msg>"} with the given status.
void jsonError(Response &res, uint16_t status, const char *msg);

} // namespace http
