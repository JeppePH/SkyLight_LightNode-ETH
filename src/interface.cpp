// Web UI + JSON API of the node.
//
//   GET  /                 the single-page UI (web/index.html, embedded in webpage.h)
//   GET  /app.css, /app.js its assets
//   GET  /api/status       live state (polled by the dashboard once a second)
//   GET  /api/config       the editable settings
//   POST /api/config       change settings (JSON, only the fields that are present). A network change is
//                          confirmed from the new address within 60 s, or, with "keep":true, saved at once
//   POST /api/confirm      confirm a pending network change (commit-confirm)
//   POST /api/identify     {"on":true,"seconds":60} flashes the status LEDs so the node can be found
//   POST /api/restart      restart the node
//   GET  /confirm          old bookmark: redirects to /#confirm
//
// Every state change is a POST with a JSON body. That plus the Host / Origin / Sec-Fetch-Site checks in
// guard() stops a web page you happen to have open from reprogramming the node behind your back (CSRF,
// DNS rebinding). The server itself (http_server.cpp) never blocks the main loop.
//
// tools/web_mock_server.py mimics this API for working on the UI without flashing; keep them in step.

#include "interface.h"

#include <string.h>

#include "artnet.h"
#include "config.h"
#include "http_server.h"
#include "httplite.h"
#include "jsonlite.h"
#include "status.h"
#include "webpage.h"

using namespace qindesign::network;
using http::Request;
using http::Response;

extern Artnet artnet; // main.cpp

// ---------------------------------------------------------------- helpers
static IPAddress assignedFromBaseAndOffset(const IPAddress &base, int off)
{
    IPAddress ip = base;
    int last = (int)base[3] + (off & 0x0F);
    if (last < 1)
        last = 1;
    if (last > 254)
        last = 254;
    ip[3] = (uint8_t)last;
    return ip;
}

static bool isZeroIp(const IPAddress &ip)
{
    return ip[0] == 0 && ip[1] == 0 && ip[2] == 0 && ip[3] == 0;
}

// "Identify": flash the status LEDs for a while, then stop by itself
static uint32_t sIdentifyUntil = 0;

static void identifyService()
{
    if (sIdentifyUntil && (int32_t)(millis() - sIdentifyUntil) >= 0)
    {
        sIdentifyUntil = 0;
        if (artnet.indicatorMode() == IND_LOCATE)
            artnet.setIndicatorMode(IND_NORMAL);
    }
}

static void sendJson(Response &res, jl::Writer &w)
{
    if (!w.ok())
    {
        http::jsonError(res, 500, "Response too large");
        return;
    }
    res.contentType = "application/json";
    res.len = w.size();
}

// ---------------------------------------------------------------- guard
static bool guard(const Request &req, Response &res)
{
    if (!hl::hostAllowed(req.host, deviceHostname().c_str()))
    {
        http::jsonError(res, 403, "Unexpected Host header");
        return false;
    }
    if (req.method == http::POST)
    {
        if (!req.json)
        {
            http::jsonError(res, 415, "POST bodies must be application/json");
            return false;
        }
        if (!hl::originMatchesHost(req.origin, req.host) ||
            (req.fetchSite[0] && !hl::ieq(req.fetchSite, "same-origin")))
        {
            http::jsonError(res, 403, "Cross-site request refused");
            return false;
        }
    }
    return true;
}

// ---------------------------------------------------------------- static assets
static void serveAsset(Response &res, const char *type, const char *body, size_t len)
{
    res.contentType = type;
    res.staticBody = body;
    res.staticLen = len;
    res.noStore = false; // revalidate each time, so a new firmware's UI shows up at once
}
static void hIndex(const Request &, Response &res) { serveAsset(res, "text/html; charset=utf-8", kPageHtml, kPageHtmlLen); }
static void hCss(const Request &, Response &res) { serveAsset(res, "text/css; charset=utf-8", kPageCss, kPageCssLen); }
static void hJs(const Request &, Response &res) { serveAsset(res, "text/javascript; charset=utf-8", kPageJs, kPageJsLen); }

static void hConfirmRedirect(const Request &, Response &res)
{
    res.status = 302;
    res.location = "/#confirm";
    res.contentType = "text/plain; charset=utf-8";
    res.len = 0;
}

