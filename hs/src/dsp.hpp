// ============================================================================
//  Unlimited HS - the high-speed multi-tone modem.  SPDX-License-Identifier: MIT
// ----------------------------------------------------------------------------
//  File:   hs/src/dsp.hpp
//
//  Small signal-processing helpers shared by the modem, the channel simulator
//  and the tools: a radix-2 complex FFT, a portable pseudo-random generator
//  (the same numbers on every compiler and system, unlike <random>'s
//  distributions), CRC-16/CRC-32 and a windowed-sinc FIR designer.
// ============================================================================
#ifndef UNLIMITED_HS_DSP_HPP
#define UNLIMITED_HS_DSP_HPP

#include <cmath>
#include <complex>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace unlimited {
namespace hs {

typedef std::complex<double> Cx;
const double kPi = 3.14159265358979323846;

// In-place iterative radix-2 FFT; n must be a power of two.  forward:
// X[k] = sum x[j] e^{-2 pi i jk/n}; inverse: the conjugate sum divided by n.
class Fft {
public:
    explicit Fft(std::size_t n = 0) { resize(n); }
    void resize(std::size_t n);
    std::size_t size() const { return n_; }
    void transform(Cx* data, bool inverse) const;
    void transform(std::vector<Cx>& data, bool inverse) const { transform(&data[0], inverse); }

private:
    std::size_t n_;
    std::vector<Cx> tw_;
    std::vector<std::size_t> rev_;
};

bool is_power_of_two(std::size_t n);
std::size_t next_power_of_two(std::size_t n);

// SplitMix64 / xoshiro-style generator with portable uniform and Gaussian draws.
class Rng {
public:
    explicit Rng(std::uint64_t seed = 1) : s_(seed ? seed : 0x9E3779B97F4A7C15ull), spare_(false), g_(0) {}
    std::uint64_t next() {
        std::uint64_t z = (s_ += 0x9E3779B97F4A7C15ull);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31);
    }
    double uniform() { return static_cast<double>(next() >> 11) * (1.0 / 9007199254740992.0); }  // [0, 1)
    std::uint32_t below(std::uint32_t n) { return static_cast<std::uint32_t>(uniform() * n); }
    double gauss();  // N(0, 1), Box-Muller
    Cx cgauss() { return Cx(gauss(), gauss()) * std::sqrt(0.5); }  // E|z|^2 = 1

private:
    std::uint64_t s_;
    bool spare_;
    double g_;
};

std::uint16_t crc16(const std::uint8_t* data, std::size_t n);  // CRC-16/CCITT-FALSE
std::uint32_t crc32(const std::uint8_t* data, std::size_t n);  // CRC-32 (IEEE)

// Linear-phase FIR taps (odd length): band-pass lo..hi Hz (lo = 0: low-pass),
// Blackman-windowed sinc, unity gain in the pass band.
std::vector<double> design_bandpass(double fs, double lo, double hi, int taps);
// y = h * x, same length, delay of (taps - 1) / 2 removed.
std::vector<double> filter_zero_phase_delay(const std::vector<double>& h, const std::vector<double>& x);

}  // namespace hs
}  // namespace unlimited

#endif
