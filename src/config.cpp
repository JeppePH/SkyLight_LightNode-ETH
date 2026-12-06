#include "config.h"
#include "netvalidate.h"
#include <EEPROM.h>

// =======================================================
//  Live configuration + FACTORY DEFAULTS
//
//  The factory defaults are "the standard IP": a node with nothing saved, in SAFE mode,
//  or after a FACTORY reset comes up at   2.0.0.100 + DIP offset   mask 255.0.0.0,
//  no gateway (Art-Net's classic 2.x.x.x network). Ten fresh nodes in a rack therefore get
//  ten different addresses (2.0.0.100 .. 2.0.0.115) from their DIP switches.
// =======================================================
IPAddress baseIP(2, 0, 0, 100);
IPAddress subnetMask(255, 0, 0, 0);
IPAddress gateway(0, 0, 0, 0);
IPAddress staticIP = baseIP;
uint8_t dipOffset = 0;
String colorOrder = "GRB";
uint16_t updateSpeed = 60;   // Hz
uint16_t startUniverse = 0;  // base Art-Net universe for OUT0
uint8_t mac[6] = {0x04, 0xE9, 0xE5, 0x00, 0x00, 0x01}; // replaced by initDeviceMAC()
String customShortName;        // "" = default name
String customLongName;         // "" = default name
bool remoteProgEnabled = true; // ArtIpProg / ArtAddress programming allowed

ConfigSource configSource = CFG_FACTORY_DEFAULTS;
volatile bool gNetApplyRequested = false;
volatile bool gRuntimeApplyRequested = false;
volatile bool gRestartRequested = false;

static bool sdPresent = false;
void configSetSdPresent(bool present) { sdPresent = present; }

void configFactoryNetwork(IPAddress &base, IPAddress &mask, IPAddress &gw)
{
    base = IPAddress(2, 0, 0, 100);
    mask = IPAddress(255, 0, 0, 0);
    gw = IPAddress(0, 0, 0, 0);
}

void configSetDefaults()
{
    configFactoryNetwork(baseIP, subnetMask, gateway);
    colorOrder = "GRB";
    updateSpeed = 60;
    startUniverse = 0;
    customShortName = "";
    customLongName = "";
    remoteProgEnabled = true;
    configSource = CFG_FACTORY_DEFAULTS;
}

bool remoteProgAllowed()
{
    return remoteProgEnabled && configSource != CFG_SAFE_DEFAULTS;
}

const char *configSourceName()
{
    switch (configSource)
    {
    case CFG_FACTORY_DEFAULTS:
        return "factory defaults (nothing saved yet)";
    case CFG_FLASH:
        return "saved in internal flash";
    case CFG_SD_IMPORT:
        return "imported from SD, now stored in flash";
    case CFG_SAFE_DEFAULTS:
        return "SAFE MODE - defaults forced, saved config untouched";
    }
    return "unknown";
}

// =======================================================
//  Validation
// =======================================================
static uint32_t toU32(const IPAddress &ip)
{
    IPAddress t = ip;
    return netv::ip4(t[0], t[1], t[2], t[3]);
}

bool validateNetwork(const IPAddress &base, const IPAddress &mask, const IPAddress &gw, const char **why)
{
    const netv::Err e = netv::validate(toU32(base), toU32(mask), toU32(gw));
    if (e != netv::NE_OK)
    {
        if (why)
            *why = netv::errText(e);
        return false;
    }
    return true;
}

bool validateName(const String &name, size_t maxLen, const char **why)
{
    const char *msg = nullptr;
    if (name.length() > maxLen)
        msg = "Name is too long.";
    else
        for (unsigned i = 0; i < name.length(); ++i)
            if (name[i] < 0x20 || name[i] > 0x7E)
                msg = "Names may only contain printable ASCII characters.";
    if (msg)
    {
        if (why)
            *why = msg;
        return false;
    }
    return true;
}

bool validateRuntime(const String &order, long hz, long startUni, const char **why)
{
    const char *msg = nullptr;
    if (!(order == "GRB" || order == "RGB" || order == "BRG"))
        msg = "Color order must be GRB, RGB or BRG.";
    else if (hz < 1 || hz > 250)
        msg = "Update speed must be 1-250 Hz.";
    else if (startUni < 0 || startUni > 32767)
        msg = "First universe must be 0-32767.";
    if (msg)
    {
        if (why)
            *why = msg;
        return false;
    }
    return true;
}

// =======================================================
//  Commit-confirm transaction for network changes
// =======================================================
static bool sTxnPending = false;
static IPAddress sPrevBase, sPrevMask, sPrevGw;
static uint32_t sTxnDeadline = 0;