// ---------------------------------------------------------------- GET /api/status
static void hStatus(const Request &, Response &res)
{
    NodeStatus st;
    collectNodeStatus(st);

    const uint32_t leds = st.ledsPerOutput;
    const uint32_t frameUs = leds * 30u + 300u; // 24 bits x 1.25 us per LED + 300 us reset
    const uint32_t maxHz = 1000000u / frameUs;

    static const char *const kRecovery[] = {"none", "safe", "factory"};
    char fw[56];
    snprintf(fw, sizeof(fw), "%u.%u (built %s)", (unsigned)kArtFwVersionHi, (unsigned)kArtFwVersionLo,
             fwBuildStamp());

    jl::Writer w(res.buf, res.cap);
    w.beginObject();

    w.beginObject("node");
    w.str("name", deviceName().c_str());
    w.str("hostname", deviceHostname().c_str());
    w.str("mac", macToString(mac).c_str());
    w.str("fw", fw);
    w.unum("uptime", millis() / 1000UL);
    w.str("config", configSourceName());
    w.boolean("defaults", configSource == CFG_FACTORY_DEFAULTS);
    w.boolean("safe", configSource == CFG_SAFE_DEFAULTS);
    w.str("recovery", kRecovery[st.recovery <= 2 ? st.recovery : 0]);
    w.unum("dip", st.dip);
    w.boolean("remote", remoteProgEnabled);
    w.endObject();

    w.beginObject("net");
    w.str("ip", ipToString(Ethernet.localIP()).c_str());
    w.str("mask", ipToString(Ethernet.subnetMask()).c_str());
    w.str("gw", ipToString(Ethernet.gatewayIP()).c_str());
    w.str("base", ipToString(baseIP).c_str());
    w.unum("offset", dipOffset);
    w.boolean("link", st.linkUp);
    w.num("mbps", st.linkUp ? Ethernet.linkSpeed() : 0);
    w.boolean("pending", netTxnPending());
    w.unum("secs", netTxnSecondsLeft());
    w.boolean("byArtnet", st.txnByArtnet);
    w.endObject();

    const IPAddress ctl = artnet.lastRemote();
    w.beginObject("out");
    w.unum("mode", st.mode);
    w.unum("upo", st.upo);
    w.unum("first", startUniverse);
    w.unum("ports", 8);
    w.unum("leds", leds);
    w.unum("hz", updateSpeed);
    w.unum("maxHz", maxHz);
    w.unum("active", artnet.outputActivity());
    w.boolean("locate", artnet.indicatorMode() == IND_LOCATE);
    w.unum("shown", st.latchCount);
    w.unum("skipped", st.latchSkipped);
    w.unum("dmx", st.dmxPackets);
    w.unum("polls", st.pollCount);
    w.num("lastDmx", st.lastDmxAgeMs == 0xFFFFFFFFu ? -1L : (long)st.lastDmxAgeMs);
    w.str("controller", isZeroIp(ctl) ? "" : ipToString(ctl).c_str());
    w.endObject();

    w.endObject();
    sendJson(res, w);
}

// ---------------------------------------------------------------- GET /api/config
static void hConfigGet(const Request &, Response &res)
{
    jl::Writer w(res.buf, res.cap);
    w.beginObject();
    w.str("ipbase", ipToString(baseIP).c_str());
    w.str("subnet", ipToString(subnetMask).c_str());
    w.str("gateway", ipToString(gateway).c_str());
    w.str("colororder", colorOrder.c_str());
    w.unum("updateSpeed", updateSpeed);
    w.unum("startuni", startUniverse);
    w.str("shortname", customShortName.c_str());
    w.str("longname", customLongName.c_str());
    w.boolean("remoteprog", remoteProgEnabled);
    w.str("defaultShort", deviceName().c_str());
    w.str("defaultLong", (deviceName() + " - 8 x Art-Net Outputs").c_str());
    w.endObject();
    sendJson(res, w);
}

// ---------------------------------------------------------------- POST /api/config
static void rejectConfig(Response &res, const String &why)
{
    Serial.print("[Web] config rejected: ");
    Serial.println(why);
    http::jsonError(res, 400, why.c_str());
}

