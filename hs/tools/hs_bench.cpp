// ============================================================================
//  Unlimited HS - the high-speed multi-tone modem.  SPDX-License-Identifier: MIT
// ----------------------------------------------------------------------------
//  File:   hs/tools/hs_bench.cpp  -  unlimited_hs_bench
//
//  The measurements of the README: for each profile, channel model, SNR (or
//  FM carrier-to-noise ratio) and mode, F frames of random data go through
//  modulator -> channel simulator -> receiver, exactly as the WAV programs
//  do it (same audio, in memory).  Reported per point: frames fully good,
//  codewords good, net throughput = good payload bits / frame airtime.
//  The "best" column is the fastest mode at that point: what a link with
//  ideal rate adaptation would get.  Every seed is fixed: runs repeat.
// ============================================================================
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <thread>

#include "../src/channel.hpp"
#include "../src/modem.hpp"
#include "hs_cli.hpp"

using namespace unlimited::hs;

namespace {

struct Job {
    const Profile* p;
    std::string channel;
    double snr;  // SNR (2500 Hz) for HF channels, CNR for FM
    int mode;
    int frames;
    double frame_seconds;
    // results
    int frames_ok = 0, cw = 0, cw_ok = 0, frames_found = 0;
    double bits_ok = 0, airtime = 0;
    double snr_est = 0;
    bool done = false;
};

bool is_fm(const std::string& ch) { return ch == "nfm" || ch == "wfm"; }

ChannelSpec spec_for(const Job& j, int frame) {
    ChannelSpec s;
    std::string ch = j.channel;
    if (ch == "impaired") {  // SSB with everything at once
        channel_preset("ssb", s);
        s.cfo_hz = 47;
        s.drift_hz_per_s = 0.05;
        s.clock_ppm = 60;
        s.impulse_rate_hz = 2;
        s.impulse_db = 20;
    } else if (ch == "poor+") {  // CCIR poor with offset, drift and clock error
        channel_preset("poor", s);
        s.cfo_hz = -35;
        s.drift_hz_per_s = 0.05;
        s.clock_ppm = -60;
    } else {
        channel_preset(ch, s);
    }
    s.fs = j.p->fs;
    if (is_fm(ch))
        s.fm_cnr_db = j.snr;
    else
        s.snr_db = j.snr;
    s.seed = static_cast<std::uint64_t>(frame) * 7919u + static_cast<std::uint64_t>(j.mode) * 104729u +
             static_cast<std::uint64_t>((j.snr + 100) * 1000) * 31u + std::hash<std::string>()(ch) % 100000u;
    return s;
}

void run(Job& j) {
    Modulator mod(*j.p);
    RxOptions o;
    Demodulator dem(*j.p, o);
    const std::size_t bytes = bytes_for_seconds(*j.p, j.mode, j.frame_seconds);
    Layout L;
    make_layout(*j.p, j.mode, bytes, L);
    double snr_sum = 0;
    int snr_n = 0;
    for (int f = 0; f < j.frames; ++f) {
        Rng r(static_cast<std::uint64_t>(f) * 1000003u + static_cast<std::uint64_t>(j.mode));
        std::vector<std::uint8_t> data(bytes);
        for (std::size_t i = 0; i < bytes; ++i) data[i] = static_cast<std::uint8_t>(r.next());
        std::vector<float> frame;
        mod.modulate(j.mode, data, static_cast<std::uint8_t>(f), frame);
        const std::size_t gap = static_cast<std::size_t>(0.3 * j.p->fs);
        std::vector<float> audio(gap, 0.0f);
        audio.insert(audio.end(), frame.begin(), frame.end());
        audio.insert(audio.end(), gap, 0.0f);
        const std::vector<float> rx = apply_channel(audio, spec_for(j, f));
        const std::vector<RxFrame> got = dem.demodulate(rx);
        j.cw += L.n_cw;
        j.airtime += L.seconds;
        for (std::size_t k = 0; k < got.size(); ++k) {
            const RxFrame& g = got[k];
            if (g.seq != f || g.mode != j.mode || g.payload.size() != bytes) continue;
            ++j.frames_found;
            for (int c = 0; c < g.n_cw; ++c) {
                if (!g.cw_ok[static_cast<std::size_t>(c)]) continue;
                // count only bytes that really match (a CRC-16 false accept would show here)
                const std::size_t off = static_cast<std::size_t>(c) * static_cast<std::size_t>(L.cw_bytes);
                const std::size_t n = std::min(static_cast<std::size_t>(L.cw_bytes), bytes - off);
                if (std::equal(data.begin() + static_cast<long>(off), data.begin() + static_cast<long>(off + n), g.payload.begin() + static_cast<long>(off))) {
                    ++j.cw_ok;
                    j.bits_ok += 8.0 * static_cast<double>(n);
                }
            }
            if (g.ok && g.payload == data) ++j.frames_ok;
            if (g.ok) {
                snr_sum += g.snr_db;
                ++snr_n;
            }
            break;
        }
    }
    j.snr_est = snr_n ? snr_sum / snr_n : -99;
    j.done = true;
}

double goodput(const Job& j) { return j.airtime > 0 ? j.bits_ok / j.airtime : 0; }

}  // namespace

