#pragma once
// Pure network-config validation. No Arduino/lwIP dependencies, so the rules are
// unit-tested at compile time by the static_asserts at the bottom of this file:
// if a rule is broken, the firmware does not build.
//
// Addresses are host-order uint32_t with the FIRST octet in the most significant byte
// (build them with netv::ip4()). 0 means "not set".
//
// Node model: the node's IP is  base + DIP(1-4) offset  on the LAST octet (offset 0..15),
// so the whole range [base .. base+15] must be usable host addresses in the subnet.

#include <stdint.h>

namespace netv
{

constexpr uint32_t ip4(uint8_t a, uint8_t b, uint8_t c, uint8_t d)
{
    return (uint32_t(a) << 24) | (uint32_t(b) << 16) | (uint32_t(c) << 8) | uint32_t(d);
}

enum Err : uint8_t
{
    NE_OK = 0,
    NE_MASK,        // not a contiguous mask between /8 and /30
    NE_BASE_RANGE,  // first octet 0, 127 (loopback) or >= 224 (multicast/reserved)
    NE_BASE_LAST,   // last octet must be 1..239 (the DIP offset adds 0..15)
    NE_BASE_SUBNET, // base..base+15 leaves the subnet or hits its network/broadcast address
    NE_GW_SUBNET,   // gateway is outside the subnet or is its network/broadcast address
    NE_GW_IN_NODES  // gateway sits inside the node range base..base+15
};

constexpr bool maskOk(uint32_t m)
{
    const uint32_t inv = ~m;
    return (inv & (inv + 1)) == 0            // ones are contiguous
           && (m & 0xFF000000u) == 0xFF000000u // at least a /8
           && inv >= 3;                        // at most a /30
}

// True if ip is a normal host address (not the subnet's network or broadcast address).
constexpr bool hostOk(uint32_t ip, uint32_t mask)
{
    const uint32_t host = ip & ~mask;
    return host != 0 && host != ~mask;
}

constexpr Err validate(uint32_t base, uint32_t mask, uint32_t gw)
{
    if (!maskOk(mask))
        return NE_MASK;

    const uint32_t first = base >> 24;
    if (first == 0 || first == 127 || first >= 224)
        return NE_BASE_RANGE;

    const uint32_t last = base & 0xFF;
    if (last < 1 || last > 239) // 239 + 15 = 254, so the offset can never overflow the octet
        return NE_BASE_LAST;

    const uint32_t top = base + 15;
    if ((top & mask) != (base & mask) || !hostOk(base, mask) || !hostOk(top, mask))
        return NE_BASE_SUBNET;

    if (gw != 0) // 0 = no gateway
    {
        if ((gw & mask) != (base & mask) || !hostOk(gw, mask))
            return NE_GW_SUBNET;
        if (gw >= base && gw <= top)
            return NE_GW_IN_NODES;
    }
    return NE_OK;
}

inline const char *errText(Err e)
{
    switch (e)
    {
    case NE_OK:
        return "OK";
    case NE_MASK:
        return "Subnet mask must be a contiguous mask between /8 (255.0.0.0) and /30 (255.255.255.252).";
    case NE_BASE_RANGE:
        return "Base IP must be a unicast address (first octet 1-223, not 127).";
    case NE_BASE_LAST:
        return "Base IP last octet must be 1-239, because the DIP switches add 0-15 to it.";
    case NE_BASE_SUBNET:
        return "With this subnet mask, Base IP + 0..15 (the DIP range) must all be usable host addresses in the same subnet.";
    case NE_GW_SUBNET:
        return "Gateway must be a host address inside the same subnet (or 0.0.0.0 for none).";
    case NE_GW_IN_NODES:
        return "Gateway must not be inside the node range (Base IP + 0..15).";
    }
    return "Invalid network settings.";
}

// ---------------- compile-time tests ----------------
static_assert(validate(ip4(2, 0, 0, 100), ip4(255, 0, 0, 0), 0) == NE_OK, "factory default must be valid");
static_assert(validate(ip4(192, 168, 1, 100), ip4(255, 255, 255, 0), ip4(192, 168, 1, 1)) == NE_OK, "typical /24 + gateway");
static_assert(validate(ip4(10, 1, 2, 239), ip4(255, 255, 0, 0), 0) == NE_OK, "last octet 239 is the highest allowed");
static_assert(validate(ip4(192, 168, 1, 100), ip4(255, 0, 255, 0), 0) == NE_MASK, "non-contiguous mask");
static_assert(validate(ip4(192, 168, 1, 100), ip4(255, 255, 255, 255), 0) == NE_MASK, "/32 rejected");
static_assert(validate(ip4(192, 168, 1, 100), ip4(255, 255, 255, 254), 0) == NE_MASK, "/31 rejected");
static_assert(validate(ip4(192, 168, 1, 100), ip4(254, 0, 0, 0), 0) == NE_MASK, "shorter than /8 rejected");
static_assert(validate(ip4(224, 0, 0, 5), ip4(255, 0, 0, 0), 0) == NE_BASE_RANGE, "multicast rejected");
static_assert(validate(ip4(127, 0, 0, 5), ip4(255, 0, 0, 0), 0) == NE_BASE_RANGE, "loopback rejected");
static_assert(validate(ip4(0, 0, 0, 5), ip4(255, 0, 0, 0), 0) == NE_BASE_RANGE, "0.x rejected");
static_assert(validate(ip4(192, 168, 1, 240), ip4(255, 255, 255, 0), 0) == NE_BASE_LAST, "240 + 15 would overflow");
static_assert(validate(ip4(192, 168, 1, 0), ip4(255, 255, 255, 0), 0) == NE_BASE_LAST, ".0 rejected");
static_assert(validate(ip4(192, 168, 1, 17), ip4(255, 255, 255, 240), 0) == NE_BASE_SUBNET, "/28: .17+15 leaves the subnet");
static_assert(validate(ip4(192, 168, 1, 16), ip4(255, 255, 255, 240), 0) == NE_BASE_SUBNET, "/28: .16 is the network address");
static_assert(validate(ip4(192, 168, 1, 100), ip4(255, 255, 255, 0), ip4(192, 168, 2, 1)) == NE_GW_SUBNET, "gateway off-subnet");
static_assert(validate(ip4(192, 168, 1, 100), ip4(255, 255, 255, 0), ip4(192, 168, 1, 255)) == NE_GW_SUBNET, "gateway = broadcast");
static_assert(validate(ip4(192, 168, 1, 100), ip4(255, 255, 255, 0), ip4(192, 168, 1, 105)) == NE_GW_IN_NODES, "gateway inside node range");

} // namespace netv
