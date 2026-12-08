// ============================================================================
//  Unlimited HS - the high-speed multi-tone modem.  SPDX-License-Identifier: MIT
// ----------------------------------------------------------------------------
//  File:   hs/tools/hs_modem.cpp  -  unlimited_hs_modem
//
//  A KISS TNC on Unlimited HS, for AX.25 stacks (AX25Net on AX25Toolkit,
//  Linux's kissattach, anything that speaks KISS):
//
//    * KISS over TCP (--kiss 127.0.0.1:8001, what AX25Net's kiss-tcp and
//      Direwolf clients use) and/or a pseudo-terminal (--pty /tmp/unlimited-hs);
//    * the radio: a sound card and a PTT (-d, --input/--output, --ptt ...,
//      the options of unlimited_modem), or the simulated air of
//      unlimited_hs_airhub (--air 127.0.0.1:8100);
//    * every frame waiting is sent in one HS frame (link.hpp); the mode is
//      fixed (--mode N) or chosen from the SNR of the stations heard
//      (--mode auto: recommend_mode() on the weakest of the last frames);
//    * channel access (stream.hpp): ordered turns by default - the header's
//      seq byte carries this station's id, every station derives the same
//      rotation from the last sender, and the link reports register who is
//      heard - with the synchronized slotted backoff on DCD when the last
//      sender is unknown (--access slotted: only that), or KISS
//      p-persistence (--access persistent).  The KISS TXDELAY and
//      SLOTTIME commands set the TX delay and the slot (never shorter than
//      the TX delay plus 100 ms, so a later slot hears an earlier one).
// ============================================================================
#include <poll.h>
#include <signal.h>

#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <thread>

#include "../../pc/audio.hpp"
#include "../../pc/kiss_port.hpp"
#include "../../pc/ptt.hpp"
#include "../../pc/radio_options.hpp"
#include "../../pc/resampler.hpp"
#include "../src/link.hpp"
#include "../src/stream.hpp"
#include "hs_cli.hpp"
#include "hs_net.hpp"

using namespace unlimited::hs;
namespace upc = unlimited::pc;

namespace {

volatile sig_atomic_t g_stop = 0;
void on_signal(int) { g_stop = 1; }

double now_s() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// The sound card's input, resampled to the profile's rate, handed to the main loop.
class CardSink : public unlimited::SampleSink {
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
    std::string profile = "ssb";
    std::string mode = "auto";
    double max_seconds = 8;
    std::string kiss = "127.0.0.1:8001";
    std::string pty;
    std::string air;
    std::string name = "hs";
    std::string access = "ordered";
    int cw = 0;  // 0: two slots per station heard (2..16)
    int persist = 63;
    double slot_ms = 200, txdelay_ms = 100;
    bool verbose = false;
};

void usage(const upc::RadioOptions& ro) {
    std::fprintf(stderr,
                 "usage: unlimited_hs_modem [--profile ssb|nfm|wfm] [--mode auto|0..13] [--max-seconds 8]\n"
                 "       [--kiss HOST:PORT (127.0.0.1:8001; off: none)] [--pty LINK]\n"
                 "       [--air HOST:PORT (the simulated channel of unlimited_hs_airhub) | the sound card below]\n"
                 "       [--access ordered|slotted|persistent] [--cw auto|N] [--persist 63] [--slot 200] [--txdelay 100]\n"
                 "       [--name NAME] [-v]\n%s",
                 ro.help().c_str());
}

}  // namespace