void netTxnBegin(const IPAddress &base, const IPAddress &mask, const IPAddress &gw)
{
    if (!sTxnPending) // keep the ORIGINAL known-good config if a second change arrives before confirm
    {
        sPrevBase = baseIP;
        sPrevMask = subnetMask;
        sPrevGw = gateway;
        sTxnPending = true;
    }
    baseIP = base;
    subnetMask = mask;
    gateway = gw;
    sTxnDeadline = millis() + kNetConfirmMs;
}

bool netTxnPending() { return sTxnPending; }

bool netTxnExpired()
{
    return sTxnPending && (int32_t)(millis() - sTxnDeadline) >= 0;
}

uint32_t netTxnSecondsLeft()
{
    if (!sTxnPending)
        return 0;
    const int32_t left = (int32_t)(sTxnDeadline - millis());
    return left > 0 ? (uint32_t)((left + 999) / 1000) : 0;
}

bool netTxnConfirm()
{
    if (!sTxnPending)
        return false;
    sTxnPending = false;
    configSave(); // now the new network settings become the saved ones
    return true;
}

void netTxnRollback()
{
    if (!sTxnPending)
        return;
    baseIP = sPrevBase;
    subnetMask = sPrevMask;
    gateway = sPrevGw;
    sTxnPending = false;
}

// The network values that are safe to persist: while a change is unconfirmed, the previous ones.
static void effectiveNetwork(IPAddress &b, IPAddress &m, IPAddress &g)
{
    b = sTxnPending ? sPrevBase : baseIP;
    m = sTxnPending ? sPrevMask : subnetMask;
    g = sTxnPending ? sPrevGw : gateway;
}

// =======================================================
//  Strict string <-> IP
// =======================================================
String ipToString(IPAddress ip)
{
    return String(ip[0]) + "." + String(ip[1]) + "." + String(ip[2]) + "." + String(ip[3]);
}

bool stringToIP(String str, IPAddress &ip)
{
    str.trim();
    int parts[4];
    int count = 0;
    int val = -1;
    int digits = 0;
    for (unsigned i = 0; i <= str.length(); ++i)
    {
        const char c = (i < str.length()) ? str[i] : '.'; // '.' sentinel flushes the last octet
        if (c >= '0' && c <= '9')
        {
            if (++digits > 3)
                return false;
            val = (val < 0 ? 0 : val) * 10 + (c - '0');
            if (val > 255)
                return false;
        }
        else if (c == '.')
        {
            if (digits == 0 || count > 3)
                return false;
            parts[count++] = val;
            val = -1;
            digits = 0;
        }
        else
        {
            return false;
        }
    }
    if (count != 4)
        return false;
    ip = IPAddress(parts[0], parts[1], parts[2], parts[3]);
    return true;
}

// =======================================================
//  Internal-flash store (Teensy EEPROM emulation) - AUTHORITATIVE
//
//  Two independent CRC-protected blocks, so a factory reset can wipe the settings
//  without ever touching the node's identity (generated MAC):
//     [0   ] CfgBlob  network + runtime settings
//     [64  ] IdBlob   MAC (only used when the chip has no fuse MAC)
// =======================================================
static const uint32_t kCfgMagic = 0x53434647; // "SCFG"
static const uint16_t kCfgVersion = 1;
static const int kCfgAddr = 0;
static const uint32_t kIdMagic = 0x534B4944; // "SKID"
static const int kIdAddr = 64;
static const uint32_t kExtMagic = 0x53585431; // "SXT1"
static const uint16_t kExtVersion = 1;
static const int kExtAddr = 128;

struct __attribute__((packed)) CfgBlob
{
    uint32_t magic;
    uint16_t version;
    uint16_t length;
    uint8_t base[4];
    uint8_t mask[4];
    uint8_t gw[4];
    uint16_t hz;
    uint16_t startUni;
    char order[4];
    uint32_t crc; // over everything above
};

// Art-Net names + remote-programming switch. Separate from CfgBlob so adding it did not
// change (or invalidate) configs already stored by earlier firmware.
struct __attribute__((packed)) ExtBlob
{
    uint32_t magic;
    uint16_t version;
    uint16_t length;
    uint8_t remoteProg; // 1 = allowed
    uint8_t pad[3];
    char shortName[18];
    char longName[64];
    uint32_t crc; // over everything above
};

struct __attribute__((packed)) IdBlob
{
    uint32_t magic;
    uint8_t mac[6];
    uint16_t pad;
    uint32_t crc;
};

