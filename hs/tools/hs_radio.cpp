// ============================================================================
//  Unlimited HS - the high-speed multi-tone modem.  SPDX-License-Identifier: MIT
// ----------------------------------------------------------------------------
//  File:   hs/tools/hs_radio.cpp  -  unlimited_hs_radio
//
//  The on-air test: a real radio through its sound card and PTT (the same
//  device and PTT options as unlimited_hs_modem and unlimited_modem).
//
//    levels  the receive audio, live: level, peak, noise floor (set the radio's
//            USB/line levels before anything is sent)
//    tune    key up and send HS frames back to back for --seconds (set the
//            transmit level: ALC at zero, the power where you want it)
//    tx      key up and send the test ladder: frames of known content in every
//            mode asked, each opening with "UNLIMITED HS TEST DE <CALL>" (the
//            station's identification); --record FILE records the input at the
//            same time (a loopback cable, or the radio's TX monitor)
//    rx      decode the input (a sound card, or a recording: --input wav:FILE)
//            and check every byte against the known test content; prints one
//            line per frame and a table of what each mode delivered
//
//  The test content is a fixed function of (seed, mode, frame number, byte
//  position), so the receiver needs no file from the sender: any station that
//  hears the ladder can measure it.
// ============================================================================
#include <signal.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../../pc/audio.hpp"
#include "../../pc/ptt.hpp"
#include "../../pc/radio_options.hpp"
#include "../../pc/resampler.hpp"
#include "../../pc/wav.hpp"
#include "../src/stream.hpp"

using namespace unlimited::hs;
namespace upc = unlimited::pc;

