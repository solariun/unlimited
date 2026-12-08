// ============================================================================
//  Unlimited HS - KISS and packing link frames into HS frames.  SPDX-License-Identifier: MIT
// ----------------------------------------------------------------------------
//  File:   hs/src/link.hpp
//
//  An HS frame takes seconds and carries kilobytes; an AX.25 frame is 20 to
//  300 bytes.  So the modem sends every frame waiting in its queue in one HS
//  frame: records of a 2-byte length (big endian) and the frame, back to back;
//  a length of 0 ends them (the rest is padding).  Each LDPC codeword has its
//  own CRC, so when one codeword of a frame fails, the records before it still
//  arrive (the chain of lengths stops at the first bad codeword).
//
//  First comes the link report: FF FE, the sender's 16-bit id, a count, then
//  for each station recently heard its id and the SNR it was heard at
//  ((SNR + 20) x 4, 0..255: -20 to +43.75 dB).  With it every station learns
//  how the others hear it, and sends in a mode the weakest of them can decode
//  (a link is not symmetric: levels, antennas and local noise differ).
// ============================================================================
#ifndef UNLIMITED_HS_LINK_HPP
#define UNLIMITED_HS_LINK_HPP

#include <cstddef>
#include <cstdint>
#include <deque>
#include <vector>

#include "modem.hpp"

namespace unlimited {
namespace hs {

// KISS framing (FEND C0, FESC DB, TFEND DC, TFESC DD).
const std::uint8_t kFend = 0xC0, kFesc = 0xDB, kTfend = 0xDC, kTfesc = 0xDD;

void kiss_encode(std::uint8_t command, const std::uint8_t* data, std::size_t n, std::vector<std::uint8_t>& out);

class KissReader {
public:
    // Feed bytes; complete frames (command byte first) are appended to `frames`.
    void feed(const std::uint8_t* b, std::size_t n, std::vector<std::vector<std::uint8_t> >& frames);

private:
    std::vector<std::uint8_t> cur_;
    bool esc_ = false, in_ = false;
};

struct LinkReport {
    std::uint16_t from = 0;  // the sender's id
    std::vector<std::pair<std::uint16_t, double> > heard;  // (station id, SNR dB at which the sender hears it)
};

// Takes frames from the front of `queue` while they fit in max_bytes; the payload of one HS frame, the report
// (when given) first.
std::vector<std::uint8_t> pack_frames(std::deque<std::vector<std::uint8_t> >& queue, std::size_t max_bytes,
                                      const LinkReport* report = 0);
// The link frames of a received HS frame: those before its first bad codeword (all, when f.ok); the report, when
// there is one and it arrived intact, into *report (report->from stays 0 otherwise).
std::vector<std::vector<std::uint8_t> > unpack_frames(const Profile& p, const RxFrame& f, LinkReport* report = 0);

}  // namespace hs
}  // namespace unlimited

#endif
