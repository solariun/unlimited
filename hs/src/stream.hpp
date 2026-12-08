// ============================================================================
//  Unlimited HS - live reception and channel access.  SPDX-License-Identifier: MIT
// ----------------------------------------------------------------------------
//  File:   hs/src/stream.hpp
//
//  Many stations share one channel.  Each frame carries its own Costas sync, so
//  the receiver finds every station's time, frequency offset, clock error and
//  level afresh for each frame: nothing is assumed from the frame before.
//  Taking turns is the stations' job:
//
//    * StreamReceiver takes audio as it arrives, decodes each frame once it is
//      complete, and says whether the channel is busy (DCD).  DCD is on while
//      the band holds energy above the noise floor, and also from a frame's
//      header to the frame's end: the header gives the frame's length, so a
//      listener knows how long the channel stays taken even through a fade
//      (like 802.11's NAV);
//    * ChannelAccess is KISS's p-persistent CSMA on top of DCD: wait until the
//      channel is free, then send with probability p each slot time.
// ============================================================================
#ifndef UNLIMITED_HS_STREAM_HPP
#define UNLIMITED_HS_STREAM_HPP

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <vector>

#include "modem.hpp"

namespace unlimited {
namespace hs {

struct StreamOptions {
    double hop_seconds = 0.25;        // how often the decoder looks at new audio
    double max_frame_seconds = 30.0;  // longer frames (a corrupt length) are given up
    double dcd_block_seconds = 0.02;  // energy detector block
    double dcd_ratio_db = 6.0;        // in-band energy this far above the noise floor: busy
    double floor_seconds = 10.0;      // the noise floor is the quietest block over this long
};

class StreamReceiver {
public:
    explicit StreamReceiver(const Profile& p, const RxOptions& o = RxOptions(), const StreamOptions& so = StreamOptions());

    // Audio in; frames that completed come out, each once, in time order, with
    // RxFrame::start in samples since the first push.
    void push(const float* x, std::size_t n, std::vector<RxFrame>& out);
    // End of the input: decode what is left (incomplete frames are dropped).
    void flush(std::vector<RxFrame>& out);

    // While the station transmits its receiver hears nothing (or its own signal): the audio pushed meanwhile is
    // kept for timing but zeroed, and teaches the noise floor nothing.
    void set_muted(bool m) { muted_ = m; }
    bool dcd() const { return energy_busy_ || total_ < nav_end_; }
    bool energy_busy() const { return energy_busy_; }
    long long nav_end() const { return nav_end_; }  // the end of the last frame whose header was heard
    // The header's sequence byte of the frame that ends last among those whose header was heard (-1: none), and
    // where it ends.  Known from the header, before the frame is over: ordered access needs the sender at once.
    int last_header_seq() const { return last_seq_; }
    long long last_header_end() const { return last_seq_end_; }
    long long samples() const { return total_; }
    double noise_floor_db() const;
    double level_db() const;

private:
    void run(bool final_pass, std::vector<RxFrame>& out);
    void dcd_block(const float* x, std::size_t n);