namespace {

volatile sig_atomic_t g_stop = 0;
void on_signal(int) { g_stop = 1; }

const double kMaxKeySeconds = 60;  // no single transmission longer than this

// Audio from the input device, at the profile's rate (filled by the device's thread).
class Collector : public unlimited::SampleSink {
public:
    void write(const std::int16_t* in, std::size_t count) override {
        std::lock_guard<std::mutex> l(m_);
        for (std::size_t i = 0; i < count; ++i) q_.push_back(in[i] / 32768.0f);
    }
    std::size_t take(std::vector<float>& out, std::size_t max) {
        std::lock_guard<std::mutex> l(m_);
        const std::size_t n = std::min(max, q_.size());
        out.assign(q_.begin(), q_.begin() + static_cast<long>(n));
        q_.erase(q_.begin(), q_.begin() + static_cast<long>(n));
        return n;
    }

private:
    std::mutex m_;
    std::deque<float> q_;
};

struct Opts {
    std::string cmd;
    std::string profile = "ssb";
    std::string call;
    std::string modes = "all";
    int frames = 1;
    double frame_seconds = 5;
    double gap = 1.0;
    double seconds = -1;  // levels 20, tune 10, rx until Ctrl-C (or the file's end)
    int tune_mode = 6;
    double level_db = 0;
    std::uint64_t seed = 1;
    std::string record, save, report;
};

void usage(const upc::RadioOptions& ro) {
    std::fprintf(stderr,
                 "usage: unlimited_hs_radio levels|tune|tx|rx [options] [sound card and PTT options]\n"
                 "  --profile ssb|nfm|wfm        (ssb)\n"
                 "  levels  [--seconds 20]       the receive audio, once a second: level, peak, noise floor\n"
                 "  tune    --call CALL [--seconds 10] [--tune-mode 6]\n"
                 "                               key up and send frames back to back (set ALC and power)\n"
                 "  tx      --call CALL [--modes all|3-11|3,6,9] [--frames 1] [--frame-seconds 5] [--gap 1]\n"
                 "          [--record FILE.wav] [--save FILE.wav]\n"
                 "                               the test ladder; --record: the input meanwhile (loopback),\n"
                 "                               --save: the audio sent\n"
                 "  rx      [--seconds S] [--record FILE.wav] [--report FILE.md]\n"
                 "                               decode the input and check it against the test content;\n"
                 "                               a recording: --input wav:FILE (any rate)\n"
                 "  --level DB    transmit level against the modem's own (-12 dBFS RMS, peaks clipped at -2 dBFS); 0\n"
                 "  --seed N      the test content (sender and receiver must agree); 1\n"
                 "Ctrl-C stops between frames; a frame is never longer than %.0f s on the air.\n%s",
                 kMaxKeySeconds, ro.help().c_str());
}

// ---- the test content
std::uint64_t mix64(std::uint64_t z) {
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}
std::uint8_t test_byte(std::uint64_t seed, int mode, int index, std::size_t pos) {
    return static_cast<std::uint8_t>(
        mix64(seed * 0x9E3779B97F4A7C15ull + static_cast<std::uint64_t>(mode) * 0x100000001B3ull +
              static_cast<std::uint64_t>(index) * 0x1000193ull + static_cast<std::uint64_t>(pos) * 0xD6E8FEB86659FD93ull) &
        0xFF);
}
std::string id_text(const std::string& call, const Profile& p, int mode, int index) {
    char b[128];
    std::snprintf(b, sizeof b, "UNLIMITED HS TEST DE %s %s %s #%d\n", call.c_str(), p.name, mode_info(mode).name, index);
    return b;
}
std::vector<std::uint8_t> test_payload(const Profile& p, int mode, int index, std::size_t bytes, const std::string& call,
                                       std::uint64_t seed) {
    const std::string t = id_text(call, p, mode, index);
    std::vector<std::uint8_t> v(bytes);
    for (std::size_t i = 0; i < bytes; ++i) v[i] = i < t.size() ? static_cast<std::uint8_t>(t[i]) : test_byte(seed, mode, index, i);
    return v;
}

bool parse_modes(const std::string& s, const Profile& p, std::vector<int>& out) {
    out.clear();
    if (s == "all") {
        for (int m = p.min_mode; m <= p.max_mode; ++m) out.push_back(m);
        return true;
    }
    std::size_t at = 0;
    while (at <= s.size()) {
        std::size_t e = s.find(',', at);
        if (e == std::string::npos) e = s.size();
        const std::string part = s.substr(at, e - at);
        const std::size_t dash = part.find('-');
        int a = std::atoi(part.c_str()), b = a;
        if (dash != std::string::npos) b = std::atoi(part.c_str() + dash + 1);
        for (int m = a; m <= b; ++m) {
            if (!p.allows(m)) return false;
            out.push_back(m);
        }
        at = e + 1;
    }
    return !out.empty();
}

// ---- receive-side bookkeeping
struct ModeStats {
    int frames = 0, cw = 0, cw_ok = 0;
    long bytes_good = 0, bytes_checked = 0, bytes_wrong = 0;
    double airtime = 0, snr = 0, cfo = 0, ppm = 0;
};

class Checker {
public:
    Checker(const Profile& p, std::uint64_t seed) : p_(p), seed_(seed) {}
    void frame(const RxFrame& f, double t_s) {
        Layout L;
        if (!make_layout(p_, f.mode, f.payload.size(), L)) return;
        ModeStats& m = stats_[f.mode];
        ++m.frames;
        m.cw += f.n_cw;
        m.cw_ok += f.n_cw_ok;
        m.airtime += L.seconds;
        m.snr += f.snr_db;
        m.cfo += f.cfo_hz;
        m.ppm += f.skew_ppm;
        // the identification line, when its codeword arrived
        std::size_t text_len = 0;
        std::string ident;
        if (!f.cw_ok.empty() && f.cw_ok[0]) {
            for (std::size_t i = 0; i < f.payload.size() && i < 96; ++i)
                if (f.payload[i] == '\n') {
                    text_len = i + 1;
                    break;
                }
            if (text_len) ident.assign(f.payload.begin(), f.payload.begin() + static_cast<long>(text_len - 1));
        }
        long good = 0, checked = 0, wrong = 0;
        for (std::size_t c = 0; c < f.cw_ok.size(); ++c) {
            if (!f.cw_ok[c]) continue;
            const std::size_t a = c * static_cast<std::size_t>(L.cw_bytes), b = std::min(f.payload.size(), a + static_cast<std::size_t>(L.cw_bytes));
            for (std::size_t i = a; i < b; ++i) {
                ++good;
                const std::size_t from = text_len ? text_len : 96;  // without the text line, skip where it may be
                if (i < from) continue;
                ++checked;
                if (f.payload[i] != test_byte(seed_, f.mode, f.seq, i)) ++wrong;
            }
        }
        m.bytes_good += good;
        m.bytes_checked += checked;
        m.bytes_wrong += wrong;
        std::printf("%8.2f s  %-12s #%-3d %2d/%-2d codewords  %5ld/%-5zu bytes checked%s  SNR %5.1f dB  cfo %+6.1f Hz  clock %+5.0f ppm  %s\n",
                    t_s, mode_info(f.mode).name, f.seq, f.n_cw_ok, f.n_cw, checked, f.payload.size(),
                    wrong ? " WRONG BYTES!" : "", f.snr_db, f.cfo_hz, f.skew_ppm, ident.empty() ? "(no id line)" : ident.c_str());
        std::fflush(stdout);
    }
    std::string table() const {
        std::string out =
            "| Mode | Frames | Codewords good | Bytes checked | Wrong | Mean SNR dB | Mean CFO Hz | Mean clock ppm | Net bit/s (checked bytes / airtime) |\n"
            "|---|---|---|---|---|---|---|---|---|\n";
        char b[320];
        for (std::map<int, ModeStats>::const_iterator it = stats_.begin(); it != stats_.end(); ++it) {
            const ModeStats& m = it->second;
            std::snprintf(b, sizeof b, "| %d %s | %d | %d/%d | %ld | %ld | %.1f | %+.1f | %+.0f | %.0f |\n", it->first, mode_info(it->first).name,
                          m.frames, m.cw_ok, m.cw, m.bytes_checked, m.bytes_wrong, m.snr / m.frames, m.cfo / m.frames, m.ppm / m.frames,
                          m.airtime > 0 ? 8.0 * static_cast<double>(m.bytes_good) / m.airtime : 0.0);
            out += b;
        }
        if (stats_.empty()) out += "| (no frame heard) | | | | | | | | |\n";
        return out;
    }
    long wrong() const {
        long w = 0;
        for (std::map<int, ModeStats>::const_iterator it = stats_.begin(); it != stats_.end(); ++it) w += it->second.bytes_wrong;
        return w;
    }

private:
    const Profile& p_;
    std::uint64_t seed_;
    std::map<int, ModeStats> stats_;
};

// Decodes audio at the profile's rate, frame by frame, as it comes.
void decode_all(const Profile& p, const std::vector<float>& x, Checker& ck) {
    StreamReceiver rx(p);
    std::vector<RxFrame> got;
    const std::size_t B = static_cast<std::size_t>(0.02 * p.fs);
    for (std::size_t at = 0; at < x.size(); at += B) rx.push(&x[at], std::min(B, x.size() - at), got);
    rx.flush(got);
    for (std::size_t i = 0; i < got.size(); ++i) ck.frame(got[i], static_cast<double>(got[i].start) / p.fs);
}

std::vector<std::int16_t> to_pcm(const std::vector<float>& x, double gain, std::uint32_t from, std::uint32_t to, bool& clipped) {
    std::vector<float> y;
    if (from == to) {
        y = x;
    } else {
        upc::Resampler r(from, to);
        r.process(&x[0], x.size(), y);
        r.flush(y);
    }
    std::vector<std::int16_t> pcm(y.size());
    clipped = false;
    for (std::size_t i = 0; i < y.size(); ++i) {
        float v = static_cast<float>(y[i] * gain);
        if (v > 1.0f || v < -1.0f) clipped = true;
        v = std::max(-1.0f, std::min(1.0f, v));
        pcm[i] = static_cast<std::int16_t>(v * 32767.0f);
    }
    return pcm;
}

// One transmission: key, TX delay of silence, the audio, unkey.
bool transmit(upc::Ptt& ptt, const upc::RadioOptions& ro, const std::vector<std::int16_t>& pcm, std::uint32_t rate, double txdelay_ms) {
    std::string err;
    std::unique_ptr<upc::OutputDevice> out = upc::open_output(ro.output, err, rate);
    if (!out) {
        std::fprintf(stderr, "output: %s\n", err.c_str());
        return false;
    }
    if (!ptt.key(true)) {
        std::fprintf(stderr, "PTT: could not key the radio (%s)\n", ptt.description().c_str());
        return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(static_cast<int>(txdelay_ms)));
    upc::MemorySource src(pcm);
    const bool ok = out->start(src, rate) && out->drain();
    ptt.key(false);
    if (!ok) std::fprintf(stderr, "output: %s\n", out->error().c_str());
    return ok;
}

}  // namespace

