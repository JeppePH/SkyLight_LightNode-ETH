// artpages.h - which universes the node advertises in its ArtPollReply, and how they are grouped.
//
// Every universe the node listens to (8 outputs x universes-per-output) is advertised as one Art-Net
// "port", because controllers such as MadMapper only send to universes they see listed. One reply
// carries at most 4 ports that share Net + Sub-Net (it has one NetSwitch/SubSwitch and only the low
// nibble of each port's universe), so a page never straddles a 16-universe boundary.
//
// Pure arithmetic with no Arduino or network dependency: it is unit-tested on the PC
// (tools/host_tests/web_logic_test.cpp).
#pragma once
#include <stdint.h>

namespace artpages
{

constexpr uint8_t kOutputs = 8;                      // LED outputs
constexpr uint8_t kMaxUpo = 4;                       // universes per output (DIP 7-8)
constexpr uint8_t kMaxUniverses = kOutputs * kMaxUpo; // 32
constexpr uint8_t kPortsPerPage = 4;                 // ArtPollReply carries max 4 ports

// firstUni = index of the page's first universe (0 = the start universe); count = ports on the page.
struct Page
{
    uint8_t firstUni;
    uint8_t count;
};

// Number of universes the node owns: 8 outputs x UPO (UPO clamped to 1..4).
inline uint8_t universeCount(uint8_t upo)
{
    const uint8_t u = (upo < 1) ? 1 : (upo > kMaxUpo ? kMaxUpo : upo);
    return (uint8_t)(kOutputs * u);
}

// 15-bit Port-Address of the node's i-th universe (output n owns i = n*upo .. n*upo+upo-1).
inline uint16_t address(uint16_t startUniverse, uint16_t i)
{
    return (uint16_t)((startUniverse + i) & 0x7FFF);
}

// Fills `pages` (room for kMaxUniverses) and returns how many pages there are.
inline uint8_t build(uint16_t startUniverse, uint8_t upo, Page *pages)
{
    const uint8_t total = universeCount(upo);
    uint8_t n = 0;
    for (uint8_t i = 0; i < total; ++i)
    {
        if (n > 0)
        {
            Page &cur = pages[n - 1];
            if (cur.count < kPortsPerPage &&
                (address(startUniverse, cur.firstUni) >> 4) == (address(startUniverse, i) >> 4))
            {
                cur.count++;
                continue;
            }
        }
        pages[n].firstUni = i;
        pages[n].count = 1;
        n++;
    }
    return n;
}

// Does any universe the page lists fall in [bottom..top]? (the two bounds may come in either order)
inline bool inRange(uint16_t startUniverse, const Page &pg, uint16_t bottom, uint16_t top)
{
    if (bottom > top)
    {
        const uint16_t t = bottom;
        bottom = top;
        top = t;
    }
    const uint32_t lo = address(startUniverse, pg.firstUni);
    const uint32_t hi = address(startUniverse, (uint16_t)(pg.firstUni + pg.count - 1));
    return lo <= top && hi >= bottom;
}

} // namespace artpages