static uint32_t crc32(const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    uint32_t c = 0xFFFFFFFFu;
    while (len--)
    {
        c ^= *p++;
        for (int k = 0; k < 8; ++k)
            c = (c >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(c & 1)));
    }
    return ~c;
}

static void fillBlob(CfgBlob &b)
{
    IPAddress base, mask, gw;
    effectiveNetwork(base, mask, gw);

    memset(&b, 0, sizeof(b));
    b.magic = kCfgMagic;
    b.version = kCfgVersion;
    b.length = sizeof(CfgBlob);
    for (int i = 0; i < 4; ++i)
    {
        b.base[i] = base[i];
        b.mask[i] = mask[i];
        b.gw[i] = gw[i];
    }
    b.hz = updateSpeed;
    b.startUni = startUniverse;
    strncpy(b.order, colorOrder.c_str(), sizeof(b.order) - 1);
    b.crc = crc32(&b, sizeof(b) - sizeof(b.crc));
}

static void fillExt(ExtBlob &e)
{
    memset(&e, 0, sizeof(e));
    e.magic = kExtMagic;
    e.version = kExtVersion;
    e.length = sizeof(ExtBlob);
    e.remoteProg = remoteProgEnabled ? 1 : 0;
    strncpy(e.shortName, customShortName.c_str(), sizeof(e.shortName) - 1);
    strncpy(e.longName, customLongName.c_str(), sizeof(e.longName) - 1);
    e.crc = crc32(&e, sizeof(e) - sizeof(e.crc));
}

// Independent of the main config block: valid or not, it never blocks the network config.
static void loadExt()
{
    ExtBlob e;
    EEPROM.get(kExtAddr, e);
    if (e.magic != kExtMagic || e.version != kExtVersion || e.length != sizeof(ExtBlob))
        return; // never saved: defaults stay
    if (crc32(&e, sizeof(e) - sizeof(e.crc)) != e.crc)
    {
        Serial.println("[Config] names/remote-programming block CRC mismatch - using defaults");
        return;
    }
    e.shortName[sizeof(e.shortName) - 1] = '\0';
    e.longName[sizeof(e.longName) - 1] = '\0';
    const String s(e.shortName), l(e.longName);
    if (validateName(s, 17, nullptr))
        customShortName = s;
    if (validateName(l, 63, nullptr))
        customLongName = l;
    remoteProgEnabled = (e.remoteProg != 0);
}

String artShortName()
{
    return customShortName.length() ? customShortName : deviceName();
}

String artLongName()
{
    return customLongName.length() ? customLongName : (deviceName() + " - 8 x Art-Net Outputs");
}

bool configLoadFlash()
{
    loadExt();
    CfgBlob b;
    EEPROM.get(kCfgAddr, b);
    if (b.magic != kCfgMagic || b.version != kCfgVersion || b.length != sizeof(CfgBlob))
        return false; // blank or foreign
    if (crc32(&b, sizeof(b) - sizeof(b.crc)) != b.crc)
    {
        Serial.println("[Config] flash config CRC mismatch - ignoring it");
        return false;
    }

    b.order[sizeof(b.order) - 1] = '\0';
    const IPAddress nBase(b.base[0], b.base[1], b.base[2], b.base[3]);
    const IPAddress nMask(b.mask[0], b.mask[1], b.mask[2], b.mask[3]);
    const IPAddress nGw(b.gw[0], b.gw[1], b.gw[2], b.gw[3]);
    const String nOrder(b.order);

    const char *why = nullptr;
    if (!validateNetwork(nBase, nMask, nGw, &why) || !validateRuntime(nOrder, b.hz, b.startUni, &why))
    {
        Serial.printf("[Config] flash config rejected: %s\n", why ? why : "invalid");
        return false;
    }

    baseIP = nBase;
    subnetMask = nMask;
    gateway = nGw;
    colorOrder = nOrder;
    updateSpeed = b.hz;
    startUniverse = b.startUni;
    configSource = CFG_FLASH;
    return true;
}

// Optional mirror/export to SD so settings can be copied to other nodes. Never read at
// boot while flash holds a valid config; never contains the MAC (would clone identities).
static void saveSettingsToSD()
{
    if (!sdPresent)
        return;
    IPAddress base, mask, gw;
    effectiveNetwork(base, mask, gw);

    File file = SD.open("config.txt", FILE_WRITE);
    if (!file)
    {
        Serial.println("[Config] SD mirror: could not open config.txt for writing.");
        return;
    }
    file.seek(0);
    file.truncate();
    file.print("BASE=");     file.println(ipToString(base));
    file.print("SUBNET=");   file.println(ipToString(mask));
    file.print("GATEWAY=");  file.println(ipToString(gw));
    file.print("ORDER=");    file.println(colorOrder);
    file.print("HZ=");       file.println(updateSpeed);
    file.print("STARTUNI="); file.println(startUniverse);
    file.close();
}

