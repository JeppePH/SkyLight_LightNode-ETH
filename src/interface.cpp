#include "interface.h"
#include "config.h"

using namespace qindesign::network;

static EthernetServer server(80);

// -------------- Helpers ---------------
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

// ---------------- Utilities ----------------
static String urlDecode(const String &in)
{
    String out;
    out.reserve(in.length());
    for (size_t i = 0; i < in.length(); ++i)
    {
        char c = in[i];
        if (c == '+')
        {
            out += ' ';
            continue;
        }
        if (c == '%' && i + 2 < in.length())
        {
            char h1 = in[i + 1], h2 = in[i + 2];
            auto hex = [](char h) -> int
            {
                if (h >= '0' && h <= '9')
                    return h - '0';
                if (h >= 'A' && h <= 'F')
                    return h - 'A' + 10;
                if (h >= 'a' && h <= 'f')
                    return h - 'a' + 10;
                return -1;
            };
            int v1 = hex(h1), v2 = hex(h2);
            if (v1 >= 0 && v2 >= 0)
            {
                out += char((v1 << 4) | v2);
                i += 2;
                continue;
            }
        }
        out += c;
    }
    return out;
}

// Values placed inside HTML attributes (names can contain quotes, &, <, >)
static String htmlEscape(const String &in)
{
    String out;
    out.reserve(in.length() + 8);
    for (unsigned i = 0; i < in.length(); ++i)
    {
        const char c = in[i];
        if (c == '&')
            out += "&amp;";
        else if (c == '<')
            out += "&lt;";
        else if (c == '>')
            out += "&gt;";
        else if (c == '"')
            out += "&quot;";
        else if (c == '\'')
            out += "&#39;";
        else
            out += c;
    }
    return out;
}

static void sendHtml(EthernetClient &client, const char *status, const String &body)
{
    client.print("HTTP/1.1 ");
    client.println(status);
    client.println("Content-Type: text/html; charset=utf-8");
    client.println("Connection: close");
    client.println();
    client.print(body);
}

static void send404(EthernetClient &client)
{
    sendHtml(client, "404 Not Found", "<!doctype html><html><body><h1>404 Not Found</h1></body></html>");
}

static void send204(EthernetClient &client)
{
    client.println("HTTP/1.1 204 No Content");
    client.println("Connection: close");
    client.println();
}

static const char htmlPage[] =
    R"HTML(<!DOCTYPE html>
