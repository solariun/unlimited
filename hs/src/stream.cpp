// Unlimited HS - live reception and channel access.  SPDX-License-Identifier: MIT
#include "stream.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace unlimited {
namespace hs {

StreamReceiver::StreamReceiver(const Profile& p, const RxOptions& o, const StreamOptions& so)
    : p_(p), demod_(p, o), so_(so) {
    const int taps = (static_cast<int>(63 * p.fs / 8000) | 1);
    bp_ = design_bandpass(p.fs, std::max(50.0, p.low_hz() - 50), p.high_hz() + 50, taps);
    hist_.assign(bp_.size(), 0.0);
}

double StreamReceiver::noise_floor_db() const {
    if (blocks_.empty()) return -200;
    std::vector<double> srt(blocks_);
    std::sort(srt.begin(), srt.end());
    return 10 * std::log10(srt[srt.size() / 5] + 1e-30);
}

double StreamReceiver::level_db() const { return 10 * std::log10(last_power_ + 1e-30); }

void StreamReceiver::dcd_block(const float* x, std::size_t n) {
    const long blk = std::max(1L, static_cast<long>(so_.dcd_block_seconds * p_.fs));
    const std::size_t max_blocks = static_cast<std::size_t>(std::max(2.0, so_.floor_seconds / so_.dcd_block_seconds));
    const std::size_t T = bp_.size();
    for (std::size_t i = 0; i < n; ++i) {
        hist_[hpos_] = x[i];
        double y = 0;
        std::size_t k = hpos_;
        for (std::size_t t = 0; t < T; ++t) {
            y += bp_[t] * hist_[k];
            k = k == 0 ? T - 1 : k - 1;
        }
        hpos_ = hpos_ + 1 == T ? 0 : hpos_ + 1;
        acc_ += y * y;
        if (++acc_n_ == blk) {
            last_power_ = acc_ / static_cast<double>(blk);
            // the floor learns only from blocks heard while the channel was free, so a long frame cannot lift
            // it; a channel busy for longer than any frame (the noise itself went up) is learned all the same
            const bool was_busy = energy_busy_ || total_ < nav_end_;
            busy_blocks_ = was_busy ? busy_blocks_ + 1 : 0;
            if (!was_busy || blocks_.size() < 8 || busy_blocks_ * so_.dcd_block_seconds > so_.max_frame_seconds) {
                blocks_.push_back(last_power_);
                if (blocks_.size() > max_blocks) blocks_.erase(blocks_.begin());
            }
            // the noise floor: a low percentile of the recent blocks (the minimum would sit several dB under the
            // noise's average and let ordinary noise peaks look like a signal)
            std::vector<double> srt(blocks_);
            std::sort(srt.begin(), srt.end());
            const double floor = srt[srt.size() / 5];
            energy_busy_ = blocks_.size() >= 8 && floor > 0 && last_power_ > floor * std::pow(10.0, so_.dcd_ratio_db / 10);
            // a silent input (a muted receiver, a test) has no floor: any real signal is busy
            if (floor <= 0 && last_power_ > 1e-9) energy_busy_ = true;
            acc_ = 0;
            acc_n_ = 0;
        }
    }
}

void StreamReceiver::push(const float* x, std::size_t n, std::vector<RxFrame>& out) {
    if (muted_) {
        buf_.insert(buf_.end(), n, 0.0f);
        energy_busy_ = false;
        acc_ = 0;
        acc_n_ = 0;
    } else {
        dcd_block(x, n);
        buf_.insert(buf_.end(), x, x + n);
    }
    total_ += static_cast<long long>(n);
    since_run_ += static_cast<long long>(n);
    // a frame whose header is in: wait for its end rather than decode it half-heard again and again (but look
    // every second all the same, for a stronger station starting over it)
    const bool waiting = total_ < wait_until_ && since_run_ < static_cast<long long>(p_.fs);
    if (since_run_ >= static_cast<long long>(so_.hop_seconds * p_.fs) && !waiting) {
        since_run_ = 0;
        run(false, out);
    }
}

void StreamReceiver::flush(std::vector<RxFrame>& out) {
    run(true, out);
    buf_.clear();
    base_ = total_;
}

void StreamReceiver::run(bool final_pass, std::vector<RxFrame>& out) {
    const long Ns = p_.symbol_len();
    // a frame's start is known only once its Costas array and header are in: keep that much audio, always
    const long head = static_cast<long>(2 * kCostasSymbols + 1 + std::max(p_.header_symbols, p_.header_symbols_robust) + 3) * Ns;
    const long long buf_end = base_ + static_cast<long long>(buf_.size());
    long long pending_start = -1;
    wait_until_ = 0;
    if (static_cast<long>(buf_.size()) > head / 2 || final_pass) {
        const std::vector<RxFrame> fr = demod_.demodulate(buf_);
        for (std::size_t i = 0; i < fr.size(); ++i) {
            const long long s = base_ + static_cast<long long>(fr[i].start), e = s + static_cast<long long>(fr[i].length);
            if (static_cast<double>(e - s) <= so_.max_frame_seconds * p_.fs && e >= last_seq_end_) {
                last_seq_ = fr[i].seq;
                last_seq_end_ = e;
            }
            if (e > buf_end) {  // header heard, the rest still on the air
                if (static_cast<double>(e - s) > so_.max_frame_seconds * p_.fs) continue;
                nav_end_ = std::max(nav_end_, e);
                if (!final_pass && (pending_start < 0 || s < pending_start)) pending_start = s;
                wait_until_ = wait_until_ == 0 ? e : std::min(wait_until_, e);
                continue;
            }
            nav_end_ = std::max(nav_end_, e);
            bool seen = false;
            for (std::size_t k = 0; k < emitted_.size() && !seen; ++k)
                if (std::llabs(emitted_[k] - s) < Ns) seen = true;
            if (seen) continue;
            emitted_.push_back(s);
            if (emitted_.size() > 32) emitted_.erase(emitted_.begin());
            RxFrame f = fr[i];
            f.start = static_cast<std::size_t>(s);
            out.push_back(f);
            last_end_ = std::max(last_end_, e);
        }
    }
    if (final_pass) return;
    // drop the audio no frame can still need
    long long keep_from = std::max(buf_end - head, std::min(last_end_, buf_end));
    if (pending_start >= 0) keep_from = std::min(keep_from, pending_start - Ns);
    const long long cap = buf_end - static_cast<long long>(so_.max_frame_seconds * p_.fs);
    keep_from = std::max(keep_from, std::max(cap, base_));
    if (keep_from > base_) {
        buf_.erase(buf_.begin(), buf_.begin() + static_cast<long>(keep_from - base_));
        base_ = keep_from;
    }
}

ChannelAccess::ChannelAccess(const AccessOptions& a, std::uint64_t seed) : a_(a), rng_(seed) {}

bool ChannelAccess::step(double now_ms, bool busy, bool pending) {
    if (busy) {
        // busy at once after our own transmission (sooner than anyone could have answered it: an answer comes a
        // TX delay later): another station was sending over ours, so we were not the last sender after all
        if (last_id_ == id_ && now_ms - tx_end_ms_ < 0.6 * a_.txdelay_ms) last_id_ = -1;
        if (free_after_tx_) defer_ = false;  // someone else is on the air after our transmission
        free_since_ = -1;
        next_slot_ = -1;
        backoff_ = -1;  // slotted: a fresh draw after every busy period (frozen counters converge and collide)
        tried_slot_ = -1;
        target_slot_ = -1;
        return false;
    }
    if (defer_) free_after_tx_ = true;
    if (free_since_ < 0) {
        free_since_ = now_ms;
        counted_ = now_ms + a_.dwait_ms;
        next_slot_ = now_ms + a_.dwait_ms;
    }
    if (!pending) {
        backoff_ = -1;
        return false;
    }
    if (now_ms < free_since_ + a_.dwait_ms) return false;
    if (a_.mode == AccessOptions::ordered && id_ > 0) {
        // the sender of the frame that just ended, if its header was heard (its end is the instant the channel
        // went free, give or take DCD's release)
        if (last_id_ > 0 && std::fabs(last_end_ms_ - free_since_) < 600) return step_ordered(now_ms, pending);
        // not known: a header can arrive up to a second after its frame (the decoder looks every 0.25-1 s), so
        // give it that long before falling back to the random backoff
        if (now_ms - free_since_ < 1000) return false;
    }
    if (a_.mode == AccessOptions::persistent) {
        if (defer_) {  // after our own transmission: cw slots for the others first
            next_slot_ = std::max(next_slot_, now_ms + a_.cw * a_.slot_ms);
            defer_ = false;
        }
        if (now_ms < next_slot_) return false;
        next_slot_ = now_ms + a_.slot_ms;
        return rng_.below(256) <= static_cast<std::uint32_t>(a_.persist);
    }
    if (backoff_ < 0) {
        backoff_ = static_cast<int>(rng_.below(static_cast<std::uint32_t>(std::max(1, a_.cw))));
        if (defer_) backoff_ += std::max(1, a_.cw);
        defer_ = false;
        // slots are counted from the instant the channel went free, the same for every listener
        if (counted_ < now_ms - a_.slot_ms) counted_ = now_ms;
    }
    while (backoff_ > 0 && now_ms >= counted_ + a_.slot_ms) {
        counted_ += a_.slot_ms;
        --backoff_;
    }
    if (backoff_ == 0 && now_ms >= counted_) {
        backoff_ = -1;
        return true;
    }
    return false;
}

void ChannelAccess::heard_frame(int id, double end_ms, double now_ms) {
    if (id <= 0) return;
    active_[id] = now_ms;
    if (end_ms >= last_end_ms_ - 1) {
        last_id_ = id;
        last_end_ms_ = end_ms;
    }
}

void ChannelAccess::reported(int from, const std::vector<int>& hears, double now_ms) {
    if (from > 0) active_[from] = now_ms;
    for (std::size_t i = 0; i < hears.size(); ++i) {
        if (hears[i] == id_) registered_ms_ = now_ms;
        else if (hears[i] > 0) active_[hears[i]] = std::max(active_[hears[i]], now_ms - 1);
    }
}

std::vector<int> ChannelAccess::rotation(double now_ms) const {
    std::vector<int> ids;
    for (std::map<int, double>::const_iterator it = active_.begin(); it != active_.end(); ++it)
        if (now_ms - it->second <= a_.active_seconds * 1000) ids.push_back(it->first);
    if (id_ > 0) ids.push_back(id_);
    if (last_id_ > 0) ids.push_back(last_id_);
    std::sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    // start after the last sender
    std::vector<int> r;
    const std::size_t L = static_cast<std::size_t>(std::find(ids.begin(), ids.end(), last_id_) - ids.begin());
    for (std::size_t k = 1; k <= ids.size(); ++k) r.push_back(ids[(L + k) % ids.size()]);
    return r;
}

bool ChannelAccess::step_ordered(double now_ms, bool pending) {
    if (!pending) return false;
    const std::vector<int> rot = rotation(now_ms);
    // the newcomer region: newcomer_slots, or the contention window if larger (it follows the stations heard)
    const long c = std::max(std::max(1, a_.newcomer_slots), a_.cw);
    const long n = static_cast<long>(rot.size()), R = n + c;
    const double t0 = free_since_ + a_.dwait_ms;
    const long slot = static_cast<long>(std::floor((now_ms - t0) / a_.slot_ms));
    // key up only at the start of a slot: a station that learned the sender late waits for its next turn
    // rather than key up in the middle of someone else's slot
    // (lateness + TX delay + DCD's latency must stay under one slot, or the next slot's owner keys up too)
    const bool early = now_ms - (t0 + slot * a_.slot_ms) < 0.2 * a_.slot_ms;
    // Once per cycle of the rotation (the last sender was the highest id) the newcomer slots come first, the
    // ordered slots after them; otherwise the ordered slots come first.  Stations with traffic always take
    // the first ordered slots, so newcomer slots at the end alone would starve a newcomer on a busy channel.
    const bool cycle_end = std::is_sorted(rot.begin(), rot.end());
    const long ordered0 = cycle_end ? c : 0, newcomer0 = cycle_end ? 0 : n;
    if (registered(now_ms)) {
        newcomer_tries_ = 0;
        const long mine = ordered0 + static_cast<long>(std::find(rot.begin(), rot.end(), id_) - rot.begin());
        if (slot % R == mine && slot != tried_slot_ && early) {
            tried_slot_ = slot;
            return true;
        }
        return false;
    }
    // a newcomer: a random newcomer slot, the window doubling with every try that did not get it registered
    // (two newcomers that collide keep colliding otherwise), spread over the rounds so that it never falls on
    // a registered station's slot
    if (target_slot_ < 0) {
        const long w = c << std::min(newcomer_tries_, 2);
        const long j = static_cast<long>(rng_.below(static_cast<std::uint32_t>(w)));
        target_slot_ = (j / c) * R + newcomer0 + (j % c);
    }
    if (slot >= target_slot_ && slot != tried_slot_ && early && slot % R == target_slot_ % R) {
        tried_slot_ = slot;
        target_slot_ = -1;
        ++newcomer_tries_;
        return true;
    }
    return false;
}

}  // namespace hs
}  // namespace unlimited
