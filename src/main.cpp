// main.cpp
#include <Arduino.h>
#include <SD.h>
#include <OctoWS2811.h>

#include "hardware2_3.h"
#include "config.h"
#include "artnet.h"
#include "interface.h"
#include "status.h"

// ================== PARAMETERS / CONSTANTS ==================
// Base universe for OUT0 is the runtime config var `startUniverse` (config.cpp): the
// 0-vs-1 numbering base, the same on every node. The node owns the local universe block
// [startUniverse, startUniverse + kNumOutputs*UPO). Nodes are distinguished by IP (the
// controller unicasts each node's universes to its IP), so universes may repeat per node.
#define CHANNELS_PER_UNI 510              // 170 RGB pixels
#define CHANNELS_PER_LED 3
#define LEDS_PER_UNI (CHANNELS_PER_UNI / CHANNELS_PER_LED) // 170

// ================== GLOBAL STATE ==================
Artnet artnet;
OctoWS2811 *leds = nullptr;

static uint8_t gUniversesPerOut = 1;          // DIP 7–8 (1..4)
static uint16_t gLedsPerStrip = LEDS_PER_UNI; // = 170 * gUniversesPerOut

// DMA buffers sized for worst case: 4 segments × 170 px × 8 outs × 3 bytes
DMAMEM int displayMemory[(LEDS_PER_UNI * 4 * kNumOutputs * 3) / 4 + 32];
int drawingMemory[(LEDS_PER_UNI * 4 * kNumOutputs * 3) / 4 + 32];

int test_brightness = 100; // for test patterns

static inline uint8_t scaleTest(uint8_t v) {
    return (uint16_t(v) * test_brightness) / 255;
}

// Mode & latch
enum RunMode : uint8_t
{
    MODE_ART_TIMED = 0,
    MODE_ART_SYNC = 1,
    MODE_TEST_WHITE = 2,
    MODE_TEST_RAINBOW = 3
};
static RunMode gMode = MODE_ART_SYNC;
static volatile bool gGotArtSync = false;
static volatile bool gFrameDirty = false;
static unsigned long lastLatchMs = 0;
static uint32_t gLatchCount = 0; // frames pushed to the LEDs (used by the BENCH refresh-rate test)
static uint32_t gLatchSkipped = 0; // latches deferred because the LEDs were still transmitting the last frame
static uint32_t gDmxPackets = 0; // ArtDmx packets mapped to an output (web dashboard)
static uint32_t gPollCount = 0;  // ArtPoll packets received (web dashboard)

static bool gLinkUp = false;
static uint32_t gLastLinkCheckMs = 0;
static uint32_t gLastArtNetMs = 0;          // last time a DMX frame arrived
static const uint32_t kArtNetTimeoutMs = 3000; // conn LED off after 3s no data
static uint32_t pollLedTimer = 0;
static const uint16_t pollLedDurationMs = 200;

// ================== BOOT RECOVERY (button held at power-up) ==================
//   hold  < 1 s   : ignored (normal boot)
//   hold 1–10 s   : SAFE    - saved config ignored (NOT erased); defaults + DIP offset are used
//   hold 10–20 s  : FACTORY - saved config erased; defaults + DIP offset are used
//   hold > 20 s   : treated as a stuck button, ignored (so a jammed button can't wipe config)
// The action is decided when the button is released. Status LED: off <1 s,
// slow blink = SAFE armed, fast blink = FACTORY armed.
enum BootRecovery : uint8_t
{
    RECOVERY_NONE = 0,
    RECOVERY_SAFE,
    RECOVERY_FACTORY
};
static BootRecovery gRecovery = RECOVERY_NONE;

static const uint32_t kRecoverySafeMs = 1000;
static const uint32_t kRecoveryFactoryMs = 10000;
static const uint32_t kRecoveryStuckMs = 20000;

static BootRecovery checkBootRecovery()
{
    buttonInit();
    delay(20); // let the pull-up settle before sampling
    Serial.printf("[Button] pin %u raw=%d pressed=%d\n",
                  (unsigned)PIN_BUTTON, (int)digitalRead(PIN_BUTTON), (int)buttonPressed());
    if (!buttonPressed())
        return RECOVERY_NONE;

    const uint32_t t0 = millis();
    uint32_t lastPressedMs = t0;
    uint32_t releasedSince = 0;
    for (;;)
    {
        const uint32_t now = millis();
        if (buttonPressed())
        {
            lastPressedMs = now;
            releasedSince = 0;
        }
        else
        {
            if (!releasedSince)
                releasedSince = now;
            if (now - releasedSince >= 50) // released for 50 ms = debounced release
                break;
        }

        const uint32_t held = now - t0;
        if (held > kRecoveryStuckMs)
        {
            ledWrite(PIN_LED_STATUS, false);
            Serial.println("[Recovery] button held > 20 s - treating as stuck, booting normally");
            return RECOVERY_NONE;
        }

        bool on = false;
        if (held >= kRecoveryFactoryMs)
            on = (now / 100) & 1; // fast blink: FACTORY armed
        else if (held >= kRecoverySafeMs)
            on = (now / 500) & 1; // slow blink: SAFE armed
        ledWrite(PIN_LED_STATUS, on);
        delay(5);
    }

    ledWrite(PIN_LED_STATUS, false);
    const uint32_t held = lastPressedMs - t0;
    BootRecovery r = RECOVERY_NONE;
    if (held >= kRecoveryFactoryMs)
        r = RECOVERY_FACTORY;
    else if (held >= kRecoverySafeMs)
        r = RECOVERY_SAFE;

    Serial.printf("[Recovery] button held %lu ms -> %s\n", (unsigned long)held,
                  r == RECOVERY_FACTORY ? "FACTORY reset" : r == RECOVERY_SAFE ? "SAFE mode" : "ignored (too short)");

    if (r != RECOVERY_NONE)
    {
        // Acknowledge: all three LEDs on for 1 s
        ledWrite(PIN_LED_STATUS, true);
        ledWrite(PIN_LED_DMX, true);
        ledWrite(PIN_LED_POLL, true);
        delay(1000);
        ledWrite(PIN_LED_STATUS, false);
        ledWrite(PIN_LED_DMX, false);
        ledWrite(PIN_LED_POLL, false);
    }
    return r;
}

