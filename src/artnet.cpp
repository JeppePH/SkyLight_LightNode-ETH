#include "artnet.h"

// ---------- Ctor ----------
Artnet::Artnet()
    : packetSize(0),
      lastOpcode(0),
      lastSequence(0),
      lastUniverse(0),
      lastLength(0) {}

// ---------- Public: stop ----------
void Artnet::stop()
{
    Udp.stop();
    // Replies still waiting for their random delay belong to the old socket/address.
    // Subscribers are kept: after a live IP change they get the new address pushed to them.
    for (auto &p : pending)
        p.used = false;
}

// ---------- Public: begin ----------
void Artnet::begin()
{
    bool ok = Udp.begin(ARTNET_PORT);
    // QNEthernet's default receive queue holds ONE datagram and a newer one overwrites the older.
    // Packets that arrive together (MadMapper's ArtPoll + Art-Ext pair, a frame of up to 32 ArtDmx
    // universes) must all survive until the main loop has drained them.
    Udp.setReceiveQueueCapacity(kRxQueuePackets);
    Serial.printf("[ArtNet] UDP %s on %u\n", ok ? "listening" : "FAILED", (unsigned)ARTNET_PORT);

    if (!seeded)
    {
        // The reply delay must differ between nodes powered up in the same instant, and the
        // boot time alone is nearly identical across a rack: mix in the (unique) MAC.
        uint8_t m[6];
        Ethernet.macAddress(m);
        const uint32_t macPart = ((uint32_t)m[2] << 24) | ((uint32_t)m[3] << 16) | ((uint32_t)m[4] << 8) | m[5];
        randomSeed(micros() ^ macPart);
        seeded = true;
    }

    // Anyone subscribed (reply-on-change) learns about the new address / mapping
    notifyChanged();
}

// ---------- Public: identity ----------
void Artnet::setShortName(const char *s)
{
    if (!s)
        return;
    char tmp[sizeof(shortName)];
    strncpy(tmp, s, sizeof(tmp) - 1);
    tmp[sizeof(tmp) - 1] = '\0';
    if (strcmp(tmp, shortName) == 0)
        return;
    memcpy(shortName, tmp, sizeof(shortName));
    notifyChanged();
}
void Artnet::setLongName(const char *s)
{
    if (!s)
        return;
    char tmp[sizeof(longName)];
    strncpy(tmp, s, sizeof(tmp) - 1);
    tmp[sizeof(tmp) - 1] = '\0';
    if (strcmp(tmp, longName) == 0)
        return;
    memcpy(longName, tmp, sizeof(longName));
    notifyChanged();
}

// ---------- Public: mapping / status ----------
void Artnet::setStartUniverse(uint16_t u)
{
    if (u == startUniverse)
        return;
    startUniverse = u;
    notifyChanged();
}
void Artnet::setUniversesPerOutput(uint8_t n)
{
    const uint8_t v = (n < 1) ? 1 : n;
    if (v == upo)
        return;
    upo = v;
    notifyChanged();
}
void Artnet::setRefreshRate(uint16_t hz)
{
    if (hz == refreshHz)
        return;
    refreshHz = hz;
    notifyChanged();
}
void Artnet::setNodeReport(uint16_t code, const char *text)
{
    if (!text)
        text = "";
    if (code == reportCode && strncmp(text, reportText, sizeof(reportText) - 1) == 0)
        return;
    reportCode = code;
    strncpy(reportText, text, sizeof(reportText) - 1);
    reportText[sizeof(reportText) - 1] = '\0';
    notifyChanged();
}
void Artnet::setIndicatorMode(IndicatorMode m)
{
    if (m == indMode)
        return;
    indMode = m;
    notifyChanged();
}

// OUTi handles [start + i*UPO .. start + i*UPO + UPO-1]
int8_t Artnet::universeToPortIndex(uint16_t universe) const
{
    for (uint8_t i = 0; i < kNumPhysicalOutputs; ++i)
    {
        uint16_t base = startUniverse + i * upo;
        if (universe >= base && universe < (base + upo))
            return (int8_t)i;
    }
    return -1;
}

