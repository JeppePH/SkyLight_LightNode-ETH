#ifndef CONFIG_H
#define CONFIG_H

#include <Arduino.h>
#include <SD.h>
#include <QNEthernet.h>
using namespace qindesign::network;

// =====================================================================
//  Live configuration (RAM). Persisted in INTERNAL FLASH (EEPROM emulation);
//  the SD card is only an optional import/export channel + recovery-flag channel.
// =====================================================================
extern IPAddress baseIP;      // node IP = baseIP with last octet + DIP(1-4) offset
extern IPAddress subnetMask;
extern IPAddress gateway;     // 0.0.0.0 = none
extern IPAddress staticIP;    // address actually applied = baseIP + DIP offset
extern uint8_t dipOffset;     // DIP 1-4 offset currently in effect (0..15)
extern String colorOrder;     // "GRB" | "RGB" | "BRG"
extern uint16_t updateSpeed;  // Hz
extern uint16_t startUniverse; // base Art-Net universe for OUT0
extern uint8_t mac[6];

// Art-Net identity + remote programming (stored in their own flash block)
extern String customShortName;   // "" = default SkyLED-XXXX   (max 17 chars)
extern String customLongName;    // "" = default "SkyLED-XXXX - 8 x Art-Net Outputs" (max 63)
extern bool remoteProgEnabled;   // allow ArtIpProg / ArtAddress changes from the network (default on)

// Where the running config came from (shown in the web UI / serial).
enum ConfigSource : uint8_t
{
    CFG_FACTORY_DEFAULTS = 0, // nothing saved yet (or just factory-reset)
    CFG_FLASH,                // loaded from / saved to internal flash
    CFG_SD_IMPORT,            // imported from SD config.txt, then stored in flash
    CFG_SAFE_DEFAULTS         // SAFE mode: defaults forced, saved config left untouched
};
extern ConfigSource configSource;
const char *configSourceName();

// Flags raised by the web UI and consumed by the main loop.
extern volatile bool gNetApplyRequested;     // network settings changed -> re-address live
extern volatile bool gRuntimeApplyRequested; // universe etc. changed -> push into Art-Net
extern volatile bool gRestartRequested;      // color order changed -> needs a restart

// ---------------- Lifecycle ----------------
void configSetDefaults();            // factory defaults = the "standard IP" (see config.cpp)
bool configLoadFlash();              // true if a valid saved config was loaded
bool configImportFromSD();           // one-time import of a legacy/exported config.txt
bool configSave();                   // flash (authoritative) + SD mirror (best effort)
void configEraseSaved();             // flash config + SD config.txt; keeps the MAC identity
void configSetSdPresent(bool present);

// The standard (factory) network: 2.0.0.100 / 255.0.0.0 / no gateway.
void configFactoryNetwork(IPAddress &base, IPAddress &mask, IPAddress &gw);

// Remote (network) programming is refused in SAFE mode: that mode must never overwrite the
// saved config on its own, and a controller is not "the user" confirming a save.
bool remoteProgAllowed();

// Names shown to Art-Net controllers: the custom name if one is set, else the identity default.
String artShortName();
String artLongName();

// ---------------- Validation ----------------
// Names: printable ASCII only, at most maxLen characters (empty is valid = use the default).
bool validateName(const String &name, size_t maxLen, const char **why);
// Both return true when valid; otherwise *why points at a human-readable reason.
bool validateNetwork(const IPAddress &base, const IPAddress &mask, const IPAddress &gw, const char **why);
bool validateRuntime(const String &order, long hz, long startUni, const char **why);

// ---------------- Commit-confirm for network changes ----------------
// A new network config is applied live but only persisted once the user reaches the
// node at the NEW address and confirms. Otherwise it rolls back after kNetConfirmMs.
static const uint32_t kNetConfirmMs = 60000;
void netTxnBegin(const IPAddress &base, const IPAddress &mask, const IPAddress &gw);
bool netTxnPending();
bool netTxnExpired();
uint32_t netTxnSecondsLeft();
bool netTxnConfirm();   // persists the pending config; false if nothing was pending
void netTxnRollback();  // restores the previous network settings in RAM

// ---------------- Helpers ----------------
String ipToString(IPAddress ip);
bool stringToIP(String str, IPAddress &ip); // strict: 4 decimal octets 0-255

// ---------------- Identity (derived from the MAC) ----------------
void initDeviceMAC();
bool parseMAC(const String &s, uint8_t out[6]);
String macToString(const uint8_t m[6]);
String deviceId();       // "AB12"
String deviceName();     // "SkyLED-AB12"   (Art-Net names, page title)
String deviceHostname(); // "skyled-ab12"   (mDNS: skyled-ab12.local)

#endif // CONFIG_H
