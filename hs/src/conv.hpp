// ============================================================================
//  Unlimited HS - the high-speed multi-tone modem.  SPDX-License-Identifier: MIT
// ----------------------------------------------------------------------------
//  File:   hs/src/conv.hpp
//
//  The header's code: the classic K = 7, rate 1/2 convolutional code
//  (generators 171 and 133 octal), terminated with 6 zero tail bits, and a
//  soft-decision Viterbi decoder.  Short messages (the 48-bit header) are
//  where a convolutional code beats a long LDPC code.
// ============================================================================
#ifndef UNLIMITED_HS_CONV_HPP
#define UNLIMITED_HS_CONV_HPP

#include <cstdint>
#include <vector>

namespace unlimited {
namespace hs {

// bits (0/1) -> 2 * (bits.size() + 6) coded bits
std::vector<std::uint8_t> conv_encode(const std::vector<std::uint8_t>& bits);
// llr (positive = 0) for 2 * (n + 6) coded bits -> n bits
std::vector<std::uint8_t> conv_decode(const std::vector<double>& llr, std::size_t n);

}  // namespace hs
}  // namespace unlimited

#endif