int main(int argc, char** argv) {
    std::vector<std::string> flags;
    flags.push_back("quick");
    Args a(argc, argv, flags);
    const bool quick = a.has("quick");
    const int frames = static_cast<int>(a.num("frames", quick ? 3 : 10));
    const int threads = static_cast<int>(a.num("threads", std::max(1u, std::thread::hardware_concurrency())));
    const std::string only_p = a.str("profile", ""), only_c = a.str("channel", "");
    const std::string csv = a.str("csv", "hs_bench.csv"), md = a.str("markdown", "hs_bench.md");

    struct Set {
        std::string profile, channel;
        double lo, hi, step;
    };
    std::vector<Set> sets;
    const double st = quick ? 4 : 2;
    sets.push_back(Set{"ssb", "ssb", -12, 36, st});
    sets.push_back(Set{"ssb", "good", -10, 36, st});
    sets.push_back(Set{"ssb", "moderate", -10, 36, st});
    sets.push_back(Set{"ssb", "poor", -10, 36, st});
    sets.push_back(Set{"ssb", "poor+", -10, 36, st});
    sets.push_back(Set{"ssb", "flutter", -10, 36, st});
    sets.push_back(Set{"ssb", "impaired", -10, 36, st});
    sets.push_back(Set{"nfm", "nfm", 2, 44, st});
    sets.push_back(Set{"wfm", "wfm", 2, 44, st});

    std::vector<Job> jobs;
    for (std::size_t i = 0; i < sets.size(); ++i) {
        if (!only_p.empty() && sets[i].profile != only_p) continue;
        if (!only_c.empty() && sets[i].channel != only_c) continue;
        const Profile* p = find_profile(sets[i].profile);
        for (double s = sets[i].lo; s <= sets[i].hi + 1e-9; s += sets[i].step)
            for (int m = p->min_mode; m <= p->max_mode; ++m) {
                Job j;
                j.p = p;
                j.channel = sets[i].channel;
                j.snr = s;
                j.mode = m;
                j.frames = frames;
                j.frame_seconds = a.num("frame-seconds", 5.0);
                jobs.push_back(j);
            }
    }
    // Skip what cannot work: below the SNR where a mode lost every codeword at two SNRs in a row on the same
    // channel (the sweep runs from high SNR to low), the mode is not run again and counts as 0 bit/s.
    std::atomic<std::size_t> next(0);
    std::mutex mu;
    std::map<std::string, double> dead;  // profile/channel/mode -> SNR where it failed every frame twice
    std::map<std::string, int> misses;
    std::vector<std::size_t> order(jobs.size());
    for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [&](std::size_t x, std::size_t y) {
        if (jobs[x].snr != jobs[y].snr) return jobs[x].snr > jobs[y].snr;
        return x < y;
    });
    std::atomic<int> finished(0);
    std::vector<std::thread> pool;
    for (int t = 0; t < threads; ++t)
        pool.push_back(std::thread([&]() {
            for (;;) {
                const std::size_t k = next++;
                if (k >= order.size()) return;
                Job& j = jobs[order[k]];
                std::ostringstream key;
                key << j.p->name << "/" << j.channel << "/" << j.mode;
                {
                    std::lock_guard<std::mutex> g(mu);
                    if (dead.count(key.str()) && j.snr < dead[key.str()]) {
                        j.done = true;
                        ++finished;
                        continue;
                    }
                }
                run(j);
                {
                    std::lock_guard<std::mutex> g(mu);
                    if (j.cw_ok == 0) {
                        if (++misses[key.str()] >= 2 && !dead.count(key.str())) dead[key.str()] = j.snr;
                    } else {
                        misses[key.str()] = 0;
                    }
                    const int f = ++finished;
                    if (f % 50 == 0) std::fprintf(stderr, "  %d / %zu points\n", f, jobs.size());
                }
            }
        }));
    for (std::size_t t = 0; t < pool.size(); ++t) pool[t].join();

    std::ofstream c(csv.c_str());
    c << "profile,channel,snr_db,mode,mode_name,frames,frames_ok,codewords,codewords_ok,airtime_s,net_bps,snr_est_db\n";
    for (std::size_t i = 0; i < jobs.size(); ++i) {
        const Job& j = jobs[i];
        c << j.p->name << "," << j.channel << "," << j.snr << "," << j.mode << "," << mode_info(j.mode).name << "," << j.frames << ","
          << j.frames_ok << "," << j.cw << "," << j.cw_ok << "," << j.airtime << "," << goodput(j) << "," << j.snr_est << "\n";
    }
    // Markdown: per profile/channel, the best mode at each SNR
    std::ofstream m(md.c_str());
    std::string cur;
    for (std::size_t i = 0; i < sets.size(); ++i) {
        const std::string pc = sets[i].profile + "/" + sets[i].channel;
        std::vector<const Job*> js;
        for (std::size_t k = 0; k < jobs.size(); ++k)
            if (jobs[k].p->name == sets[i].profile && jobs[k].channel == sets[i].channel) js.push_back(&jobs[k]);
        if (js.empty()) continue;
        const bool fm = is_fm(sets[i].channel);
        m << "\n### " << pc << "\n\n| " << (fm ? "CNR dB" : "SNR dB (2500 Hz)") << " | best mode | net bit/s | its frames OK | its codewords OK |\n|---|---|---|---|---|\n";
        for (double s = sets[i].lo; s <= sets[i].hi + 1e-9; s += sets[i].step) {
            const Job* best = 0;
            for (std::size_t k = 0; k < js.size(); ++k)
                if (std::fabs(js[k]->snr - s) < 1e-9 && js[k]->airtime > 0 && (!best || goodput(*js[k]) > goodput(*best))) best = js[k];
            if (!best || goodput(*best) <= 0) {
                m << "| " << s << " | - | 0 | - | - |\n";
                continue;
            }
            char line[256];
            std::snprintf(line, sizeof line, "| %g | %s | %.0f | %d/%d | %d/%d |\n", s, mode_info(best->mode).name, goodput(*best),
                          best->frames_ok, best->frames, best->cw_ok, best->cw);
            m << line;
        }
    }
    // thresholds: the lowest SNR from which a mode loses <= 10 % of its frames at every higher SNR
    m << "\n### Mode thresholds (lowest SNR/CNR with <= 10 % frame loss from there up)\n\n| profile/channel | ";
    for (int k = 0; k < mode_count(); ++k) m << mode_info(k).name << " | ";
    m << "\n|---|";
    for (int k = 0; k < mode_count(); ++k) m << "---|";
    m << "\n";
    for (std::size_t i = 0; i < sets.size(); ++i) {
        const Profile* p = find_profile(sets[i].profile);
        bool any = false;
        std::ostringstream row;
        row << "| " << sets[i].profile << "/" << sets[i].channel << " | ";
        for (int k = 0; k < mode_count(); ++k) {
            if (!p->allows(k)) {
                row << " | ";
                continue;
            }
            double thr = 999;
            for (double s = sets[i].hi; s >= sets[i].lo - 1e-9; s -= sets[i].step) {
                const Job* j = 0;
                for (std::size_t q = 0; q < jobs.size(); ++q)
                    if (jobs[q].p == p && jobs[q].channel == sets[i].channel && jobs[q].mode == k && std::fabs(jobs[q].snr - s) < 1e-9) j = &jobs[q];
                if (!j || j->airtime <= 0) break;
                any = true;
                if (j->frames_ok * 10 >= j->frames * 9)
                    thr = s;
                else
                    break;
            }
            if (thr > 900)
                row << "> max | ";
            else
                row << thr << " | ";
        }
        if (any) m << row.str() << "\n";
    }
    std::printf("wrote %s and %s (%zu points, %d frames each)\n", csv.c_str(), md.c_str(), jobs.size(), frames);
    return 0;
}