// ================== HELPERS ==================
static inline int octoIndex(uint8_t out, uint16_t pixelInStrip)
{
    // OctoWS2811_imxrt uses sequential layout: strip i = [i*stripLen .. (i+1)*stripLen)
    return (int)out * gLedsPerStrip + pixelInStrip;
}

static int octoConfigFromColorOrder(const String &order)
{
    int cfg = WS2811_800kHz;
    if (order == "RGB")
        cfg |= WS2811_RGB;
    else if (order == "BRG")
        cfg |= WS2811_BRG;
    else
        cfg |= WS2811_GRB; // default
    return cfg;
}

static void initOcto()
{
    if (leds)
    {
        delete leds;
        leds = nullptr;
    }
    // Force IOMUXC pad mux to GPIO (ALT5) for all data pins before begin().
    // OctoWS2811::begin() writes the GPIO direction register directly without
    // calling pinMode(), so pins whose mux isn't in GPIO mode silently won't drive.
    for (uint8_t i = 0; i < kNumOutputs; ++i)
        pinMode(kDataPins[i], OUTPUT);

    int cfg = octoConfigFromColorOrder(colorOrder);
    leds = new OctoWS2811(gLedsPerStrip, displayMemory, drawingMemory, cfg, kNumOutputs, (byte *)kDataPins);
    leds->begin();

    // ---- Make the LED refresh immune to Ethernet-induced timing jitter ----
    // OctoWS2811 clocks the WS281x bits with a scatter-gather DMA whose completion ISR must refill the
    // bit buffer within ~400 us; if it is late the data line is left high for that chunk and the strip
    // flashes WHITE for one frame. The library attaches that ISR at the default priority (128), the same
    // as QNEthernet's ENET interrupt and others, so with the network streaming the refill occasionally
    // loses the race - which is exactly why the flicker appears only with Art-Net running and never on
    // the local test patterns. Raise every eDMA channel IRQ above the networking/USB interrupts so the
    // LED refill always preempts them. The ISR is only a few microseconds, so this starves nothing.
    for (uint8_t ch = 0; ch < 16; ++ch)
        NVIC_SET_PRIORITY(IRQ_DMA_CH0 + ch, 16);

    leds->show();
}

// ---- Remote (Art-Net) programming state ----
// An ArtIpProg change is confirmed by a controller reaching the node on its NEW address
// (an ArtPoll / ArtDmx / ArtAddress from an address in the new subnet), the Art-Net equivalent of
// opening /confirm in the web UI. Otherwise it rolls back after kNetConfirmMs like any other change.
static bool gTxnByArtnet = false; // the pending network change came from ArtIpProg
static bool gTxnApplied = false;  // ...and has actually been applied to the interface

// One-off events (name programmed, change rejected...) are shown in the NodeReport for a few seconds.
static uint32_t sEventUntil = 0;
static uint16_t sEventCode = RC_POWER_OK;
static char sEventText[48] = "";

static void refreshNodeReport(); // (below)

static void reportEvent(uint16_t code, const char *text)
{
    sEventCode = code;
    strncpy(sEventText, text, sizeof(sEventText) - 1);
    sEventText[sizeof(sEventText) - 1] = '\0';
    sEventUntil = millis() + 8000;
    if (sEventUntil == 0)
        sEventUntil = 1;
    refreshNodeReport();
}

// What the node tells controllers about its state (ArtPollReply NodeReport "#cccc [nnnn] text").
// Cheap and de-duplicated inside Artnet, so it is fine to call whenever the state may have changed.
static void refreshNodeReport()
{
    if (sEventUntil)
    {
        if ((int32_t)(millis() - sEventUntil) < 0)
        {
            artnet.setNodeReport(sEventCode, sEventText);
            return;
        }
        sEventUntil = 0;
    }
    if (netTxnPending())
        artnet.setNodeReport(RC_POWER_OK, gTxnByArtnet ? "IP change UNCONFIRMED - poll the new IP"
                                                       : "IP change UNCONFIRMED - open /confirm");
    else if (configSource == CFG_SAFE_DEFAULTS)
        artnet.setNodeReport(RC_POWER_OK, "SAFE MODE - saved config ignored");
    else if (gRecovery == RECOVERY_FACTORY && configSource == CFG_FACTORY_DEFAULTS)
        artnet.setNodeReport(RC_FACTORY_RES, "Factory reset - running on defaults");
    else if (configSource == CFG_FACTORY_DEFAULTS)
        artnet.setNodeReport(RC_POWER_OK, "OK - factory defaults");
    else
        artnet.setNodeReport(RC_POWER_OK, "OK");
}

static void initArtnet()
{
    artnet.stop();  // close any existing socket before rebinding
    artnet.begin(); // Ethernet is already up via QNEthernet

    artnet.setStartUniverse(startUniverse);          // per-node base universe for OUT0
    artnet.setUniversesPerOutput(gUniversesPerOut);  // keep poll-reply + tracking in sync
    artnet.setRefreshRate((uint16_t)updateSpeed);    // max frame rate we process

    // One identity everywhere: SkyLED-AB12 (from the MAC) = Art-Net names = mDNS name = page title
    artnet.setShortName(artShortName().c_str());
    artnet.setLongName(artLongName().c_str());
    refreshNodeReport();
}

static void initNetwork()
{
    // stopWebServer();
    // Ethernet.end();
    // delay(1000);

    // Bring up Ethernet (QNEthernet supports this overload)
    IPAddress dns(0, 0, 0, 0);
    if (MDNS)
        MDNS.end(); // re-registered below once the interface has its new address
    Ethernet.setHostname(deviceName().c_str());
    Ethernet.begin(mac, staticIP, dns, gateway, subnetMask);

    if (!Ethernet.waitForLocalIP(3000))
    {
        Serial.println("[Net] No local IP after 3s");
    }

    // mDNS (must come after Ethernet.begin): reach the node as http://skyled-ab12.local
    if (MDNS.begin(deviceHostname().c_str()))
    {
        MDNS.addService("_http", "_tcp", 80);
        Serial.printf("[Net] mDNS: %s.local\n", deviceHostname().c_str());
    }
    else
    {
        Serial.println("[Net] mDNS failed to start");
    }
}

static inline void blackoutAll()
{
    if (!leds)
        return;
    for (uint16_t p = 0; p < gLedsPerStrip; ++p)
    {
        for (uint8_t o = 0; o < kNumOutputs; ++o)
        {
            leds->setPixel(octoIndex(o, p), 0, 0, 0);
        }
    }
    leds->show();
    gFrameDirty = false;
    gGotArtSync = false;
}