static void hConfigPost(const Request &req, Response &res)
{
    jl::Field f[16];
    const char *perr = nullptr;
    const int n = jl::parseObject(req.body, req.bodyLen, f, 16, &perr);
    if (n < 0)
    {
        rejectConfig(res, String("Bad JSON: ") + (perr ? perr : "?"));
        return;
    }

    // Start from the live values; only fields present in the request change.
    IPAddress nBase = baseIP, nMask = subnetMask, nGw = gateway;
    String nOrder = colorOrder;
    long nHz = updateSpeed, nStart = startUniverse;
    String nShort = customShortName, nLong = customLongName;
    bool nRemote = remoteProgEnabled;
    bool keep = false; // save a network change right away instead of waiting for a confirmation
    String err;

    for (int i = 0; i < n && err.length() == 0; ++i)
    {
        const jl::Field &fl = f[i];
        const char *k = fl.key;
        const bool isStr = (fl.type == jl::Type::Str);

        if (!strcmp(k, "ipbase"))
        {
            if (!isStr || !stringToIP(fl.str, nBase))
                err = "Base IP is not a valid address (use four numbers 0-255, e.g. 2.0.0.100).";
        }
        else if (!strcmp(k, "subnet"))
        {
            if (!isStr || !stringToIP(fl.str, nMask))
                err = "Subnet mask is not a valid address (e.g. 255.0.0.0).";
        }
        else if (!strcmp(k, "gateway"))
        {
            String g = isStr ? String(fl.str) : String();
            g.trim();
            if (!isStr)
                err = "Gateway must be text (use 0.0.0.0 for none).";
            else if (g.length() == 0)
                nGw = IPAddress(0, 0, 0, 0);
            else if (!stringToIP(g, nGw))
                err = "Gateway is not a valid address (use 0.0.0.0 for none).";
        }
        else if (!strcmp(k, "colororder"))
        {
            if (!isStr)
                err = "Color order must be GRB, RGB or BRG.";
            else
                nOrder = fl.str;
        }
        else if (!strcmp(k, "updateSpeed"))
        {
            if (fl.type != jl::Type::Int)
                err = "Update speed must be a whole number of Hz.";
            else
                nHz = fl.num;
        }
        else if (!strcmp(k, "startuni"))
        {
            if (fl.type != jl::Type::Int)
                err = "First universe must be a whole number.";
            else
                nStart = fl.num;
        }
        else if (!strcmp(k, "shortname") || !strcmp(k, "longname"))
        {
            if (!isStr)
            {
                err = String(k) + " must be text.";
            }
            else
            {
                String v = fl.str;
                v.trim();
                (k[0] == 's' ? nShort : nLong) = v;
            }
        }
        else if (!strcmp(k, "remoteprog"))
        {
            if (fl.type != jl::Type::Bool)
                err = "remoteprog must be true or false.";
            else
                nRemote = fl.flag;
        }
        else if (!strcmp(k, "keep"))
        {
            if (fl.type != jl::Type::Bool)
                err = "keep must be true or false.";
            else
                keep = fl.flag;
        }
        else
        {
            err = String("Unknown field '") + k + "'.";
        }
    }

    const char *why = nullptr;
    if (err.length() == 0)
    {
        if (!validateNetwork(nBase, nMask, nGw, &why))
            err = why;
        else if (!validateRuntime(nOrder, nHz, nStart, &why))
            err = why;
        else if (!validateName(nShort, 17, &why))
            err = String("Short name: ") + why;
        else if (!validateName(nLong, 63, &why))
            err = String("Long name: ") + why;
    }
    if (err.length() > 0)
    {
        rejectConfig(res, err);
        return;
    }

    const bool netChanged = (nBase != baseIP) || (nMask != subnetMask) || (nGw != gateway);
    const bool orderChanged = (nOrder != colorOrder);
    const bool runtimeChanged = ((uint16_t)nHz != updateSpeed) || ((uint16_t)nStart != startUniverse) ||
                                (nShort != customShortName) || (nLong != customLongName);

    colorOrder = nOrder;
    updateSpeed = (uint16_t)nHz;
    startUniverse = (uint16_t)nStart;
    customShortName = nShort;
    customLongName = nLong;
    remoteProgEnabled = nRemote;
    // A network change is applied live by the main loop and normally persisted only once it is confirmed
    // from the new address (commit-confirm). With "keep" it is persisted at once instead: for a node that is
    // being set up for ANOTHER network that this computer cannot reach, so nothing could ever confirm it.
    // (A node that ends up unreachable is recovered with Safe mode / Factory reset, see the README.)
    const bool kept = netChanged && keep;
    if (netChanged)
    {
        netTxnBegin(nBase, nMask, nGw);
        if (kept)
            netTxnConfirm(); // saves everything, the new network included
    }
    if (!kept)
        configSave(); // runtime fields now; network fields only if/when confirmed
    if (runtimeChanged)
        gRuntimeApplyRequested = true;
    if (orderChanged)
        gRestartRequested = true;

    const IPAddress predicted = assignedFromBaseAndOffset(baseIP, dipOffset);
    const String predictedStr = ipToString(predicted);
    Serial.printf("[Web] config saved%s%s%s%s\n", netChanged ? " | network change -> " : "",
                  netChanged ? predictedStr.c_str() : "", kept ? " (kept without confirmation)" : "",
                  orderChanged ? " | restart for color order" : "");

    jl::Writer w(res.buf, res.cap);
    w.beginObject().boolean("ok", true).boolean("net", netChanged).boolean("restart", orderChanged && !netChanged);
    w.boolean("kept", kept);
    w.boolean("runtime", runtimeChanged);
    w.str("newIp", predictedStr.c_str());
    w.str("newUrl", (String("http://") + predictedStr + "/#confirm").c_str());
    w.endObject();
    sendJson(res, w);

    if (netChanged)
        gNetApplyRequested = true; // the main loop re-addresses ~300 ms from now, after this response is out
}