bool configSave()
{
    CfgBlob b;
    fillBlob(b);
    EEPROM.put(kCfgAddr, b); // writes only the bytes that changed

    ExtBlob e;
    fillExt(e);
    EEPROM.put(kExtAddr, e);

    CfgBlob rb;
    EEPROM.get(kCfgAddr, rb);
    ExtBlob re;
    EEPROM.get(kExtAddr, re);
    const bool ok = (memcmp(&rb, &b, sizeof(b)) == 0) && (memcmp(&re, &e, sizeof(e)) == 0);
    if (ok)
    {
        configSource = CFG_FLASH;
        Serial.println("[Config] saved to internal flash.");
    }
    else
    {
        Serial.println("[Config] ERROR: flash write verify failed!");
    }
    saveSettingsToSD();
    return ok;
}

void configEraseSaved()
{
    CfgBlob blank;
    memset(&blank, 0xFF, sizeof(blank));
    EEPROM.put(kCfgAddr, blank);
    ExtBlob blankExt;
    memset(&blankExt, 0xFF, sizeof(blankExt));
    EEPROM.put(kExtAddr, blankExt);
    if (sdPresent && SD.exists("config.txt"))
        SD.remove("config.txt"); // otherwise the next boot would re-import it
    Serial.println("[Config] saved config erased (MAC identity kept).");
}

// One-time import of an exported / legacy config.txt (used only while flash is empty).
bool configImportFromSD()
{
    if (!sdPresent)
        return false;
    File file = SD.open("config.txt");
    if (!file)
        return false;

    IPAddress nBase = baseIP, nSub = subnetMask, nGw = gateway;
    String nOrd = colorOrder;
    long nHz = updateSpeed, nStart = startUniverse;

    int legacyIdx = 0;
    while (file.available())
    {
        String line = file.readStringUntil('\n');
        line.trim();
        if (!line.length())
            continue;

        const int eq = line.indexOf('=');
        if (eq > 0)
        {
            String k = line.substring(0, eq);
            String v = line.substring(eq + 1);
            k.trim();
            v.trim();
            if (k == "BASE")           stringToIP(v, nBase);
            else if (k == "SUBNET")    stringToIP(v, nSub);
            else if (k == "GATEWAY")   stringToIP(v, nGw);
            else if (k == "ORDER")     nOrd = v;
            else if (k == "HZ")        nHz = v.toInt();
            else if (k == "STARTUNI")  nStart = v.toInt();
            // MAC / LEDTYPE / unknown keys are deliberately ignored
        }
        else
        {
            // Oldest format: bare lines = ip, subnet, gateway, ledType, colorOrder, hz
            switch (legacyIdx)
            {
            case 0: stringToIP(line, nBase); break;
            case 1: stringToIP(line, nSub);  break;
            case 2: stringToIP(line, nGw);   break;
            case 3: break; // ledType (removed)
            case 4: nOrd = line; break;
            case 5: nHz = line.toInt(); break;
            default: break;
            }
            legacyIdx++;
        }
    }
    file.close();

    const char *why = nullptr;
    if (!validateNetwork(nBase, nSub, nGw, &why) || !validateRuntime(nOrd, nHz, nStart, &why))
    {
        Serial.printf("[Config] SD config.txt rejected: %s\n", why ? why : "invalid");
        return false;
    }

    baseIP = nBase;
    subnetMask = nSub;
    gateway = nGw;
    colorOrder = nOrd;
    updateSpeed = (uint16_t)nHz;
    startUniverse = (uint16_t)nStart;
    configSource = CFG_SD_IMPORT;
    return true;
}

// =======================================================
//  Unique MAC address + identity
// =======================================================
static bool isAll(const uint8_t *p, uint8_t v, size_t n)
{
    for (size_t i = 0; i < n; ++i)
        if (p[i] != v)
            return false;
    return true;
}

