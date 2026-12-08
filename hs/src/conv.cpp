// ============================================================================
//  Unlimited HS - the high-speed multi-tone modem.  SPDX-License-Identifier: MIT
// ----------------------------------------------------------------------------
//  File:   hs/src/conv.cpp   (see conv.hpp)
// ============================================================================
#include "conv.hpp"

#include <limits>

namespace unlimited {
namespace hs {

namespace {
const unsigned kG0 = 0171, kG1 = 0133;
inline int parity(unsigned v) {
    v ^= v >> 4;
    v ^= v >> 2;
    v ^= v >> 1;
    return static_cast<int>(v & 1);
}
}  // namespace

std::vector<std::uint8_t> conv_encode(const std::vector<std::uint8_t>& bits) {
    std::vector<std::uint8_t> out;
    out.reserve(2 * (bits.size() + 6));
    unsigned sr = 0;
    for (std::size_t i = 0; i < bits.size() + 6; ++i) {
        const unsigned b = i < bits.size() ? (bits[i] & 1u) : 0u;
        sr = ((sr << 1) | b) & 0x7F;
        out.push_back(static_cast<std::uint8_t>(parity(sr & kG0)));
        out.push_back(static_cast<std::uint8_t>(parity(sr & kG1)));
    }
    return out;
}

std::vector<std::uint8_t> conv_decode(const std::vector<double>& llr, std::size_t n) {
    const std::size_t steps = n + 6;
    const int S = 64;
    const double inf = std::numeric_limits<double>::infinity();
    std::vector<double> metric(S, -inf), next(S);
    metric[0] = 0;
    std::vector<std::uint8_t> from(steps * S);  // predecessor's dropped bit
    for (std::size_t t = 0; t < steps; ++t) {
        const double l0 = 2 * t < llr.size() ? llr[2 * t] : 0.0, l1 = 2 * t + 1 < llr.size() ? llr[2 * t + 1] : 0.0;
        for (int s = 0; s < S; ++s) next[static_cast<std::size_t>(s)] = -inf;
        for (int s = 0; s < S; ++s) {
            const double m = metric[static_cast<std::size_t>(s)];
            if (m == -inf) continue;
            for (unsigned b = 0; b < 2; ++b) {
                if (t >= n && b) continue;  // tail
                const unsigned sr = ((static_cast<unsigned>(s) << 1) | b) & 0x7F;
                const int c0 = parity(sr & kG0), c1 = parity(sr & kG1);
                const double bm = (c0 ? -l0 : l0) + (c1 ? -l1 : l1);
                const int ns = static_cast<int>(sr & 0x3F);
                if (m + bm > next[static_cast<std::size_t>(ns)]) {
                    next[static_cast<std::size_t>(ns)] = m + bm;
                    from[t * S + static_cast<std::size_t>(ns)] = static_cast<std::uint8_t>((s >> 5) & 1);
                }
            }
        }
        metric.swap(next);
    }
    std::vector<std::uint8_t> out(steps);
    int s = 0;
    for (std::size_t t = steps; t-- > 0;) {
        out[t] = static_cast<std::uint8_t>(s & 1);
        s = (s >> 1) | (from[t * S + static_cast<std::size_t>(s)] << 5);
    }
    out.resize(n);
    return out;
}

}  // namespace hs
}  // namespace unlimited