// Node address = base IP + DIP(1-4) offset on the last octet. validateNetwork() guarantees
// baseIP[3] <= 239, so base + 15 can never overflow the octet (the clamp is defensive only).
static void computeStaticIp(uint8_t dip)
{
    dipOffset = dip & 0x0F;
    staticIP = baseIP;
    int lastOctet = (int)baseIP[3] + (int)dipOffset;
    if (lastOctet > 254)
        lastOctet = 254;
    staticIP[3] = (uint8_t)lastOctet;
}

// ================== DIP WATCHER ==================
struct DipWatcher
{
    uint8_t stable = 0, sample = 0, lastApplied = 0;
    uint32_t sampleSince = 0, lastPoll = 0;
    const uint16_t pollMs = 10, debounceMs = 40;

    void begin()
    {
        dipInit();
        sample = readDip8();
        delay(debounceMs);
        stable = readDip8();
        sample = stable;
        sampleSince = millis();
        lastPoll = millis();
        apply(stable, true);
    }
    void update()
    {
        uint32_t now = millis();
        if (now - lastPoll < pollMs)
            return;
        lastPoll = now;

        uint8_t raw = readDip8();
        if (raw != sample)
        {
            sample = raw;
            sampleSince = now;
            return;
        }
        if ((now - sampleSince) >= debounceMs && sample != stable)
        {
            stable = sample;
            apply(stable, false);
        }
    }
    void apply(uint8_t dip, bool first)
    {
        // ---- Blackout immediately on any DIP change (but skip at very first boot apply if you want) ----
        if (!first)
            blackoutAll();

        // DIP 1–4: IP last octet offset (0..15), add to config base
        computeStaticIp(dip);

        // DIP 5–6: Mode
        gMode = static_cast<RunMode>((dip >> 4) & 0x03);

        // DIP 7–8: Universes per output (1..4) -> LEDs per strip
        uint8_t upo = 1 + ((dip >> 6) & 0x03);
        bool lengthChanged = (upo != gUniversesPerOut);
        gUniversesPerOut = upo;
        gLedsPerStrip = (uint16_t)(LEDS_PER_UNI * gUniversesPerOut);
        artnet.setUniversesPerOutput(gUniversesPerOut); // keep poll-reply mapping in sync even on UPO-only change

        // (Re)initialize subsystems as needed
        if (first || ((lastApplied & 0x0F) != (dip & 0x0F)))
        {
            // Re-apply full IP config to NIC
            
            initNetwork();
            initArtnet();
            setupWebServer(); // ensure HTTP server is listening
        }
        if (first || lengthChanged)
        {
            // ensure black before reinit (safety if first==true and you still want blackout at boot)
            // blackoutAll(); // uncomment if you ALSO want blackout at boot-time first apply
            initOcto();
        }

        lastApplied = dip;
        Serial.printf("DIP %s -> 0x%02X | IP=%d.%d.%d.%d | Mode=%u | UPO=%u | LEDs/strip=%u\n",
                      first ? "init" : "changed", dip,
                      staticIP[0], staticIP[1], staticIP[2], staticIP[3],
                      (unsigned)gMode, (unsigned)gUniversesPerOut, (unsigned)gLedsPerStrip);
    }
} gDip;

// Re-address the node LIVE (no reboot). Used when the web UI changes the network settings
// and again if an unconfirmed change is rolled back.
static void reapplyNetwork()
{
    computeStaticIp(gDip.stable);
    Serial.printf("[Net] applying IP=%s mask=%s gw=%s\n", ipToString(staticIP).c_str(),
                  ipToString(subnetMask).c_str(), ipToString(gateway).c_str());
    initNetwork();
    initArtnet();
    setupWebServer();
    if (gTxnByArtnet && netTxnPending())
        gTxnApplied = true; // from now on a controller reaching us counts as the confirmation
}

// Settings that need no re-addressing: update-rate is read live by latchIfDue();
// the universe base also has to reach the Art-Net object (poll reply).
static void applyRuntimeConfig()
{
    artnet.setStartUniverse(startUniverse);
    artnet.setRefreshRate((uint16_t)updateSpeed);
    artnet.setShortName(artShortName().c_str()); // names may have been edited in the web UI
    artnet.setLongName(artLongName().c_str());
    Serial.printf("[Config] applied: %u Hz, first universe %u\n", (unsigned)updateSpeed, (unsigned)startUniverse);
}

// ================== ART-NET REMOTE PROGRAMMING ==================
// node address for a given base: base with the DIP offset added to the last octet
static IPAddress nodeIpFor(const IPAddress &base)
{
    IPAddress ip = base;
    int last = (int)base[3] + (int)dipOffset;
    ip[3] = (uint8_t)(last > 254 ? 254 : last);
    return ip;
}

// ArtAddress: names + first universe. Policy lives here (lock switch, SAFE mode); the Art-Net
// layer only decodes the packet. Returns true if the changes were applied and saved.
static bool onArtAddress(const ArtAddressRequest &r)
{
    if (!remoteProgAllowed())
    {
        const bool safe = (configSource == CFG_SAFE_DEFAULTS);
        Serial.printf("[ArtAddress] ignored: %s\n", safe ? "SAFE mode" : "remote programming is locked");
        reportEvent(RC_POWER_OK, safe ? "Remote prog refused: SAFE MODE" : "Remote programming is locked");
        return false;
    }

    // Validate everything first so a bad field never half-applies the packet
    const char *why = nullptr;
    if (r.setStartUniverse && !validateRuntime(colorOrder, updateSpeed, r.startUniverse, &why))
    {
        Serial.printf("[ArtAddress] rejected: %s\n", why ? why : "invalid universe");
        reportEvent(RC_POWER_OK, "Universe programming rejected");
        return false;
    }

    if (r.setShortName)
    {
        customShortName = r.shortName;
        artnet.setShortName(artShortName().c_str());
        reportEvent(RC_SH_NAME_OK, "Short name programmed");
        Serial.printf("[ArtAddress] short name -> %s\n", r.shortName);
    }
    if (r.setLongName)
    {
        customLongName = r.longName;
        artnet.setLongName(artLongName().c_str());
        reportEvent(RC_LO_NAME_OK, "Long name programmed");
        Serial.printf("[ArtAddress] long name -> %s\n", r.longName);
    }
    if (r.setStartUniverse)
    {
        startUniverse = r.startUniverse;
        artnet.setStartUniverse(startUniverse); // now: the ArtPollReply to this very packet must show it
        gRuntimeApplyRequested = true;          // the main loop still pushes the rest of the runtime config
        reportEvent(RC_POWER_OK, "Universe programmed");
        Serial.printf("[ArtAddress] first universe -> %u\n", (unsigned)r.startUniverse);
    }
    configSave();
    return true;
}

