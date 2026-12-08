// ============================================================================
//  Unlimited HS - several stations on one simulated channel.  SPDX-License-Identifier: MIT
// ----------------------------------------------------------------------------
//  File:   hs/src/air.hpp
//
//  A deterministic, sample-exact simulation of a shared channel: every station
//  has a queue of frames, a StreamReceiver hearing the air (everyone else's
//  audio, each through its own path: mistuning, clock error, level, fading)
//  plus its own receiver noise, and p-persistent CSMA (ChannelAccess) on that
//  receiver's DCD.  Stations are half duplex: while keyed they hear nothing.
//  The result says which frame reached which station, and how often two
//  stations were on the air at once.
//
//  Simplifications: a transmitter's path is the same towards every receiver;
//  on FM, overlapping signals add in the audio (no FM capture effect).
// ============================================================================
#ifndef UNLIMITED_HS_AIR_HPP
#define UNLIMITED_HS_AIR_HPP

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "channel.hpp"
#include "modem.hpp"
#include "stream.hpp"

namespace unlimited {
namespace hs {

struct StationSpec {
    std::string name;
    double cfo_hz = 0;       // its transmitter's mistuning, as heard
    double clock_ppm = 0;    // its sound card's clock error
    double gain_db = 0;      // its level at the receivers
    double spread_hz = 0;    // > 0: Watterson fading on its path
    double delay_ms = 0;
    int mode = 6;
    int frames = 3;          // frames it has to send
    std::size_t bytes = 200; // payload per frame
    double first_s = 0;      // its first frame is queued at this time
};

struct AirSpec {
    double snr_db = 20;          // a 0 dB station's SNR (2500 Hz) at every receiver
    bool csma = true;            // false: everyone sends at first_s, no listening (ALOHA)
    AccessOptions access;
    double block_ms = 10;
    double max_seconds = 300;
    double tail_seconds = 3;
    bool fm = false;             // the profile's FM path on each transmitter
    std::uint64_t seed = 7;
};

struct AirTx {
    int station, index;
    long long start, end;  // samples
    bool overlapped;       // another transmission was on the air at the same time
};

struct AirResult {
    std::vector<AirTx> tx;
    // heard[r][t]: receiver r decoded transmission t with every codeword good
    std::vector<std::vector<bool> > heard;
    // false_frames: frames decoded "ok" whose payload no station sent (must be 0)
    int false_frames = 0;
    int collisions = 0;      // transmissions that overlapped another
    double seconds = 0;
    double busy_seconds = 0; // time with at least one station on the air
    long long payload_bits_delivered = 0;  // sum over transmissions of bits heard by all intended receivers
    std::string log;         // one line per event
};

AirResult run_air(const Profile& p, const std::vector<StationSpec>& st, const AirSpec& a);

}  // namespace hs
}  // namespace unlimited

#endif
