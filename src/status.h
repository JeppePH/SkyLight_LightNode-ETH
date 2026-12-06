#pragma once
// Live node state that only main.cpp knows (DIP-derived run mode, counters, ...), handed to the web
// API as a snapshot. main.cpp implements collectNodeStatus().

#include <stdint.h>

struct NodeStatus
{
    uint8_t mode;           // 0 Art-Net timed, 1 Art-Net sync, 2 test white, 3 test rainbow
    uint8_t upo;            // universes per output (1..4)
    uint16_t ledsPerOutput; // 170 * upo
    uint8_t dip;            // raw 8-bit DIP value (see hardware2_3.h for the bit order)
    uint8_t recovery;       // 0 normal, 1 SAFE, 2 FACTORY (how this boot started)
    bool linkUp;
    bool txnByArtnet;       // the pending network change came from ArtIpProg (not from the web UI)
    uint32_t latchCount;    // frames pushed to the LEDs since boot
    uint32_t latchSkipped;  // latches deferred because the LEDs were still transmitting (asked-for FPS > physical max)
    uint32_t dmxPackets;    // ArtDmx packets that were mapped to an output since boot
    uint32_t pollCount;     // ArtPoll packets received since boot
    uint32_t lastDmxAgeMs;  // ms since the last mapped ArtDmx packet; 0xFFFFFFFF = none yet
};

void collectNodeStatus(NodeStatus &out); // main.cpp