// ArtIpProg: the node's address is baseIP + DIP offset, so the requested absolute IP becomes
// base = requested - offset. The change uses the same commit-confirm transaction as the web UI,
// except that the confirmation is a controller reaching the node at its new address.
static void onArtIpProg(const ArtIpProgRequest &r, IPAddress &outIp, IPAddress &outMask, IPAddress &outGw)
{
    // What the reply reports unless something is accepted below: the settings in effect
    outIp = nodeIpFor(baseIP);
    outMask = subnetMask;
    outGw = gateway;

    if (!(r.command & 0x80))
        return; // bit 7 clear = enquiry only

    if (!remoteProgAllowed())
    {
        const bool safe = (configSource == CFG_SAFE_DEFAULTS);
        Serial.printf("[ArtIpProg] ignored: %s\n", safe ? "SAFE mode" : "remote programming is locked");
        reportEvent(RC_POWER_OK, safe ? "Remote prog refused: SAFE MODE" : "Remote programming is locked");
        return;
    }
    if (netTxnPending())
    {
        Serial.println("[ArtIpProg] ignored: the previous network change is not confirmed yet");
        reportEvent(RC_POWER_OK, "IP change refused: one is pending");
        return;
    }
    if (r.command & 0x40)
    {
        Serial.println("[ArtIpProg] DHCP requested - not supported, ignored");
        reportEvent(RC_POWER_OK, "DHCP is not supported");
        return;
    }

    IPAddress nBase = baseIP, nMask = subnetMask, nGw = gateway;
    if (r.command & 0x08) // return all three parameters to their defaults
    {
        configFactoryNetwork(nBase, nMask, nGw);
    }
    else
    {
        if (r.command & 0x04) // program IP address
        {
            if (r.ip[3] < dipOffset)
            {
                Serial.printf("[ArtIpProg] rejected: %s is below this node's DIP offset (%u)\n",
                              ipToString(r.ip).c_str(), (unsigned)dipOffset);
                reportEvent(RC_POWER_OK, "IP rejected: below DIP offset");
                return;
            }
            nBase = r.ip;
            nBase[3] = (uint8_t)(r.ip[3] - dipOffset);
        }
        if (r.command & 0x02) // program subnet mask
            nMask = r.mask;
        if (r.command & 0x10) // program default gateway
            nGw = r.gw;
    }

    if (nBase == baseIP && nMask == subnetMask && nGw == gateway)
        return; // nothing would change

    const char *why = nullptr;
    if (!validateNetwork(nBase, nMask, nGw, &why))
    {
        Serial.printf("[ArtIpProg] rejected: %s\n", why ? why : "invalid network settings");
        reportEvent(RC_POWER_OK, "IP programming rejected");
        return;
    }

    netTxnBegin(nBase, nMask, nGw); // live now, saved only once a controller reaches the new address
    gTxnByArtnet = true;
    gTxnApplied = false;
    gNetApplyRequested = true; // re-addressed ~300 ms from now, after the reply has left
    outIp = nodeIpFor(nBase);
    outMask = nMask;
    outGw = nGw;
    Serial.printf("[ArtIpProg] accepted: %s mask %s gw %s - moving now, rolls back in %u s unless a controller polls the new address\n",
                  ipToString(outIp).c_str(), ipToString(outMask).c_str(), ipToString(outGw).c_str(),
                  (unsigned)(kNetConfirmMs / 1000));
}

// ================== ART-NET CALLBACKS ==================
static void onArtSync(IPAddress)
{
    gGotArtSync = true;
}

static void onDmxFrame(uint16_t uni, uint16_t len, uint8_t /*seq*/, uint8_t *data, IPAddress)
{
    if (!leds)
        return;
    if (uni < startUniverse)
        return;

    // ----- BLOCKED mapping: UPO universes per output -----
    uint32_t rel = (uint32_t)uni - (uint32_t)startUniverse;
    uint8_t out = (uint8_t)(rel / gUniversesPerOut);   // which output
    uint16_t seg = (uint16_t)(rel % gUniversesPerOut); // universe# within that output
    if (out >= kNumOutputs)
        return;

    // Start pixel of this universe on that output
    const uint16_t base = (uint16_t)(seg * LEDS_PER_UNI); // 0,170,340,...
    uint16_t pxInUni = (uint16_t)min((int)(len / 3), (int)LEDS_PER_UNI);

    // Clip to configured strip length (safety)
    if (base >= gLedsPerStrip)
        return;
    if (base + pxInUni > gLedsPerStrip)
        pxInUni = gLedsPerStrip - base;
    if (pxInUni == 0)
        return;

    // ----- Write pixels: CONTIGUOUS block per output -----
    const uint32_t outBase = (uint32_t)out * (uint32_t)gLedsPerStrip; // start of this output’s block
    for (uint16_t i = 0; i < pxInUni; ++i)
    {
        const int di = i * 3;                                         // R,G,B
        const int gi = (int)(outBase + base + i);                     // global linear index
        leds->setPixel(gi, data[di + 0], data[di + 1], data[di + 2]); // RGB; color order handled by Octo config
    }

    gFrameDirty = true;
    gDmxPackets++;
    gLastArtNetMs = millis();
    ledWrite(PIN_LED_DMX, true);
}