// ---------------------------------------------------------------- POST /api/confirm, /api/identify, /api/restart
static void hConfirm(const Request &, Response &res)
{
    // Reaching the node on its NEW address and asking for this proves the new network settings work.
    const bool was = netTxnPending();
    if (was)
    {
        netTxnConfirm();
        Serial.println("[Web] network change confirmed - settings saved.");
    }
    jl::Writer w(res.buf, res.cap);
    w.beginObject().boolean("ok", true).boolean("confirmed", was).endObject();
    sendJson(res, w);
}

static void hIdentify(const Request &req, Response &res)
{
    jl::Field f[4];
    const char *perr = nullptr;
    const int n = jl::parseObject(req.body, req.bodyLen, f, 4, &perr);
    if (n < 0)
    {
        http::jsonError(res, 400, (String("Bad JSON: ") + (perr ? perr : "?")).c_str());
        return;
    }
    const jl::Field *on = jl::find(f, n, "on");
    if (!on || on->type != jl::Type::Bool)
    {
        http::jsonError(res, 400, "\"on\" (true/false) is required.");
        return;
    }
    long secs = 60;
    const jl::Field *sf = jl::find(f, n, "seconds");
    if (sf)
    {
        if (sf->type != jl::Type::Int || sf->num < 1 || sf->num > 600)
        {
            http::jsonError(res, 400, "\"seconds\" must be 1-600.");
            return;
        }
        secs = sf->num;
    }

    if (on->flag)
    {
        sIdentifyUntil = millis() + (uint32_t)secs * 1000UL;
        if (sIdentifyUntil == 0)
            sIdentifyUntil = 1;
        artnet.setIndicatorMode(IND_LOCATE);
    }
    else
    {
        sIdentifyUntil = 0;
        if (artnet.indicatorMode() == IND_LOCATE)
            artnet.setIndicatorMode(IND_NORMAL);
    }
    jl::Writer w(res.buf, res.cap);
    w.beginObject().boolean("ok", true).boolean("locate", artnet.indicatorMode() == IND_LOCATE).endObject();
    sendJson(res, w);
}

static void hRestart(const Request &, Response &res)
{
    if (netTxnPending())
    {
        http::jsonError(res, 409, "A network change is waiting for confirmation. Confirm it (or let it roll back) first.");
        return;
    }
    Serial.println("[Web] restart requested.");
    gRestartRequested = true; // the main loop restarts after this response has drained
    jl::Writer w(res.buf, res.cap);
    w.beginObject().boolean("ok", true).endObject();
    sendJson(res, w);
}

// ---------------------------------------------------------------- routing
static const http::Route kRoutes[] = {
    {http::GET, "/", hIndex},
    {http::GET, "/index.html", hIndex},
    {http::GET, "/app.css", hCss},
    {http::GET, "/app.js", hJs},
    {http::GET, "/confirm", hConfirmRedirect},
    {http::GET, "/api/status", hStatus},
    {http::GET, "/api/config", hConfigGet},
    {http::POST, "/api/config", hConfigPost},
    {http::POST, "/api/confirm", hConfirm},
    {http::POST, "/api/identify", hIdentify},
    {http::POST, "/api/restart", hRestart},
};

void setupWebServer()
{
    http::begin(80, kRoutes, sizeof(kRoutes) / sizeof(kRoutes[0]), guard);
    Serial.print("Web server is at ");
    Serial.println(Ethernet.localIP());
}

void stopWebServer()
{
    http::end();
}

void handleWebServer()
{
    http::poll();
    identifyService();
}
