#ifndef ARTNET_H
#define ARTNET_H

#include <Arduino.h>
#include <QNEthernet.h>
#include "artpages.h"
using namespace qindesign::network;

// ---------- Art-Net constants ----------
#define ARTNET_PORT        6454
#define ART_POLL           0x2000  // LE
#define ART_POLL_REPLY     0x2100  // LE
#define ART_DMX            0x5000  // LE
#define ART_SYNC           0x5200  // LE
#define ART_ADDRESS        0x6000  // LE  remote programming (names, port-address, indicators)
#define ART_IPPROG         0xF800  // LE  remote IP programming
#define ART_IPPROG_REPLY   0xF900  // LE

// Max packet size we accept (DMX=512 + header headroom)
#define ARTNET_MAX_BUFFER  530

// "Art-Net\0" (8 bytes)
static const char ART_NET_ID[8] = "Art-Net";

// Node firmware revision reported in ArtPollReply (higher = newer; controllers only use it
// to decide whether a firmware update should proceed). This is the single source of truth for the
// firmware version shown everywhere (Art-Net, web UI, serial STATUS) - bump it on every release.
//   1.1  flicker fix: non-blocking free-running latch, raised eDMA refresh-ISR priority, 250 Hz ceiling
//   1.0  initial
constexpr uint8_t kArtFwVersionHi = 1;
constexpr uint8_t kArtFwVersionLo = 1;

// Build timestamp ("Mmm dd yyyy hh:mm:ss"), from ONE translation unit so the web UI and the serial
// STATUS always report the same value. Defined in artnet.cpp, which recompiles whenever the version
// above changes; do a clean build for a release so the stamp matches the whole binary.
const char *fwBuildStamp();

// ArtPollReply NodeReport codes (Art-Net 4, Table 3) used by this node
constexpr uint16_t RC_POWER_OK    = 0x0001; // Power on tests successful / running normally
constexpr uint16_t RC_SH_NAME_OK  = 0x0006; // Short name programmed via ArtAddress
constexpr uint16_t RC_LO_NAME_OK  = 0x0007; // Long name programmed via ArtAddress
constexpr uint16_t RC_FACTORY_RES = 0x0010; // Factory reset has occurred

// ---------- Callbacks ----------
typedef void (*ArtDmxCallback)(uint16_t universe, uint16_t length, uint8_t sequence,
                               uint8_t *data, IPAddress remoteIP);
typedef void (*ArtSyncCallback)(IPAddress remoteIP);

// Front-panel indicator state a controller can request with ArtAddress (also Status1 bits 7-6)
enum IndicatorMode : uint8_t { IND_NORMAL = 0, IND_MUTE, IND_LOCATE };

// ArtAddress: the parts that change persistent settings, already decoded and translated into
// this node's own terms. The callback owns the policy (lock switch, SAFE mode) and persistence.
struct ArtAddressRequest {
  bool     setShortName = false;
  char     shortName[18] = {0};
  bool     setLongName = false;
  char     longName[64] = {0};
  bool     setStartUniverse = false;   // new universe for OUT0 (the page's port address, translated)
  uint16_t startUniverse = 0;
};
// Returns true if the changes were accepted and applied.
typedef bool (*ArtAddressCallback)(const ArtAddressRequest &req);

// ArtIpProg: the callback decides what to accept and reports the settings that will be in
// effect afterwards (these go back to the controller in ArtIpProgReply).
struct ArtIpProgRequest {
  uint8_t   command = 0;   // bit7 enable, bit6 DHCP, bit4 gateway, bit3 defaults, bit2 IP, bit1 mask
  IPAddress ip, mask, gw;
};
typedef void (*ArtIpProgCallback)(const ArtIpProgRequest &req, IPAddress &outIp, IPAddress &outMask,
                                  IPAddress &outGw);

// ---------- Class ----------
class Artnet {
public:
  Artnet();

  // Begin listening (Ethernet must already be up via QNEthernet)
  void begin();

  // Stop listening (call before re-initializing to avoid socket leak)
  void stop();

  // Identity / discovery (names shown in controllers)
  void setShortName(const char *s);  // up to 17 chars
  void setLongName (const char *s);  // up to 63 chars

  // Universe mapping for advertised ports
  // - startUniverse: base universe for OUT0 (0-based typical)
  // - universesPerOutput: UPO >=1 (default 1). OUTi handles [base + i*UPO .. base + i*UPO + UPO-1]
  void setStartUniverse(uint16_t u);
  void setUniversesPerOutput(uint8_t n);

  // Maximum frame rate the node can process (Hz), advertised as RefreshRate.
  void setRefreshRate(uint16_t hz);

  // NodeReport text: reported as "#cccc [nnnn] text" (cccc = code in hex, nnnn = reply counter).
  void setNodeReport(uint16_t code, const char *text);

  // Front-panel indicator mode: Normal (Status1 bits 7-6 = 11), Mute (10) or Locate/Identify (01).
  // Set by ArtAddress commands; main drives the LEDs from it.
  void setIndicatorMode(IndicatorMode m);
  IndicatorMode indicatorMode() const { return indMode; }
  // Bit i set = output i received ArtDmx within the last few seconds (the web dashboard shows it)
  uint8_t outputActivity() const { return activityMask(millis()); }

  // Source address of the packet read() just returned (for reachability checks)
  IPAddress lastRemote() const { return remoteIP; }