// Bit i set = output i got ArtDmx data within the last kActivityTimeoutMs
uint8_t Artnet::activityMask(uint32_t now) const
{
    uint8_t m = 0;
    for (uint8_t i = 0; i < kNumPhysicalOutputs; ++i)
        if (portSeen[i] && (now - portLastDataMs[i]) < kActivityTimeoutMs)
            m |= (uint8_t)(1u << i);
    return m;
}

// ---------- Public: periodic work ----------
void Artnet::notifyChanged()
{
    if (changeDirty)
        return; // a burst is already scheduled and will carry the latest state
    const uint32_t now = millis();
    const uint32_t earliest = lastChangeSentMs + kMinChangeIntervalMs;
    changeDueMs = ((int32_t)(now - earliest) < 0) ? earliest : now;
    changeDirty = true;
}

void Artnet::service()
{
    const uint32_t now = millis();

    // Output activity (GoodOutputA bit 7) turned on / timed out -> controllers should hear about it
    const uint8_t mask = activityMask(now);
    if (mask != lastActivityMask)
    {
        lastActivityMask = mask;
        notifyChanged();
    }

    // Answer ArtPolls whose random delay has run out
    for (auto &p : pending)
    {
        if (p.used && (int32_t)(now - p.dueMs) >= 0)
        {
            p.used = false;
            sendPollReply(p.to, p.targeted, p.bottom, p.top);
        }
    }

    // Reply-on-change (ArtPoll Flags bit 1): push the new state to every subscribed controller
    if (changeDirty && (int32_t)(now - changeDueMs) >= 0)
    {
        changeDirty = false;
        lastChangeSentMs = now;
        for (auto &s : subscribers)
        {
            if (!s.used)
                continue;
            if ((now - s.lastPollMs) > kSubscriberTimeoutMs)
            {
                s.used = false; // controller went away
                continue;
            }
            sendPollReply(s.ip);
        }
    }
}

// ---------- Public: read/process ----------
uint16_t Artnet::read()
{
    packetSize = Udp.parsePacket();
    if (packetSize == 0)
        return 0;

    if (packetSize > ARTNET_MAX_BUFFER)
    {
        // Drain to keep socket healthy
        Udp.read(packetBuffer, ARTNET_MAX_BUFFER);
        return 0;
    }

    Udp.read(packetBuffer, packetSize);
    remoteIP = Udp.remoteIP();
    remotePort = Udp.remotePort();

    // Header: "Art-Net\0" + OpCode (+ ProtVer). Nothing shorter than that is valid.
    if (packetSize < 12 || memcmp(packetBuffer, "Art-Net", 7) != 0 || packetBuffer[7] != 0x00)
    {
        return 0;
    }

    // OpCode (LE)
    uint16_t opcode = packetBuffer[8] | (packetBuffer[9] << 8);
    lastOpcode = opcode;

    if (opcode == ART_DMX)
    {
        if (packetSize < 18)
            return 0; // header incomplete

        // Seq @12, SubUni @14, Net @15
        lastSequence = packetBuffer[12];

        uint8_t uniLow = packetBuffer[14];
        uint8_t uniHigh = packetBuffer[15]; // 7-bit net in hi
        uint16_t universe = ((uniHigh & 0x7F) << 8) | uniLow;
        lastUniverse = universe;

        // Length (BE)
        uint16_t length = (uint16_t(packetBuffer[16]) << 8) | packetBuffer[17];
        if (length > 512)
            length = 512;
        if (18 + length > packetSize)
            return 0; // malformed
        lastLength = length;

        // This universe belongs to one of our outputs: that output now has live data
        int8_t port = universeToPortIndex(universe);
        if (port >= 0)
        {
            portSeen[(uint8_t)port] = true;
            portLastDataMs[(uint8_t)port] = millis();
        }

        if (artDmxCallback)
        {
            artDmxCallback(universe, length, lastSequence, packetBuffer + 18, remoteIP);
        }
        return ART_DMX;
    }
    else if (opcode == ART_POLL)
    {
        if (packetSize < 14)
            return 0; // spec: 14 bytes is the minimum valid ArtPoll
        handlePoll();
        return ART_POLL;
    }
    else if (opcode == ART_SYNC)
    {
        if (packetSize < 14)
            return 0;
        if (artSyncCallback)
            artSyncCallback(remoteIP);
        return ART_SYNC;
    }
    else if (opcode == ART_ADDRESS)
    {
        if (packetSize < 107)
            return 0; // ArtAddress is 107 bytes (Command is the last field)
        handleAddress();
        return ART_ADDRESS;
    }
    else if (opcode == ART_IPPROG)
    {
        if (packetSize < 30)
            return 0; // up to and including the gateway field
        handleIpProg();
        return ART_IPPROG;
    }

    return 0; // unsupported
}

