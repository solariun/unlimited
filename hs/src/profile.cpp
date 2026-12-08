// ============================================================================
//  Unlimited HS - the high-speed multi-tone modem.  SPDX-License-Identifier: MIT
// ----------------------------------------------------------------------------
//  File:   hs/src/profile.cpp
//
//  The mode ladder, the channel profiles, frame layout and rate choice.
// ============================================================================
#include <algorithm>
#include <cmath>
#include <cstdlib>

#include "ldpc.hpp"
#include "modem.hpp"

namespace unlimited {
namespace hs {

namespace {
const ModeInfo kModes[] = {
    {"MFSK8-1/4x2", Kind::mfsk, 3, 1, 4, 2},  // 0  multi-group 8-FSK, noncoherent
    {"MFSK8-1/4", Kind::mfsk, 3, 1, 4, 1},    // 1
    {"MFSK8-1/2", Kind::mfsk, 3, 1, 2, 1},    // 2
    {"QPSK-1/4", Kind::qam, 2, 1, 4, 1},      // 3  coherent, every carrier
    {"QPSK-1/2", Kind::qam, 2, 1, 2, 1},      // 4
    {"QPSK-3/4", Kind::qam, 2, 3, 4, 1},      // 5
    {"16QAM-1/2", Kind::qam, 4, 1, 2, 1},     // 6
    {"16QAM-3/4", Kind::qam, 4, 3, 4, 1},     // 7
    {"64QAM-2/3", Kind::qam, 6, 2, 3, 1},     // 8
    {"64QAM-5/6", Kind::qam, 6, 5, 6, 1},     // 9
    {"256QAM-3/4", Kind::qam, 8, 3, 4, 1},    // 10
    {"256QAM-8/9", Kind::qam, 8, 8, 9, 1},    // 11
    {"1024QAM-5/6", Kind::qam, 10, 5, 6, 1},  // 12
    {"1024QAM-8/9", Kind::qam, 10, 8, 9, 1},  // 13
};
const int kModeCount = static_cast<int>(sizeof(kModes) / sizeof(kModes[0]));

std::vector<Profile> make_profiles() {
    std::vector<Profile> v;
    // SSB (USB or LSB): 72 carriers, 31.25 Hz apart, 359..2609 Hz (2.25 kHz, inside VARA HF's 2.3 kHz class);
    // 4 ms guard for HF multipath.
    Profile ssb = {"ssb", "HF SSB (USB/LSB) voice passband, 2.25 kHz, 4 ms guard", 0, 8000, 256, 32, 12, 72, 6, 18,
                   0,     11,                                                   150.0, 0.25, 3.2, std::vector<double>()};
    // NFM through microphone and speaker: 86 carriers, 344..3031 Hz (2.69 kHz, like VARA FM Narrow's 2.67 kHz).
    Profile nfm = {"nfm", "VHF/UHF FM via mic/speaker audio, 2.69 kHz, 2 ms guard", 1, 8000, 256, 16, 11, 86, 4, 12,
                   3,     13,                                                    60.0, 0.25, 3.2, std::vector<double>()};
    // FM data port (flat 9600 port): 115 carriers 46.875 Hz apart, 281..5672 Hz (5.39 kHz, VARA FM Wide's band).
    Profile wfm = {"wfm", "VHF/UHF FM via the flat 9600 data port, 5.39 kHz, 1.3 ms guard", 2, 24000, 512, 32, 6, 115, 4, 12,
                   3,     13,                                                         60.0, 0.25, 3.2, std::vector<double>()};
    v.push_back(ssb);
    v.push_back(nfm);
    v.push_back(wfm);
    for (std::size_t i = 0; i < v.size(); ++i) v[i].threshold_db.assign(static_cast<std::size_t>(kModeCount), 99.0);
    // AWGN thresholds: the SNR the receiver reports (2500 Hz; for FM after the discriminator) from which a mode loses at most 1 frame in 10, measured by unlimited_hs_bench (README, results).
    const double ssb_t[] = {-4.0, -4.0, -2.0, -2.0, 2.0, 4.0, 6.0, 10.0, 14.0, 18.0, 22.0, 24.0, 99, 99};
    const double nfm_t[] = {99, 99, 99, 3.0, 3.0, 6.0, 8.0, 12.0, 16.0, 18.0, 21.5, 25.0, 28.0, 31.0};
    const double wfm_t[] = {99, 99, 99, 3.5, 5.5, 10.0, 10.0, 14.0, 20.0, 22.0, 25.5, 29.0, 32.0, 34.5};
    for (int m = 0; m < kModeCount; ++m) {
        v[0].threshold_db[static_cast<std::size_t>(m)] = ssb_t[m];
        v[1].threshold_db[static_cast<std::size_t>(m)] = nfm_t[m];
        v[2].threshold_db[static_cast<std::size_t>(m)] = wfm_t[m];
    }
    return v;
}

int pilot_count(const Profile& p, int q) {
    const int C = p.carriers, ph = 3 * (q % 4);
    int n = 0;
    for (int c = 0; c < C; ++c)
        if (c == 0 || c == C - 1 || c % 12 == ph) ++n;
    return n;
}
}  // namespace

int mode_count() { return kModeCount; }
const ModeInfo& mode_info(int mode) { return kModes[std::max(0, std::min(kModeCount - 1, mode))]; }
int find_mode(const std::string& name) {
    for (int m = 0; m < kModeCount; ++m)
        if (name == kModes[m].name) return m;
    // also accept a number
    if (!name.empty() && name.find_first_not_of("0123456789") == std::string::npos) {
        const int m = std::atoi(name.c_str());
        if (m >= 0 && m < kModeCount) return m;
    }
    return -1;
}

const std::vector<Profile>& profiles() {
    static const std::vector<Profile> v = make_profiles();
    return v;
}

const Profile* find_profile(const std::string& name) {
    const std::vector<Profile>& v = profiles();
    for (std::size_t i = 0; i < v.size(); ++i)
        if (name == v[i].name) return &v[i];
    return 0;
}

int lifting_for(int mode, std::size_t bytes) {
    if (mode <= 3) return 64;              // the slow modes: short codewords keep frames short
    if (bytes <= 2u * 126u) return 64;     // small payloads
    return 256;
}

bool make_layout(const Profile& p, int mode, std::size_t bytes, Layout& L) {
    if (mode < 0 || mode >= kModeCount || !p.allows(mode) || bytes == 0 || bytes > 65535) return false;
    const ModeInfo& mi = kModes[mode];
    L.mode = mode;
    L.bytes = bytes;
    L.z = lifting_for(mode, bytes);
    const int K = kInfoCols * L.z;
    L.cw_bytes = K / 8 - 2;
    L.n_cw = static_cast<int>((bytes + static_cast<std::size_t>(L.cw_bytes) - 1) / static_cast<std::size_t>(L.cw_bytes));
    const long k = K;
    long nb = (k * mi.den + mi.num - 1) / mi.num;
    nb = std::max<long>(nb, (kInfoCols - kPunctured + kCoreRows) * L.z);
    nb = std::min<long>(nb, (kCols - kPunctured) * L.z);
    L.nb = static_cast<int>(nb);
    L.stream_bits = static_cast<long>(L.n_cw) * L.nb * mi.rep;
    // data symbols
    const int q0 = 1 + header_symbols_for(p, mode);  // pilot-pattern index of the first data symbol
    long slots = 0;
    int d = 0;
    if (mi.kind == Kind::mfsk) {
        const int groups = p.carriers / (1 << mi.bits);
        const long per = static_cast<long>(groups) * mi.bits;
        d = static_cast<int>((L.stream_bits + per - 1) / per);
        slots = per * d;
    } else {
        while (slots < L.stream_bits) {
            slots += static_cast<long>(p.carriers - pilot_count(p, q0 + d)) * mi.bits;
            ++d;
        }
    }
    L.slots = slots;
    L.data_symbols = d;
    L.total_symbols = costas_symbols_for(mode) + 1 + header_symbols_for(p, mode) + d;
    L.samples = static_cast<long>(L.total_symbols) * p.symbol_len();
    L.seconds = static_cast<double>(L.samples) / p.fs;
    return true;
}

std::size_t bytes_for_seconds(const Profile& p, int mode, double seconds) {
    Layout L;
    if (!make_layout(p, mode, 1, L)) return 0;
    // grow whole codewords (of the big lifting once past 252 bytes) while the frame fits
    std::size_t best = static_cast<std::size_t>(L.cw_bytes);
    for (int n = 1; n < 200; ++n) {
        const std::size_t small = static_cast<std::size_t>(n) * 126u, big = static_cast<std::size_t>(n) * 510u;
        const std::size_t sizes[2] = {small, big};
        bool any = false;
        for (int i = 0; i < 2; ++i) {
            if (sizes[i] > 65535) continue;
            Layout t;
            if (!make_layout(p, mode, sizes[i], t)) continue;
            if (t.seconds <= seconds) {
                best = std::max(best, sizes[i]);
                any = true;
            }
        }
        if (!any) break;
    }
    return best;
}

double mode_peak_bps(const Profile& p, int mode) {
    const ModeInfo& mi = mode_info(mode);
    double cells;
    if (mi.kind == Kind::mfsk)
        cells = p.carriers / (1 << mi.bits);
    else
        cells = p.carriers - 0.25 * (pilot_count(p, 0) + pilot_count(p, 1) + pilot_count(p, 2) + pilot_count(p, 3));
    return cells * mi.bits * mi.num / mi.den / mi.rep / p.symbol_seconds();
}

int recommend_mode(const Profile& p, double snr_db, double margin_db) {
    int best = p.min_mode;
    for (int m = p.min_mode; m <= p.max_mode; ++m)
        if (p.threshold_db[static_cast<std::size_t>(m)] + margin_db <= snr_db) best = m;
    return best;
}

}  // namespace hs
}  // namespace unlimited
