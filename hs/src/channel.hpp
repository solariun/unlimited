// ============================================================================
//  Unlimited HS - the high-speed multi-tone modem.  SPDX-License-Identifier: MIT
// ----------------------------------------------------------------------------
//  File:   hs/src/channel.hpp
//
//  The channel simulator: audio in, audio out (both at the profile's rate).
//
//  HF (SSB) path, in this order:
//    Watterson two-path fading (ITU-R F.1487 / CCIR 520: equal-power paths,
//    Gaussian Doppler spectrum; "spread" is the two-sigma frequency spread),
//    frequency offset and linear drift (the receiver's mistuning), QRN
//    impulses, white noise (SNR in snr_bw_hz, 2500 Hz by default), the
//    receiver's SSB filter, and finally the sound card's clock error.
//  FM path: pre-emphasis, deviation, the deviation limiter and splatter
//  filter, an FM modulator at RF rate, white noise at the carrier-to-noise
//  ratio in the IF bandwidth, the IF filter, a discriminator (with the real
//  threshold clicks), de-emphasis and the receiver's audio filter.
//  Every random draw comes from the seed: the same run on every system.
// ============================================================================
#ifndef UNLIMITED_HS_CHANNEL_HPP
#define UNLIMITED_HS_CHANNEL_HPP

#include <cstdint>
#include <string>
#include <vector>

namespace unlimited {
namespace hs {

struct ChannelSpec {
    int fs = 8000;
    // noise
    double snr_db = 300;          // >= 200: no noise
    double snr_bw_hz = 2500;
    // HF
    double spread_hz = 0;         // > 0: Watterson two-path fading
    double delay_ms = 0;          // second path's delay
    double cfo_hz = 0;
    double drift_hz_per_s = 0;
    double impulse_rate_hz = 0;   // QRN impulses per second (Poisson)
    double impulse_db = 20;       // impulse peak over the signal RMS
    bool ssb_filter = false;
    double filter_lo_hz = 300, filter_hi_hz = 2700;
    // sound-card clock (both paths)
    double clock_ppm = 0;
    // FM
    bool fm = false;
    double fm_cnr_db = 30;        // carrier to noise in fm_if_bw_hz
    double fm_dev_rms_hz = 1000;  // RMS deviation of the modem's audio
    double fm_dev_max_hz = 2500;  // deviation limiter
    double fm_if_bw_hz = 11000;
    double fm_emphasis_us = 750;  // 0: flat (data port)
    double fm_audio_lo_hz = 300, fm_audio_hi_hz = 3000;
    std::uint64_t seed = 1;
};

// Named presets: awgn, good, moderate, poor, flutter (CCIR/ITU HF), ssb (awgn + SSB filter),
// nfm, wfm (FM). Returns false for an unknown name.  Sets fs only for the FM presets.
bool channel_preset(const std::string& name, ChannelSpec& spec);
std::vector<std::string> channel_preset_names();

std::vector<float> apply_channel(const std::vector<float>& in, const ChannelSpec& spec);

}  // namespace hs
}  // namespace unlimited

#endif
