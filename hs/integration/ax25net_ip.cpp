// ============================================================================
//  Unlimited HS - the high-speed multi-tone modem.  SPDX-License-Identifier: MIT
// ----------------------------------------------------------------------------
//  File:   hs/integration/ax25net_ip.cpp  -  bin/unlimited_hs_ax25net_ip
//
//  IPv4 over AX.25 over Unlimited HS, without root: AX25Net's own IpRouter
//  (IPv4 packets in UI frames, PID 0xCC, RFC 1226 style) on two AX25Net
//  stacks, each on a KISS-over-TCP link to an unlimited_hs_modem.  Each
//  stack's "interface" is one end of a datagram socket pair (as in
//  AX25Net's tests/test_ip.cpp) where a TUN device would be: this program
//  holds the other ends, as the kernel would.
//
//  It pings: W1AW (44.0.0.1) sends ICMP echo requests to N0CALL (44.0.0.2);
//  N0CALL's side answers each with an echo reply, as a host's IP stack would;
//  every reply must come back to W1AW intact (IPv4 and ICMP checksums
//  checked).  Prints the round-trip times.
//
//  usage: unlimited_hs_ax25net_ip KISS_PORT_A KISS_PORT_B [COUNT 10] [SIZE 500]
//  (make hs_ax25net AX25NET=path builds it; hs/integration/ax25net_link.py runs it)
// ============================================================================
#include <sys/socket.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "core/Loop.h"
#include "ip/IpRouter.h"
#include "stack/KissTransport.h"
#include "stack/Stack.h"

using namespace axn;

