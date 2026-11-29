#include <gtest/gtest.h>

#include <vector>

#include "src/NetFilterPolicy.h"

using namespace NetFilterPolicy;

// Ethernet II + IPv4 (20 B header) + the given L4 bytes.
static std::vector<uint8_t> frame(uint8_t proto, std::vector<uint8_t> l4, uint16_t frag = 0, uint16_t ethertype = 0x0800) {
    std::vector<uint8_t> f(14, 0);
    f[12] = ethertype >> 8;
    f[13] = ethertype & 0xff;
    std::vector<uint8_t> ip(20, 0);
    ip[0] = 0x45;
    ip[6] = frag >> 8;
    ip[7] = frag & 0xff;
    ip[9] = proto;
    f.insert(f.end(), ip.begin(), ip.end());
    f.insert(f.end(), l4.begin(), l4.end());
    return f;
}
static std::vector<uint8_t> udp(uint16_t sport, uint16_t dport) {
    return frame(17, { uint8_t(sport >> 8), uint8_t(sport), uint8_t(dport >> 8), uint8_t(dport), 0, 8, 0, 0 });
}
static std::vector<uint8_t> tcp(uint16_t dport, uint8_t flags) {
    std::vector<uint8_t> h(20, 0);
    h[0]  = 0xc0;  // sport 49152
    h[2]  = dport >> 8;
    h[3]  = dport & 0xff;
    h[12] = 0x50;
    h[13] = flags;
    return frame(6, h);
}
static Class cls(const std::vector<uint8_t>& f) { return classify(f.data(), f.size()); }

TEST(NetFilterPolicy, PassesWhatTheTableNeeds) {
    EXPECT_EQ(cls(frame(0, {}, 0, 0x0806)), Pass);     // ARP
    EXPECT_EQ(cls(frame(0, {}, 0, 0x86DD)), Pass);     // IPv6
    EXPECT_EQ(cls(udp(67, 68)), Pass);                 // DHCP offer
    EXPECT_EQ(cls(udp(53, 50000)), Pass);              // DNS answer
    EXPECT_EQ(cls(udp(123, 50001)), Pass);             // NTP answer
    EXPECT_EQ(cls(udp(5353, 5353)), Pass);             // mDNS
    EXPECT_EQ(cls(udp(50002, 5353)), Pass);            // unicast mDNS query
    EXPECT_EQ(cls(tcp(80, 0x10)), Pass);               // ACK on a web connection
    EXPECT_EQ(cls(tcp(80, 0x18)), Pass);               // request data
    EXPECT_EQ(cls(tcp(50003, 0x12)), Pass);            // SYN-ACK to our own connect
    EXPECT_EQ(cls(tcp(81, 0x02)), Pass);               // SYN to a closed port: free (RST)
    EXPECT_EQ(cls(tcp(23, 0x02)), Pass);               // telnet is not built: closed too
    EXPECT_EQ(cls(frame(1, { 0, 0, 0, 0 })), Pass);    // ICMP echo reply
    EXPECT_EQ(cls(frame(1, { 3, 3, 0, 0 })), Pass);    // ICMP unreachable
}

TEST(NetFilterPolicy, NamesTheCostlyClasses) {
    EXPECT_EQ(cls(frame(1, { 8, 0, 0, 0 })), Ping);
    EXPECT_EQ(cls(tcp(80, 0x02)), SynIn);
    EXPECT_EQ(cls(udp(50004, 9)), UdpOther);           // the MiniDune repro
    EXPECT_EQ(cls(udp(1900, 1900)), UdpOther);         // SSDP
    EXPECT_EQ(cls(udp(50005, 9)), UdpOther);
    EXPECT_EQ(cls(frame(17, {}, 0x2000)), Frag);       // MF
    EXPECT_EQ(cls(frame(17, {}, 0x00b9)), Frag);       // offset
    auto df = udp(50007, 9);
    df[14 + 6] = 0x40;                                 // DF only: not a fragment
    EXPECT_EQ(cls(df), UdpOther);
}

TEST(NetFilterPolicy, RuntsAndMalformedPass) {
    std::vector<uint8_t> f = udp(50006, 9);
    EXPECT_EQ(classify(f.data(), 20), Pass);           // shorter than eth + ip
    f[14] = 0x44;                                      // IHL 16 < 20
    EXPECT_EQ(cls(f), Pass);
    f[14] = 0x65;                                      // IPv6 version nibble in an IPv4 ethertype
    EXPECT_EQ(cls(f), Pass);
}

TEST(NetFilterPolicy, LimiterBurstThenRate) {
    Limiter l;
    int     ok = 0;
    for (int i = 0; i < 100; ++i) {
        ok += l.allow(Ping, 1000);  // same instant: only the burst
    }
    EXPECT_EQ(ok, 20);
    EXPECT_EQ(l.dropped[Ping], 80u);
    EXPECT_FALSE(l.allow(Ping, 1050));  // 50 ms at 10/s = half a token
    EXPECT_TRUE(l.allow(Ping, 1100));   // 100 ms = one token
    ok = 0;
    for (uint32_t t = 2000; t < 12000; t += 10) {  // 100 attempts/s for 10 s
        ok += l.allow(Ping, t);
    }
    EXPECT_NEAR(ok, 100 + 9, 10);  // ~10/s, plus what refilled since 1100
    EXPECT_TRUE(l.allow(Pass, 0));
    EXPECT_EQ(l.dropped[Pass], 0u);
}

TEST(NetFilterPolicy, LimiterRefillCapsAtBurstAndSurvivesWrap) {
    Limiter l;
    EXPECT_TRUE(l.allow(SynIn, 0xFFFFFF00u));
    int ok = 0;
    for (int i = 0; i < 100; ++i) {
        ok += l.allow(SynIn, 0x00000100u);  // clock wrapped: 512 ms later
    }
    EXPECT_EQ(ok, 30);  // refill capped at the burst
}

TEST(NetFilterPolicy, EmergencyAdmitsOnlyRecovery) {
    EXPECT_TRUE(essential(frame(0, {}, 0, 0x0806).data(), 34));  // ARP
    auto ack = tcp(80, 0x10);
    EXPECT_TRUE(essential(ack.data(), ack.size()));              // ACK frees our send buffer
    auto data = tcp(80, 0x18);
    EXPECT_TRUE(essential(data.data(), data.size()));
    auto syn = tcp(80, 0x02);
    EXPECT_FALSE(essential(syn.data(), syn.size()));             // no new connections
    auto synack = tcp(50010, 0x12);
    EXPECT_TRUE(essential(synack.data(), synack.size()));        // our own connect completing
    for (auto f : { udp(67, 68), udp(53, 50000), udp(123, 50001) }) {
        EXPECT_TRUE(essential(f.data(), f.size()));
    }
    for (auto f : { udp(5353, 5353), udp(50002, 9), udp(1900, 1900), frame(1, { 8, 0, 0, 0 }), frame(0, {}, 0, 0x86DD),
                    frame(17, { 0, 53, 0, 9 }, 0x2000) }) {
        EXPECT_FALSE(essential(f.data(), f.size()));
    }
    EXPECT_FALSE(essential(ack.data(), 20));  // runt
}