// ---------- Private: ArtAddress ----------
// Layout: NetSwitch @12, BindIndex @13, PortName[18] @14, LongName[64] @32, SwIn[4] @96,
// SwOut[4] @100, SubSwitch @104, AcnPriority @105, Command @106.
//
// A name is only changed if its first byte is non-zero (null = ignore). Port-Address fields
// follow the spec: bit 7 set = program the low bits. A plain 0x00 should mean "reset to the
// physical switch setting", but this node has no switch for it (the first universe is a stored
// setting), and some controllers send 0x00 for "no change" - resetting the universe by
// accident would silently misroute a whole installation. So 0x00 is treated as no change.
//
// This node's universes are one linear block: OUT(i) = firstUniverse + i * UPO. ArtAddress
// can only address one page (BindIndex) of up to 4 ports, so the programmed Port-Address of that
// page's FIRST port is translated back into the block's first universe; SwOut[1..3] are ignored.
void Artnet::handleAddress()
{
    const uint8_t *b = packetBuffer;
    ArtAddressRequest req;
    bool any = false;

    // Printable-ASCII only; anything else is ignored as a whole rather than half-applied.
    auto cleanName = [](const uint8_t *src, size_t fieldLen, char *dst) -> bool
    {
        size_t n = 0;
        while (n < fieldLen - 1 && src[n])
        {
            if (src[n] < 0x20 || src[n] > 0x7E)
                return false;
            dst[n] = (char)src[n];
            n++;
        }
        dst[n] = '\0';
        return n > 0;
    };
    if (b[14] && cleanName(&b[14], 18, req.shortName) && strcmp(req.shortName, shortName) != 0)
    {
        req.setShortName = true;
        any = true;
    }
    if (b[32] && cleanName(&b[32], 64, req.longName) && strcmp(req.longName, longName) != 0)
    {
        req.setLongName = true;
        any = true;
    }

    // Port-Address of the page named by BindIndex (0 or 1 = root)
    Page pages[kNumPhysicalOutputs];
    const uint8_t nPages = buildPages(pages);
    const uint8_t bind = b[13];
    const uint8_t pageIdx = (bind <= 1) ? 0 : (uint8_t)(bind - 1);
    if (pageIdx < nPages)
    {
        const Page &pg = pages[pageIdx];
        const uint16_t cur = portAddress(pg.firstPort);
        uint8_t net = (cur >> 8) & 0x7F, sub = (cur >> 4) & 0x0F, uni = cur & 0x0F;
        bool touched = false;
        if (b[12] & 0x80)  { net = b[12] & 0x7F;  touched = true; }
        if (b[104] & 0x80) { sub = b[104] & 0x0F; touched = true; }
        if (b[100] & 0x80) { uni = b[100] & 0x0F; touched = true; }
        if (touched)
        {
            const int32_t pa = ((int32_t)net << 8) | ((int32_t)sub << 4) | uni;
            const int32_t first = pa - (int32_t)pg.firstPort * upo; // universe of OUT0
            // The whole block of 8 outputs must stay inside the 15-bit Port-Address space
            if (first >= 0 && first + (int32_t)kNumPhysicalOutputs * upo <= 0x8000 && first != startUniverse)
            {
                req.setStartUniverse = true;
                req.startUniverse = (uint16_t)first;
                any = true;
            }
        }
    }

    if (any && artAddressCallback)
        artAddressCallback(req);

    // Indicator commands are harmless, so they are never locked out
    switch (b[106])
    {
    case 0x02: setIndicatorMode(IND_NORMAL); break; // AcLedNormal
    case 0x03: setIndicatorMode(IND_MUTE);   break; // AcLedMute
    case 0x04: setIndicatorMode(IND_LOCATE); break; // AcLedLocate
    default: break; // merge / failsafe / direction / RDM commands do not apply to this node
    }

    // Spec: the node answers ArtAddress with a unicast ArtPollReply (all pages, no random delay)
    sendPollReply(remoteIP);
}

