#include "WakeOnLAN.h"
#include <cassert>
#include <cstdio>

using namespace tv;
using namespace tv::wol;

int main() {
    // 1. Magic packet exact 102-byte format
    {
        std::array<uint8_t, kMagicPacketLength> pkt{};
        assert(buildMagicPacket("aa:bb:cc:11:22:33", pkt));
        for (size_t i = 0; i < 6; ++i) assert(pkt[i] == 0xFF);
        const std::array<uint8_t, 6> expected{0xAA, 0xBB, 0xCC, 0x11, 0x22, 0x33};
        for (size_t r = 0; r < 16; ++r) {
            for (size_t b = 0; b < 6; ++b) {
                assert(pkt[6 + r * 6 + b] == expected[b]);
            }
        }
    }

    // 2. MAC parsing & strict validation
    {
        assert(normalizeMac("00:11:22:aa:bb:cc") == "00:11:22:AA:BB:CC");
        std::array<uint8_t, 6> out{};
        assert(parseMac("DE:AD:BE:EF:01:23", out));
        assert(out[0] == 0xDE && out[5] == 0x23);

        assert(!parseMac("AA-BB-CC-DD-EE-FF", out));
        assert(!parseMac("AABBCCDDEEFF", out));
        assert(!parseMac("AA:BB:CC:DD:EE", out));
        assert(!parseMac("AA:BB:CC:DD:EE:FF:00", out));
        assert(!parseMac("GG:11:22:33:44:55", out));
        assert(!parseMac("00:00:00:00:00:00", out));
        assert(!parseMac("FF:FF:FF:FF:FF:FF", out));
        assert(!parseMac("ff:ff:ff:ff:ff:ff", out));
        assert(!parseMac(" AA:BB:CC:DD:EE:FF", out));

        std::array<uint8_t, kMagicPacketLength> pkt{};
        assert(!buildMagicPacket("invalid", pkt));
    }

    // 3. IPv4, broadcast, and subnet math
    {
        uint32_t ip = 0, net = 0, bcast = 0;
        std::string cidr;
        assert(parseIPv4("192.168.1.42", ip));
        assert(computeSubnet(ip, 24, net, bcast, cidr));
        assert(cidr == "192.168.1.0/24");
        assert(formatIPv4(bcast) == "192.168.1.255");

        assert(parseIPv4("10.0.4.130", ip));
        assert(computeSubnet(ip, 25, net, bcast, cidr));
        assert(cidr == "10.0.4.128/25");
        assert(formatIPv4(bcast) == "10.0.4.255");

        assert(!computeSubnet(ip, 0, net, bcast, cidr));
        assert(!computeSubnet(ip, 31, net, bcast, cidr));
        assert(!computeSubnet(ip, 32, net, bcast, cidr));

        assert(ipInSubnet("192.168.1.99", "192.168.1.0/24"));
        assert(!ipInSubnet("192.168.2.99", "192.168.1.0/24"));
        assert(subnetsMatch("192.168.1.0/24", "192.168.1.50/24"));
        assert(!subnetsMatch("192.168.1.0/24", "192.168.1.0/16"));

        assert(isValidBroadcastIPv4("192.168.1.255"));
        assert(isValidBroadcastIPv4("255.255.255.255"));
        assert(!isValidBroadcastIPv4("127.0.0.1"));
        assert(!isValidBroadcastIPv4("0.0.0.0"));
        assert(!isValidBroadcastIPv4("01.2.3.4"));
        assert(!isValidBroadcastIPv4("not-an-ip"));

        std::vector<LanInterface> lans{
            LanInterface{"Ethernet", "AA:11:22:33:44:55", "192.168.1.10", "192.168.1.255", "192.168.1.0/24"}
        };
        assert(matchesSubnet(lans, "192.168.1.0/24"));
        assert(matchesSubnet(lans, "", "192.168.1.77"));
        assert(!matchesSubnet(lans, "10.144.144.0/24", "10.144.144.5"));

        // Local broadcast whitelist
        assert(isAllowedLocalBroadcast("192.168.1.255", lans));
        assert(isAllowedLocalBroadcast("255.255.255.255", lans));
        assert(!isAllowedLocalBroadcast("8.8.8.8", lans));
        assert(!isAllowedLocalBroadcast("192.168.1.42", lans));
        assert(!isAllowedLocalBroadcast("10.144.144.255", lans));

        // Multi-homed explicit secondary MAC resolution
        CachedPeerWol cached;
        cached.id = "node-multi";
        cached.name = "Workstation";
        cached.mac = "11:22:33:44:55:01";
        cached.lan = {
            LanInterface{"Eth0", "11:22:33:44:55:01", "10.0.0.10", "10.0.0.255", "10.0.0.0/24"},
            LanInterface{"Eth1", "11:22:33:44:55:02", "192.168.2.10", "192.168.2.255", "192.168.2.0/24"}
        };
        auto resolvedSec = resolveInterfaces("11:22:33:44:55:02", &cached);
        assert(resolvedSec.size() == 1 && resolvedSec[0].mac == "11:22:33:44:55:02" && resolvedSec[0].broadcast == "192.168.2.255");
        auto resolvedAll = resolveInterfaces("Workstation", &cached);
        assert(resolvedAll.size() == 2);
    }

    std::puts("test_wake_on_lan: ALL PASSED");
    return 0;
}