<html><head><meta charset="utf-8"><title>%DEVNAME%</title>
<meta name="viewport" content="width=device-width, initial-scale=1">
<style>
 body{font-family:system-ui,-apple-system,Segoe UI,Roboto,Ubuntu,sans-serif;margin:2rem;max-width:760px}
 label{display:block;margin-top:1rem}
 input,select{padding:.5rem;font-size:1rem;width:100%;max-width:360px}
 input[type=checkbox]{width:auto;margin-right:.5rem;transform:scale(1.2)}
 .row{display:flex;gap:1rem;flex-wrap:wrap}
 .col{flex:1 1 320px}
 .card{padding:1rem;border:1px solid #ddd;border-radius:.5rem}
 .muted{color:#666;font-size:.95rem;margin:.4rem 0 0}
 .readonly{background:#f7f7f7}
 .info{background:#eef5ff;border:1px solid #b9d3f5;padding:.7rem 1rem;border-radius:.5rem;margin:1rem 0;line-height:1.5}
 .warn{background:#fff3cd;border:1px solid #e0c36a;padding:.7rem 1rem;border-radius:.5rem;margin:1rem 0;line-height:1.5}
</style></head>
<body>
<h1>%DEVNAME%</h1>
%BANNER%
<form action="/submit" method="get" class="card">
  <div class="row">
    <div class="col">
      <label for="ipbase"><b>Base IP (A.B.C.D)</b></label>
      <input id="ipbase" name="ipbase" value="%IP_BASE%" placeholder="e.g. 2.0.0.100">

      <div class="muted">
        The node's address is <b>Base IP + DIP&nbsp;1&ndash;4</b> on the last octet (offset 0&ndash;15),
        so the last octet of the base must be 1&ndash;239.
      </div>
      <label for="dipoff">Current DIP offset (read-only)</label>
      <input id="dipoff" class="readonly" value="%DIP_OFFSET%" readonly>

      <label for="assignedip">Assigned IP (read-only)</label>
      <input id="assignedip" class="readonly" value="%IP_ASSIGNED%" readonly>

      <label for="subnet">Subnet Mask</label>
      <input id="subnet" name="subnet" value="%SUBNET%">
      <label for="gateway">Gateway</label>
      <input id="gateway" name="gateway" value="%GATEWAY%">
      <div class="muted">0.0.0.0 = no gateway (normal for a closed Art-Net network).</div>
    </div>

    <div class="col">
      <label for="colororder">Color Order</label>
      <select id="colororder" name="colororder">
        <option value="GRB" %GRB_SELECTED%>GRB</option>
        <option value="RGB" %RGB_SELECTED%>RGB</option>
        <option value="BRG" %BRG_SELECTED%>BRG</option>
      </select>
      <div class="muted">Changing the color order restarts the node.</div>

      <label for="updateSpeed">Update Speed (Hz)</label>
      <input type="number" id="updateSpeed" name="updateSpeed" min="1" max="120" value="%UPDATE_SPEED%">

      <label for="startuni">First Universe (0 or 1)</label>
      <input type="number" id="startuni" name="startuni" min="0" max="32767" value="%START_UNI%">
      <div class="muted">
        Base universe for OUT0 &mdash; set to match the controller's numbering
        (<b>0</b> for 0-based, <b>1</b> for 1-based). The node then owns the local block
        <b>[First .. First + 8&times;UPO &minus; 1]</b>. Use the <i>same</i> value on every
        node; nodes are distinguished by IP, not by universe.
      </div>
    </div>
  </div>

  <div class="row">
    <div class="col">
      <label for="shortname">Art-Net short name (max 17)</label>
      <input id="shortname" name="shortname" maxlength="17" value="%SHORT_NAME%" placeholder="%DEFAULT_SHORT%">
      <label for="longname">Art-Net long name (max 63)</label>
      <input id="longname" name="longname" maxlength="63" value="%LONG_NAME%" placeholder="%DEFAULT_LONG%">
      <div class="muted">Shown in controllers such as MadMapper. Leave blank for the default.</div>
    </div>
    <div class="col">
      <label for="remoteprog"><input type="hidden" name="remoteprog" value="0">
        <input type="checkbox" id="remoteprog" name="remoteprog" value="1" %REMOTE_CHECKED%>
        <b>Allow remote programming</b></label>
      <div class="muted">
        Lets an Art-Net controller change this node's <b>IP address</b> (ArtIpProg) and its
        <b>names and first universe</b> (ArtAddress). A remote IP change is applied live and rolls back
        after 60&nbsp;s unless a controller reaches the node on the new address. Untick to make the node
        ignore all of it. (Ignored anyway in SAFE mode; the &ldquo;locate&rdquo; flash command always works.)
      </div>
    </div>
  </div>

  <p class="muted">
    A changed IP / mask / gateway is applied immediately and <b>must be confirmed</b> from the new address
    within 60&nbsp;s &mdash; otherwise the node reverts to the previous settings by itself.
  </p>
  <input type="submit" value="Save">
</form>

</body></html>)HTML";

// ------------- Page builders ---------------
static String buildBanner()
{
    String b;
    if (netTxnPending())
    {
        b += "<div class='warn'><b>Network change pending.</b> You reached the node on its new address, so it works. ";
        b += "<a href='/confirm'><b>Confirm it now</b></a> &mdash; otherwise it reverts to the previous settings in ";
        b += String(netTxnSecondsLeft());
        b += " s.</div>";
    }
    b += (configSource == CFG_SAFE_DEFAULTS) ? "<div class='warn'>" : "<div class='info'>";
    b += "<b>" + deviceName() + "</b> &middot; <a href='http://" + deviceHostname() + ".local/'>" + deviceHostname() + ".local</a>";
    b += " &middot; MAC " + macToString(mac);
    b += "<br>Config: " + String(configSourceName());
    if (configSource == CFG_SAFE_DEFAULTS)
        b += "<br><b>Saving here overwrites the stored config.</b> Power-cycle without the button to return to it.";
    b += "<br>Address in use: <b>" + ipToString(Ethernet.localIP()) + "</b> / " + ipToString(Ethernet.subnetMask());
    b += "</div>";
    return b;
}

static void serveConfigPage(EthernetClient &client)
{
    String s(htmlPage);

    IPAddress assigned = assignedFromBaseAndOffset(baseIP, dipOffset);

    s.replace("%DEVNAME%", deviceName());
    s.replace("%BANNER%", buildBanner());
    s.replace("%IP_BASE%", ipToString(baseIP));
    s.replace("%DIP_OFFSET%", String((int)dipOffset));
    s.replace("%IP_ASSIGNED%", ipToString(assigned));

    s.replace("%SUBNET%", ipToString(subnetMask));
    s.replace("%GATEWAY%", ipToString(gateway));
    s.replace("%UPDATE_SPEED%", String(updateSpeed));
    s.replace("%START_UNI%", String(startUniverse));

    s.replace("%SHORT_NAME%", htmlEscape(customShortName));
    s.replace("%LONG_NAME%", htmlEscape(customLongName));
    s.replace("%DEFAULT_SHORT%", htmlEscape(deviceName()));
    s.replace("%DEFAULT_LONG%", htmlEscape(deviceName() + " - 8 x Art-Net Outputs"));
    s.replace("%REMOTE_CHECKED%", remoteProgEnabled ? "checked" : "");

    s.replace("%GRB_SELECTED%", (colorOrder == "GRB") ? "selected" : "");
    s.replace("%RGB_SELECTED%", (colorOrder == "RGB") ? "selected" : "");
    s.replace("%BRG_SELECTED%", (colorOrder == "BRG") ? "selected" : "");

    sendHtml(client, "200 OK", s);
}

static void sendError(EthernetClient &client, const String &msg)
{
    String h = "<!doctype html><html><head><meta charset='utf-8'><title>Not saved</title></head><body>"
               "<h1>Not saved</h1><p>";
    h += msg;
    h += "</p><p>Nothing was changed.</p><p><a href='/'>Back</a></p></body></html>";
    sendHtml(client, "400 Bad Request", h);
}

// -------------- /submit ---------------
static void handleSubmit(EthernetClient &client, const String &query)
{
    // Start from the live values; only fields present in the query change.
    IPAddress nBase = baseIP, nMask = subnetMask, nGw = gateway;
    String nOrder = colorOrder;
    long nHz = updateSpeed, nStart = startUniverse;
    String nShort = customShortName, nLong = customLongName;
    bool nRemote = remoteProgEnabled;
    String err;

    int start = 0;
    const int qlen = (int)query.length();
    while (start < qlen)
    {
        int amp = query.indexOf('&', start);
        if (amp < 0)
            amp = qlen;
        String pair = query.substring(start, amp);
        int eq = pair.indexOf('=');
        if (eq > 0)
        {
            String key = urlDecode(pair.substring(0, eq));
            String val = urlDecode(pair.substring(eq + 1));

            if (key == "ipbase")
            {
                if (!stringToIP(val, nBase))
                    err += "Base IP is not a valid address (use four numbers 0-255, e.g. 2.0.0.100). ";
            }
            else if (key == "subnet")
            {
                if (!stringToIP(val, nMask))
                    err += "Subnet mask is not a valid address (e.g. 255.0.0.0). ";
            }
            else if (key == "gateway")
            {
                val.trim();
                if (val.length() == 0)
                    nGw = IPAddress(0, 0, 0, 0);
                else if (!stringToIP(val, nGw))
                    err += "Gateway is not a valid address (use 0.0.0.0 for none). ";
            }
            else if (key == "colororder")
            {
                nOrder = val;
            }
            else if (key == "updateSpeed")
            {
                nHz = val.toInt();
            }
            else if (key == "startuni")
            {
                nStart = val.toInt();
            }
            else if (key == "shortname")
            {
                val.trim();
                nShort = val;
            }
            else if (key == "longname")
            {
                val.trim();
                nLong = val;
            }
            else if (key == "remoteprog")
            {
                nRemote = (val == "1"); // the form sends 0, then 1 as well when the box is ticked
            }
        }
        start = amp + 1;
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
        Serial.print("[Web] rejected: ");
        Serial.println(err);
        sendError(client, err);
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
    if (netChanged)
        netTxnBegin(nBase, nMask, nGw); // applied live by the main loop; persisted only once confirmed
    configSave();                       // runtime fields now; network fields only if/when confirmed
    if (runtimeChanged)
        gRuntimeApplyRequested = true;
    if (orderChanged)
        gRestartRequested = true;

    const IPAddress predicted = assignedFromBaseAndOffset(baseIP, dipOffset);

    String target = "/";
    int waitMs = 1500;
    if (netChanged)
    {
        target = "http://" + ipToString(predicted) + "/confirm";
        waitMs = 4000;
    }
    else if (orderChanged)
    {
        waitMs = 8000;
    }

    String h = "<!doctype html><html><head><meta charset='utf-8'><title>Saved</title>";
    h += "<script>setTimeout(function(){location.href='" + target + "';}," + String(waitMs) + ");</script></head><body>";
    h += "<h1>Settings saved</h1>";
    if (netChanged)
    {
        h += "<p>The node is moving to <b>" + ipToString(predicted) + "</b> (mask " + ipToString(nMask) + "). ";
        h += "This page opens the new address in a few seconds and confirms it.</p>";
        h += "<p><b>If the new address can't be reached within 60&nbsp;s, the node automatically reverts to its previous "
             "network settings.</b> Make sure this computer is on the new subnet.</p>";
    }
    if (orderChanged)
        h += "<p>The color order change restarts the node.</p>";
    if (!netChanged && !orderChanged)
        h += "<p>Applied.</p>";
    h += "</body></html>";
    sendHtml(client, "200 OK", h);
    client.flush();

    if (netChanged)
        gNetApplyRequested = true; // main loop re-addresses ~300 ms from now, after the response is out
}

// -------------- HTTP routing ---------------
void setupWebServer()
{
    server.begin();
    Serial.print("Web server is at ");
    Serial.println(Ethernet.localIP());
}

void stopWebServer()
{
    server.end();
    delay(50);
}

void handleWebServer()
{
    EthernetClient client = server.available();
    if (!client)
        return;

    client.setTimeout(250);
    Serial.println("Client connected");

    // 1) Read request line: "GET /path?query HTTP/1.1"
    String reqLine = client.readStringUntil('\n');
    reqLine.trim(); // drop trailing \r
    Serial.println(reqLine);

    // 2) Drain headers
    while (client.connected())
    {
        String h = client.readStringUntil('\n');
        if (h == "\r" || h.length() == 0)
            break;
    }

    // 3) Basic parse
    int sp1 = reqLine.indexOf(' ');
    int sp2 = reqLine.indexOf(' ', sp1 + 1);
    if (sp1 <= 0 || sp2 <= sp1)
    {
        client.stop();
        Serial.println("Bad request line");
        return;
    }
    String method = reqLine.substring(0, sp1);
    String path = reqLine.substring(sp1 + 1, sp2);

    if (method != "GET")
    {
        client.stop();
        Serial.println("Non-GET -> close");
        return;
    }

    // Split path/query
    String pathname = path;
    String query;
    int qpos = path.indexOf('?');
    if (qpos >= 0)
    {
        pathname = path.substring(0, qpos);
        query = path.substring(qpos + 1);
    }

    // Route
    if (pathname == "/" || pathname == "/index.html")
    {
        serveConfigPage(client);
    }
    else if (pathname == "/submit")
    {
        handleSubmit(client, query);
    }
    else if (pathname == "/confirm")
    {
        // Reaching this page from the NEW address proves the new network settings work.
        const bool wasPending = netTxnPending();
        if (wasPending)
            netTxnConfirm();

        String h = "<!doctype html><html><head><meta charset='utf-8'><title>Confirmed</title>"
                   "<script>setTimeout(function(){location.href='/';},2000);</script></head><body>";
        h += wasPending ? "<h1>Network change confirmed</h1><p>The new settings are now saved.</p>"
                        : "<h1>Nothing to confirm</h1><p>No network change is pending.</p>";
        h += "</body></html>";
        sendHtml(client, "200 OK", h);
    }
    else if (pathname == "/favicon.ico")
    {
        send204(client);
    }
    else
    {
        send404(client);
    }

    delay(1);
    client.stop();
    Serial.println("Client disconnected");
}