// ---------- Private: ArtIpProg ----------
// Layout: Command @14, ProgIp @16-19, ProgSm @20-23, ProgPort @24-25 (deprecated),
// DefaultGateway @26-29. Reply (34 bytes): ProgIp @16, ProgSm @20, Status @26 (bit 6 = DHCP),
// DefaultGateway @28.
void Artnet::handleIpProg()
{
    const uint8_t *b = packetBuffer;

    ArtIpProgRequest req;
    req.command = b[14];
    req.ip = IPAddress(b[16], b[17], b[18], b[19]);
    req.mask = IPAddress(b[20], b[21], b[22], b[23]);
    req.gw = IPAddress(b[26], b[27], b[28], b[29]);

    // Default: report what is in effect now (this is also the answer to an enquiry-only packet)
    IPAddress outIp = Ethernet.localIP();
    IPAddress outMask = Ethernet.subnetMask();
    IPAddress outGw = Ethernet.gatewayIP();
    if (artIpProgCallback)
        artIpProgCallback(req, outIp, outMask, outGw);

    uint8_t p[34] = {0};
    memcpy(&p[0], "Art-Net", 7);
    p[8] = (uint8_t)(ART_IPPROG_REPLY & 0xFF);
    p[9] = (uint8_t)(ART_IPPROG_REPLY >> 8);
    p[11] = 14; // protocol revision
    for (uint8_t i = 0; i < 4; ++i)
    {
        p[16 + i] = outIp[i];
        p[20 + i] = outMask[i];
        p[28 + i] = outGw[i];
    }
    // p[26] status: DHCP is never enabled on this node

    Udp.beginPacket(remoteIP, ARTNET_PORT); // unicast to whoever asked
    Udp.write(p, sizeof(p));
    Udp.endPacket();
}

// ---------- Private: ArtPoll handling ----------
// ArtPoll layout: Flags @12, DiagPriority @13, TargetPortAddressTop @14-15 (BE),
// TargetPortAddressBottom @16-17 (BE). Fields beyond the received length count as zero.
//   Flags bit 1 = send ArtPollReply whenever node conditions change
//   Flags bit 5 = targeted mode: only reply if subscribed to a Port-Address in [Bottom..Top]
void Artnet::handlePoll()
{
    const uint8_t flags = packetBuffer[12];
    const bool targeted = (flags & 0x20) != 0;
    uint16_t top = (packetSize >= 16) ? (uint16_t)(((uint16_t)packetBuffer[14] << 8) | packetBuffer[15]) : 0;
    uint16_t bottom = (packetSize >= 18) ? (uint16_t)(((uint16_t)packetBuffer[16] << 8) | packetBuffer[17]) : 0;
    top &= 0x7FFF;
    bottom &= 0x7FFF;

    if (targeted)
    {
        Page pages[kNumPhysicalOutputs];
        const uint8_t n = buildPages(pages);
        bool any = false;
        for (uint8_t i = 0; i < n && !any; ++i)
            any = pageInRange(pages[i], bottom, top);
        if (!any)
            return; // none of our Port-Addresses is in the requested range: stay silent
    }

    if (flags & 0x02)
        touchSubscriber(remoteIP);

    queueReply(remoteIP, targeted, bottom, top);
}

// Reply after a random delay of up to 1 s (spec: reduces packet bunching on big networks)
void Artnet::queueReply(IPAddress to, bool targeted, uint16_t bottom, uint16_t top)
{
    PendingReply *slot = nullptr;
    for (auto &p : pending)
    {
        if (p.used && p.to == to)
            return; // this controller is already going to get an answer
        if (!p.used && !slot)
            slot = &p;
    }
    if (!slot)
    {
        sendPollReply(to, targeted, bottom, top); // queue full (very busy network): answer now
        return;
    }
    slot->used = true;
    slot->to = to;
    slot->dueMs = millis() + (uint32_t)random(0, (long)kMaxReplyDelayMs + 1);
    slot->targeted = targeted;
    slot->bottom = bottom;
    slot->top = top;
}