int main(int argc, char** argv) {
    Opts o;
    upc::RadioOptions ro(upc::k_radio_input | upc::k_radio_output | upc::k_radio_ptt);
    for (int i = 1; i < argc; ++i) {
        const std::string k = argv[i];
        bool has_value = false;
        if (ro.takes(k, has_value)) {
            std::string v;
            if (has_value) {
                if (i + 1 >= argc) {
                    std::fprintf(stderr, "%s needs a value\n", k.c_str());
                    return 2;
                }
                v = argv[++i];
            }
            std::string err;
            if (!ro.apply(k, v, err)) {
                std::fprintf(stderr, "%s\n", err.c_str());
                return 2;
            }
            continue;
        }
        if (k == "-v" || k == "--verbose") {
            o.verbose = true;
            continue;
        }
        if (k == "-h" || k == "--help") {
            usage(ro);
            return 0;
        }
        if (i + 1 >= argc) {
            usage(ro);
            return 2;
        }
        const std::string v = argv[++i];
        if (k == "--profile") o.profile = v;
        else if (k == "--mode") o.mode = v;
        else if (k == "--max-seconds") o.max_seconds = std::atof(v.c_str());
        else if (k == "--kiss") o.kiss = v;
        else if (k == "--pty") o.pty = v;
        else if (k == "--air") o.air = v;
        else if (k == "--name") o.name = v;
        else if (k == "--access") o.access = v;
        else if (k == "--cw") o.cw = v == "auto" ? 0 : std::atoi(v.c_str());
        else if (k == "--persist") o.persist = std::atoi(v.c_str());
        else if (k == "--slot") o.slot_ms = std::atof(v.c_str());
        else if (k == "--txdelay") o.txdelay_ms = std::atof(v.c_str());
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
    if (!pp) {
        std::fprintf(stderr, "unknown profile %s\n", o.profile.c_str());
        return 2;
    }
    const Profile& p = *pp;
    const bool auto_mode = o.mode == "auto";
    int fixed_mode = auto_mode ? -1 : std::atoi(o.mode.c_str());
    if (!auto_mode && !p.allows(fixed_mode)) {
        std::fprintf(stderr, "mode %d is not allowed on %s (%d..%d)\n", fixed_mode, p.name, p.min_mode, p.max_mode);
        return 2;
    }
    std::string err;
    if (o.air.empty() && !ro.check(err)) {
        std::fprintf(stderr, "%s\n", err.c_str());
        return 2;
    }
    ::signal(SIGINT, on_signal);
    ::signal(SIGTERM, on_signal);
    ::signal(SIGPIPE, SIG_IGN);

    // ---- the radio
    int air_fd = -1, B = static_cast<int>(0.02 * p.fs);
    std::unique_ptr<upc::InputDevice> in_dev;
    std::unique_ptr<upc::ResamplingSink> in_rs;
    CardSink card;
    std::unique_ptr<upc::Ptt> ptt;
    std::uint32_t out_rate = 0;
    if (!o.air.empty()) {
        std::string host;
        int port = 0;
        if (!net::split_host_port(o.air, host, port) || (air_fd = net::connect_tcp(host, port, err)) < 0) {
            std::fprintf(stderr, "unlimited_hs_modem: air: %s\n", err.c_str());
            return 1;
        }
        const std::string hello = "HSAIR1 " + o.name + "\n";
        std::string line;
        if (!net::write_all(air_fd, hello.data(), hello.size()) || !net::read_line(air_fd, line)) {
            std::fprintf(stderr, "unlimited_hs_modem: air hub did not answer\n");
            return 1;
        }
        int fs = 0, idx = 0;
        if (std::sscanf(line.c_str(), "HSAIR1 %d %d %d", &fs, &B, &idx) != 3 || fs != p.fs) {
            std::fprintf(stderr, "unlimited_hs_modem: the hub runs another rate (%s)\n", line.c_str());
            return 1;
        }
    } else {
        if (ro.input.empty() || ro.output.empty()) {
            std::fprintf(stderr, "unlimited_hs_modem: give --air, or a sound card (-d, or --input and --output)\n");
            return 2;
        }
        in_dev = upc::open_input(ro.input, err, ro.rate_hz);
        if (!in_dev) {
            std::fprintf(stderr, "input: %s\n", err.c_str());
            return 1;
        }
        in_rs.reset(new upc::ResamplingSink(card, in_dev->sample_rate_hz(), p.fs));
        ptt = upc::open_ptt(ro.ptt, err);
        if (!ptt) {
            std::fprintf(stderr, "ptt: %s\n", err.c_str());
            return 1;
        }
        {
            std::unique_ptr<upc::OutputDevice> probe = upc::open_output(ro.output, err, ro.rate_hz);
            if (!probe) {
                std::fprintf(stderr, "output: %s\n", err.c_str());
                return 1;
            }
            out_rate = probe->sample_rate_hz() ? probe->sample_rate_hz() : static_cast<std::uint32_t>(p.fs);
        }
        if (!in_dev->start(*in_rs, in_dev->sample_rate_hz())) {
            std::fprintf(stderr, "input: %s\n", in_dev->error().c_str());
            return 1;
        }
    }

    // ---- the computer's side
    int kiss_fd = -1;
    if (o.kiss != "off" && !o.kiss.empty()) {
        std::string host;
        int port = 0;
        if (!net::split_host_port(o.kiss, host, port) || (kiss_fd = net::listen_tcp(host, port, err)) < 0) {
            std::fprintf(stderr, "unlimited_hs_modem: kiss: %s\n", err.c_str());
            return 1;
        }
    }
    std::unique_ptr<upc::KissPort> pty;
    if (!o.pty.empty()) {
        pty = upc::KissPort::open_pty(o.pty, err);
        if (!pty) {
            std::fprintf(stderr, "unlimited_hs_modem: pty: %s\n", err.c_str());
            return 1;
        }
    }
    struct Host {
        int fd;
        KissReader rd;
    };
    std::vector<Host> hosts;
    KissReader pty_rd;

    StreamReceiver rx(p);
    AccessOptions ao;
    ao.mode = o.access == "persistent" ? AccessOptions::persistent : o.access == "slotted" ? AccessOptions::slotted : AccessOptions::ordered;
    ao.cw = o.cw > 0 ? o.cw : 2;
    ao.persist = o.persist;
    ao.txdelay_ms = o.txdelay_ms;
    ao.slot_ms = std::max(o.slot_ms, o.txdelay_ms + 100);
    std::unique_ptr<ChannelAccess> acc(new ChannelAccess(ao, static_cast<std::uint64_t>(std::hash<std::string>()(o.name)) | 1));
    Modulator mod(p);
    std::deque<std::vector<std::uint8_t> > txq;
    // link adaptation: how I hear each station, and how each says it hears me (from its link reports)
    const std::uint16_t my_id = static_cast<std::uint16_t>((std::hash<std::string>()(o.name) % 65535) + 1);
    std::map<std::uint16_t, std::pair<double, double> > i_hear, hears_me;  // id -> (time, SNR dB)
    std::vector<float> tx;                              // the transmission being sent (air)
    std::size_t tx_pos = 0;
    bool keyed = false;
    long long samples = 0;
    // the id in the header's seq byte (1..255), for ordered access; the link reports carry the 16-bit id
    auto phy_id = [](std::uint16_t id) { return static_cast<int>(id % 255) + 1; };
    const int my_phy = phy_id(my_id);
    acc->set_id(my_phy);
    auto clock_ms = [&]() { return 1000.0 * static_cast<double>(samples) / p.fs; };
    unsigned long frames_in = 0, frames_out = 0, hs_in = 0, hs_out = 0;
    const double t0 = now_s();

    std::fprintf(stderr, "unlimited_hs_modem \"%s\": %s (%s), mode %s, %s access, slot %.0f ms, TX delay %.0f ms\n", o.name.c_str(), p.name,
                 p.description, o.mode.c_str(), o.access.c_str(), ao.slot_ms, ao.txdelay_ms);
    if (kiss_fd >= 0) std::fprintf(stderr, "  KISS on TCP %s\n", o.kiss.c_str());
    if (pty) std::fprintf(stderr, "  KISS on %s -> %s\n", pty->link().c_str(), pty->name().c_str());
    std::fprintf(stderr, "  radio: %s\n", air_fd >= 0 ? ("simulated air " + o.air).c_str() : (ro.input + " / " + ro.output).c_str());

    auto to_hosts = [&](const std::vector<std::uint8_t>& frame) {
        std::vector<std::uint8_t> k;
        kiss_encode(0x00, frame.empty() ? 0 : &frame[0], frame.size(), k);
        for (std::size_t i = 0; i < hosts.size(); ++i)
            if (hosts[i].fd >= 0 && !net::write_all(hosts[i].fd, &k[0], k.size())) {
                ::close(hosts[i].fd);
                hosts[i].fd = -1;
            }
        if (pty) {
            ssize_t w = ::write(pty->fd(), &k[0], k.size());
            (void)w;
        }
    };
    auto from_host = [&](const std::vector<std::uint8_t>& f) {
        if (f.empty()) return;
        const int cmd = f[0] & 0x0F;
        if (cmd == 0) {
            txq.push_back(std::vector<std::uint8_t>(f.begin() + 1, f.end()));
            ++frames_in;
        } else if (f.size() >= 2) {
            if (cmd == 1) ao.txdelay_ms = 10.0 * f[1];
            if (cmd == 2) ao.persist = f[1];
            if (cmd == 3) ao.slot_ms = 10.0 * f[1];
            ao.slot_ms = std::max(ao.slot_ms, ao.txdelay_ms + 100);
            acc.reset(new ChannelAccess(ao, static_cast<std::uint64_t>(std::hash<std::string>()(o.name)) | 1));
            if (o.verbose)
                std::fprintf(stderr, "%9.2f  KISS: TX delay %.0f ms, persist %d, slot %.0f ms\n", now_s() - t0, ao.txdelay_ms, ao.persist,
                             ao.slot_ms);
        }
    };
    // The fastest mode every station heard in the last two minutes can decode: for each, the SNR it reported
    // hearing us at, or (no report yet) the SNR we hear it at.
    auto choose_mode = [&]() -> int {
        if (!auto_mode) return fixed_mode;
        const double now = now_s();
        double worst = 99;
        for (std::map<std::uint16_t, std::pair<double, double> >::const_iterator it = i_hear.begin(); it != i_hear.end(); ++it) {
            if (now - it->second.first > 120) continue;
            std::map<std::uint16_t, std::pair<double, double> >::const_iterator r = hears_me.find(it->first);
            // no report from it yet: how it hears us is unknown, and stations differ in power and noise by up to
            // about 10 dB, so assume the worse direction (a lost first frame costs a whole AX.25 T1)
            const double snr = (r != hears_me.end() && now - r->second.first <= 120) ? r->second.second : it->second.second - 10;
            worst = std::min(worst, snr);
        }
        if (worst >= 99) return p.allows(4) ? 4 : p.min_mode;  // nobody heard yet: QPSK-1/2
        if (o.verbose) {
            std::string t;
            char b[96];
            for (std::map<std::uint16_t, std::pair<double, double> >::const_iterator it = i_hear.begin(); it != i_hear.end(); ++it) {
                std::map<std::uint16_t, std::pair<double, double> >::const_iterator r = hears_me.find(it->first);
                std::snprintf(b, sizeof b, " [%04x: I hear %.1f, it hears me %s]", it->first, it->second.second,
                              r == hears_me.end() ? "?" : std::to_string(r->second.second).substr(0, 4).c_str());
                t += b;
            }
            std::fprintf(stderr, "%9.2f  mode for %.1f dB:%s\n", now_s() - t0, worst, t.c_str());
        }
        return recommend_mode(p, worst, 3.0);
    };
    auto contention_window = [&]() -> int {
        const double now = now_s();
        int others = 0;
        for (std::map<std::uint16_t, std::pair<double, double> >::const_iterator it = i_hear.begin(); it != i_hear.end(); ++it)
            if (now - it->second.first <= 120) ++others;
        return std::max(4, std::min(16, 2 * others));
    };
    auto my_report = [&]() {
        LinkReport r;
        r.from = my_id;
        const double now = now_s();
        for (std::map<std::uint16_t, std::pair<double, double> >::const_iterator it = i_hear.begin(); it != i_hear.end(); ++it)
            if (now - it->second.first <= 120 && it->first != 0) r.heard.push_back(std::make_pair(it->first, it->second.second));
        return r;
    };
    // One block of received audio: decode, then decide whether to key up.
    std::vector<RxFrame> got;
    long long last_hdr_end = -1;
    auto on_audio = [&](const float* x, std::size_t n) {
        rx.set_muted(keyed);
        got.clear();
        rx.push(x, n, got);
        samples += static_cast<long long>(n);
        // a header names its sender: ordered access needs it at the frame's end, before the frame decodes
        if (rx.last_header_end() != last_hdr_end && rx.last_header_seq() > 0) {
            last_hdr_end = rx.last_header_end();
            if (rx.last_header_seq() != my_phy)
                acc->heard_frame(rx.last_header_seq(), 1000.0 * static_cast<double>(last_hdr_end) / p.fs, clock_ms());
        }
        for (std::size_t i = 0; i < got.size(); ++i) {
            const RxFrame& f = got[i];
            LinkReport rep;
            const std::vector<std::vector<std::uint8_t> > fr = unpack_frames(p, f, &rep);
            ++hs_in;
            if (f.n_cw_ok > 0) {
                i_hear[rep.from] = std::make_pair(now_s(), f.snr_db);
                std::vector<int> ids;
                for (std::size_t k = 0; k < rep.heard.size(); ++k) {
                    if (rep.heard[k].first == my_id) hears_me[rep.from] = std::make_pair(now_s(), rep.heard[k].second);
                    ids.push_back(phy_id(rep.heard[k].first));
                }
                if (rep.from != 0) acc->reported(phy_id(rep.from), ids, clock_ms());
            }
            if (o.verbose || !f.ok)
                std::fprintf(stderr, "%9.2f  RX %s seq %d: %d/%d codewords, %zu link frames, cfo %+.1f Hz, clock %+.0f ppm, SNR %.1f dB\n",
                             now_s() - t0, mode_info(f.mode).name, f.seq, f.n_cw_ok, f.n_cw, fr.size(), f.cfo_hz, f.skew_ppm, f.snr_db);
            for (std::size_t k = 0; k < fr.size(); ++k) {
                to_hosts(fr[k]);
                ++frames_out;
            }
        }
    };
    auto start_tx = [&]() -> bool {
        const int mode = choose_mode();
        const std::size_t max_bytes = std::max<std::size_t>(64, bytes_for_seconds(p, mode, o.max_seconds));
        const std::size_t queued = txq.size();
        const LinkReport rep = my_report();
        std::vector<std::uint8_t> payload = pack_frames(txq, max_bytes, &rep);
        std::vector<float> audio;
        if (!mod.modulate(mode, payload, static_cast<std::uint8_t>(my_phy), audio)) return false;
        ++hs_out;
        if (o.verbose)
            std::fprintf(stderr, "%9.2f  TX %s: %zu link frames, %zu bytes, %.2f s\n", now_s() - t0, mode_info(mode).name, queued - txq.size(),
                         payload.size(), audio.size() / static_cast<double>(p.fs));
        if (air_fd >= 0) {
            tx.assign(static_cast<std::size_t>(ao.txdelay_ms * p.fs / 1000), 0.0f);
            tx.insert(tx.end(), audio.begin(), audio.end());
            tx_pos = 0;
            keyed = true;
            return true;
        }
        // the sound card: resample, key, play, unkey (the input keeps running, muted)
        std::vector<float> res;
        {
            upc::Resampler r(p.fs, out_rate);
            r.process(&audio[0], audio.size(), res);
            r.flush(res);
        }
        std::vector<std::int16_t> pcm(res.size());
        for (std::size_t i = 0; i < res.size(); ++i)
            pcm[i] = static_cast<std::int16_t>(std::max(-32767.0f, std::min(32767.0f, res[i] * 32767.0f)));
        keyed = true;
        rx.set_muted(true);
        ptt->key(true);
        std::this_thread::sleep_for(std::chrono::milliseconds(static_cast<int>(ao.txdelay_ms)));
        std::unique_ptr<upc::OutputDevice> out = upc::open_output(ro.output, err, out_rate);
        if (out) {
            upc::MemorySource src(pcm);
            if (out->start(src, out_rate)) out->drain();
        } else {
            std::fprintf(stderr, "output: %s\n", err.c_str());
        }
        ptt->key(false);
        keyed = false;
        acc->transmitted(clock_ms());
        return true;
    };

    std::vector<float> block(static_cast<std::size_t>(B)), txb(static_cast<std::size_t>(B));
    std::vector<std::uint8_t> buf(4096);
    double last_stats = now_s();
    while (!g_stop) {
        std::vector<pollfd> pf;
        pollfd z;
        z.events = POLLIN;
        z.revents = 0;
        if (air_fd >= 0) {
            z.fd = air_fd;
            pf.push_back(z);
        }
        if (kiss_fd >= 0) {
            z.fd = kiss_fd;
            pf.push_back(z);
        }
        for (std::size_t i = 0; i < hosts.size(); ++i) {
            z.fd = hosts[i].fd;
            pf.push_back(z);
        }
        if (pty) {
            z.fd = pty->fd();
            pf.push_back(z);
        }
        ::poll(&pf[0], static_cast<nfds_t>(pf.size()), air_fd >= 0 ? 50 : 10);
        // the computer
        if (kiss_fd >= 0)
            for (;;) {
                const int c = ::accept(kiss_fd, 0, 0);
                if (c < 0) break;
                net::set_nonblock(c);
                net::set_nodelay(c);
                Host h;
                h.fd = c;
                hosts.push_back(h);
                std::fprintf(stderr, "%9.2f  KISS client connected\n", now_s() - t0);
            }
        for (std::size_t i = 0; i < hosts.size(); ++i) {
            if (hosts[i].fd < 0) continue;
            const ssize_t r = ::recv(hosts[i].fd, &buf[0], buf.size(), 0);
            if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                ::close(hosts[i].fd);
                hosts[i].fd = -1;
                std::fprintf(stderr, "%9.2f  KISS client left\n", now_s() - t0);
                continue;
            }
            if (r > 0) {
                std::vector<std::vector<std::uint8_t> > fr;
                hosts[i].rd.feed(&buf[0], static_cast<std::size_t>(r), fr);
                for (std::size_t k = 0; k < fr.size(); ++k) from_host(fr[k]);
            }
        }
        for (std::size_t i = 0; i < hosts.size();)
            if (hosts[i].fd < 0) hosts.erase(hosts.begin() + static_cast<long>(i));
            else ++i;
        if (pty) {
            const ssize_t r = ::read(pty->fd(), &buf[0], buf.size());
            if (r > 0) {
                std::vector<std::vector<std::uint8_t> > fr;
                pty_rd.feed(&buf[0], static_cast<std::size_t>(r), fr);
                for (std::size_t k = 0; k < fr.size(); ++k) from_host(fr[k]);
            }
        }
        // the radio
        if (air_fd >= 0) {
            bool readable = false;
            for (std::size_t i = 0; i < pf.size(); ++i)
                if (pf[i].fd == air_fd && (pf[i].revents & (POLLIN | POLLHUP | POLLERR))) readable = true;
            if (!readable) continue;
            if (!net::read_all(air_fd, &block[0], block.size() * sizeof(float))) {
                std::fprintf(stderr, "unlimited_hs_modem: the air hub went away\n");
                break;
            }
            // answer first (the hub waits for it), then decode
            for (int k = 0; k < B; ++k) txb[static_cast<std::size_t>(k)] = tx_pos < tx.size() ? tx[tx_pos++] : 0.0f;
            if (!net::write_all(air_fd, &txb[0], txb.size() * sizeof(float))) break;
            if (keyed && tx_pos >= tx.size()) {
                keyed = false;
                tx.clear();
                acc->transmitted(clock_ms());
            }
            on_audio(&block[0], block.size());
            const double ms = 1000.0 * static_cast<double>(samples) / p.fs;
            if (o.cw <= 0) acc->set_cw(contention_window());
            if (acc->step(ms, keyed || rx.dcd(), !keyed && !txq.empty()) && !keyed && !txq.empty()) start_tx();
        } else {
            std::vector<float> got_audio;
            while (card.take(got_audio, static_cast<std::size_t>(B)) > 0) {
                on_audio(&got_audio[0], got_audio.size());
                const double ms = 1000.0 * static_cast<double>(samples) / p.fs;
                if (o.cw <= 0) acc->set_cw(contention_window());
                if (acc->step(ms, rx.dcd(), !txq.empty()) && !txq.empty()) start_tx();
            }
        }
        if (o.verbose && now_s() - last_stats > 30) {
            last_stats = now_s();
            std::fprintf(stderr, "%9.2f  stats: from computer %lu frames, to computer %lu, HS frames sent %lu, heard %lu, queue %zu, DCD %d\n",
                         now_s() - t0, frames_in, frames_out, hs_out, hs_in, txq.size(), rx.dcd() ? 1 : 0);
        }
    }
    if (in_dev) in_dev->stop();
    if (air_fd >= 0) ::close(air_fd);
    std::fprintf(stderr, "unlimited_hs_modem: %lu link frames from the computer, %lu to it; %lu HS frames sent, %lu heard\n", frames_in, frames_out,
                 hs_out, hs_in);
    return 0;
}