  // Tell every controller that asked for "reply on change" that something changed.
  // (Coalesced: at most one burst of replies per kMinChangeIntervalMs.)
  void notifyChanged();

  // Call every loop(): sends the randomly delayed replies to ArtPolls and the on-change replies.
  void service();

  // Process incoming Art-Net packet. Returns opcode or 0 if none.
  uint16_t read();

  // Debug helpers
  void printPacketHeader();
  void printPacketContent();

  // Callbacks
  inline void setArtDmxCallback(ArtDmxCallback cb) { artDmxCallback = cb; }
  inline void setArtSyncCallback(ArtSyncCallback cb) { artSyncCallback = cb; }
  inline void setArtAddressCallback(ArtAddressCallback cb) { artAddressCallback = cb; }
  inline void setArtIpProgCallback(ArtIpProgCallback cb) { artIpProgCallback = cb; }

private:
  static constexpr uint8_t  kNumPhysicalOutputs   = artpages::kOutputs;      // LED outputs
  static constexpr uint8_t  kMaxUniverses         = artpages::kMaxUniverses; // 32, every one is advertised
  static constexpr uint8_t  kMaxSubscribers       = 4;     // controllers asking for on-change replies
  static constexpr uint8_t  kMaxPending           = 4;     // delayed poll replies in flight
  static constexpr uint32_t kMaxReplyDelayMs      = 1000;  // spec: random delay of up to 1 s
  static constexpr uint32_t kSubscriberTimeoutMs  = 15000; // controllers poll every 2.5-3 s
  static constexpr uint32_t kActivityTimeoutMs    = 3000;  // "data is being output" hold time
  static constexpr size_t   kRxQueuePackets       = 64;    // UDP receive queue: a 32-universe frame + polls
  static constexpr uint32_t kMinChangeIntervalMs  = 250;   // coalesce on-change replies

  // Every universe the node listens to is advertised as one Art-Net "port" (controllers such as
  // MadMapper only send to universes they see listed), four per ArtPollReply page. The grouping
  // lives in artpages.h so it can be unit-tested on the PC.
  using Page = artpages::Page;

  struct PendingReply {
    bool      used = false;
    IPAddress to;
    uint32_t  dueMs = 0;
    bool      targeted = false;
    uint16_t  bottom = 0, top = 0;
  };
  struct Subscriber {
    bool      used = false;
    IPAddress ip;
    uint32_t  lastPollMs = 0;
  };

  // UDP socket
  EthernetUDP Udp;

  // RX state
  uint8_t   packetBuffer[ARTNET_MAX_BUFFER];
  uint16_t  packetSize;
  IPAddress remoteIP;
  uint16_t  remotePort = 0;

  // Last packet (debug)
  uint16_t lastOpcode;
  uint8_t  lastSequence;
  uint16_t lastUniverse;
  uint16_t lastLength;

  // Config / identity
  uint16_t startUniverse = 0; // base universe for OUT0
  uint8_t  upo = 1;           // universes-per-output (>=1)
  uint16_t refreshHz = 44;
  char     shortName[18] = "SkyLED Node";
  char     longName[64]  = "SkyLED Node 8 x Art-Net Outputs by DESORB";
  uint16_t reportCode = RC_POWER_OK;
  char     reportText[48] = "OK";
  IndicatorMode indMode = IND_NORMAL;
  uint16_t replyCounter = 0;  // the [nnnn] in NodeReport, 0..9999

  // Per-output activity: "ArtDmx data is being output" (GoodOutputA bit 7) for 3 s after data
  uint32_t portLastDataMs[kNumPhysicalOutputs] = {0};
  bool     portSeen[kNumPhysicalOutputs] = {false};
  uint8_t  lastActivityMask = 0;

  // Delayed replies to ArtPoll and on-change subscribers
  PendingReply pending[kMaxPending];
  Subscriber   subscribers[kMaxSubscribers];
  bool         changeDirty = false;
  uint32_t     changeDueMs = 0;
  uint32_t     lastChangeSentMs = 0;
  bool         seeded = false;

  // Callbacks
  ArtDmxCallback  artDmxCallback  = nullptr;
  ArtSyncCallback artSyncCallback = nullptr;
  ArtAddressCallback artAddressCallback = nullptr;
  ArtIpProgCallback  artIpProgCallback  = nullptr;

  // Helpers
  void     handleAddress();
  void     handleIpProg();
  // Port-Address of the node's i-th universe (i = 0 .. universeCount()-1); output n owns i = n*upo .. n*upo+upo-1
  uint16_t universeAddress(uint16_t i) const { return artpages::address(startUniverse, i); }
  uint8_t  universeCount() const { return artpages::universeCount(upo); }
  uint8_t  activityMask(uint32_t now) const;
  uint8_t  buildPages(Page *pages) const { return artpages::build(startUniverse, upo, pages); }
  bool     pageInRange(const Page &pg, uint16_t bottom, uint16_t top) const
  {
    return artpages::inRange(startUniverse, pg, bottom, top);
  }
  void     handlePoll();
  void     queueReply(IPAddress to, bool targeted, uint16_t bottom, uint16_t top);
  void     touchSubscriber(IPAddress ip);
  void     sendPollReply(IPAddress to, bool targeted = false, uint16_t bottom = 0, uint16_t top = 0);
  void     sendPage(IPAddress to, const Page &pg, uint8_t bindIndex, uint8_t activeMask);
  int8_t   universeToPortIndex(uint16_t universe) const; // -1 if outside any port range
};

#endif // ARTNET_H
