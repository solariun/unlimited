// ============================================================================
//  Unlimited HS - the high-speed multi-tone modem.  SPDX-License-Identifier: MIT
// ----------------------------------------------------------------------------
//  File:   hs/src/dsp.cpp   (see dsp.hpp)
// ============================================================================
#include "dsp.hpp"

namespace unlimited {
namespace hs {

bool is_power_of_two(std::size_t n) { return n && !(n & (n - 1)); }

std::size_t next_power_of_two(std::size_t n) {
    std::size_t p = 1;
    while (p < n) p <<= 1;
    return p;
}

void Fft::resize(std::size_t n) {
    n_ = n;
    tw_.clear();
    rev_.clear();
    if (!n || !is_power_of_two(n)) {
        n_ = 0;
        return;
    }
    tw_.resize(n / 2 + 1);
    for (std::size_t k = 0; k < tw_.size(); ++k) tw_[k] = std::polar(1.0, -2.0 * kPi * static_cast<double>(k) / static_cast<double>(n));
    rev_.resize(n);
    std::size_t bits = 0;
    while ((static_cast<std::size_t>(1) << bits) < n) ++bits;
    for (std::size_t i = 0; i < n; ++i) {
        std::size_t r = 0;
        for (std::size_t b = 0; b < bits; ++b)
            if (i & (static_cast<std::size_t>(1) << b)) r |= static_cast<std::size_t>(1) << (bits - 1 - b);
        rev_[i] = r;
    }
}

void Fft::transform(Cx* a, bool inverse) const {
    const std::size_t n = n_;
    if (n < 2) return;
    for (std::size_t i = 0; i < n; ++i)
        if (i < rev_[i]) std::swap(a[i], a[rev_[i]]);
    for (std::size_t len = 2; len <= n; len <<= 1) {
        const std::size_t half = len / 2, step = n / len;
        for (std::size_t i = 0; i < n; i += len)
            for (std::size_t j = 0; j < half; ++j) {
                Cx w = tw_[j * step];
                if (inverse) w = std::conj(w);
                const Cx u = a[i + j], v = a[i + j + half] * w;
                a[i + j] = u + v;
                a[i + j + half] = u - v;
            }
    }
    if (inverse) {
        const double s = 1.0 / static_cast<double>(n);
        for (std::size_t i = 0; i < n; ++i) a[i] *= s;
    }
}

double Rng::gauss() {
    if (spare_) {
        spare_ = false;
        return g_;
    }
    double u = uniform(), v = uniform();
    if (u < 1e-300) u = 1e-300;
    const double r = std::sqrt(-2.0 * std::log(u));
    g_ = r * std::sin(2.0 * kPi * v);
    spare_ = true;
    return r * std::cos(2.0 * kPi * v);
}

std::uint16_t crc16(const std::uint8_t* d, std::size_t n) {
    std::uint16_t c = 0xFFFF;
    for (std::size_t i = 0; i < n; ++i) {
        c = static_cast<std::uint16_t>(c ^ (static_cast<std::uint16_t>(d[i]) << 8));
        for (int b = 0; b < 8; ++b) c = static_cast<std::uint16_t>((c & 0x8000) ? (c << 1) ^ 0x1021 : (c << 1));
    }
    return c;
}

std::uint32_t crc32(const std::uint8_t* d, std::size_t n) {
    std::uint32_t c = 0xFFFFFFFFu;
    for (std::size_t i = 0; i < n; ++i) {
        c ^= d[i];
        for (int b = 0; b < 8; ++b) c = (c & 1) ? (c >> 1) ^ 0xEDB88320u : (c >> 1);
    }
    return ~c;
}

std::vector<double> design_bandpass(double fs, double lo, double hi, int taps) {
    if (taps % 2 == 0) ++taps;
    std::vector<double> h(static_cast<std::size_t>(taps));
    const int m = taps / 2;
    const double a = lo / fs, b = hi / fs;
    for (int i = 0; i < taps; ++i) {
        const int k = i - m;
        double v;
        if (k == 0)
            v = 2 * (b - a);
        else
            v = (std::sin(2 * kPi * b * k) - std::sin(2 * kPi * a * k)) / (kPi * k);
        const double w = 0.42 - 0.5 * std::cos(2 * kPi * i / (taps - 1)) + 0.08 * std::cos(4 * kPi * i / (taps - 1));
        h[static_cast<std::size_t>(i)] = v * w;
    }
    // unity gain at the pass-band centre
    const double fc = lo > 0 ? 0.5 * (lo + hi) : 0.0;
    Cx g(0, 0);
    for (int i = 0; i < taps; ++i) g += h[static_cast<std::size_t>(i)] * std::polar(1.0, -2 * kPi * fc / fs * (i - m));
    const double s = 1.0 / std::abs(g);
    for (std::size_t i = 0; i < h.size(); ++i) h[i] *= s;
    return h;
}

std::vector<double> filter_zero_phase_delay(const std::vector<double>& h, const std::vector<double>& x) {
    const long m = static_cast<long>(h.size() / 2), n = static_cast<long>(x.size()), t = static_cast<long>(h.size());
    std::vector<double> y(x.size(), 0.0);
    for (long i = 0; i < n; ++i) {
        double s = 0;
        for (long k = 0; k < t; ++k) {
            const long j = i + m - k;
            if (j >= 0 && j < n) s += h[static_cast<std::size_t>(k)] * x[static_cast<std::size_t>(j)];
        }
        y[static_cast<std::size_t>(i)] = s;
    }
    return y;
}

}  // namespace hs
}  // namespace unlimited
