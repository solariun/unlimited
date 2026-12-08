// ============================================================================
//  Unlimited HS - the high-speed multi-tone modem.  SPDX-License-Identifier: MIT
// ----------------------------------------------------------------------------
//  File:   hs/src/channel.cpp   (see channel.hpp)
// ============================================================================
#include "channel.hpp"

#include <algorithm>
#include <cmath>

#include "dsp.hpp"

namespace unlimited {
namespace hs {

namespace {

// Analytic signal (positive frequencies doubled, negatives removed).
std::vector<Cx> analytic(const std::vector<double>& x) {
    const std::size_t n = next_power_of_two(std::max<std::size_t>(x.size(), 2));
    std::vector<Cx> a(n, Cx(0, 0));
    for (std::size_t i = 0; i < x.size(); ++i) a[i] = Cx(x[i], 0);
    Fft f(n);
    f.transform(a, false);
    for (std::size_t k = 1; k < n / 2; ++k) a[k] *= 2.0;
    for (std::size_t k = n / 2 + 1; k < n; ++k) a[k] = 0;
    f.transform(a, true);
    a.resize(x.size());
    return a;
}

// A sum-of-sinusoids fading process with a Gaussian Doppler spectrum of two-sigma width `spread`.
struct Fader {
    std::vector<double> f, ph;
    Fader(double spread, Rng& r) {
        const int M = 48;
        for (int m = 0; m < M; ++m) {
            f.push_back(r.gauss() * spread / 2);
            ph.push_back(2 * kPi * r.uniform());
        }
    }
    Cx at(double t) const {
        Cx g(0, 0);
        for (std::size_t m = 0; m < f.size(); ++m) g += std::polar(1.0, 2 * kPi * f[m] * t + ph[m]);
        return g / std::sqrt(static_cast<double>(f.size()));
    }
};

// Resample by a factor (1 + ppm 1e-6) with a windowed sinc (the receiving sound card's clock).
std::vector<double> clock_resample(const std::vector<double>& x, double ppm) {
    const double r = 1 + ppm * 1e-6;
    const std::size_t n = static_cast<std::size_t>(std::floor(x.size() * r + 0.5));
    std::vector<double> y(n, 0.0);
    const int T = 16;
    for (std::size_t i = 0; i < n; ++i) {
        const double t = i / r;
        const long c = static_cast<long>(std::floor(t));
        double s = 0;
        for (long k = c - T + 1; k <= c + T; ++k) {
            if (k < 0 || k >= static_cast<long>(x.size())) continue;
            const double d = t - k;
            const double sinc = std::fabs(d) < 1e-12 ? 1.0 : std::sin(kPi * d) / (kPi * d);
            const double w = 0.42 + 0.5 * std::cos(kPi * d / T) + 0.08 * std::cos(2 * kPi * d / T);
            s += x[static_cast<std::size_t>(k)] * sinc * w;
        }
        y[i] = s;
    }
    return y;
}

// The signal's power while it is on: the mean over the 10 ms blocks that are not silent (gaps between frames
// do not count).
double active_power(const std::vector<double>& x, double fs) {
    const std::size_t blk = std::max<std::size_t>(1, static_cast<std::size_t>(fs / 100));
    double s = 0;
    std::size_t n = 0;
    for (std::size_t b = 0; b < x.size(); b += blk) {
        const std::size_t e = std::min(x.size(), b + blk);
        double sb = 0;
        for (std::size_t i = b; i < e; ++i) sb += x[i] * x[i];
        if (sb > 1e-12 * static_cast<double>(e - b)) {
            s += sb;
            n += e - b;
        }
    }
    return n ? s / static_cast<double>(n) : 0.0;
}

// First-order emphasis: pre (+6 dB/octave above 1/(2 pi tau)) or de; unity gain at 1 kHz.
std::vector<double> emphasis(const std::vector<double>& x, double fs, double tau, bool pre) {
    // bilinear transform of (1 + s tau) / (1 + s tau2), tau2 a pole far above the audio band
    const double tau2 = 1.0 / (2 * kPi * fs * 0.45);
    const double k = 2 * fs;
    double b0, b1, a0, a1;
    if (pre) {
        b0 = 1 + k * tau;
        b1 = 1 - k * tau;
        a0 = 1 + k * tau2;
        a1 = 1 - k * tau2;
    } else {
        b0 = 1 + k * tau2;
        b1 = 1 - k * tau2;
        a0 = 1 + k * tau;
        a1 = 1 - k * tau;
    }
    // gain at 1 kHz
    const Cx z1 = std::polar(1.0, -2 * kPi * 1000 / fs);
    const double g = std::abs((b0 + b1 * z1) / (a0 + a1 * z1));
    std::vector<double> y(x.size());
    double xp = 0, yp = 0;
    for (std::size_t i = 0; i < x.size(); ++i) {
        const double v = (b0 * x[i] + b1 * xp - a1 * yp) / a0;
        xp = x[i];
        yp = v;
        y[i] = v / g;
    }
    return y;
}

std::vector<double> fm_channel(const std::vector<double>& in, const ChannelSpec& s, Rng& rng) {
    const double fs = s.fs;
    std::vector<double> a = in;
    if (s.fm_emphasis_us > 0) a = emphasis(a, fs, s.fm_emphasis_us * 1e-6, true);
    // deviation: the audio's RMS (while transmitting) maps to fm_dev_rms_hz
    const double pr = active_power(a, fs);
    const double k = pr > 0 ? s.fm_dev_rms_hz / std::sqrt(pr) : 0.0;
    for (std::size_t i = 0; i < a.size(); ++i) a[i] = std::max(-s.fm_dev_max_hz, std::min(s.fm_dev_max_hz, a[i] * k));
    // splatter filter
    a = filter_zero_phase_delay(design_bandpass(fs, 0, s.fm_audio_hi_hz + 300, 127), a);
    // up to RF rate
    const int U = std::max(2, static_cast<int>(std::ceil(4 * s.fm_if_bw_hz / fs)));
    const double frf = fs * U;
    std::vector<double> up(a.size() * static_cast<std::size_t>(U), 0.0);
    for (std::size_t i = 0; i < a.size(); ++i) up[i * static_cast<std::size_t>(U)] = a[i] * U;
    up = filter_zero_phase_delay(design_bandpass(frf, 0, 0.45 * fs, 8 * U * 4 + 1), up);
    // modulate, add noise, IF filter, discriminate
    const double sigma = std::sqrt(frf / (s.fm_if_bw_hz * std::pow(10.0, s.fm_cnr_db / 10)));
    std::vector<double> I(up.size()), Q(up.size());
    double ph = 0;
    for (std::size_t i = 0; i < up.size(); ++i) {
        ph += 2 * kPi * up[i] / frf;
        if (ph > kPi) ph -= 2 * kPi;
        if (ph < -kPi) ph += 2 * kPi;
        const Cx n = rng.cgauss() * sigma;
        I[i] = std::cos(ph) + n.real();
        Q[i] = std::sin(ph) + n.imag();
    }
    const std::vector<double> hif = design_bandpass(frf, 0, s.fm_if_bw_hz / 2, 8 * U + 1);
    I = filter_zero_phase_delay(hif, I);
    Q = filter_zero_phase_delay(hif, Q);
    std::vector<double> d(up.size(), 0.0);
    for (std::size_t i = 1; i < up.size(); ++i) {
        const Cx z = Cx(I[i], Q[i]) * std::conj(Cx(I[i - 1], Q[i - 1]));
        d[i] = std::arg(z) * frf / (2 * kPi);
    }
    d = filter_zero_phase_delay(design_bandpass(frf, 0, 0.45 * fs, 8 * U * 4 + 1), d);
    std::vector<double> out(a.size());
    for (std::size_t i = 0; i < a.size(); ++i) out[i] = k > 0 ? d[i * static_cast<std::size_t>(U)] / k : 0.0;
    if (s.fm_emphasis_us > 0) out = emphasis(out, fs, s.fm_emphasis_us * 1e-6, false);
    out = filter_zero_phase_delay(design_bandpass(fs, s.fm_audio_lo_hz, s.fm_audio_hi_hz, 255), out);
    return out;
}

}  // namespace

bool channel_preset(const std::string& name, ChannelSpec& s) {
    if (name == "awgn") return true;
    if (name == "ssb") {
        s.ssb_filter = true;
        return true;
    }
    // ITU-R F.1487 / CCIR 520 two-path channels (delay, two-sigma frequency spread)
    if (name == "good") {
        s.delay_ms = 0.5;
        s.spread_hz = 0.1;
        s.ssb_filter = true;
        return true;
    }
    if (name == "moderate") {
        s.delay_ms = 1.0;
        s.spread_hz = 0.5;
        s.ssb_filter = true;
        return true;
    }
    if (name == "poor") {
        s.delay_ms = 2.0;
        s.spread_hz = 1.0;
        s.ssb_filter = true;
        return true;
    }
    if (name == "flutter") {
        s.delay_ms = 0.5;
        s.spread_hz = 10.0;
        s.ssb_filter = true;
        return true;
    }
    if (name == "nfm") {  // 12.5 kHz channel, mic/speaker audio with 750 us emphasis
        s.fs = 8000;
        s.fm = true;
        s.fm_dev_rms_hz = 750;  // the modem's peaks (crest 3.2) just under the limiter, as an operator sets the level
        s.fm_dev_max_hz = 2500;
        s.fm_if_bw_hz = 11000;
        s.fm_emphasis_us = 750;
        s.fm_audio_lo_hz = 300;
        s.fm_audio_hi_hz = 3100;
        return true;
    }
    if (name == "wfm") {  // 25 kHz channel, flat 9600 data port
        s.fs = 24000;
        s.fm = true;
        s.fm_dev_rms_hz = 1050;
        s.fm_dev_max_hz = 3500;
        s.fm_if_bw_hz = 16000;
        s.fm_emphasis_us = 0;
        s.fm_audio_lo_hz = 200;
        s.fm_audio_hi_hz = 6000;
        return true;
    }
    return false;
}

std::vector<std::string> channel_preset_names() {
    const char* n[] = {"awgn", "ssb", "good", "moderate", "poor", "flutter", "nfm", "wfm"};
    return std::vector<std::string>(n, n + 8);
}

std::vector<float> apply_channel(const std::vector<float>& in, const ChannelSpec& s) {
    Rng rng(s.seed * 0x9E3779B97F4A7C15ull + 12345);
    std::vector<double> x(in.begin(), in.end());
    const double fs = s.fs;
    const double psig = active_power(x, fs);
    if (s.fm) {
        x = fm_channel(x, s, rng);
    } else {
        if (s.spread_hz > 0 || s.cfo_hz != 0 || s.drift_hz_per_s != 0) {
            std::vector<Cx> a = analytic(x);
            if (s.spread_hz > 0) {
                Fader f1(s.spread_hz, rng), f2(s.spread_hz, rng);
                const long d = static_cast<long>(std::floor(s.delay_ms * 1e-3 * fs + 0.5));
                std::vector<Cx> b(a.size());
                // the fading processes are sampled every 4 ms and interpolated (they change far slower)
                const long step = std::max(1L, static_cast<long>(fs * 0.004));
                Cx g1a = f1.at(0), g2a = f2.at(0), g1b = g1a, g2b = g2a;
                for (long i = 0; i < static_cast<long>(a.size()); ++i) {
                    if (i % step == 0) {
                        g1a = f1.at(i / fs);
                        g2a = f2.at(i / fs);
                        g1b = f1.at((i + step) / fs);
                        g2b = f2.at((i + step) / fs);
                    }
                    const double t = static_cast<double>(i % step) / step;
                    const Cx g1 = (1 - t) * g1a + t * g1b, g2 = (1 - t) * g2a + t * g2b;
                    const Cx late = i - d >= 0 ? a[static_cast<std::size_t>(i - d)] : Cx(0, 0);
                    b[static_cast<std::size_t>(i)] = (g1 * a[static_cast<std::size_t>(i)] + g2 * late) / std::sqrt(2.0);
                }
                a.swap(b);
            }
            for (std::size_t i = 0; i < a.size(); ++i) {
                const double t = i / fs;
                a[i] *= std::polar(1.0, 2 * kPi * (s.cfo_hz * t + 0.5 * s.drift_hz_per_s * t * t));
            }
            for (std::size_t i = 0; i < a.size(); ++i) x[i] = a[i].real();
        }
        const double rms = std::sqrt(psig);
        if (s.impulse_rate_hz > 0) {
            double t = 0;
            for (;;) {
                double u = rng.uniform();
                if (u < 1e-12) u = 1e-12;
                t += -std::log(u) / s.impulse_rate_hz;
                const long at = static_cast<long>(t * fs);
                if (at >= static_cast<long>(x.size())) break;
                const double a = rms * std::pow(10.0, s.impulse_db / 20) * (rng.uniform() < 0.5 ? -1 : 1);
                const long len = static_cast<long>(0.0005 * fs) + 1;  // 0.5 ms decaying burst
                for (long k = 0; k < len * 4 && at + k < static_cast<long>(x.size()); ++k)
                    x[static_cast<std::size_t>(at + k)] += a * std::exp(-static_cast<double>(k) / len) * (k % 2 ? -1 : 1) * (0.5 + rng.uniform());
            }
        }
        if (s.snr_db < 200) {
            const double sigma = std::sqrt(psig / std::pow(10.0, s.snr_db / 10) * fs / (2 * s.snr_bw_hz));
            for (std::size_t i = 0; i < x.size(); ++i) x[i] += sigma * rng.gauss();
        }
        if (s.ssb_filter) {
            const int taps = static_cast<int>(255 * fs / 8000) | 1;
            x = filter_zero_phase_delay(design_bandpass(fs, s.filter_lo_hz, s.filter_hi_hz, taps), x);
        }
    }
    if (s.clock_ppm != 0) x = clock_resample(x, s.clock_ppm);
    std::vector<float> out(x.size());
    for (std::size_t i = 0; i < x.size(); ++i) out[i] = static_cast<float>(x[i]);
    return out;
}

}  // namespace hs
}  // namespace unlimited
