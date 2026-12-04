// main.cpp
#include <Arduino.h>
#include <SD.h>
#include <OctoWS2811.h>

#include "hardware2_3.h"
#include "config.h"
#include "artnet.h"
#include "interface.h"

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
    leds->show();
}

static void initArtnet()
{
    artnet.stop();  // close any existing socket before rebinding
    artnet.begin(); // Ethernet is already up via QNEthernet
    artnet.setBroadcastAuto(Ethernet.localIP(), Ethernet.subnetMask());

    artnet.setStartUniverse(startUniverse);          // per-node base universe for OUT0
    artnet.setUniversesPerOutput(gUniversesPerOut);  // keep poll-reply + tracking in sync
}

static void initNetwork()
{
    // stopWebServer();
    // Ethernet.end();
    // delay(1000);

    // Bring up Ethernet (QNEthernet supports this overload)
    IPAddress dns(0, 0, 0, 0);
    Ethernet.begin(mac, staticIP, dns, gateway, subnetMask);
    // Ethernet.setHostname("SkyLED");

    if (!Ethernet.waitForLocalIP(3000))
    {
        Serial.println("[Net] No local IP after 3s");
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
        staticIP = baseIP;
        int lastOctet = (int)baseIP[3] + (int)(dip & 0x0F);
        if (lastOctet > 254) lastOctet = 254;
        staticIP[3] = (uint8_t)lastOctet;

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
    gLastArtNetMs = millis();
    ledWrite(PIN_LED_DMX, true);
}

// ================== LATCH & TEST MODES ==================
static void latchIfDue()
{
    const unsigned long now = millis();
    const unsigned long period = 1000UL / (updateSpeed ? updateSpeed : 60);

    bool shouldLatch = false;
    if (gMode == MODE_ART_SYNC)
    {
        shouldLatch = (gGotArtSync && gFrameDirty) || ((now - lastLatchMs) >= period && gFrameDirty);
    }
    else if (gMode == MODE_ART_TIMED)
    {
        shouldLatch = ((now - lastLatchMs) >= period);
    }

    if (shouldLatch)
    {
        leds->show();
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

    // SD config
    if (SD.begin(BUILTIN_SDCARD))
    {
        if (gRecovery == RECOVERY_FACTORY)
        {
            SD.remove("config.txt");
            Serial.println("[Recovery] FACTORY: saved config erased; using compiled defaults.");
        }
        else if (gRecovery == RECOVERY_SAFE)
        {
            Serial.println("[Recovery] SAFE: saved config ignored (kept on SD); using compiled defaults.");
        }
        else
        {
            loadSettingsFromSD(); // loads staticIP, subnetMask, gateway, colorOrder, updateSpeed
        }
    }
    else
    {
        Serial.println("SD init failed; using compiled defaults.");
    }

    // Initialize subsystems using current config; DIP will immediately re-apply/override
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
        // Conn LED: on only while Art-Net DMX data is actively flowing
        bool artnetActive = gLinkUp && (millis() - gLastArtNetMs < kArtNetTimeoutMs);
        ledWrite(PIN_LED_STATUS, artnetActive);
    }

    // Safe mode indicator: status LED heartbeat (1 Hz) for the whole session
    if (gRecovery == RECOVERY_SAFE)
        ledWrite(PIN_LED_STATUS, (millis() / 500) & 1);

    // Network / Art-Net
    uint16_t pkt = artnet.read();
    if (pkt == ART_POLL)
    {
        Serial.println("Art-Net Poll received.");
        ledWrite(PIN_LED_POLL, true);
        pollLedTimer = millis(); // start short blink timer
    }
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
}