namespace {

std::uint16_t checksum(const std::uint8_t* p, std::size_t n) {
    std::uint32_t s = 0;
    for (std::size_t i = 0; i + 1 < n; i += 2) s += static_cast<std::uint32_t>((p[i] << 8) | p[i + 1]);
    if (n & 1) s += static_cast<std::uint32_t>(p[n - 1] << 8);
    while (s >> 16) s = (s & 0xFFFF) + (s >> 16);
    return static_cast<std::uint16_t>(~s);
}

void put16(std::vector<std::uint8_t>& p, std::size_t at, std::uint16_t v) {
    p[at] = static_cast<std::uint8_t>(v >> 8);
    p[at + 1] = static_cast<std::uint8_t>(v & 0xFF);
}

// IPv4 + ICMP echo (type 8 request, 0 reply)
std::vector<std::uint8_t> icmp(std::uint32_t src, std::uint32_t dst, int type, std::uint16_t id, std::uint16_t seq,
                               const std::vector<std::uint8_t>& data) {
    std::vector<std::uint8_t> p(20 + 8 + data.size(), 0);
    p[0] = 0x45;
    put16(p, 2, static_cast<std::uint16_t>(p.size()));
    put16(p, 4, seq);
    p[8] = 64;
    p[9] = 1;  // ICMP
    for (int i = 0; i < 4; ++i) {
        p[static_cast<std::size_t>(12 + i)] = static_cast<std::uint8_t>(src >> (24 - 8 * i));
        p[static_cast<std::size_t>(16 + i)] = static_cast<std::uint8_t>(dst >> (24 - 8 * i));
    }
    put16(p, 10, checksum(&p[0], 20));
    p[20] = static_cast<std::uint8_t>(type);
    put16(p, 24, id);
    put16(p, 26, seq);
    std::copy(data.begin(), data.end(), p.begin() + 28);
    put16(p, 22, checksum(&p[20], p.size() - 20));
    return p;
}

bool valid(const std::vector<std::uint8_t>& p) {
    return p.size() >= 28 && p[0] == 0x45 && p[9] == 1 && checksum(&p[0], 20) == 0 && checksum(&p[20], p.size() - 20) == 0;
}

std::unique_ptr<Stack> stack(Loop& loop, const std::string& call, int port) {
    std::unique_ptr<Stack> s(new Stack(loop));
    s->setCallsign(call);
    KissParams p;
    p.mode = KissParams::Tcp;
    p.host = "127.0.0.1";
    p.port = port;
    p.txdelay = 100;
    s->addTransport(std::unique_ptr<Transport>(new KissTransport(loop, "hs", p)));
    return s;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: unlimited_hs_ax25net_ip KISS_PORT_A KISS_PORT_B [COUNT] [SIZE]\n");
        return 2;
    }
    const int count = argc > 3 ? std::atoi(argv[3]) : 10, size = argc > 4 ? std::atoi(argv[4]) : 500;
    Loop loop;
    std::unique_ptr<Stack> a = stack(loop, "W1AW-4", std::atoi(argv[1])), b = stack(loop, "N0CALL-4", std::atoi(argv[2]));
    int pa[2], pb[2];
    ::socketpair(AF_UNIX, SOCK_DGRAM, 0, pa);
    ::socketpair(AF_UNIX, SOCK_DGRAM, 0, pb);
    std::vector<IpRoute> ra, rb;
    std::string e;
    parseRoutes("44.0.0.2/32=N0CALL-4", ra, e);
    parseRoutes("44.0.0.1/32=W1AW-4", rb, e);
    IpRouter ia(*a, std::unique_ptr<PacketDevice>(new PairDevice(pa[0])), ra, "", 1500);
    IpRouter ib(*b, std::unique_ptr<PacketDevice>(new PairDevice(pb[0])), rb, "", 1500);
    ia.start();
    ib.start();
    loop.runFor(1500);  // the KISS links come up
    std::uint32_t ipa = 0, ipb = 0;
    parseIp("44.0.0.1", ipa);
    parseIp("44.0.0.2", ipb);
    int replies = 0;
    double total_ms = 0;
    for (int s = 1; s <= count; ++s) {
        std::vector<std::uint8_t> data(static_cast<std::size_t>(size));
        for (std::size_t i = 0; i < data.size(); ++i) data[i] = static_cast<std::uint8_t>(s * 31 + i);
        const std::vector<std::uint8_t> req = icmp(ipa, ipb, 8, 0x4853, static_cast<std::uint16_t>(s), data);
        const Ms t0 = nowMs();
        ::send(pa[1], &req[0], req.size(), 0);
        bool answered = false, back = false;
        // N0CALL's host: answer the request; W1AW's host: wait for the reply
        loop.runUntil([&]() {
            std::uint8_t buf[2048];
            ssize_t n = ::recv(pb[1], buf, sizeof buf, MSG_DONTWAIT);
            if (n > 0 && !answered) {
                std::vector<std::uint8_t> q(buf, buf + n);
                if (valid(q) && q[20] == 8 && q == req) {
                    std::vector<std::uint8_t> d(q.begin() + 28, q.end());
                    const std::vector<std::uint8_t> rep = icmp(ipb, ipa, 0, 0x4853, static_cast<std::uint16_t>(s), d);
                    ::send(pb[1], &rep[0], rep.size(), 0);
                    answered = true;
                }
            }
            n = ::recv(pa[1], buf, sizeof buf, MSG_DONTWAIT);
            if (n > 0) {
                std::vector<std::uint8_t> r(buf, buf + n);
                if (valid(r) && r[20] == 0 && ((r[26] << 8) | r[27]) == s && std::equal(data.begin(), data.end(), r.begin() + 28))
                    back = true;
            }
            return back;
        }, 60000);
        const double ms = static_cast<double>(nowMs() - t0);
        if (back) {
            ++replies;
            total_ms += ms;
            std::printf("   %zu bytes from 44.0.0.2: icmp_seq=%d time=%.0f ms\n", req.size(), s, ms);
        } else {
            std::printf("   icmp_seq=%d: no reply (%s)\n", s, answered ? "the request arrived, the reply did not" : "the request did not arrive");
        }
        std::fflush(stdout);
    }
    std::printf("   %d packets sent, %d replies, %.0f%% loss, average round trip %.0f ms; IP router W1AW out %llu in %llu, "
                "N0CALL out %llu in %llu\n",
                count, replies, 100.0 * (count - replies) / count, replies ? total_ms / replies : 0.0,
                static_cast<unsigned long long>(ia.packetsOut()), static_cast<unsigned long long>(ia.packetsIn()),
                static_cast<unsigned long long>(ib.packetsOut()), static_cast<unsigned long long>(ib.packetsIn()));
    ::close(pa[1]);
    ::close(pb[1]);
    return replies == count ? 0 : 1;
}
