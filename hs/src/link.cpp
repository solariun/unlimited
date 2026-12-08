// Unlimited HS - KISS and packing link frames into HS frames.  SPDX-License-Identifier: MIT
#include "link.hpp"

#include <algorithm>
#include <cmath>

namespace unlimited {
namespace hs {

void kiss_encode(std::uint8_t command, const std::uint8_t* data, std::size_t n, std::vector<std::uint8_t>& out) {
    out.push_back(kFend);
    out.push_back(command);
    for (std::size_t i = 0; i < n; ++i) {
        if (data[i] == kFend) {
            out.push_back(kFesc);
            out.push_back(kTfend);
        } else if (data[i] == kFesc) {
            out.push_back(kFesc);
            out.push_back(kTfesc);
        } else {
            out.push_back(data[i]);
        }
    }
    out.push_back(kFend);
}

void KissReader::feed(const std::uint8_t* b, std::size_t n, std::vector<std::vector<std::uint8_t> >& frames) {
    for (std::size_t i = 0; i < n; ++i) {
        const std::uint8_t c = b[i];
        if (c == kFend) {
            if (in_ && !cur_.empty()) frames.push_back(cur_);
            cur_.clear();
            in_ = true;
            esc_ = false;
            continue;
        }
        if (!in_) continue;
        if (esc_) {
            cur_.push_back(c == kTfend ? kFend : c == kTfesc ? kFesc : c);
            esc_ = false;
        } else if (c == kFesc) {
            esc_ = true;
        } else {
            cur_.push_back(c);
        }
        if (cur_.size() > 65536) {  // garbage, not a frame
            cur_.clear();
            in_ = false;
        }
    }
}

std::vector<std::uint8_t> pack_frames(std::deque<std::vector<std::uint8_t> >& queue, std::size_t max_bytes,
                                      const LinkReport* report) {
    std::vector<std::uint8_t> out;
    if (report) {
        const std::size_t n = std::min<std::size_t>(report->heard.size(), 32);
        out.push_back(0xFF);
        out.push_back(0xFE);
        out.push_back(static_cast<std::uint8_t>(report->from >> 8));
        out.push_back(static_cast<std::uint8_t>(report->from & 0xFF));
        out.push_back(static_cast<std::uint8_t>(n));
        for (std::size_t i = 0; i < n; ++i) {
            const double q = std::floor((report->heard[i].second + 20) * 4 + 0.5);
            out.push_back(static_cast<std::uint8_t>(report->heard[i].first >> 8));
            out.push_back(static_cast<std::uint8_t>(report->heard[i].first & 0xFF));
            out.push_back(static_cast<std::uint8_t>(std::max(0.0, std::min(255.0, q))));
        }
    }
    while (!queue.empty() && queue.front().size() <= 65535 && out.size() + 2 + queue.front().size() <= max_bytes) {
        const std::vector<std::uint8_t>& f = queue.front();
        out.push_back(static_cast<std::uint8_t>(f.size() >> 8));
        out.push_back(static_cast<std::uint8_t>(f.size() & 0xFF));
        out.insert(out.end(), f.begin(), f.end());
        queue.pop_front();
    }
    if (out.empty() && !queue.empty()) queue.pop_front();  // larger than any frame can carry: dropped
    if (out.size() + 2 <= max_bytes) {
        out.push_back(0);
        out.push_back(0);
    }
    return out;
}

std::vector<std::vector<std::uint8_t> > unpack_frames(const Profile& p, const RxFrame& f, LinkReport* report) {
    std::vector<std::vector<std::uint8_t> > out;
    if (report) {
        report->from = 0;
        report->heard.clear();
    }
    Layout L;
    if (!make_layout(p, f.mode, f.payload.size(), L)) return out;
    // bytes up to the first bad codeword are good
    std::size_t good = f.payload.size();
    for (std::size_t c = 0; c < f.cw_ok.size(); ++c)
        if (!f.cw_ok[c]) {
            good = std::min(good, c * static_cast<std::size_t>(L.cw_bytes));
            break;
        }
    std::size_t at = 0;
    if (good >= 5 && f.payload[0] == 0xFF && f.payload[1] == 0xFE) {
        const std::size_t n = f.payload[4];
        if (5 + 3 * n > good) return out;
        if (report) {
            report->from = static_cast<std::uint16_t>((f.payload[2] << 8) | f.payload[3]);
            for (std::size_t i = 0; i < n; ++i) {
                const std::uint8_t* e = &f.payload[5 + 3 * i];
                report->heard.push_back(std::make_pair(static_cast<std::uint16_t>((e[0] << 8) | e[1]), e[2] / 4.0 - 20));
            }
        }
        at = 5 + 3 * n;
    }
    while (at + 2 <= good) {
        const std::size_t n = (static_cast<std::size_t>(f.payload[at]) << 8) | f.payload[at + 1];
        if (n == 0 || at + 2 + n > good) break;
        out.push_back(std::vector<std::uint8_t>(f.payload.begin() + static_cast<long>(at + 2), f.payload.begin() + static_cast<long>(at + 2 + n)));
        at += 2 + n;
    }
    return out;
}

}  // namespace hs
}  // namespace unlimited