    const Profile& p_;
    Demodulator demod_;
    StreamOptions so_;
    std::vector<float> buf_;
    long long base_ = 0;         // absolute sample of buf_[0]
    long long total_ = 0;        // samples pushed
    long long since_run_ = 0;
    long long nav_end_ = 0;
    long long wait_until_ = 0;  // a frame in progress ends here: no need to decode before
    long long last_end_ = 0;     // end of the last frame emitted
    int last_seq_ = -1;          // the latest-ending frame whose header was heard: its seq byte, its end
    long long last_seq_end_ = -1;
    std::vector<long long> emitted_;  // starts of recent frames emitted
    // energy detector
    std::vector<double> bp_;     // band-pass FIR
    std::vector<double> hist_;   // its input history (ring)
    std::size_t hpos_ = 0;
    double acc_ = 0;
    long acc_n_ = 0;
    std::vector<double> blocks_;  // recent block powers
    double last_power_ = 0;
    long busy_blocks_ = 0;
    bool muted_ = false;
    bool energy_busy_ = false;
};

struct AccessOptions {
    // slotted (default): synchronized backoff.  Every listener knows when the last frame ended (its header
    // gave its length; the energy detector confirms), so all count slots from the same instant.  A station
    // draws a backoff of 0..cw-1 slots (cw..2cw-1 right after its own transmission: the answer goes first),
    // counts down only while the channel is free, freezes while it is busy, and keys up when it reaches zero.
    // The slot is longer than the TX delay plus DCD's latency, so a station that drew a later slot always
    // hears the earlier one before its own turn.
    // persistent: KISS p-persistent CSMA (persist, slot_ms), for comparison and for KISS's own parameters.
    // ordered (default): taking turns.  Every frame's header carries its sender's id (the seq byte, 1..255).
    // Every listener heard the same frame end, so every listener can compute the same rotation: the active
    // stations' ids in order, starting after the last sender.  Station k of the rotation keys up in slot k
    // (k = 0 answers first; the last sender comes last), slots with nobody to send pass empty, and after the n
    // ordered slots come newcomer_slots slots where stations nobody has reported hearing yet draw a random
    // slot; then the round repeats.  No two registered stations share a slot, so they never collide.  When
    // the last frame's sender is unknown (a collision, or nothing heard yet) every station falls back to the
    // slotted backoff below.
    // slotted: synchronized random backoff (the fallback above, or the whole scheme).
    enum Mode { ordered, slotted, persistent };
    Mode mode = ordered;
    int newcomer_slots = 3;  // ordered: random slots for stations not registered yet, after the ordered ones
    double active_seconds = 120;  // ordered: a station heard (or reported) within this long is in the rotation
    int cw = 8;              // slotted: contention window in slots
    int persist = 63;        // persistent: p = (persist + 1) / 256
    double slot_ms = 200;    // slot time
    double txdelay_ms = 100; // PTT-on to audio
    double dwait_ms = 0;     // extra wait after the channel goes free
};

// Channel access.  Call step() often (every 10-20 ms); it says when to key up.
class ChannelAccess {
public:
    explicit ChannelAccess(const AccessOptions& a = AccessOptions(), std::uint64_t seed = 1);
    // now_ms: time; busy: DCD; pending: something to send.
    bool step(double now_ms, bool busy, bool pending);
    // The station's own transmission just ended.  Its next backoff is drawn from the second window
    // (cw..2cw-1 slots): the stations that heard it answer first, and a sender never collides with the one
    // answering it.  (KISS p-persistence: the same, as cw slots of waiting.)  The deferral lasts only until
    // another station is heard: then this station's turn is as good as anyone's (otherwise, after a collision,
    // every station that ever sent would crowd into the second window together).
    void transmitted(double now_ms) {
        defer_ = true;
        free_after_tx_ = false;
        if (id_ > 0) {
            last_id_ = id_;
            last_end_ms_ = now_ms;
        }
        tx_end_ms_ = now_ms;
    }
    // ordered: this station's id (1..255, the seq byte of its frames)
    void set_id(int id) { id_ = id; }
    // ordered: a header from station `id` was heard; its frame ends at end_ms (perhaps still ahead)
    void heard_frame(int id, double end_ms, double now_ms);
    // ordered: station `from` reports hearing the stations in `hears` (its link report).  A report that names
    // this station registers it: the others have it in their rotation, so it may use its ordered slot.
    void reported(int from, const std::vector<int>& hears, double now_ms);
    bool registered(double now_ms) const { return registered_ms_ >= 0 && now_ms - registered_ms_ <= a_.active_seconds * 1000; }
    // ordered: the rotation as this station sees it (for logs and tests)
    std::vector<int> rotation(double now_ms) const;
    // The contention window can follow the number of stations active on the channel (the modem counts them from
    // their link reports): about two slots per station, so a few stations rarely draw the same slot and two
    // stations talking to each other do not wait for slots nobody uses.
    void set_cw(int cw) { a_.cw = std::max(1, cw); }
    const AccessOptions& options() const { return a_; }

private:
    AccessOptions a_;
    Rng rng_;
    double free_since_ = -1;  // when the channel last went free (-1: busy)
    double next_slot_ = -1;   // persistent: next slot boundary
    int backoff_ = -1;        // slotted: slots still to wait (-1: none drawn)
    double counted_ = 0;      // slotted: time of the last slot counted
    bool defer_ = false;      // the last transmission was ours
    bool free_after_tx_ = false;  // the channel went free after it (so the next busy is another station)
    bool step_ordered(double now_ms, bool pending);
    int id_ = -1;
    std::map<int, double> active_;  // ordered: id -> last time heard or reported
    int last_id_ = -1;              // ordered: the sender of the last frame, and when it ended
    double last_end_ms_ = -1e18;
    double registered_ms_ = -1;     // ordered: last time a report named this station
    long tried_slot_ = -1;          // ordered: the slot of this free period already used
    long target_slot_ = -1;         // ordered: a newcomer's drawn slot
    int newcomer_tries_ = 0;        // ordered: transmissions since this station was last registered
    double tx_end_ms_ = -1e18;      // when this station's last transmission ended
};

}  // namespace hs
}  // namespace unlimited

#endif