String macToString(const uint8_t m[6])
{
    char buf[18];
    snprintf(buf, sizeof(buf), "%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
    return String(buf);
}

bool parseMAC(const String &s, uint8_t out[6])
{
    unsigned int b[6];
    if (sscanf(s.c_str(), "%2x:%2x:%2x:%2x:%2x:%2x", &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) == 6)
    {
        for (int i = 0; i < 6; ++i)
            out[i] = (uint8_t)b[i];
        return true;
    }
    return false;
}

// Teensy 4.x fuse MAC (IMXRT OCOTP) - programmed by PJRC on every Teensy 4.1 (04:E9:E5:xx:xx:xx,
// unique per board). Same registers QNEthernet and the Teensy USB serial number use.
//
// History: this used to read 0x401F4410 / 0x401F4414. Those are NOT the MAC fuses: 0x...4410 is
// OCOTP_CFG0 (low half of the chip's unique ID) and 0x...4414 is only its "SET" alias, so both reads
// returned the same word. The MAC came out as [X>>8, X, X>>24, X>>16, X>>8, X] - no PJRC OUI, the
// last two bytes repeating the first two, and only 16 bits of variety in the name (SkyLED-xxxx),
// so two nodes could easily end up with the same name or even the same MAC.
static bool readFuseMAC(uint8_t out[6])
{
    const uint32_t mac1 = HW_OCOTP_MAC1; // 0x401F4630: OUI + high 16 bits
    const uint32_t mac0 = HW_OCOTP_MAC0; // 0x401F4620: low 32 bits

    out[0] = (mac1 >> 8) & 0xFF;
    out[1] = mac1 & 0xFF;
    out[2] = (mac0 >> 24) & 0xFF;
    out[3] = (mac0 >> 16) & 0xFF;
    out[4] = (mac0 >> 8) & 0xFF;
    out[5] = mac0 & 0xFF;

    if (isAll(out, 0x00, 6) || isAll(out, 0xFF, 6))
        return false; // unprogrammed
    out[0] &= 0xFE;   // ensure unicast
    return true;
}

static bool loadIdMac(uint8_t out[6])
{
    IdBlob b;
    EEPROM.get(kIdAddr, b);
    if (b.magic != kIdMagic || crc32(&b, sizeof(b) - sizeof(b.crc)) != b.crc)
        return false;
    memcpy(out, b.mac, 6);
    return true;
}

static void saveIdMac(const uint8_t m[6])
{
    IdBlob b;
    memset(&b, 0, sizeof(b));
    b.magic = kIdMagic;
    memcpy(b.mac, m, 6);
    b.crc = crc32(&b, sizeof(b) - sizeof(b.crc));
    EEPROM.put(kIdAddr, b);
}

// Pre-flash firmware stored a generated MAC as "MAC=" in SD config.txt - migrate it once.
static bool loadLegacySdMac(uint8_t out[6])
{
    if (!sdPresent)
        return false;
    File f = SD.open("config.txt");
    if (!f)
        return false;
    bool ok = false;
    while (f.available())
    {
        String line = f.readStringUntil('\n');
        line.trim();
        if (line.startsWith("MAC="))
        {
            ok = parseMAC(line.substring(4), out);
            break;
        }
    }
    f.close();
    return ok;
}

// Locally-administered, unicast
static void generateLocalMAC(uint8_t out[6])
{
    out[0] = 0x02;
    out[1] = 0xDE;
    out[2] = 0x5B;
    const uint32_t salt = micros() ^ (millis() << 7) ^ ((uint32_t)baseIP[3] << 8);
    out[3] = (salt >> 16) & 0xFF;
    out[4] = (salt >> 8) & 0xFF;
    out[5] = salt & 0xFF;
}

void initDeviceMAC()
{
    uint8_t temp[6];

    if (readFuseMAC(temp)) // 1) chip fuse MAC (normal case)
    {
        memcpy(mac, temp, 6);
        Serial.print("Using fuse MAC: ");
    }
    else if (loadIdMac(temp)) // 2) MAC generated earlier, stored in flash
    {
        memcpy(mac, temp, 6);
        Serial.print("Using flash-stored MAC: ");
    }
    else if (loadLegacySdMac(temp)) // 3) migrate an old SD-stored MAC into flash
    {
        memcpy(mac, temp, 6);
        saveIdMac(mac);
        Serial.print("Migrated SD MAC to flash: ");
    }
    else // 4) generate + persist
    {
        generateLocalMAC(temp);
        memcpy(mac, temp, 6);
        saveIdMac(mac);
        Serial.print("Generated & stored new MAC: ");
    }
    Serial.println(macToString(mac));
}

String deviceId()
{
    char b[5];
    snprintf(b, sizeof(b), "%02X%02X", mac[4], mac[5]);
    return String(b);
}

String deviceName() { return "SkyLED-" + deviceId(); }

String deviceHostname()
{
    String h = "skyled-" + deviceId();
    h.toLowerCase();
    return h;
}