void Artnet::touchSubscriber(IPAddress ip)
{
    const uint32_t now = millis();
    Subscriber *slot = nullptr;
    for (auto &s : subscribers)
    {
        if (s.used && s.ip == ip)
        {
            s.lastPollMs = now;
            return;
        }
        if (!s.used && !slot)
            slot = &s;
    }
    if (!slot)
    {
        // Full: replace the controller we have heard from least recently
        slot = &subscribers[0];
        for (auto &s : subscribers)
            if ((now - s.lastPollMs) > (now - slot->lastPollMs))
                slot = &s;
    }
    slot->used = true;
    slot->ip = ip;
    slot->lastPollMs = now;
}

// ---------- Private: ArtPollReply ----------
// Group the 8 outputs into reply pages (BindIndex 1..n): up to 4 ports per page, all in the same
// Net + Sub-Net because the reply only carries one NetSwitch/SubSwitch plus a low nibble per port.
uint8_t Artnet::buildPages(Page *pages) const
{
    uint8_t n = 0;
    for (uint8_t i = 0; i < kNumPhysicalOutputs; ++i)
    {
        if (n > 0)
        {
            Page &cur = pages[n - 1];
            if (cur.count < kPortsPerPage && (portAddress(cur.firstPort) >> 4) == (portAddress(i) >> 4))
            {
                cur.count++;
                continue;
            }
        }
        pages[n].firstPort = i;
        pages[n].count = 1;
        n++;
    }
    return n;
}

// Does any universe this page listens to fall in [bottom..top]? (a page covers its ports' whole UPO blocks)
bool Artnet::pageInRange(const Page &pg, uint16_t bottom, uint16_t top) const
{
    if (bottom > top)
    {
        const uint16_t t = bottom;
        bottom = top;
        top = t;
    }
    const uint32_t lo = portAddress(pg.firstPort);
    const uint32_t hi = (uint32_t)portAddress(pg.firstPort + pg.count - 1) + upo - 1;
    return lo <= top && hi >= bottom;
}

void Artnet::sendPollReply(IPAddress to, bool targeted, uint16_t bottom, uint16_t top)
{
    // Spec: ArtPollReply is UNICAST to the controller (broadcast is not allowed).
    Page pages[kNumPhysicalOutputs];
    const uint8_t nPages = buildPages(pages);
    const uint8_t active = activityMask(millis());

    replyCounter = (replyCounter + 1) % 10000; // NodeReport [nnnn]: one tick per answer
    bool first = true;
    for (uint8_t i = 0; i < nPages; ++i)
    {
        if (targeted && !pageInRange(pages[i], bottom, top))
            continue;
        if (!first)
        {
            // If the controller's MAC is not in our ARP table yet (right after boot or a re-address),
            // lwIP parks only ONE packet while it asks for it, and a newer packet replaces the older.
            // Give that ARP exchange ~1.5 ms to finish (keeping the stack running) so page 1
            // is not lost when page 2 follows immediately.
            const uint32_t t = micros();
            while ((uint32_t)(micros() - t) < 1500)
                Ethernet.loop();
        }
        first = false;
        sendPage(to, pages[i], (uint8_t)(i + 1), active);
    }
}