// ================== LATCH & TEST MODES ==================
static void latchIfDue()
{
    // CRITICAL: never block the main loop inside show(). If the previous frame is still being
    // clocked out (DMA + the WS2812 reset gap), defer this latch to the next loop pass instead of
    // busy-waiting. show() itself would otherwise stall the loop for up to a full frame (~20 ms at
    // UPO 4), during which Ethernet.loop() and the Art-Net receive path do NOT run - so UDP packets
    // arrive in bursts and a frame can be latched half-updated, which shows up as a brief flash on
    // whichever strips tore. Deferring instead also self-paces the output at the physical maximum, so
    // an Update Speed set higher than the strip length can sustain (the 60 Hz default already exceeds
    // the ~48 Hz ceiling at UPO 4) no longer starves the network stack.
    if (leds->busy())
    {
        gLatchSkipped++;
        return;
    }

    const unsigned long now = millis();
    const unsigned long period = 1000UL / (updateSpeed ? updateSpeed : 60);

    // FREE-RUNNING REFRESH (both Art-Net modes). Re-clock the strips every `period` whether or not new
    // data arrived, self-limited to the physical maximum by the busy() guard above. A white flicker is a
    // single frame corrupted in transit (almost always the 3.3 V data line sampled marginally by the
    // first WS281x, not the network): it stays lit until the next show() overwrites it, so the FASTER we
    // re-clock, the shorter it shows - at the physical max it is gone before the eye catches it. This is
    // why raising Update Speed hid the flicker; running the refresh free makes that automatic even when
    // the controller streams slowly or pauses. Re-clocking identical data costs nothing visually.
    bool shouldLatch = (now - lastLatchMs) >= period;

    // Honor an ArtSync the instant it arrives so a freshly completed frame is not held back by `period`.
    if (gMode == MODE_ART_SYNC && gGotArtSync && gFrameDirty)
        shouldLatch = true;

    if (shouldLatch)
    {
        leds->show();
        gLatchCount++;
        gFrameDirty = false;
        gGotArtSync = false;
        lastLatchMs = now;
        ledWrite(PIN_LED_DMX, false);
        ledWrite(PIN_LED_POLL, false);
    }
}

static void runTestWhite()
{
    static uint32_t t0 = 0;

    uint8_t v = scaleTest(255);

    if (millis() - t0 < 500)
        return;
    t0 = millis();
    for (uint16_t p = 0; p < gLedsPerStrip; ++p)
    {
        for (uint8_t o = 0; o < kNumOutputs; ++o)
        {   
            
            leds->setPixel(octoIndex(o, p), v, v, v);
        }
    }
    leds->show();
}

static void runTestRainbow()
{
    // Tune these two to taste
    const uint16_t frameIntervalMs = 40; // time between hue steps (larger = slower)
    const uint8_t spatialStride = 2;     // how fast color changes along each strip (1 = slower than 3)

    static uint16_t h = 0;
    static uint32_t last = 0;
    uint32_t now = millis();
    if (now - last < frameIntervalMs)
        return; // throttle animation speed
    last = now;

    for (uint16_t p = 0; p < gLedsPerStrip; ++p)
    {
        // gentler spatial variation and slow temporal shift
        uint8_t v = (uint8_t)((p * spatialStride + h) & 255);

        // compact HSV->RGB (S=1, V=1), 6 sectors of 43 steps each
        uint8_t region = v / 43, rem = v % 43;
        uint8_t q = (uint8_t)((255 * (43 - rem)) / 43); // falling
        uint8_t t = (uint8_t)((255 * rem) / 43);         // rising
        uint8_t r, g, b;
        switch (region)
        {
        case 0:  r = 255; g = t;   b = 0;   break; // red   -> yellow
        case 1:  r = q;   g = 255; b = 0;   break; // yellow-> green
        case 2:  r = 0;   g = 255; b = t;   break; // green -> cyan
        case 3:  r = 0;   g = q;   b = 255; break; // cyan  -> blue
        case 4:  r = t;   g = 0;   b = 255; break; // blue  -> magenta
        default: r = 255; g = 0;   b = q;   break; // magenta->red
        }
        r = scaleTest(r); g = scaleTest(g); b = scaleTest(b);

        for (uint8_t o = 0; o < kNumOutputs; ++o)
        {
            leds->setPixel(octoIndex(o, p), r, g, b);
        }
    }
    leds->show();

    // Slow temporal advance (smaller step = slower)
    h = (uint16_t)((h + 1) & 0xFF);
}

// ================== REFRESH-RATE BENCHMARK ==================
// Type BENCH + Enter on the USB serial port (or run tools/refresh_test.ps1). For each universes-
// per-output setting (UPO 1..4 = 170/340/510/680 LEDs per strip) it measures:
//   A) the fastest the LEDs can be refreshed: back-to-back OctoWS2811 show() for 1 s
//      (physical limit: ledsPerStrip * 30 us + 300 us reset, so 185 / 95 / 64 / 48 Hz)
//   B) what the node's own scheduler (latchIfDue) delivers at the configured Update Speed for 2 s
// LEDs stay black, the DIP-selected UPO is not touched, and the node RESTARTS when done so the
// OctoWS2811 DMA state is clean again. Refused while Art-Net data is flowing (never blanks a show).
static void runRefreshBenchmark()
{
    if (gLastArtNetMs != 0 && (millis() - gLastArtNetMs) < 5000)
    {
        Serial.println("[Bench] refused: Art-Net data is flowing - stop the stream first.");
        return;
    }
    const uint16_t target = updateSpeed ? updateSpeed : 60;
    Serial.printf("[Bench] BEGIN - update speed %u Hz. LEDs blank, node unresponsive for ~15 s, then it restarts.\n",
                  (unsigned)target);
    Serial.println("BENCH-COLUMNS,upo,leds_per_strip,avg_us,min_us,max_us,theory_us,max_hz_x100,target_hz,paced_hz_x100");

    for (uint8_t upo = 1; upo <= 4; ++upo)
    {
        gUniversesPerOut = upo;
        gLedsPerStrip = (uint16_t)(LEDS_PER_UNI * upo);
        initOcto(); // same re-init the DIP switches trigger
        for (uint32_t i = 0; i < (uint32_t)gLedsPerStrip * kNumOutputs; ++i)
            leds->setPixel((int)i, 0, 0, 0);

        // ---- A) back-to-back show(): the physical maximum ----
        for (uint8_t i = 0; i < 3; ++i)
            leds->show(); // warm-up, also drains whatever initOcto() started
        uint32_t frames = 0, minUs = 0xFFFFFFFFu, maxUs = 0;
        const uint32_t tStart = micros();
        uint32_t tPrev = tStart;
        while ((uint32_t)(micros() - tStart) < 1000000u)
        {
            leds->show(); // blocks until the previous frame + reset gap is done
            const uint32_t now = micros();
            const uint32_t d = now - tPrev;
            tPrev = now;
            if (d < minUs)
                minUs = d;
            if (d > maxUs)
                maxUs = d;
            frames++;
        }
        const uint32_t elapsedUs = tPrev - tStart; // exactly `frames` frame periods
        const uint32_t avgUs = frames ? elapsedUs / frames : 0;
        const uint32_t theoryUs = (uint32_t)gLedsPerStrip * 3u * 10u + 300u;
        const uint32_t maxHzX100 = avgUs ? (uint32_t)(100000000ull / avgUs) : 0;

        // ---- B) the real scheduler at the configured Update Speed ----
        gMode = MODE_ART_TIMED;
        gFrameDirty = true;
        lastLatchMs = millis();
        const uint32_t c0 = gLatchCount;
        const uint32_t m0 = millis();
        uint32_t m1 = m0;
        while ((m1 = millis()) - m0 < 2000)
        {
            Ethernet.loop(); // keep the stack serviced like the real loop does
            latchIfDue();
        }
        const uint32_t pacedHzX100 = (uint32_t)(((uint64_t)(gLatchCount - c0) * 100000ull) / (m1 - m0));

        Serial.printf("BENCH,%u,%u,%lu,%lu,%lu,%lu,%lu,%u,%lu\n", (unsigned)upo, (unsigned)gLedsPerStrip,
                      (unsigned long)avgUs, (unsigned long)minUs, (unsigned long)maxUs, (unsigned long)theoryUs,
                      (unsigned long)maxHzX100, (unsigned)target, (unsigned long)pacedHzX100);
        Serial.flush();
    }

    Serial.println("BENCH-DONE - restarting the node");
    Serial.flush();
    delay(300);
    SCB_AIRCR = 0x05FA0004;
}

