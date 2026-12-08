// ============================================================================
//  Unlimited HS - the high-speed multi-tone modem.  SPDX-License-Identifier: MIT
// ----------------------------------------------------------------------------
//  File:   hs/tools/hs_rx.cpp  -  unlimited_hs_rx
//
//  A WAV file -> every frame found: report, and the payload (good frames in
//  sequence order) written to --out.
// ============================================================================
#include <cstdio>
#include <fstream>

#include "../src/modem.hpp"
#include "hs_cli.hpp"

using namespace unlimited::hs;

int main(int argc, char** argv) {
    std::vector<std::string> flags;
    flags.push_back("min-sum");
    flags.push_back("no-blanker");
    Args a(argc, argv, flags);
    const Profile* p = find_profile(a.str("profile", "ssb"));
    if (!p || a.pos.size() != 1) {
        std::fprintf(stderr, "usage: unlimited_hs_rx --profile ssb|nfm|wfm IN.wav [--out FILE] [--min-sum] [--no-blanker]\n");
        return 2;
    }
    std::vector<float> s;
    int rate = 0;
    if (!load_wav(a.pos[0], s, rate)) return 1;
    if (rate != p->fs) {
        std::fprintf(stderr, "%s is %d Hz; profile %s needs %d Hz\n", a.pos[0].c_str(), rate, p->name, p->fs);
        return 1;
    }
    RxOptions o;
    o.sum_product = !a.has("min-sum");
    o.noise_blanker = !a.has("no-blanker");
    Demodulator dem(*p, o);
    const std::vector<RxFrame> fr = dem.demodulate(s);
    std::vector<std::uint8_t> all;
    int good = 0;
    for (std::size_t i = 0; i < fr.size(); ++i) {
        const RxFrame& f = fr[i];
        std::printf("frame seq %3d at %8.3f s  %-12s %6zu bytes  codewords %d/%d  %s  SNR %5.1f dB  CFO %+7.2f Hz  clock %+6.1f ppm\n",
                    f.seq, static_cast<double>(f.start) / p->fs, mode_info(f.mode).name, f.payload.size(), f.n_cw_ok, f.n_cw,
                    f.ok ? "OK " : "BAD", f.snr_db, f.cfo_hz, f.skew_ppm);
        if (f.ok) {
            ++good;
            all.insert(all.end(), f.payload.begin(), f.payload.end());
        }
    }
    std::printf("%zu frame(s), %d good, %zu bytes\n", fr.size(), good, all.size());
    if (a.has("out")) {
        std::ofstream o2(a.str("out", "").c_str(), std::ios::binary);
        o2.write(reinterpret_cast<const char*>(all.empty() ? 0 : &all[0]), static_cast<std::streamsize>(all.size()));
    }
    return good == static_cast<int>(fr.size()) && good > 0 ? 0 : 1;
}