void Artnet::sendPage(IPAddress to, const Page &pg, uint8_t bindIndex, uint8_t activeMask)
{
    const IPAddress localIP = Ethernet.localIP();
    uint8_t mac6[6];
    Ethernet.macAddress(mac6);

    // Full-length reply, zero-filled so every field we don't use is clean.
    uint8_t p[239] = {0};

    // ID[8] + OpCode (OpPollReply 0x2100, little-endian)
    memcpy(&p[0], "Art-Net", 7);
    p[8] = 0x00;
    p[9] = 0x21;

    // IP address (first entry = most significant byte) and port (always 0x1936, little-endian)
    p[10] = localIP[0];
    p[11] = localIP[1];
    p[12] = localIP[2];
    p[13] = localIP[3];
    p[14] = 0x36;
    p[15] = 0x19;

    // Firmware revision
    p[16] = kArtFwVersionHi;
    p[17] = kArtFwVersionLo;

    // NetSwitch / SubSwitch: bits 14-8 / 7-4 of the page's first Port-Address
    const uint16_t firstPA = portAddress(pg.firstPort);
    p[18] = (uint8_t)((firstPA >> 8) & 0x7F);
    p[19] = (uint8_t)((firstPA >> 4) & 0x0F);

    // OEM (0xFFFF = development)
    p[20] = 0xFF;
    p[21] = 0xFF;

    // Status1: bits 7-6 indicator state (11 normal / 01 locate), bits 5-4 Port-Address authority
    // (10 = programmed by network or web browser: the first universe is set from the web UI).
    const uint8_t indicator = (indMode == IND_LOCATE) ? 0x1 : (indMode == IND_MUTE) ? 0x2 : 0x3;
    p[23] = (uint8_t)((indicator << 6) | (0x2 << 4));

    // ESTA manufacturer code (Lo, Hi): 0 = unset
    p[24] = 0x00;
    p[25] = 0x00;

    // ShortName[18] / LongName[64]
    memcpy(&p[26], shortName, strnlen(shortName, 17)); // p[] is zero-filled, so these stay terminated
    memcpy(&p[44], longName, strnlen(longName, 63));

    // NodeReport[64]: "#cccc [nnnn] text" (cccc = hex code from Table 3, nnnn = answer counter)
    char report[64];
    snprintf(report, sizeof(report), "#%04x [%04u] %s", (unsigned)reportCode, (unsigned)replyCounter, reportText);
    memcpy(&p[108], report, strnlen(report, 63));

    // NumPorts (max 4 per reply) and per-port arrays
    p[172] = 0x00;
    p[173] = pg.count;
    for (uint8_t i = 0; i < pg.count; ++i)
    {
        const uint8_t port = pg.firstPort + i;
        p[174 + i] = 0x80;                                // PortTypes: outputs DMX data from Art-Net
        p[178 + i] = 0x08;                                // GoodInput: input disabled
        p[182 + i] = ((activeMask >> port) & 1) ? 0x80 : 0; // GoodOutputA bit 7: data is being output
        p[190 + i] = (uint8_t)(portAddress(port) & 0x0F); // SwOut: low nibble of the Port-Address
        p[213 + i] = 0x80;                                // GoodOutputB bit 7: RDM disabled
    }

    p[194] = 100; // AcnPriority (unused: we don't convert to sACN)
    p[200] = 0x00; // Style: StNode

    // MAC, root device IP and bind index (1 = root; later pages are bound devices of the same node)
    memcpy(&p[201], mac6, 6);
    p[207] = localIP[0];
    p[208] = localIP[1];
    p[209] = localIP[2];
    p[210] = localIP[3];
    p[211] = bindIndex;

    // Status2: bit 0 = web browser configuration, bit 3 = 15-bit Port-Address.
    // (bit 1 clear = IP manually configured, bit 2 clear = not DHCP capable.)
    p[212] = 0x09;

    // RefreshRate: max ArtDmx rate in Hz this node can process (0-44 = plain DMX512 rate)
    p[226] = (uint8_t)(refreshHz >> 8);
    p[227] = (uint8_t)(refreshHz & 0xFF);

    Udp.beginPacket(to, ARTNET_PORT);
    Udp.write(p, sizeof(p));
    Udp.endPacket();
}

// ---------- Debug ----------
void Artnet::printPacketHeader()
{
    Serial.print(F("Packet size="));
    Serial.print(packetSize);
    Serial.print(F(" bytes, OpCode=0x"));
    Serial.print(lastOpcode, HEX);
    Serial.print(F(", From "));
    Serial.println(remoteIP);
    if (lastOpcode == ART_DMX)
    {
        Serial.print(F("  Universe="));
        Serial.print(lastUniverse);
        Serial.print(F(", Length="));
        Serial.print(lastLength);
        Serial.print(F(", Seq="));
        Serial.println(lastSequence);
    }
    else if (lastOpcode == ART_POLL)
    {
        Serial.println(F("  (ArtPoll)"));
    }
    else if (lastOpcode == ART_SYNC)
    {
        Serial.println(F("  (ArtSync)"));
    }
}

void Artnet::printPacketContent()
{
    Serial.println(F("Packet content (first 32 bytes):"));
    uint16_t n = (packetSize < 32) ? packetSize : 32;
    for (uint16_t i = 0; i < n; ++i)
    {
        if (packetBuffer[i] < 16)
            Serial.print('0');
        Serial.print(packetBuffer[i], HEX);
        Serial.print(' ');
    }
    if (packetSize > n)
        Serial.print(F("..."));
    Serial.println();
}