// FACTORY over USB serial: the reset for boards with neither the recovery button nor an SD card.
// Same effect as the button's Factory reset: the saved settings are erased (the MAC identity is
// kept) and the node restarts on the factory network, 2.0.0.100 + its DIP address.
// It is destructive, so it takes two steps: the first FACTORY only arms it for 15 s.
static void serialFactoryReset()
{
    static uint32_t armedAt = 0;
    const uint32_t now = millis();
    if (!armedAt || (uint32_t)(now - armedAt) > 15000)
    {
        armedAt = now ? now : 1;
        Serial.println("[Reset] This erases ALL saved settings (IP, names, first universe, colour order, ...).");
        Serial.println("[Reset] The node then restarts on 2.0.0.100 + its DIP address. Type FACTORY again within 15 s to do it.");
        return;
    }
    Serial.println("[Reset] FACTORY: erasing the saved settings and restarting ...");
    configEraseSaved();
    Serial.flush();
    delay(300);
    SCB_AIRCR = 0x05FA0004;
}

// STATUS over USB serial: what network the node is on right now (read-only, safe any time).
static void printSerialStatus()
{
    NodeStatus st;
    collectNodeStatus(st);

    static const char *const kMode[] = {"Art-Net, timed", "Art-Net, sync (ArtSync)", "test: white", "test: rainbow"};
    static const char *const kBoot[] = {"normal boot", "SAFE mode (saved settings ignored)", "FACTORY boot"};

    const IPAddress live = Ethernet.localIP();
    const IPAddress ctl = artnet.lastRemote();

    Serial.println();
    Serial.printf("[Status] %s  (%s.local)  fw %u.%u, built %s, up %lu s\n", deviceName().c_str(),
                  deviceHostname().c_str(), (unsigned)kArtFwVersionHi, (unsigned)kArtFwVersionLo,
                  fwBuildStamp(), (unsigned long)(millis() / 1000UL));
    Serial.printf("  MAC        %s\n", macToString(mac).c_str());
    Serial.printf("  IP         %s   mask %s   gateway %s\n", ipToString(live).c_str(),
                  ipToString(Ethernet.subnetMask()).c_str(),
                  (uint32_t)Ethernet.gatewayIP() ? ipToString(Ethernet.gatewayIP()).c_str() : "none");
    if (live != staticIP)
        Serial.printf("  !! wanted  %s (the interface does not have it yet)\n", ipToString(staticIP).c_str());
    Serial.printf("  Base       %s + DIP offset %u   (DIP 0x%02X)\n", ipToString(baseIP).c_str(), (unsigned)dipOffset,
                  (unsigned)st.dip);
    if (st.linkUp)
        Serial.printf("  Link       up, %d Mbit/s\n", (int)Ethernet.linkSpeed());
    else
        Serial.println("  Link       DOWN (no cable or no switch)");
    Serial.printf("  Config     %s, %s\n", configSourceName(), kBoot[st.recovery <= 2 ? st.recovery : 0]);
    if (netTxnPending())
        Serial.printf("  PENDING    unconfirmed network change, rolls back in %lu s (%s)\n",
                      (unsigned long)netTxnSecondsLeft(), st.txnByArtnet ? "from Art-Net" : "from the web page");
    Serial.printf("  Art-Net    %s, %u universe(s) per output, first universe %u, %u Hz\n",
                  kMode[st.mode <= 3 ? st.mode : 0], (unsigned)st.upo, (unsigned)startUniverse, (unsigned)updateSpeed);
    {
        const uint32_t frameUs = (uint32_t)st.ledsPerOutput * 30u + 300u;
        const uint32_t maxHz = frameUs ? 1000000u / frameUs : 0;
        Serial.printf("  Frames     %lu shown, %lu deferred (LEDs still busy); physical max ~%lu Hz at %u LEDs/out%s\n",
                      (unsigned long)st.latchCount, (unsigned long)st.latchSkipped, (unsigned long)maxHz,
                      (unsigned)st.ledsPerOutput,
                      (updateSpeed > maxHz) ? "  <-- Update Speed is above this; lower it" : "");
    }
    Serial.printf("  Traffic    last packet from %s, %lu ArtPoll, %lu ArtDmx",
                  (uint32_t)ctl ? ipToString(ctl).c_str() : "-", (unsigned long)st.pollCount,
                  (unsigned long)st.dmxPackets);
    if (st.lastDmxAgeMs == 0xFFFFFFFFu)
        Serial.println(", no ArtDmx yet");
    else
        Serial.printf(", last ArtDmx %lu.%lu s ago\n", (unsigned long)(st.lastDmxAgeMs / 1000UL),
                      (unsigned long)((st.lastDmxAgeMs % 1000UL) / 100UL));
}

