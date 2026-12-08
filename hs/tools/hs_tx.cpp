// ============================================================================
//  Unlimited HS - the high-speed multi-tone modem.  SPDX-License-Identifier: MIT
// ----------------------------------------------------------------------------
//  File:   hs/tools/hs_tx.cpp  -  unlimited_hs_tx
//
//  Bytes (a file, or random test data) -> frames -> a WAV file.
// ============================================================================
#include <cstdio>
#include <fstream>
#include <iterator>

#include "../src/modem.hpp"
#include "hs_cli.hpp"

using namespace unlimited::hs;

static int usage() {
    std::fprintf(stderr,
                 "usage: unlimited_hs_tx --profile ssb|nfm|wfm --mode NAME|N (--in FILE | --random BYTES) --out FILE.wav\n"
                 "                       [--frame-seconds S (5)] [--gap S (0.5)] [--seed N] [--list]\n");
    return 2;
}

int main(int argc, char** argv) {
    Args a(argc, argv, std::vector<std::string>(1, "list"));
    if (a.has("list")) {
        for (std::size_t i = 0; i < profiles().size(); ++i) {
            const Profile& p = profiles()[i];
            std::printf("%s: %s\n  fs %d Hz, %d carriers x %.3f Hz (%.0f..%.0f Hz), symbol %.2f ms\n", p.name, p.description,
                        p.fs, p.carriers, p.spacing_hz(), p.low_hz(), p.high_hz(), 1e3 * p.symbol_seconds());
            for (int m = p.min_mode; m <= p.max_mode; ++m)
                std::printf("    %2d %-12s %8.0f bit/s peak\n", m, mode_info(m).name, mode_peak_bps(p, m));
        }
        return 0;
    }
    const Profile* p = find_profile(a.str("profile", "ssb"));
    const int mode = find_mode(a.str("mode", ""));
    if (!p || mode < 0 || !a.has("out")) return usage();
    std::vector<std::uint8_t> data;
    if (a.has("in")) {
        std::ifstream f(a.str("in", "").c_str(), std::ios::binary);
        if (!f) {
            std::fprintf(stderr, "cannot read %s\n", a.str("in", "").c_str());
            return 1;
        }
        data.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    } else if (a.has("random")) {
        Rng r(static_cast<std::uint64_t>(a.num("seed", 1)));
        data.resize(static_cast<std::size_t>(a.num("random", 1000)));
        for (std::size_t i = 0; i < data.size(); ++i) data[i] = static_cast<std::uint8_t>(r.next());
    } else {
        return usage();
    }
    if (data.empty()) return usage();
    const std::size_t per = bytes_for_seconds(*p, mode, a.num("frame-seconds", 5.0));
    const std::size_t gap = static_cast<std::size_t>(a.num("gap", 0.5) * p->fs);
    Modulator mod(*p);
    std::vector<float> out(gap, 0.0f), frame;
    int seq = 0;
    for (std::size_t off = 0; off < data.size(); off += per, ++seq) {
        const std::vector<std::uint8_t> chunk(data.begin() + static_cast<long>(off),
                                              data.begin() + static_cast<long>(std::min(data.size(), off + per)));
        if (!mod.modulate(mode, chunk, static_cast<std::uint8_t>(seq), frame)) {
            std::fprintf(stderr, "mode %s is not allowed on profile %s\n", mode_info(mode).name, p->name);
            return 1;
        }
        out.insert(out.end(), frame.begin(), frame.end());
        out.insert(out.end(), gap, 0.0f);
    }
    if (!save_wav(a.str("out", ""), out, p->fs)) return 1;
    Layout L;
    make_layout(*p, mode, per, L);
    std::printf("%s %s: %zu bytes in %d frame(s), %.2f s of audio; full frame %zu bytes / %.2f s = %.0f bit/s\n", p->name,
                mode_info(mode).name, data.size(), seq, static_cast<double>(out.size()) / p->fs, per, L.seconds, L.net_bps());
    return 0;
}