int main(int argc, char** argv) {
    Opts o;
    upc::RadioOptions ro(upc::k_radio_input | upc::k_radio_output | upc::k_radio_ptt);
    for (int i = 1; i < argc; ++i) {
        const std::string k = argv[i];
        bool has_value = false;
        if (ro.takes(k, has_value)) {
            std::string v, err;
            if (has_value) {
                if (i + 1 >= argc) {
                    std::fprintf(stderr, "%s needs a value\n", k.c_str());
                    return 2;
                }
                v = argv[++i];
            }
            if (!ro.apply(k, v, err)) {
                std::fprintf(stderr, "%s\n", err.c_str());
                return 2;
            }
            continue;
        }
        if (k == "-h" || k == "--help") {
            usage(ro);
            return 0;
        }
        if (k.size() < 2 || k[0] != '-') {
            if (!o.cmd.empty()) {
                usage(ro);
                return 2;
            }
            o.cmd = k;
            continue;
        }
        if (i + 1 >= argc) {
            std::fprintf(stderr, "%s needs a value\n", k.c_str());
            return 2;
        }
        const std::string v = argv[++i];
        if (k == "--profile") o.profile = v;
        else if (k == "--call") o.call = v;
        else if (k == "--modes") o.modes = v;
        else if (k == "--frames") o.frames = std::atoi(v.c_str());
        else if (k == "--frame-seconds") o.frame_seconds = std::atof(v.c_str());
        else if (k == "--gap") o.gap = std::atof(v.c_str());
        else if (k == "--seconds") o.seconds = std::atof(v.c_str());
        else if (k == "--tune-mode") o.tune_mode = std::atoi(v.c_str());
        else if (k == "--level") o.level_db = std::atof(v.c_str());
        else if (k == "--seed") o.seed = static_cast<std::uint64_t>(std::atoll(v.c_str()));
        else if (k == "--record") o.record = v;
        else if (k == "--save") o.save = v;
        else if (k == "--report") o.report = v;
        else {
            std::fprintf(stderr, "unknown option %s\n", k.c_str());
            usage(ro);
            return 2;
        }
    }
    if (ro.list_devices) {
        upc::print_devices(stdout);
        return 0;
    }
    const Profile* pp = find_profile(o.profile);
    if (!pp || (o.cmd != "levels" && o.cmd != "tune" && o.cmd != "tx" && o.cmd != "rx")) {
        usage(ro);
        return 2;
    }
    const Profile& p = *pp;
    ::signal(SIGINT, on_signal);
    ::signal(SIGTERM, on_signal);
    std::string err;
    const double txdelay_ms = 150;  // PTT to audio: most radios need 50-150 ms to switch

    // ------------------------------------------------------------ receiving
    if (o.cmd == "levels" || o.cmd == "rx") {
        if (ro.input.empty()) {
            std::fprintf(stderr, "unlimited_hs_radio %s: give the input (--input or -d; a recording: --input wav:FILE)\n", o.cmd.c_str());
            return 2;
        }
        std::unique_ptr<upc::InputDevice> in = upc::open_input(ro.input, err, ro.rate_hz);
        if (!in) {
            std::fprintf(stderr, "input: %s\n", err.c_str());
            return 1;
        }
        Collector col;
        upc::ResamplingSink rs(col, in->sample_rate_hz(), static_cast<std::uint32_t>(p.fs));
        std::fprintf(stderr, "input: %s, %u Hz -> %d Hz (%s)\n", in->description().c_str(), in->sample_rate_hz(), p.fs, p.name);
        if (!in->start(rs, in->sample_rate_hz())) {
            std::fprintf(stderr, "input: %s\n", in->error().c_str());
            return 1;
        }
        // wav: and null run whole inside start(): once drained, nothing more comes
        const bool file = ro.input.compare(0, 4, "wav:") == 0 || ro.input == "null";
        int silent_ms = 0;  // a live device that delivers nothing is a wrong --input
        const double limit = o.seconds > 0 ? o.seconds : (o.cmd == "levels" ? 20 : 1e12);
        std::vector<float> all, blk;
        Checker ck(p, o.seed);
        StreamReceiver rx(p);
        std::vector<RxFrame> got;
        double t = 0, next_print = 1;
        double sum2 = 0, peak = 0;
        long n_sec = 0;
        if (o.cmd == "levels")
            std::printf("  time   level dBFS  peak dBFS  in-band dB  noise floor dB  DCD   (aim: noise around -40..-30 dBFS, "
                        "a signal's peaks under -6)\n");
        while (!g_stop && t < limit) {
            const std::size_t n = col.take(blk, static_cast<std::size_t>(0.02 * p.fs));
            if (n == 0) {
                if (file) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
                if ((silent_ms += 10) >= 5000) {
                    std::fprintf(stderr, "input: no audio for 5 s; is --input the radio's sound card? (--list)\n");
                    break;
                }
                continue;
            }
            silent_ms = 0;
            if (!o.record.empty()) all.insert(all.end(), blk.begin(), blk.end());
            for (std::size_t i = 0; i < n; ++i) {
                sum2 += blk[i] * blk[i];
                peak = std::max(peak, static_cast<double>(std::fabs(blk[i])));
            }
            n_sec += static_cast<long>(n);
            got.clear();
            rx.push(&blk[0], n, got);
            for (std::size_t i = 0; i < got.size(); ++i) ck.frame(got[i], static_cast<double>(got[i].start) / p.fs);
            t += static_cast<double>(n) / p.fs;
            if (o.cmd == "levels" && t >= next_print) {
                std::printf("%6.0f s  %9.1f  %9.1f  %10.1f  %14.1f  %s\n", t, 10 * std::log10(sum2 / std::max(1L, n_sec) + 1e-12),
                            20 * std::log10(peak + 1e-9), rx.level_db(), rx.noise_floor_db(), rx.dcd() ? "busy" : "free");
                std::fflush(stdout);
                next_print += 1;
                sum2 = peak = 0;
                n_sec = 0;
            }
        }
        in->stop();
        got.clear();
        rx.flush(got);
        for (std::size_t i = 0; i < got.size(); ++i) ck.frame(got[i], static_cast<double>(got[i].start) / p.fs);
        if (!o.record.empty()) {
            if (unlimited::wav::write_wav(o.record, all, static_cast<std::uint32_t>(p.fs), err))
                std::fprintf(stderr, "recorded %.1f s to %s\n", all.size() / static_cast<double>(p.fs), o.record.c_str());
            else
                std::fprintf(stderr, "record: %s\n", err.c_str());
        }
        if (o.cmd == "rx") {
            const std::string tb = ck.table();
            std::printf("\n%s", tb.c_str());
            if (!o.report.empty()) {
                FILE* f = std::fopen(o.report.c_str(), "w");
                if (f) {
                    std::fprintf(f, "# Unlimited HS on-air test: %s, input %s, seed %llu\n\n%s", p.name, ro.input.c_str(),
                                 static_cast<unsigned long long>(o.seed), tb.c_str());
                    std::fclose(f);
                }
            }
            if (ck.wrong()) std::printf("\nWARNING: %ld bytes in codewords that passed their CRC differ from the test content\n", ck.wrong());
        }
        return 0;
    }

    // ------------------------------------------------------------ transmitting
    if (o.call.empty()) {
        std::fprintf(stderr, "unlimited_hs_radio %s: --call CALL is required (the station's identification goes in every frame)\n",
                     o.cmd.c_str());
        return 2;
    }
    if (ro.output.empty()) {
        std::fprintf(stderr, "unlimited_hs_radio %s: give the output (--output or -d; a dry run: --output wav:FILE)\n", o.cmd.c_str());
        return 2;
    }
    if (o.frame_seconds <= 0 || o.frame_seconds > kMaxKeySeconds - 1) {
        std::fprintf(stderr, "--frame-seconds must be in (0, %.0f)\n", kMaxKeySeconds - 1);
        return 2;
    }
    std::uint32_t out_rate = 0;
    {
        std::unique_ptr<upc::OutputDevice> probe = upc::open_output(ro.output, err, ro.rate_hz);
        if (!probe) {
            std::fprintf(stderr, "output: %s\n", err.c_str());
            return 1;
        }
        out_rate = probe->sample_rate_hz() ? probe->sample_rate_hz() : static_cast<std::uint32_t>(p.fs);
        std::fprintf(stderr, "output: %s, %d Hz -> %u Hz\n", probe->description().c_str(), p.fs, out_rate);
    }
    std::unique_ptr<upc::Ptt> ptt = upc::open_ptt(ro.ptt, err);
    if (!ptt) {
        std::fprintf(stderr, "ptt: %s\n", err.c_str());
        return 1;
    }
    std::fprintf(stderr, "PTT: %s\n", ptt->description().c_str());
    const double gain = std::pow(10.0, o.level_db / 20);
    Modulator mod(p);

    // the transmissions: (mode, index, audio at fs)
    struct Tx {
        int mode, index;
        std::size_t bytes;
        std::vector<float> audio;
    };
    std::vector<Tx> plan;
    if (o.cmd == "tune") {
        if (!p.allows(o.tune_mode)) {
            std::fprintf(stderr, "--tune-mode %d is not allowed on %s\n", o.tune_mode, p.name);
            return 2;
        }
        const double secs = std::min(o.seconds > 0 ? o.seconds : 10.0, kMaxKeySeconds - 1);
        Tx t;
        t.mode = o.tune_mode;
        t.index = 0;
        t.bytes = 0;
        for (int k = 0; static_cast<double>(t.audio.size()) < secs * p.fs; ++k) {
            const std::size_t bytes = bytes_for_seconds(p, o.tune_mode, 2.0);
            std::vector<float> a;
            mod.modulate(o.tune_mode, test_payload(p, o.tune_mode, k, bytes, o.call, o.seed), static_cast<std::uint8_t>(k), a);
            t.audio.insert(t.audio.end(), a.begin(), a.end());
            t.bytes += bytes;
        }
        plan.push_back(t);
    } else {
        std::vector<int> modes;
        if (!parse_modes(o.modes, p, modes)) {
            std::fprintf(stderr, "--modes %s: modes %d..%d on %s (all, 3-11, 3,6,9)\n", o.modes.c_str(), p.min_mode, p.max_mode, p.name);
            return 2;
        }
        int index = 0;
        for (std::size_t m = 0; m < modes.size(); ++m)
            for (int f = 0; f < o.frames; ++f) {
                Tx t;
                t.mode = modes[m];
                t.index = index++ & 0xFF;
                t.bytes = bytes_for_seconds(p, t.mode, o.frame_seconds);
                mod.modulate(t.mode, test_payload(p, t.mode, t.index, t.bytes, o.call, o.seed), static_cast<std::uint8_t>(t.index), t.audio);
                plan.push_back(t);
            }
    }
    double on_air = 0;
    for (std::size_t i = 0; i < plan.size(); ++i) on_air += plan[i].audio.size() / static_cast<double>(p.fs);
    std::fprintf(stderr, "%s: %zu transmission(s), %.1f s on the air in all, level %+.1f dB, ID \"UNLIMITED HS TEST DE %s\"\n",
                 o.cmd.c_str(), plan.size(), on_air, o.level_db, o.call.c_str());

    // loopback: record the input meanwhile
    std::unique_ptr<upc::InputDevice> in;
    Collector col;
    std::unique_ptr<upc::ResamplingSink> rs;
    if (!o.record.empty()) {
        if (ro.input.empty()) {
            std::fprintf(stderr, "--record needs the input (--input or -d)\n");
            return 2;
        }
        in = upc::open_input(ro.input, err, ro.rate_hz);
        if (!in) {
            std::fprintf(stderr, "input: %s\n", err.c_str());
            return 1;
        }
        rs.reset(new upc::ResamplingSink(col, in->sample_rate_hz(), static_cast<std::uint32_t>(p.fs)));
        if (!in->start(*rs, in->sample_rate_hz())) {
            std::fprintf(stderr, "input: %s\n", in->error().c_str());
            return 1;
        }
    }
    std::vector<float> sent;  // --save: everything sent, gaps included, at fs
    bool any_clip = false;
    for (std::size_t i = 0; i < plan.size() && !g_stop; ++i) {
        const Tx& t = plan[i];
        bool clipped = false;
        const std::vector<std::int16_t> pcm = to_pcm(t.audio, gain, static_cast<std::uint32_t>(p.fs), out_rate, clipped);
        any_clip = any_clip || clipped;
        Layout L;
        make_layout(p, t.mode, t.bytes, L);
        std::fprintf(stderr, "TX %3zu/%zu  %-12s #%-3d %6zu bytes  %5.2f s%s\n", i + 1, plan.size(), mode_info(t.mode).name, t.index, t.bytes,
                     t.audio.size() / static_cast<double>(p.fs), clipped ? "  (clipped: lower --level)" : "");
        if (!transmit(*ptt, ro, pcm, out_rate, txdelay_ms)) return 1;
        if (!o.save.empty()) {
            sent.insert(sent.end(), static_cast<std::size_t>(txdelay_ms / 1000 * p.fs), 0.0f);
            for (std::size_t k = 0; k < t.audio.size(); ++k) sent.push_back(static_cast<float>(std::max(-1.0, std::min(1.0, t.audio[k] * gain))));
            sent.insert(sent.end(), static_cast<std::size_t>(o.gap * p.fs), 0.0f);
        }
        if (i + 1 < plan.size()) std::this_thread::sleep_for(std::chrono::milliseconds(static_cast<int>(o.gap * 1000)));
    }
    ptt->key(false);
    if (g_stop) std::fprintf(stderr, "stopped (Ctrl-C); the radio is unkeyed\n");
    if (any_clip) std::fprintf(stderr, "some audio clipped at full scale: lower --level\n");
    if (!o.save.empty() && unlimited::wav::write_wav(o.save, sent, static_cast<std::uint32_t>(p.fs), err))
        std::fprintf(stderr, "saved the audio sent to %s\n", o.save.c_str());
    if (in) {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        in->stop();
        std::vector<float> all, blk;
        while (col.take(blk, 1 << 16) > 0) all.insert(all.end(), blk.begin(), blk.end());
        if (unlimited::wav::write_wav(o.record, all, static_cast<std::uint32_t>(p.fs), err))
            std::fprintf(stderr, "recorded %.1f s to %s; decoding it:\n", all.size() / static_cast<double>(p.fs), o.record.c_str());
        Checker ck(p, o.seed);
        decode_all(p, all, ck);
        std::printf("\n%s", ck.table().c_str());
    }
    return 0;
}