// Tiny line-based serial console. Only the exact words below do anything, so a stray keypress
// in a serial monitor can never blank the LEDs or erase the settings.
static void pollSerialCommands()
{
    static char buf[16];
    static uint8_t n = 0;
    while (Serial.available())
    {
        const char c = (char)Serial.read();
        if (c == '\n' || c == '\r')
        {
            buf[n] = '\0';
            if (n && strcasecmp(buf, "BENCH") == 0)
                runRefreshBenchmark();
            else if (n && strcasecmp(buf, "FACTORY") == 0)
                serialFactoryReset();
            else if (n && strcasecmp(buf, "STATUS") == 0)
                printSerialStatus();
            else if (n && strcasecmp(buf, "HELP") == 0)
            {
                Serial.println("Commands (type the word and press Enter):");
                Serial.println("  HELP     this list");
                Serial.println("  STATUS   current network (IP, mask, gateway, MAC, link) and Art-Net traffic");
                Serial.println("  BENCH    refresh-rate test (LEDs go dark for ~15 s, then the node restarts)");
                Serial.println("  FACTORY  erase the saved settings and restart on 2.0.0.100 + DIP address (asks twice)");
            }
            n = 0;
        }
        else if (n < sizeof(buf) - 1)
        {
            buf[n++] = c;
        }
        else
        {
            n = 0; // overlong line: not a command
        }
    }
}

// ================== STATUS SNAPSHOT (web dashboard) ==================
void collectNodeStatus(NodeStatus &s)
{
    s.mode = (uint8_t)gMode;
    s.upo = gUniversesPerOut;
    s.ledsPerOutput = gLedsPerStrip;
    s.dip = gDip.stable;
    s.recovery = (uint8_t)gRecovery;
    s.linkUp = gLinkUp;
    s.txnByArtnet = gTxnByArtnet;
    s.latchCount = gLatchCount;
    s.latchSkipped = gLatchSkipped;
    s.dmxPackets = gDmxPackets;
    s.pollCount = gPollCount;
    s.lastDmxAgeMs = gLastArtNetMs ? (uint32_t)(millis() - gLastArtNetMs) : 0xFFFFFFFFu;
}

// ================== SETUP / LOOP ==================
void setup()
{
    Serial.begin(115200);
    uint32_t t0 = millis();
    while (!Serial && (millis() - t0) < 1500)
    {
    }

    // Status LEDs
    ledInit();
    ledWrite(PIN_LED_STATUS, false);
    ledWrite(PIN_LED_DMX, false);
    ledWrite(PIN_LED_POLL, false);

    // Recovery button (hw v2.32): decide Safe / Factory before any config is loaded
    gRecovery = checkBootRecovery();

    // SD card: no longer the config store (that is internal flash). It is an optional
    // import/export channel and the recovery-flag channel for boards without the button.
    const bool sdOk = SD.begin(BUILTIN_SDCARD);
    configSetSdPresent(sdOk);
    if (sdOk)
    {
        // An empty FACTORY.TXT or SAFE.TXT on the card triggers the same recovery as the
        // button (this is how a v2.3 board, which has no button, recovers). One-shot: consumed here.
        const bool flagFactory = SD.exists("FACTORY.TXT");
        const bool flagSafe = SD.exists("SAFE.TXT");
        if (flagFactory)
            SD.remove("FACTORY.TXT");
        if (flagSafe)
            SD.remove("SAFE.TXT");
        if (flagFactory && gRecovery < RECOVERY_FACTORY)
        {
            gRecovery = RECOVERY_FACTORY;
            Serial.println("[Recovery] FACTORY.TXT found on SD");
        }
        else if (flagSafe && gRecovery < RECOVERY_SAFE)
        {
            gRecovery = RECOVERY_SAFE;
            Serial.println("[Recovery] SAFE.TXT found on SD");
        }
    }
    else
    {
        Serial.println("SD not available - fine, the config lives in internal flash.");
    }

    // Configuration: factory defaults first, then whatever the boot mode allows on top
    configSetDefaults();
    switch (gRecovery)
    {
    case RECOVERY_FACTORY:
        configEraseSaved();
        Serial.println("[Recovery] FACTORY: saved config erased; running on factory defaults.");
        break;
    case RECOVERY_SAFE:
        configSource = CFG_SAFE_DEFAULTS;
        Serial.println("[Recovery] SAFE: saved config left untouched; running on factory defaults.");
        break;
    default:
        if (configLoadFlash())
        {
            Serial.println("[Config] loaded from internal flash.");
        }
        else if (configImportFromSD())
        {
            Serial.println("[Config] imported config.txt from SD; storing it in flash.");
            configSave();
        }
        else
        {
            Serial.println("[Config] nothing saved yet - running on factory defaults.");
        }
        break;
    }
    Serial.printf("[Config] %s | base=%s mask=%s gw=%s | order=%s %uHz startUni=%u\n", configSourceName(),
                  ipToString(baseIP).c_str(), ipToString(subnetMask).c_str(), ipToString(gateway).c_str(),
                  colorOrder.c_str(), (unsigned)updateSpeed, (unsigned)startUniverse);

    // Identity (MAC) must exist before the network comes up
    initDeviceMAC();
    // initNetwork(), initOcto(), initArtnet(), setupWebServer() are all called by gDip.begin()
    // below with the correct UPO-derived stripLen. Do NOT call initOcto() here first — it would
    // set up OctoWS2811's static DMA channels for the wrong strip length and leave stale scatter-
    // gather state that corrupts strips 4-7 in the subsequent reinit.

    // DIP live watcher (applies IP/mode/UPO and re-inits as needed)
    gDip.begin();

    // Bind callbacks after DIP may have re-initialized Art-Net
    artnet.setArtDmxCallback(onDmxFrame);
    artnet.setArtSyncCallback(onArtSync);
    artnet.setArtAddressCallback(onArtAddress);
    artnet.setArtIpProgCallback(onArtIpProg);

    Serial.println("Art-Net LED node booted.");
    if (gRecovery == RECOVERY_SAFE)
        Serial.println("*** SAFE MODE: running on defaults; saving in the web UI will overwrite the saved config ***");

    Serial.printf("StartUni=%u, UPO=%u, Outputs=%u, LEDs/uni=%u, LEDs/out=%u\n",
                  (unsigned)startUniverse, (unsigned)gUniversesPerOut,
                  (unsigned)kNumOutputs, (unsigned)LEDS_PER_UNI, (unsigned)gLedsPerStrip);
}

