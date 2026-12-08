// ============================================================================
//  Unlimited HS - the high-speed multi-tone modem.  SPDX-License-Identifier: MIT
// ----------------------------------------------------------------------------
//  File:   hs/tools/hs_channel.cpp  -  unlimited_hs_channel
//
//  A WAV file through the simulated channel (channel.hpp) into another.
// ============================================================================
#include <cstdio>

#include "../src/channel.hpp"
#include "hs_cli.hpp"

using namespace unlimited::hs;

int main(int argc, char** argv) {
    std::vector<std::string> flags;
    flags.push_back("ssb-filter");
    Args a(argc, argv, flags);
    if (a.pos.size() != 2) {
        std::fprintf(stderr,
                     "usage: unlimited_hs_channel IN.wav OUT.wav [--preset awgn|ssb|good|moderate|poor|flutter|nfm|wfm]\n"
                     "       [--snr DB (in 2500 Hz)] [--cnr DB (FM)] [--cfo HZ] [--drift HZ/S] [--ppm PPM]\n"
                     "       [--spread HZ --delay MS] [--qrn PER_S --qrn-db DB] [--ssb-filter] [--seed N]\n");
        return 2;
    }
    std::vector<float> in;
    int rate = 0;
    if (!load_wav(a.pos[0], in, rate)) return 1;
    ChannelSpec s;
    if (a.has("preset") && !channel_preset(a.str("preset", ""), s)) {
        std::fprintf(stderr, "unknown preset %s\n", a.str("preset", "").c_str());
        return 2;
    }
    s.fs = rate;
    s.snr_db = a.num("snr", s.snr_db);
    s.fm_cnr_db = a.num("cnr", s.fm_cnr_db);
    s.cfo_hz = a.num("cfo", s.cfo_hz);
    s.drift_hz_per_s = a.num("drift", s.drift_hz_per_s);
    s.clock_ppm = a.num("ppm", s.clock_ppm);
    s.spread_hz = a.num("spread", s.spread_hz);
    s.delay_ms = a.num("delay", s.delay_ms);
    s.impulse_rate_hz = a.num("qrn", s.impulse_rate_hz);
    s.impulse_db = a.num("qrn-db", s.impulse_db);
    if (a.has("ssb-filter")) s.ssb_filter = true;
    s.seed = static_cast<std::uint64_t>(a.num("seed", 1));
    const std::vector<float> out = apply_channel(in, s);
    return save_wav(a.pos[1], out, rate) ? 0 : 1;
}
