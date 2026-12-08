// ============================================================================
//  Unlimited HS - the high-speed multi-tone modem.  SPDX-License-Identifier: MIT
// ----------------------------------------------------------------------------
//  File:   hs/tools/hs_air.cpp  -  unlimited_hs_air
//
//  Several stations sharing one simulated channel (air.hpp): each with its own
//  mistuning, clock error, level and path, taking turns by p-persistent CSMA
//  on its receiver's DCD.  Prints the event log and who heard what.
// ============================================================================
#include <cstdio>
#include <cstdlib>

#include "../src/air.hpp"
#include "hs_cli.hpp"

using namespace unlimited::hs;

int main(int argc, char** argv) {
    std::vector<std::string> flags;
    flags.push_back("quiet");
    Args a(argc, argv, flags);
    if (a.has("help")) {
        std::fprintf(stderr,
                     "usage: unlimited_hs_air [--profile ssb|nfm|wfm] [--stations N (2..8)] [--snr DB] [--mode M]\n"
                     "       [--frames N] [--bytes N] [--spread HZ --delay MS] [--access ordered|slotted|persistent|aloha]\n"
                     "       [--cw SLOTS (2 per other station)] [--persist P] [--slot MS] [--txdelay MS] [--seed N] [--quiet]\n");
        return 2;
    }
    const Profile* p = find_profile(a.str("profile", "ssb"));
    if (!p) {
        std::fprintf(stderr, "unknown profile\n");
        return 2;
    }
    const int n = std::max(2, std::min(8, static_cast<int>(a.num("stations", 3))));
    // every station different: mistuning, sound-card clock, level
    static const double cfo[8] = {+42, -71, +13, -28, +95, -110, +60, -5};
    static const double ppm[8] = {+80, -55, +20, -95, +40, -10, +65, -30};
    static const double gain[8] = {0, -8, +5, -3, -12, +2, -6, +8};
    static const char* names[8] = {"A", "B", "C", "D", "E", "F", "G", "H"};
    std::vector<StationSpec> st;
    for (int i = 0; i < n; ++i) {
        StationSpec s;
        s.name = names[i];
        s.cfo_hz = p->max_cfo_hz < 100 ? cfo[i] * 0.5 : cfo[i];
        s.clock_ppm = ppm[i];
        s.gain_db = gain[i];
        s.spread_hz = a.num("spread", 0);
        s.delay_ms = a.num("delay", s.spread_hz > 0 ? 1 : 0);
        s.mode = static_cast<int>(a.num("mode", p->allows(6) ? 6 : p->min_mode));
        s.frames = static_cast<int>(a.num("frames", 3));
        s.bytes = static_cast<std::size_t>(a.num("bytes", 400));
        s.first_s = 0.2 * i;  // all want the channel at about the same time
        st.push_back(s);
    }
    AirSpec as;
    as.snr_db = a.num("snr", 20);
    const std::string acc = a.str("access", "ordered");
    as.csma = acc != "aloha";
    as.access.mode = acc == "persistent" ? AccessOptions::persistent : acc == "slotted" ? AccessOptions::slotted : AccessOptions::ordered;
    // as the modem does: two slots per other station (2..16)
    as.access.cw = static_cast<int>(a.num("cw", std::max(4, std::min(16, 2 * (n - 1)))));
    as.access.persist = static_cast<int>(a.num("persist", 63));
    as.access.slot_ms = a.num("slot", acc == "persistent" ? 100 : 200);
    as.access.txdelay_ms = a.num("txdelay", 100);
    as.fm = std::string(p->name) != "ssb";
    as.seed = static_cast<std::uint64_t>(a.num("seed", 7));
    const AirResult r = run_air(*p, st, as);
    if (!a.has("quiet")) std::fputs(r.log.c_str(), stdout);
    std::printf("\n%s, %d stations, %s, SNR %.0f dB (0 dB station), %s\n", p->name, n, mode_info(st[0].mode).name, as.snr_db,
                !as.csma ? "ALOHA (no listening)" : as.access.mode == AccessOptions::ordered ? "ordered turns (sender id in the header), slotted backoff when unknown" : as.access.mode == AccessOptions::slotted ? "synchronized slotted backoff on DCD" : "KISS p-persistent CSMA on DCD");
    std::printf("stations:");
    for (int i = 0; i < n; ++i) std::printf("  %s %+.0f Hz %+.0f ppm %+.0f dB", st[i].name.c_str(), st[i].cfo_hz, st[i].clock_ppm, st[i].gain_db);
    std::printf("\n%zu transmissions, %d overlapped, %d false frames, %.1f s, channel busy %.1f s\n", r.tx.size(), r.collisions,
                r.false_frames, r.seconds, r.busy_seconds);
    int delivered = 0, wanted = 0;
    for (std::size_t k = 0; k < r.tx.size(); ++k)
        for (int i = 0; i < n; ++i)
            if (i != r.tx[k].station) {
                ++wanted;
                if (r.heard[static_cast<std::size_t>(i)][k]) ++delivered;
            }
    std::printf("delivered %d of %d (frame, receiver) pairs; net %.0f bit/s of frames every station heard\n", delivered, wanted,
                r.seconds > 0 ? r.payload_bits_delivered / r.seconds : 0.0);
    return delivered == wanted && r.false_frames == 0 ? 0 : 1;
}