void loop()
{
    Ethernet.loop();   // <-- IMPORTANT: services the TCP/IP timers and RX
    pollSerialCommands(); // "BENCH" = refresh-rate test (see runRefreshBenchmark)
    gDip.update();     // DIP live update
    handleWebServer(); // <-- poll the web server every frame

    // Quick link check every ~1s
    if (millis() - gLastLinkCheckMs >= 1000)
    {
        gLastLinkCheckMs = millis();
        bool up = (Ethernet.linkStatus() == 1);
        if (up != gLinkUp)
        {
            gLinkUp = up;
            if (gLinkUp)
            {
                Serial.println("Link came UP. Re-init artnet + server.");
                initArtnet();
                setupWebServer();
            }
            else
            {
                Serial.println("Link went DOWN (cable unplugged?).");
            }
        }
        refreshNodeReport(); // e.g. "UNCONFIRMED" appears / clears as the commit-confirm state changes
        // Conn LED: on only while Art-Net DMX data is actively flowing
        bool artnetActive = gLinkUp && (millis() - gLastArtNetMs < kArtNetTimeoutMs);
        ledWrite(PIN_LED_STATUS, artnetActive);
    }

    // ---- Config changes requested by the web UI ----
    static bool netApplyPending = false;
    static uint32_t netApplyAt = 0;
    if (gNetApplyRequested)
    {
        gNetApplyRequested = false;
        netApplyPending = true;
        netApplyAt = millis() + 300; // let the HTTP response leave on the OLD address first
    }
    if (netApplyPending && (int32_t)(millis() - netApplyAt) >= 0)
    {
        netApplyPending = false;
        reapplyNetwork();
    }
    if (netTxnExpired())
    {
        Serial.println("[Net] network change NOT confirmed in time - rolling back to the previous settings.");
        netTxnRollback();
        reapplyNetwork();
    }
    if (gRuntimeApplyRequested)
    {
        gRuntimeApplyRequested = false;
        applyRuntimeConfig();
    }
    if (gRestartRequested && !netTxnPending()) // never restart with an unconfirmed network change
    {
        gRestartRequested = false;
        Serial.println("[Config] restarting to apply the new color order...");
        for (uint32_t t = millis(); millis() - t < 400;)
            Ethernet.loop(); // let the HTTP response drain
        SCB_AIRCR = 0x05FA0004;
    }

    // Safe mode indicator: status LED heartbeat (1 Hz) for the whole session
    if (gRecovery == RECOVERY_SAFE)
        ledWrite(PIN_LED_STATUS, (millis() / 500) & 1);

    // Network / Art-Net.
    if (gTxnByArtnet && !netTxnPending())
        gTxnByArtnet = false; // confirmed, expired or rolled back by some other path

    // Drain everything that has arrived, not one packet per pass: controllers send bursts (MadMapper
    // follows every ArtPoll with an "Art-Ext" packet within microseconds; at UPO 4 a frame is 32 ArtDmx
    // universes) and the UDP queue used to hold ONE packet, so the newer packet overwrote the older one
    // and the node never saw the poll (it never showed up in MadMapper). read() returns 0 for an empty
    // queue and for a packet it ignores (e.g. Art-Ext); the count keeps one pass from running too long.
    uint16_t pkt;
    uint8_t rxBudget = 32;
    while (rxBudget-- && (pkt = artnet.read()) != 0)
    {
        // An ArtIpProg network change is confirmed by a controller reaching the node on the NEW address:
        // a poll / data / address packet from another host in the new subnet, after the change was applied.
        if (gTxnByArtnet && gTxnApplied &&
            (pkt == ART_POLL || pkt == ART_DMX || pkt == ART_ADDRESS || pkt == ART_IPPROG))
        {
            const IPAddress want = nodeIpFor(baseIP);
            const IPAddress from = artnet.lastRemote();
            bool sameSubnet = true;
            for (uint8_t i = 0; i < 4; ++i)
                if ((from[i] & subnetMask[i]) != (want[i] & subnetMask[i]))
                    sameSubnet = false;
            if (Ethernet.localIP() == want && from != want && sameSubnet)
            {
                netTxnConfirm();
                gTxnByArtnet = false;
                Serial.printf("[ArtIpProg] confirmed: %s reached the node at %s - settings saved.\n",
                              ipToString(from).c_str(), ipToString(want).c_str());
                reportEvent(RC_POWER_OK, "IP change confirmed");
            }
        }

        if (pkt == ART_POLL)
        {
            gPollCount++;
            Serial.println("Art-Net Poll received.");
            ledWrite(PIN_LED_POLL, true);
            pollLedTimer = millis(); // start short blink timer
        }
    }
    artnet.service(); // delayed ArtPollReplies + reply-on-change notifications
    // --- Auto-off for Poll LED ---
    if (pollLedTimer && (millis() - pollLedTimer >= pollLedDurationMs))
    {
        ledWrite(PIN_LED_POLL, false);
        pollLedTimer = 0;
    }

    // Run mode
    switch (gMode)
    {
    case MODE_TEST_WHITE:
        runTestWhite();
        break;
    case MODE_TEST_RAINBOW:
        runTestRainbow();
        break;
    default:
        latchIfDue();
        break; // ART_TIMED / ART_SYNC
    }

    // Indicator mode requested by a controller (ArtAddress): Locate = rapid flashing so the node
    // can be found in a rack, Mute = all LEDs off. Runs last so it wins over the normal LED logic.
    static IndicatorMode shownInd = IND_NORMAL;
    const IndicatorMode im = artnet.indicatorMode();
    if (im == IND_LOCATE)
    {
        const bool on = (millis() / 125) & 1; // 4 Hz, all three together
        ledWrite(PIN_LED_STATUS, on);
        ledWrite(PIN_LED_DMX, on);
        ledWrite(PIN_LED_POLL, on);
    }
    else if (im == IND_MUTE)
    {
        ledWrite(PIN_LED_STATUS, false);
        ledWrite(PIN_LED_DMX, false);
        ledWrite(PIN_LED_POLL, false);
    }
    else if (shownInd != IND_NORMAL)
    {
        ledWrite(PIN_LED_STATUS, false); // hand back to the normal LED logic from a clean state
        ledWrite(PIN_LED_DMX, false);
        ledWrite(PIN_LED_POLL, false);
    }
    shownInd = im;
}
