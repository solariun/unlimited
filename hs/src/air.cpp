// Unlimited HS - several stations on one simulated channel.  SPDX-License-Identifier: MIT
#include "air.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>

namespace unlimited {
namespace hs {

namespace {

struct Station {
    StationSpec spec;
    StreamReceiver* rx;
    ChannelAccess access;
    Rng noise;
    std::vector<std::vector<std::uint8_t> > queue;  // payloads still to send
    int next_index = 0;
    // transmit state: 0 idle, 1 keyed (TX delay), 2 sending
    int state = 0;
    long long until = 0;            // end of the TX delay
    std::vector<float> audio;       // the transmission being sent
    std::size_t pos = 0;
    int tx_id = -1;
    int id = 0;                     // its id: the seq byte of its frames
    std::map<int, double> hears;    // ids it decoded, and when (its report)
    int last_seq = -1;              // the receiver's last header, already passed on
    long long last_seq_end = -1;
    Station(const StationSpec& s, const Profile& p, const AccessOptions& a, std::uint64_t seed)
        : spec(s), rx(new StreamReceiver(p)), access(a, seed), noise(seed * 31 + 5) {}
};

std::uint64_t key_of(const std::vector<std::uint8_t>& v) {
    std::uint64_t h = 1469598103934665603ull;
    for (std::size_t i = 0; i < v.size(); ++i) h = (h ^ v[i]) * 1099511628211ull;
    return h ^ v.size();
}

}  // namespace

AirResult run_air(const Profile& p, const std::vector<StationSpec>& specs, const AirSpec& a) {
    AirResult res;
    const double fs = p.fs;
    const long B = std::max(1L, static_cast<long>(a.block_ms * fs / 1000));
    const long txd = static_cast<long>(a.access.txdelay_ms * fs / 1000);
    // receiver noise: a 0 dB station (the modulator's tx_rms) has snr_db in 2500 Hz
    const double sig = p.tx_rms * p.tx_rms;
    const double sigma = std::sqrt(sig / std::pow(10.0, a.snr_db / 10) * (fs / 2) / 2500.0);

    Modulator mod(p);
    std::vector<Station*> S;
    std::map<std::uint64_t, int> payload_tx;  // payload -> transmission id, filled when sent
    Rng data(a.seed);
    for (std::size_t i = 0; i < specs.size(); ++i) {
        Station* s = new Station(specs[i], p, a.access, a.seed * 977 + i * 131 + 1);
        s->id = static_cast<int>(i) + 1;
        s->access.set_id(s->id);
        for (int k = 0; k < specs[i].frames; ++k) {
            std::vector<std::uint8_t> pl(specs[i].bytes);
            for (std::size_t j = 0; j < pl.size(); ++j) pl[j] = static_cast<std::uint8_t>(data.below(256));
            s->queue.push_back(pl);
        }
        S.push_back(s);
    }
    const std::size_t n = S.size();
    std::vector<std::vector<RxFrame> > got(n);
    std::vector<float> air(static_cast<std::size_t>(B)), heard(static_cast<std::size_t>(B));
    long long t = 0, done_at = -1;
    const long long tmax = static_cast<long long>(a.max_seconds * fs);
    char line[256];
    for (; t < tmax; t += B) {
        // 1. channel access, every block
        {
            for (std::size_t i = 0; i < n; ++i) {
                Station& s = *S[i];
                const bool pending = s.next_index < static_cast<int>(s.queue.size()) && t >= static_cast<long long>(s.spec.first_s * fs);
                // the station's own transmission occupies the channel too: its receiver is muted, so say so
                const bool go = a.csma ? s.access.step(1000.0 * t / fs, s.state != 0 || s.rx->dcd(), pending && s.state == 0)
                                       : pending && s.state == 0;
                if (s.state != 0 || !pending) continue;
                if (!go) continue;
                s.state = 1;
                s.until = t + txd;
                // the transmission, through this station's path (no noise: each receiver adds its own)
                std::vector<float> tx;
                // the payload opens with a small report, as the link layer's (link.hpp): who this station hears
                {
                    std::vector<std::uint8_t>& pl = s.queue[static_cast<std::size_t>(s.next_index)];
                    std::vector<int> ids;
                    for (std::map<int, double>::const_iterator it = s.hears.begin(); it != s.hears.end(); ++it)
                        if (t / fs - it->second <= a.access.active_seconds) ids.push_back(it->first);
                    if (pl.size() >= 3 + ids.size()) {
                        pl[0] = 0xA5;
                        pl[1] = static_cast<std::uint8_t>(s.id);
                        pl[2] = static_cast<std::uint8_t>(ids.size());
                        for (std::size_t k = 0; k < ids.size(); ++k) pl[3 + k] = static_cast<std::uint8_t>(ids[k]);
                    }
                }
                mod.modulate(s.spec.mode, s.queue[static_cast<std::size_t>(s.next_index)], static_cast<std::uint8_t>(s.id), tx);
                ChannelSpec cs;
                channel_preset(a.fm ? p.name : "awgn", cs);
                cs.fs = p.fs;
                cs.snr_db = 300;
                cs.fm_cnr_db = 60;
                cs.cfo_hz = s.spec.cfo_hz;
                cs.clock_ppm = s.spec.clock_ppm;
                cs.spread_hz = s.spec.spread_hz;
                cs.delay_ms = s.spec.delay_ms;
                cs.seed = a.seed * 7919 + static_cast<std::uint64_t>(res.tx.size()) + 3;
                s.audio = apply_channel(tx, cs);
                const float g = static_cast<float>(std::pow(10.0, s.spec.gain_db / 20));
                for (std::size_t k = 0; k < s.audio.size(); ++k) s.audio[k] *= g;
                s.pos = 0;
                AirTx x;
                x.station = static_cast<int>(i);
                x.index = s.next_index;
                x.start = s.until;
                x.end = s.until + static_cast<long long>(s.audio.size());
                x.overlapped = false;
                s.tx_id = static_cast<int>(res.tx.size());
                payload_tx[key_of(s.queue[static_cast<std::size_t>(s.next_index)])] = s.tx_id;
                res.tx.push_back(x);
                std::snprintf(line, sizeof line, "%8.3f s  %s keys up: frame %d, %s, %zu bytes, %.2f s on the air%s\n", t / fs,
                              s.spec.name.c_str(), s.next_index, mode_info(s.spec.mode).name, s.spec.bytes, s.audio.size() / fs,
                              s.rx->dcd() ? " (channel busy!)" : "");
                res.log += line;
                ++s.next_index;
            }
        }
        // 2. the air for this block: everyone sending (a station keyed at any time in the block hears nothing)
        std::vector<bool> keyed(n);
        for (std::size_t i = 0; i < n; ++i) keyed[i] = S[i]->state != 0;
        std::fill(air.begin(), air.end(), 0.0f);
        int on_air = 0;
        for (std::size_t i = 0; i < n; ++i) {
            Station& s = *S[i];
            if (s.state == 1 && t + B > s.until) s.state = 2;
            if (s.state != 2) continue;
            ++on_air;
            const long off = s.pos == 0 ? static_cast<long>(std::max<long long>(0, s.until - t)) : 0;
            for (long k = off; k < B && s.pos < s.audio.size(); ++k) air[static_cast<std::size_t>(k)] += s.audio[s.pos++];
            if (s.pos >= s.audio.size()) {
                s.state = 0;
                s.audio.clear();
                s.access.transmitted(1000.0 * (t + B) / fs);
            }
        }
        if (on_air) res.busy_seconds += B / fs;
        // 3. everyone not keyed hears the air minus itself, plus its own noise
        for (std::size_t i = 0; i < n; ++i) {
            Station& s = *S[i];
            for (long k = 0; k < B; ++k) heard[static_cast<std::size_t>(k)] = static_cast<float>(sigma * s.noise.gauss());
            for (long k = 0; k < B; ++k) heard[static_cast<std::size_t>(k)] += air[static_cast<std::size_t>(k)];
            s.rx->set_muted(keyed[i]);  // half duplex: a keyed station hears nothing
            const std::size_t before = got[i].size();
            s.rx->push(&heard[0], heard.size(), got[i]);
            const double now_ms = 1000.0 * (t + B) / fs;
            // a header names the sender (ordered access needs it as soon as possible)
            if (s.rx->last_header_end() != s.last_seq_end && s.rx->last_header_seq() > 0) {
                s.last_seq = s.rx->last_header_seq();
                s.last_seq_end = s.rx->last_header_end();
                if (s.last_seq != s.id) s.access.heard_frame(s.last_seq, 1000.0 * s.last_seq_end / fs, now_ms);
            }
            for (std::size_t k = before; k < got[i].size(); ++k) {
                const RxFrame& f = got[i][k];
                if (!f.ok || f.payload.size() < 3 || f.payload[0] != 0xA5 || f.payload[1] != f.seq) continue;
                s.hears[f.seq] = now_ms / 1000;
                std::vector<int> ids;
                for (int j = 0; j < f.payload[2] && 3 + j < static_cast<int>(f.payload.size()); ++j) ids.push_back(f.payload[3 + j]);
                s.access.reported(f.seq, ids, now_ms);
            }
        }
        // 4. finished?
        bool idle = true;
        for (std::size_t i = 0; i < n && idle; ++i)
            if (S[i]->state != 0 || S[i]->next_index < static_cast<int>(S[i]->queue.size())) idle = false;
        if (idle && done_at < 0) done_at = t;
        if (done_at >= 0 && t - done_at > static_cast<long long>(a.tail_seconds * fs)) break;
    }
    for (std::size_t i = 0; i < n; ++i) S[i]->rx->flush(got[i]);
    res.seconds = t / fs;
    // overlaps
    for (std::size_t i = 0; i < res.tx.size(); ++i)
        for (std::size_t j = 0; j < res.tx.size(); ++j)
            if (i != j && res.tx[i].start < res.tx[j].end && res.tx[j].start < res.tx[i].end) res.tx[i].overlapped = true;
    for (std::size_t i = 0; i < res.tx.size(); ++i)
        if (res.tx[i].overlapped) ++res.collisions;
    // who heard what
    res.heard.assign(n, std::vector<bool>(res.tx.size(), false));
    for (std::size_t r = 0; r < n; ++r)
        for (std::size_t k = 0; k < got[r].size(); ++k) {
            const RxFrame& f = got[r][k];
            if (!f.ok) continue;
            std::map<std::uint64_t, int>::const_iterator it = payload_tx.find(key_of(f.payload));
            if (it == payload_tx.end()) {
                ++res.false_frames;
                continue;
            }
            res.heard[r][static_cast<std::size_t>(it->second)] = true;
            std::snprintf(line, sizeof line, "%8.3f s  %s hears %s frame %d: cfo %+.1f Hz, clock %+.0f ppm, SNR %.1f dB\n",
                          static_cast<double>(f.start + f.length) / fs, S[r]->spec.name.c_str(),
                          S[static_cast<std::size_t>(res.tx[static_cast<std::size_t>(it->second)].station)]->spec.name.c_str(),
                          res.tx[static_cast<std::size_t>(it->second)].index, f.cfo_hz, f.skew_ppm, f.snr_db);
            res.log += line;
        }
    for (std::size_t k = 0; k < res.tx.size(); ++k) {
        bool all = true;
        for (std::size_t r = 0; r < n; ++r)
            if (static_cast<int>(r) != res.tx[k].station && !res.heard[r][k]) all = false;
        if (all) res.payload_bits_delivered += 8 * static_cast<long long>(S[static_cast<std::size_t>(res.tx[k].station)]->spec.bytes);
    }
    {  // the log in time order
        std::vector<std::pair<double, std::string> > ls;
        std::size_t at = 0;
        while (at < res.log.size()) {
            const std::size_t e = res.log.find('\n', at);
            const std::string l = res.log.substr(at, e - at + 1);
            ls.push_back(std::make_pair(std::atof(l.c_str()), l));
            at = e + 1;
        }
        std::stable_sort(ls.begin(), ls.end(), [](const std::pair<double, std::string>& x, const std::pair<double, std::string>& y) {
            return x.first < y.first;
        });
        res.log.clear();
        for (std::size_t i = 0; i < ls.size(); ++i) res.log += ls[i].second;
    }
    for (std::size_t i = 0; i < n; ++i) {
        delete S[i]->rx;
        delete S[i];
    }
    return res;
}

}  // namespace hs
}  // namespace unlimited
