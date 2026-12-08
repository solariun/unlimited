// ============================================================================
//  Unlimited HS - the high-speed multi-tone modem.  SPDX-License-Identifier: MIT
// ----------------------------------------------------------------------------
//  File:   hs/src/modem.cpp
//
//  The transmitter and the receiver (modem.hpp).  Frame, symbol by symbol:
//
//    s = 0..6     Costas symbols: tone kCostas[s] of every group of 7 carriers
//    s = 7        reference (q = 0): every carrier a known BPSK tone
//    s = 8..7+H   header (q = 1..H): BPSK cells, scattered pilots
//    s = 8+H..    payload (q = H+1..): QAM cells with scattered pilots, or
//                 MFSK groups (no pilots: the receiver needs no phase)
//
//  Scattered pilots (q >= 1): carrier c is a pilot when c is the first or last
//  carrier or c mod 12 == 3 (q mod 4); pilots are BPSK at 4/3 amplitude.
// ============================================================================
#include "modem.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>

#include "conv.hpp"
#include "ldpc.hpp"

namespace unlimited {
namespace hs {

namespace {

inline std::uint64_t mix64(std::uint64_t z) {
    z += 0x9E3779B97F4A7C15ull;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

const double kPilotAmp = 4.0 / 3.0;

inline bool is_pilot(const Profile& p, int q, int c) {
    if (q == 0) return true;
    return c == 0 || c == p.carriers - 1 || c % 12 == 3 * (q % 4);
}
inline Cx pilot_value(int q, int c) {
    const double a = q == 0 ? 1.0 : kPilotAmp;
    return (mix64(0x50494C4Full + static_cast<std::uint64_t>(q) * 4099u + static_cast<std::uint64_t>(c)) & 1) ? Cx(-a, 0)
                                                                                                                : Cx(a, 0);
}
inline Cx unit_phase(std::uint64_t key) {
    const unsigned k = static_cast<unsigned>(mix64(key) & 3);
    static const Cx ph[4] = {Cx(1, 0), Cx(0, 1), Cx(-1, 0), Cx(0, -1)};
    return ph[k];
}
inline int scramble_bit(int cw, int i) {
    return static_cast<int>(mix64(0x5343524Dull ^ (static_cast<std::uint64_t>(cw) << 20) ^ static_cast<std::uint64_t>(i)) & 1);
}

const int kHeaderCoded = 2 * (kHeaderBits + 6);  // 108
inline int header_perm(int j) { return (j % kHeaderCoded) * 41 % kHeaderCoded; }

// Bit-slot permutation of the whole frame: slot of stream bit t = perm[t].
std::vector<long> frame_permutation(long slots, int mode) {
    std::vector<long> v(static_cast<std::size_t>(slots));
    for (long i = 0; i < slots; ++i) v[static_cast<std::size_t>(i)] = i;
    Rng r(0x494C5631ull ^ (static_cast<std::uint64_t>(slots) << 8) ^ static_cast<std::uint64_t>(mode));
    for (long i = slots - 1; i > 0; --i) {
        const long j = static_cast<long>(r.uniform() * static_cast<double>(i + 1));
        std::swap(v[static_cast<std::size_t>(i)], v[static_cast<std::size_t>(std::min(j, i))]);
    }
    return v;
}

// Square QAM, Gray per axis: the first half of the bits pick I, the second Q.
inline int gray_to_index(int g) {
    int b = g;
    for (int s = 1; s < 16; s <<= 1) b ^= b >> s;
    return b;
}
inline double qam_scale(int bits) {
    const int L = 1 << (bits / 2);
    return 1.0 / std::sqrt(2.0 * (L * L - 1) / 3.0);
}
Cx qam_map(const std::uint8_t* b, int bits) {
    const int m = bits / 2, L = 1 << m;
    int gi = 0, gq = 0;
    for (int i = 0; i < m; ++i) gi = (gi << 1) | b[i];
    for (int i = 0; i < m; ++i) gq = (gq << 1) | b[m + i];
    const double s = qam_scale(bits);
    return Cx((2 * gray_to_index(gi) - (L - 1)) * s, (2 * gray_to_index(gq) - (L - 1)) * s);
}
// max-log LLRs (positive = 0) for one axis value y (in constellation units) with weight w = |H|^2 / sigma^2.
void axis_llr(double y, int m, double w, double* out) {
    const int L = 1 << m;
    const double s = qam_scale(2 * m);
    double best0[8], best1[8];
    for (int i = 0; i < m; ++i) best0[i] = best1[i] = 1e300;
    for (int g = 0; g < L; ++g) {
        const double lv = (2 * gray_to_index(g) - (L - 1)) * s;
        const double d = (y - lv) * (y - lv);
        for (int i = 0; i < m; ++i) {
            const int bit = (g >> (m - 1 - i)) & 1;
            if (bit)
                best1[i] = std::min(best1[i], d);
            else
                best0[i] = std::min(best0[i], d);
        }
    }
    for (int i = 0; i < m; ++i) out[i] = w * (best1[i] - best0[i]);
}

void bytes_to_bits(const std::uint8_t* b, std::size_t n, std::uint8_t* out) {
    for (std::size_t i = 0; i < n; ++i)
        for (int k = 0; k < 8; ++k) out[i * 8 + static_cast<std::size_t>(k)] = static_cast<std::uint8_t>((b[i] >> (7 - k)) & 1);
}

std::vector<std::uint8_t> header_bits(const Profile& p, int mode, std::size_t bytes, int seq) {
    std::uint8_t h[6];
    h[0] = static_cast<std::uint8_t>((p.id << 6) | (mode & 0x3F));
    h[1] = static_cast<std::uint8_t>(bytes >> 8);
    h[2] = static_cast<std::uint8_t>(bytes & 0xFF);
    h[3] = static_cast<std::uint8_t>(seq);
    const std::uint16_t c = crc16(h, 4);
    h[4] = static_cast<std::uint8_t>(c >> 8);
    h[5] = static_cast<std::uint8_t>(c & 0xFF);
    std::vector<std::uint8_t> bits(kHeaderBits);
    bytes_to_bits(h, 6, &bits[0]);
    return bits;
}

// The coded stream of a frame (before interleaving): rep x n_cw x nb bits.
void payload_stream(const Layout& L, const std::vector<std::uint8_t>& payload, std::vector<std::uint8_t>& stream) {
    const ModeInfo& mi = mode_info(L.mode);
    LdpcCode code(L.z);
    const int K = code.infoBits();
    std::vector<std::vector<std::uint8_t> > cws(static_cast<std::size_t>(L.n_cw));
    std::vector<std::uint8_t> block(static_cast<std::size_t>(K / 8)), info(static_cast<std::size_t>(K)), tx;
    for (int i = 0; i < L.n_cw; ++i) {
        std::fill(block.begin(), block.end(), 0);
        const std::size_t off = static_cast<std::size_t>(i) * static_cast<std::size_t>(L.cw_bytes);
        const std::size_t n = std::min(static_cast<std::size_t>(L.cw_bytes), payload.size() - off);
        std::copy(payload.begin() + static_cast<long>(off), payload.begin() + static_cast<long>(off + n), block.begin());
        const std::uint16_t c = crc16(&block[0], static_cast<std::size_t>(L.cw_bytes));
        block[static_cast<std::size_t>(L.cw_bytes)] = static_cast<std::uint8_t>(c >> 8);
        block[static_cast<std::size_t>(L.cw_bytes) + 1] = static_cast<std::uint8_t>(c & 0xFF);
        bytes_to_bits(&block[0], block.size(), &info[0]);
        for (int b = 0; b < K; ++b) info[static_cast<std::size_t>(b)] ^= static_cast<std::uint8_t>(scramble_bit(i, b));
        code.encode(&info[0], tx);
        cws[static_cast<std::size_t>(i)].assign(tx.begin(), tx.begin() + L.nb);
    }
    stream.clear();
    stream.reserve(static_cast<std::size_t>(L.slots));
    for (int r = 0; r < mi.rep; ++r)
        for (int i = 0; i < L.n_cw; ++i) stream.insert(stream.end(), cws[static_cast<std::size_t>(i)].begin(), cws[static_cast<std::size_t>(i)].end());
    Rng pad(0x50414431ull + static_cast<std::uint64_t>(L.slots));
    while (static_cast<long>(stream.size()) < L.slots) stream.push_back(static_cast<std::uint8_t>(pad.next() & 1));
}

double median(std::vector<double> v) {
    if (v.empty()) return 0;
    std::nth_element(v.begin(), v.begin() + static_cast<long>(v.size() / 2), v.end());
    return v[v.size() / 2];
}

}  // namespace

// =============================================================== transmitter ==

Modulator::Modulator(const Profile& p) : p_(p), ifft_(static_cast<std::size_t>(p.n)) {}

bool Modulator::modulate(int mode, const std::vector<std::uint8_t>& payload, std::uint8_t seq, std::vector<float>& audio) const {
    Layout L;
    if (!make_layout(p_, mode, payload.size(), L)) return false;
    const ModeInfo& mi = mode_info(mode);
    const int C = p_.carriers, N = p_.n, CP = p_.cp, Ns = p_.symbol_len();

    std::vector<std::vector<Cx> > X(static_cast<std::size_t>(L.total_symbols), std::vector<Cx>(static_cast<std::size_t>(C)));
    // Costas
    const int g7 = C / 7;
    const double ca = std::sqrt(static_cast<double>(C) / g7);
    const int* costas = robust_mode(mode) ? kCostasRobust : kCostas;
    const int P0 = costas_symbols_for(mode);  // frame symbol of the reference
    for (int j = 0; j < P0; ++j)
        for (int g = 0; g < g7; ++g)
            X[static_cast<std::size_t>(j)][static_cast<std::size_t>(g * 7 + costas[j % kCostasSymbols])] =
                ca * unit_phase(0xC057A5ull + static_cast<std::uint64_t>(j * 977 + g));
    // reference and pilots
    const int H = header_symbols_for(p_, mode);
    for (int q = 0; q < 1 + H + L.data_symbols; ++q) {
        if (q > H && mi.kind == Kind::mfsk) break;
        for (int c = 0; c < C; ++c)
            if (is_pilot(p_, q, c)) X[static_cast<std::size_t>(P0 + q)][static_cast<std::size_t>(c)] = pilot_value(q, c);
    }
    // header
    const std::vector<std::uint8_t> hc = conv_encode(header_bits(p_, mode, payload.size(), seq));
    int j = 0;
    for (int q = 1; q <= H; ++q)
        for (int c = 0; c < C; ++c) {
            if (is_pilot(p_, q, c)) continue;
            X[static_cast<std::size_t>(P0 + q)][static_cast<std::size_t>(c)] = hc[static_cast<std::size_t>(header_perm(j++))] ? Cx(-1, 0) : Cx(1, 0);
        }
    // payload
    std::vector<std::uint8_t> stream;
    payload_stream(L, payload, stream);
    const std::vector<long> perm = frame_permutation(L.slots, mode);
    std::vector<std::uint8_t> slots(static_cast<std::size_t>(L.slots));
    for (long t = 0; t < L.slots; ++t) slots[static_cast<std::size_t>(perm[static_cast<std::size_t>(t)])] = stream[static_cast<std::size_t>(t)];
    long at = 0;
    for (int d = 0; d < L.data_symbols; ++d) {
        const int q = 1 + H + d;
        std::vector<Cx>& row = X[static_cast<std::size_t>(P0 + q)];
        if (mi.kind == Kind::mfsk) {
            const int M = 1 << mi.bits, G = C / M;
            const double a = std::sqrt(static_cast<double>(C) / G);
            for (int g = 0; g < G; ++g) {
                int m = 0;
                for (int b = 0; b < mi.bits; ++b) m = (m << 1) | slots[static_cast<std::size_t>(at++)];
                row[static_cast<std::size_t>(g + G * m)] = a * unit_phase(0x4D46534Bull + static_cast<std::uint64_t>(q) * 131u + static_cast<std::uint64_t>(g));
            }
        } else {
            for (int c = 0; c < C; ++c) {
                if (is_pilot(p_, q, c)) continue;
                row[static_cast<std::size_t>(c)] = qam_map(&slots[static_cast<std::size_t>(at)], mi.bits);
                at += mi.bits;
            }
        }
    }
    // OFDM
    std::vector<double> x(static_cast<std::size_t>(L.samples), 0.0);
    std::vector<Cx> buf(static_cast<std::size_t>(N));
    for (int s = 0; s < L.total_symbols; ++s) {
        std::fill(buf.begin(), buf.end(), Cx(0, 0));
        for (int c = 0; c < C; ++c) buf[static_cast<std::size_t>(p_.first_bin + c)] = X[static_cast<std::size_t>(s)][static_cast<std::size_t>(c)];
        ifft_.transform(buf, true);
        const std::size_t base = static_cast<std::size_t>(s) * static_cast<std::size_t>(Ns);
        for (int n = 0; n < Ns; ++n) x[base + static_cast<std::size_t>(n)] = buf[static_cast<std::size_t>((n - CP + N) % N)].real();
    }
    double e = 0;
    for (std::size_t i = 0; i < x.size(); ++i) e += x[i] * x[i];
    const double g = p_.tx_rms / std::sqrt(e / static_cast<double>(x.size()));
    const double lim = p_.clip * p_.tx_rms;
    audio.resize(x.size());
    for (std::size_t i = 0; i < x.size(); ++i) audio[i] = static_cast<float>(std::max(-lim, std::min(lim, x[i] * g)));
    return true;
}

// ================================================================== receiver ==

Demodulator::Demodulator(const Profile& p, const RxOptions& o) : p_(p), o_(o) {}

std::vector<Demodulator::Candidate> Demodulator::acquire(const std::vector<double>& x) const {
    std::vector<Candidate> out;
    const int N = p_.n, Ns = p_.symbol_len(), h = Ns / 4, C = p_.carriers;
    const int F = static_cast<int>(std::ceil(p_.max_cfo_hz / (p_.spacing_hz() / 2)));
    if (static_cast<long>(x.size()) < N) return out;
    const long T = (static_cast<long>(x.size()) - N) / h + 1;
    const int lo = 2 * p_.first_bin - F, hi = 2 * (p_.first_bin + C - 1) + F, W = hi - lo + 1;
    if (lo < 1) return out;
    Fft fft(static_cast<std::size_t>(2 * N));
    std::vector<float> P(static_cast<std::size_t>(T * W));
    std::vector<Cx> buf(static_cast<std::size_t>(2 * N));
    for (long t = 0; t < T; ++t) {
        std::fill(buf.begin(), buf.end(), Cx(0, 0));
        for (int n = 0; n < N; ++n) buf[static_cast<std::size_t>(n)] = Cx(x[static_cast<std::size_t>(t * h + n)], 0);
        fft.transform(buf, false);
        for (int b = 0; b < W; ++b) P[static_cast<std::size_t>(t * W + b)] = static_cast<float>(std::norm(buf[static_cast<std::size_t>(lo + b)]));
    }
    const int g7 = C / 7;
    const long span = 4 * (2 * kCostasSymbols - 1);  // room for a robust frame's doubled array
    std::vector<double> best(static_cast<std::size_t>(std::max<long>(T, 1)), 0.0);
    std::vector<int> bestf(best.size(), 0), bestv(best.size(), 0);
    for (long t = 0; t + span < T; ++t) {
        for (int f = -F; f <= F; ++f) {
            double m[2] = {0, 0};
            for (int j = 0; j < 2 * kCostasSymbols; ++j) {
                const float* row = &P[static_cast<std::size_t>((t + 4 * j) * W)];
                for (int g = 0; g < g7; ++g) {
                    const int b0 = 2 * (p_.first_bin + 7 * g) + f - lo;
                    double tot = 0;
                    for (int k = 0; k < 7; ++k) tot += row[b0 + 2 * k];
                    if (tot > 0) {
                        if (j < kCostasSymbols) m[0] += 7.0 * row[b0 + 2 * kCostas[j]] / tot;
                        m[1] += 7.0 * row[b0 + 2 * kCostasRobust[j % kCostasSymbols]] / tot;
                    }
                }
            }
            for (int v = 0; v < 2; ++v) {
                // the robust array's sum of 14 symbols is scaled to the same noise spread as the fast one's 7
                const double mv = v == 0 ? m[0] / (kCostasSymbols * g7) : 1.0 + (m[1] / (2 * kCostasSymbols * g7) - 1.0) * std::sqrt(2.0);
                if (mv > best[static_cast<std::size_t>(t)]) {
                    best[static_cast<std::size_t>(t)] = mv;
                    bestf[static_cast<std::size_t>(t)] = f;
                    bestv[static_cast<std::size_t>(t)] = v;
                }
            }
        }
    }
    for (long t = 0; t + span < T; ++t) {
        const double m = best[static_cast<std::size_t>(t)];
        if (m < o_.sync_threshold) continue;
        bool peak = true;
        for (long u = std::max<long>(0, t - 4); u <= std::min<long>(T - 1, t + 4) && peak; ++u)
            if (u != t && (best[static_cast<std::size_t>(u)] > m || (best[static_cast<std::size_t>(u)] == m && u < t))) peak = false;
        if (!peak) continue;
        Candidate c;
        c.sample = t * h;
        c.cfo = bestf[static_cast<std::size_t>(t)] * p_.spacing_hz() / 2;
        c.metric = m;
        c.robust = bestv[static_cast<std::size_t>(t)];
        out.push_back(c);
    }
    std::sort(out.begin(), out.end(), [](const Candidate& a, const Candidate& b) { return a.metric > b.metric; });
    if (out.size() > 400) out.resize(400);
    return out;
}

namespace {

struct Region {
    long base;
    std::vector<Cx> z;
    Cx at(long i) const {
        const long k = i - base;
        return (k >= 0 && k < static_cast<long>(z.size())) ? z[static_cast<std::size_t>(k)] : Cx(0, 0);
    }
};

void mix_region(const std::vector<Cx>& x, long from, long len, double f, double fs, Region& r) {
    r.base = from;
    r.z.assign(static_cast<std::size_t>(std::max<long>(len, 0)), Cx(0, 0));
    const double w = -2 * kPi * f / fs;
    for (long i = 0; i < len; ++i) {
        const long n = from + i;
        if (n < 0 || n >= static_cast<long>(x.size())) continue;
        r.z[static_cast<std::size_t>(i)] = x[static_cast<std::size_t>(n)] * std::polar(1.0, w * static_cast<double>(n));
    }
}

// CP correlation of symbols 0..count-1 of a frame starting at tau with clock factor (1 + eps): the coherent sum
// (its angle is the frequency offset) and the sum of magnitudes (fading-robust timing and clock metric).
Cx cp_corr(const Region& r, double tau, double eps, int count, int Ns, int N, int CP, double* noncoherent = 0) {
    Cx g(0, 0);
    double nc = 0;
    for (int s = 0; s < count; ++s) {
        const long st = static_cast<long>(std::floor(tau + s * Ns * (1 + eps) + 0.5));
        Cx gs(0, 0);
        for (int n = 0; n < CP; ++n) gs += r.at(st + n) * std::conj(r.at(st + n + N));
        g += gs;
        nc += std::abs(gs);
    }
    if (noncoherent) *noncoherent = nc;
    return g;
}

// The centre of the plateau of the timing metric: the mean of the offsets whose metric rises at least 85 % of
// the way from the floor (the noise's share of the metric, high at low SNR) to the peak.
double plateau_centre(const std::vector<double>& m, double first) {
    double best = -1e300, floor = 1e300;
    for (std::size_t i = 0; i < m.size(); ++i) {
        best = std::max(best, m[i]);
        floor = std::min(floor, m[i]);
    }
    const double thr = floor + 0.85 * (best - floor);
    double s = 0, w = 0;
    for (std::size_t i = 0; i < m.size(); ++i)
        if (m[i] >= thr) {
            s += static_cast<double>(i);
            w += 1;
        }
    return first + (w > 0 ? s / w : 0.0);
}


// The channel on every cell of rows q = 0..Q-1 (q = 0 the reference symbol) from the pilots alone: a 2-D triangular
// kernel (time +-Wt symbols, frequency +-Wf carriers) over the pilot estimates, with the mean delay's phase slope
// taken out first.  The window is chosen per frame by leave-one-out cross-validation on the pilots (each pilot
// predicted from the others): long windows when noise dominates, short ones when the channel moves (fading).
// Returns the noise variance of a unit data cell (an upper estimate: the best leave-one-out error).
double smooth_channel(const Profile& p, const std::vector<std::vector<Cx> >& Y, std::vector<std::vector<Cx> >& Hq, int* win_t = 0,
                      int* win_f = 0) {
    const int Q = static_cast<int>(Y.size()), C = p.carriers;
    Cx acc(0, 0);
    for (int c = 0; c + 1 < C; ++c)
        acc += Y[0][static_cast<std::size_t>(c + 1)] / pilot_value(0, c + 1) * std::conj(Y[0][static_cast<std::size_t>(c)] / pilot_value(0, c));
    const double sl = std::arg(acc);
    struct Pil {
        int q, c;
        Cx h;
        double w;
    };
    std::vector<Pil> pil;
    std::vector<std::vector<int> > rows(static_cast<std::size_t>(Q));
    for (int q = 0; q < Q; ++q)
        for (int c = 0; c < C; ++c)
            if (is_pilot(p, q, c)) {
                const Cx pv = pilot_value(q, c);
                Pil e;
                e.q = q;
                e.c = c;
                e.h = Y[static_cast<std::size_t>(q)][static_cast<std::size_t>(c)] / pv * std::polar(1.0, -sl * c);
                e.w = std::norm(pv);
                rows[static_cast<std::size_t>(q)].push_back(static_cast<int>(pil.size()));
                pil.push_back(e);
            }
    struct Est {
        static bool at(const std::vector<Pil>& pl, const std::vector<std::vector<int> >& rw, int Q2, int q, int c, int Wt, int Wf, int ex,
                       Cx& out) {
            Cx num(0, 0);
            double den = 0;
            for (int r = std::max(0, q - Wt); r <= std::min(Q2 - 1, q + Wt); ++r) {
                const double kt = 1.0 - std::fabs(static_cast<double>(r - q)) / (Wt + 1);
                const std::vector<int>& row = rw[static_cast<std::size_t>(r)];
                for (std::size_t i = 0; i < row.size(); ++i) {
                    if (row[i] == ex) continue;
                    const Pil& e = pl[static_cast<std::size_t>(row[i])];
                    const int dc = std::abs(e.c - c);
                    if (dc > Wf) continue;
                    const double k = kt * (1.0 - static_cast<double>(dc) / (Wf + 1)) * e.w;
                    num += k * e.h;
                    den += k;
                }
            }
            if (den <= 0) return false;
            out = num / den;
            return true;
        }
    };
    static const int kWt[] = {0, 1, 2, 3, 4, 6, 8, 12, 16, 24};
    static const int kWf[] = {1, 2, 3, 5, 8, 12, 18, 30};
    double bestErr = 1e300;
    int bt = 2, bf = 1;
    for (std::size_t a = 0; a < sizeof(kWt) / sizeof(kWt[0]); ++a)
        for (std::size_t b = 0; b < sizeof(kWf) / sizeof(kWf[0]); ++b) {
            const int Wt = kWt[a], Wf = kWf[b];
            if (Wt == 0 && Q > 1) continue;
            double err = 0;
            long n = 0, miss = 0;
            for (std::size_t i = 0; i < pil.size(); ++i) {
                Cx e;
                if (!Est::at(pil, rows, Q, pil[i].q, pil[i].c, Wt, Wf, static_cast<int>(i), e)) {
                    ++miss;
                    continue;
                }
                err += std::norm(pil[i].h - e) * pil[i].w;
                ++n;
            }
            if (n == 0 || miss * 10 > static_cast<long>(pil.size())) continue;
            err /= n;
            if (err < bestErr) {
                bestErr = err;
                bt = Wt;
                bf = Wf;
            }
        }
    if (std::getenv("HS_DEBUG")) std::fprintf(stderr, "smooth: Q=%d window t+-%d f+-%d loo=%.4g\n", Q, bt, bf, bestErr);
    if (win_t) *win_t = bt;
    if (win_f) *win_f = bf;
    Hq.assign(static_cast<std::size_t>(Q), std::vector<Cx>(static_cast<std::size_t>(C), Cx(0, 0)));
    for (int q = 0; q < Q; ++q)
        for (int c = 0; c < C; ++c) {
            Cx e(0, 0);
            int Wt = bt, Wf = bf;
            while (!Est::at(pil, rows, Q, q, c, Wt, Wf, -1, e) && Wf < 4 * C) {
                Wt = Wt * 2 + 1;
                Wf = Wf * 2 + 1;
            }
            Hq[static_cast<std::size_t>(q)][static_cast<std::size_t>(c)] = e * std::polar(1.0, sl * c);
        }
    return bestErr < 1e299 ? std::max(bestErr, 1e-12) : 1.0;
}


// Cubic Lagrange interpolation through the (up to) 4 known points nearest x (2 each side when possible).
Cx lagrange4(const std::vector<int>& xs, const std::vector<Cx>& ys, double x) {
    const int n = static_cast<int>(xs.size());
    if (n == 1) return ys[0];
    int i = static_cast<int>(std::upper_bound(xs.begin(), xs.end(), static_cast<int>(std::floor(x))) - xs.begin()) - 1;  // xs[i] <= x
    int a = std::max(0, std::min(n - std::min(n, 4), i - 1));
    const int b = std::min(n, a + 4);
    Cx s(0, 0);
    for (int k = a; k < b; ++k) {
        double l = 1;
        for (int j = a; j < b; ++j)
            if (j != k) l *= (x - xs[static_cast<std::size_t>(j)]) / static_cast<double>(xs[static_cast<std::size_t>(k)] - xs[static_cast<std::size_t>(j)]);
        s += l * ys[static_cast<std::size_t>(k)];
    }
    return s;
}

// The classic estimate for a channel that moves: on every carrier that carries pilots, cubic interpolation across
// time between its own pilots; then, on every symbol, cubic interpolation across those carriers (mean-delay slope
// removed first).  It follows the channel exactly at the pilots, so it wins when fading, not noise, dominates.
void interpolate_channel(const Profile& p, const std::vector<std::vector<Cx> >& Y, std::vector<std::vector<Cx> >& Hq) {
    const int Q = static_cast<int>(Y.size()), C = p.carriers;
    Cx acc(0, 0);
    for (int c = 0; c + 1 < C; ++c)
        acc += Y[0][static_cast<std::size_t>(c + 1)] / pilot_value(0, c + 1) * std::conj(Y[0][static_cast<std::size_t>(c)] / pilot_value(0, c));
    const double sl = std::arg(acc);
    Hq.assign(static_cast<std::size_t>(Q), std::vector<Cx>(static_cast<std::size_t>(C), Cx(0, 0)));
    std::vector<int> kc;
    for (int c = 0; c < C; ++c) {
        if (!(c % 3 == 0 || c == C - 1)) continue;
        std::vector<int> qs;
        std::vector<Cx> hs;
        for (int q = 0; q < Q; ++q)
            if (is_pilot(p, q, c)) {
                qs.push_back(q);
                hs.push_back(Y[static_cast<std::size_t>(q)][static_cast<std::size_t>(c)] / pilot_value(q, c) * std::polar(1.0, -sl * c));
            }
        if (qs.empty()) continue;
        kc.push_back(c);
        for (int q = 0; q < Q; ++q) {
            // beyond the last pilot: hold (a cubic would run away)
            const double x = std::min(static_cast<double>(q), static_cast<double>(qs.back()));
            Hq[static_cast<std::size_t>(q)][static_cast<std::size_t>(c)] = lagrange4(qs, hs, x);
        }
    }
    std::vector<Cx> ys(kc.size());
    for (int q = 0; q < Q; ++q) {
        for (std::size_t i = 0; i < kc.size(); ++i) ys[i] = Hq[static_cast<std::size_t>(q)][static_cast<std::size_t>(kc[i])];
        for (int c = 0; c < C; ++c) Hq[static_cast<std::size_t>(q)][static_cast<std::size_t>(c)] = lagrange4(kc, ys, c) * std::polar(1.0, sl * c);
    }
}

}  // namespace

bool Demodulator::decode_at(const std::vector<Cx>& x, const Candidate& cand, RxFrame& f) const {
    const int N = p_.n, CP = p_.cp, Ns = p_.symbol_len(), C = p_.carriers, h = Ns / 4;
    const int H = cand.robust ? p_.header_symbols_robust : p_.header_symbols;
    const int P0 = cand.robust ? 2 * kCostasSymbols : kCostasSymbols;  // frame symbol of the reference
    const double fs = p_.fs;
    // ---- fine time and frequency over the preamble, reference and header (CP correlation)
    double cfo = cand.cfo;
    const int pre = P0 + 1 + H;
    Region r;
    const long from = cand.sample - CP - 2 * h, len = static_cast<long>(pre + 1) * Ns + 4 * h + 2 * CP;
    mix_region(x, from, len, cfo, fs, r);
    double tau = static_cast<double>(cand.sample);
    Cx bestg(0, 0);
    {
        const long t0 = cand.sample - CP - h, t1 = cand.sample + h;
        std::vector<double> met(static_cast<std::size_t>(t1 - t0 + 1));
        std::vector<Cx> gg(met.size());
        for (long t = t0; t <= t1; ++t) gg[static_cast<std::size_t>(t - t0)] = cp_corr(r, static_cast<double>(t), 0, pre, Ns, N, CP, &met[static_cast<std::size_t>(t - t0)]);
        tau = std::floor(plateau_centre(met, static_cast<double>(t0)) + 0.5);
        bestg = gg[static_cast<std::size_t>(static_cast<long>(tau) - t0)];
    }
    cfo += -std::arg(bestg) / (2 * kPi * N / fs);
    mix_region(x, from, len, cfo, fs, r);

    Fft fft(static_cast<std::size_t>(N));
    std::vector<Cx> buf(static_cast<std::size_t>(N));
    // FFT of frame symbol s (absolute index); window CP/2 into the guard; phase referred to the useful part.
    struct Sym {
        static void get(const Region& rr, const Fft& ff, std::vector<Cx>& b, double t0, double eps, int s, const Profile& p,
                        std::vector<Cx>& Y) {
            const double useful = t0 + s * p.symbol_len() * (1 + eps) + p.cp;
            const double ws = useful - p.cp / 2.0;
            const long w = static_cast<long>(std::floor(ws + 0.5));
            for (int n = 0; n < p.n; ++n) b[static_cast<std::size_t>(n)] = rr.at(w + n);
            ff.transform(b, false);
            const double sh = static_cast<double>(w) - useful;
            Y.resize(static_cast<std::size_t>(p.carriers));
            for (int c = 0; c < p.carriers; ++c) {
                const int k = p.first_bin + c;
                Y[static_cast<std::size_t>(c)] = b[static_cast<std::size_t>(k)] * std::polar(1.0, -2 * kPi * k * sh / p.n);
            }
        }
    };
    // ---- header
    std::vector<std::vector<Cx> > Yh(static_cast<std::size_t>(H + 1));
    for (int q = 0; q <= H; ++q) Sym::get(r, fft, buf, tau, 0, P0 + q, p_, Yh[static_cast<std::size_t>(q)]);
    // residual frequency over the reference and header: per carrier, the pilots summed coherently across time after a
    // trial rotation; the rotation that gathers the most energy over all carriers wins (no channel estimate needed)
    double om = 0;
    {
        std::vector<std::vector<std::pair<int, Cx> > > byc(static_cast<std::size_t>(C));
        for (int q = 0; q <= H; ++q)
            for (int c = 0; c < C; ++c)
                if (is_pilot(p_, q, c))
                    byc[static_cast<std::size_t>(c)].push_back(std::make_pair(q, Yh[static_cast<std::size_t>(q)][static_cast<std::size_t>(c)] / pilot_value(q, c) * std::norm(pilot_value(q, c))));
        double bo = -1;
        for (double w = -0.6; w <= 0.6 + 1e-9; w += 0.004) {
            double e = 0;
            for (int c = 0; c < C; ++c) {
                const std::vector<std::pair<int, Cx> >& v = byc[static_cast<std::size_t>(c)];
                if (v.size() < 2) continue;
                Cx sum(0, 0);
                for (std::size_t i = 0; i < v.size(); ++i) sum += v[i].second * std::polar(1.0, -w * v[i].first);
                e += std::norm(sum);
            }
            if (e > bo) {
                bo = e;
                om = w;
            }
        }
    }
    for (int q = 0; q <= H; ++q) {
        const Cx rot = std::polar(1.0, -om * q);
        for (int c = 0; c < C; ++c) Yh[static_cast<std::size_t>(q)][static_cast<std::size_t>(c)] *= rot;
    }
    std::vector<std::vector<Cx> > Hh;
    smooth_channel(p_, Yh, Hh);
    std::vector<double> hl(kHeaderCoded, 0.0);
    {
        int j = 0;
        for (int q = 1; q <= H; ++q)
            for (int c = 0; c < C; ++c) {
                if (is_pilot(p_, q, c)) continue;
                hl[static_cast<std::size_t>(header_perm(j++))] +=
                    (Yh[static_cast<std::size_t>(q)][static_cast<std::size_t>(c)] * std::conj(Hh[static_cast<std::size_t>(q)][static_cast<std::size_t>(c)])).real();
            }
    }
    const std::vector<std::uint8_t> hb = conv_decode(hl, kHeaderBits);
    std::uint8_t hv[6] = {0, 0, 0, 0, 0, 0};
    for (int i = 0; i < kHeaderBits; ++i) hv[i / 8] = static_cast<std::uint8_t>(hv[i / 8] | (hb[static_cast<std::size_t>(i)] << (7 - i % 8)));
    if (crc16(hv, 4) != ((hv[4] << 8) | hv[5])) return false;
    if ((hv[0] >> 6) != p_.id) return false;
    const int mode = hv[0] & 0x3F;
    const std::size_t bytes = (static_cast<std::size_t>(hv[1]) << 8) | hv[2];
    Layout L;
    if (!make_layout(p_, mode, bytes, L)) return false;
    if (robust_mode(mode) != (cand.robust != 0)) return false;
    const ModeInfo& mi = mode_info(mode);
    f = RxFrame();
    f.mode = mode;
    f.seq = hv[3];
    f.sync_metric = cand.metric;
    f.n_cw = L.n_cw;
    f.length = static_cast<std::size_t>(L.samples);

    // ---- whole frame: clock skew and frequency by CP correlation over every symbol
    const long flen = L.samples + 4 * Ns;
    const long ffrom = static_cast<long>(tau) - 2 * Ns;
    mix_region(x, ffrom, flen, cfo, fs, r);
    double eps = 0;
    {
        const double total = static_cast<double>(L.samples);
        double step = 0.25 / total;
        step = std::max(step, 2e-6);
        const double range = 200e-6;
        double bm = -1, be = 0;
        // the noise of the metric: spread of the per-symbol CP correlations at the clock as found so far
        double m0 = 0, sd = 0;
        {
            std::vector<double> per;
            for (int s2 = 0; s2 < L.total_symbols; ++s2) {
                double nc1 = 0;
                const long st = static_cast<long>(std::floor(tau + s2 * Ns + 0.5));
                Cx gs(0, 0);
                for (int n = 0; n < CP; ++n) gs += r.at(st + n) * std::conj(r.at(st + n + N));
                nc1 = std::abs(gs);
                per.push_back(nc1);
                m0 += nc1;
            }
            const double mean = m0 / per.size();
            for (std::size_t i = 0; i < per.size(); ++i) sd += (per[i] - mean) * (per[i] - mean);
            sd = std::sqrt(sd / per.size()) * std::sqrt(static_cast<double>(per.size()));
        }
        for (double e = -range; e <= range + 1e-12; e += step)
            for (int dt = -6; dt <= 6; dt += 2) {
                double nc = 0;
                cp_corr(r, tau + dt, e, L.total_symbols, Ns, N, CP, &nc);
                if (nc > bm) {
                    bm = nc;
                    be = e;
                }
            }
        // a clock error counts only when it clearly improves the metric (else noise picks it: keep 0)
        {
            double best0 = 0;
            for (int dt = -6; dt <= 6; dt += 2) {
                double nc = 0;
                cp_corr(r, tau + dt, 0, L.total_symbols, Ns, N, CP, &nc);
                best0 = std::max(best0, nc);
            }
            if (bm - best0 < 1.0 * sd || std::getenv("HS_NO_SKEW")) be = 0;
        }
        // with the clock found, the timing at the centre of the plateau and the offset from the coherent sum
        std::vector<double> met(static_cast<std::size_t>(2 * CP + 1));
        std::vector<Cx> gg(met.size());
        for (int dt = -CP; dt <= CP; ++dt)
            gg[static_cast<std::size_t>(dt + CP)] = cp_corr(r, tau + dt, be, L.total_symbols, Ns, N, CP, &met[static_cast<std::size_t>(dt + CP)]);
        const double bt = std::floor(plateau_centre(met, tau - CP) + 0.5);
        const Cx bg = gg[static_cast<std::size_t>(static_cast<long>(bt - (tau - CP)))];
        tau = bt;
        eps = be;
        cfo += -std::arg(bg) / (2 * kPi * N / fs);
        mix_region(x, ffrom, flen, cfo, fs, r);
    }
    f.start = static_cast<std::size_t>(std::max(0.0, tau));
    f.cfo_hz = cfo;
    f.skew_ppm = eps * 1e6;

    // ---- every symbol from the reference on (q = 0 .. H + D)
    const int Q = 1 + H + L.data_symbols;
    std::vector<std::vector<Cx> > Y(static_cast<std::size_t>(Q));
    for (int q = 0; q < Q; ++q) Sym::get(r, fft, buf, tau, eps, P0 + q, p_, Y[static_cast<std::size_t>(q)]);
    // noise blanking already done; per-symbol weights from pilot residuals (QAM) below
    std::vector<double> slot_llr(static_cast<std::size_t>(L.slots), 0.0);
    std::vector<std::vector<Cx> > Hq, Hq_alt;  // channel per q (QAM): the estimate used first, and the other one
    std::vector<double> alt_llr;
    double sigma2 = 1;
    if (mi.kind == Kind::qam) {
        // residual clock error from the pilots: a timing drift turns the phase change of a carrier between two
        // pilots 4 symbols apart into a slope across carriers; carriers 12 apart share the pilot pattern
        {
            Cx B(0, 0);
            double Bm = 0;
            for (int q = 4; q < Q; ++q)
                for (int c = 0; c + 12 < C; ++c) {
                    if (!is_pilot(p_, q, c) || !is_pilot(p_, q - 4, c) || c % 12 != 3 * (q % 4)) continue;
                    const Cx d0 = Y[static_cast<std::size_t>(q)][static_cast<std::size_t>(c)] / pilot_value(q, c) *
                                  std::conj(Y[static_cast<std::size_t>(q - 4)][static_cast<std::size_t>(c)] / pilot_value(q - 4, c));
                    const Cx d1 = Y[static_cast<std::size_t>(q)][static_cast<std::size_t>(c + 12)] / pilot_value(q, c + 12) *
                                  std::conj(Y[static_cast<std::size_t>(q - 4)][static_cast<std::size_t>(c + 12)] / pilot_value(q - 4, c + 12));
                    B += d1 * std::conj(d0);
                    Bm += std::abs(d1 * d0);
                }
            if (std::abs(B) > 0 && std::abs(B) > 0.6 * Bm) {  // only when the pairs agree (not in fast fading)
                const double drift4 = std::arg(B) * N / (2 * kPi * 12);  // samples per 4 symbols (window late)
                const double er = std::getenv("HS_NO_PSKEW") ? 0.0 : drift4 / (4.0 * Ns);
                if (std::getenv("HS_DEBUG")) std::fprintf(stderr, "pilot clock: %.1f ppm (coherence %.2f), cp clock %.1f ppm, cfo %.3f\n", -drift4 / (4.0 * Ns) * 1e6, std::abs(B) / Bm, eps * 1e6, cfo);
                if (std::fabs(er) < 400e-6) {
                    for (int q = 0; q < Q; ++q) {
                        const double dl = q * Ns * er;
                        for (int c = 0; c < C; ++c)
                            Y[static_cast<std::size_t>(q)][static_cast<std::size_t>(c)] *= std::polar(1.0, -2 * kPi * (p_.first_bin + c) * dl / N);
                    }
                    f.skew_ppm -= er * 1e6;
                }
            }
        }
        // residual phase drift from pilot pairs 4 symbols apart
        std::vector<Cx> D(static_cast<std::size_t>(Q), Cx(0, 0));
        for (int q = 4; q < Q; ++q)
            for (int c = 0; c < C; ++c)
                if (is_pilot(p_, q, c) && is_pilot(p_, q - 4, c))
                    D[static_cast<std::size_t>(q)] += (Y[static_cast<std::size_t>(q)][static_cast<std::size_t>(c)] / pilot_value(q, c)) *
                                                      std::conj(Y[static_cast<std::size_t>(q - 4)][static_cast<std::size_t>(c)] / pilot_value(q - 4, c));
        std::vector<double> theta(static_cast<std::size_t>(Q), 0.0);
        if (Q > 4 && !std::getenv("HS_NO_THETA")) {
            for (int q = 1; q < Q; ++q) {
                Cx s(0, 0);
                const int c0 = std::max(4, q - 6), c1 = std::min(Q - 1, q + 6);
                for (int k = c0; k <= c1; ++k) s += D[static_cast<std::size_t>(k)];
                if (c0 > c1) s = D[static_cast<std::size_t>(std::min(Q - 1, 4))];
                theta[static_cast<std::size_t>(q)] = theta[static_cast<std::size_t>(q - 1)] + std::arg(s) / 4;
            }
            for (int q = 0; q < Q; ++q) {
                const Cx rot = std::polar(1.0, -theta[static_cast<std::size_t>(q)]);
                for (int c = 0; c < C; ++c) Y[static_cast<std::size_t>(q)][static_cast<std::size_t>(c)] *= rot;
            }
        }
        int wt = 0, wf = 0;
        sigma2 = smooth_channel(p_, Y, Hq, &wt, &wf);
        if ((wt <= 4 && wf <= 3) || std::getenv("HS_INTERP")) {  // the channel moves faster than noise matters: interpolation first
            Hq_alt.swap(Hq);
            interpolate_channel(p_, Y, Hq);
        }
        // per-symbol noise (impulses): pilot residuals against the smoothed channel
        std::vector<double> res_q(static_cast<std::size_t>(Q), -1.0);
        for (int q = 1; q < Q; ++q) {
            double s2 = 0;
            int n = 0;
            for (int c = 0; c < C; ++c) {
                if (!is_pilot(p_, q, c)) continue;
                s2 += std::norm(Y[static_cast<std::size_t>(q)][static_cast<std::size_t>(c)] - Hq[static_cast<std::size_t>(q)][static_cast<std::size_t>(c)] * pilot_value(q, c));
                ++n;
            }
            if (n) res_q[static_cast<std::size_t>(q)] = s2 / n;
        }
        // LLRs (max-log, per axis), from a channel estimate
        struct Llr {
            static void qam(const Profile& p, const Layout& Lq, const ModeInfo& mq, int Hs, const std::vector<std::vector<Cx> >& Yq,
                            const std::vector<std::vector<Cx> >& Hc, double s2, const std::vector<double>& rq, std::vector<double>& out) {
                long at = 0;
                const int m = mq.bits / 2;
                double tmp[8];
                for (int d = 0; d < Lq.data_symbols; ++d) {
                    const int q = 1 + Hs + d;
                    double w = 1.0;
                    if (rq[static_cast<std::size_t>(q)] > 4 * s2) w = s2 / rq[static_cast<std::size_t>(q)];  // impulses
                    for (int c = 0; c < p.carriers; ++c) {
                        if (is_pilot(p, q, c)) continue;
                        const Cx hc = Hc[static_cast<std::size_t>(q)][static_cast<std::size_t>(c)];
                        const double g2 = std::norm(hc);
                        const Cx z = g2 > 1e-30 ? Yq[static_cast<std::size_t>(q)][static_cast<std::size_t>(c)] / hc : Cx(0, 0);
                        const double wt = w * g2 / s2;
                        axis_llr(z.real(), m, wt, tmp);
                        for (int i = 0; i < m; ++i) out[static_cast<std::size_t>(at + i)] = tmp[i];
                        axis_llr(z.imag(), m, wt, tmp);
                        for (int i = 0; i < m; ++i) out[static_cast<std::size_t>(at + m + i)] = tmp[i];
                        at += mq.bits;
                    }
                }
            }
        };
        Llr::qam(p_, L, mi, H, Y, Hq, sigma2, res_q, slot_llr);
        if (o_.constellation)
            for (int d = 0; d < L.data_symbols; ++d) {
                const int q = 1 + H + d;
                for (int c = 0; c < C; ++c) {
                    const Cx hc = Hq[static_cast<std::size_t>(q)][static_cast<std::size_t>(c)];
                    if (!is_pilot(p_, q, c) && std::norm(hc) > 1e-30) o_.constellation->push_back(Y[static_cast<std::size_t>(q)][static_cast<std::size_t>(c)] / hc);
                }
            }
        if (std::getenv("HS_DUMP")) {  // per-symbol hard-decision error (EVM) of the first estimate, for debugging
            const int mm = mi.bits / 2, Lv = 1 << mm;
            const double sc = qam_scale(mi.bits);
            for (int d = 0; d < L.data_symbols; ++d) {
                const int q = 1 + H + d;
                double e = 0, g = 0;
                for (int c = 0; c < C; ++c) {
                    if (is_pilot(p_, q, c)) continue;
                    const Cx hc = Hq[static_cast<std::size_t>(q)][static_cast<std::size_t>(c)];
                    const Cx z = Y[static_cast<std::size_t>(q)][static_cast<std::size_t>(c)] / hc;
                    double xr = std::floor((z.real() / sc + Lv - 1) / 2 + 0.5), xi = std::floor((z.imag() / sc + Lv - 1) / 2 + 0.5);
                    xr = std::max(0.0, std::min(Lv - 1.0, xr));
                    xi = std::max(0.0, std::min(Lv - 1.0, xi));
                    const Cx xs((2 * xr - (Lv - 1)) * sc, (2 * xi - (Lv - 1)) * sc);
                    e += std::norm(Y[static_cast<std::size_t>(q)][static_cast<std::size_t>(c)] - hc * xs);
                    g += std::norm(hc);
                }
                std::fprintf(stderr, "%5.1f%s", 10 * std::log10(g / std::max(e, 1e-30)), d % 20 == 19 ? "\n" : " ");
            }
            std::fprintf(stderr, "\n");
        }
        // the other estimator, for codewords that fail with the first (estimator diversity)
        if (Hq_alt.empty()) interpolate_channel(p_, Y, Hq_alt);
        alt_llr.assign(slot_llr.size(), 0.0);
        Llr::qam(p_, L, mi, H, Y, Hq_alt, sigma2, res_q, alt_llr);
    } else {
        // noncoherent multi-group MFSK.  The tone energies e_m give the symbol metric e_m a2 / (s2 (s2 + a2)), the
        // optimum for a Rayleigh-faded tone of mean energy a2 in noise s2 (robust in fading, near-optimum in AWGN);
        // bit LLRs by log-sum-exp.  s2: the mean energy of the tones that are not the strongest of their group;
        // a2: the strongest tones' mean energy minus s2.
        const int M = 1 << mi.bits, G = C / M;
        const int first = 1 + H;
        std::vector<double> se(static_cast<std::size_t>(L.data_symbols));
        double emax = 0, eoth = 0;
        long nmax = 0, noth = 0;
        for (int d = 0; d < L.data_symbols; ++d) {
            const std::vector<Cx>& row = Y[static_cast<std::size_t>(first + d)];
            double s2 = 0;
            for (int g = 0; g < G; ++g) {
                int km = 0;
                double bm = -1;
                for (int k = 0; k < M; ++k) {
                    const double e = std::norm(row[static_cast<std::size_t>(g + G * k)]);
                    s2 += e;
                    if (e > bm) {
                        bm = e;
                        km = k;
                    }
                }
                emax += bm;
                ++nmax;
                for (int k = 0; k < M; ++k)
                    if (k != km) {
                        eoth += std::norm(row[static_cast<std::size_t>(g + G * k)]);
                        ++noth;
                    }
            }
            se[static_cast<std::size_t>(d)] = s2;
        }
        const double s2n = noth ? std::max(eoth / noth, 1e-30) : 1.0;
        const double a2 = std::max(emax / std::max<long>(nmax, 1) - s2n, 0.05 * s2n);
        const double kq = a2 / (s2n * (s2n + a2));
        const double med = median(se);
        long at = 0;
        std::vector<double> e(static_cast<std::size_t>(M));
        for (int d = 0; d < L.data_symbols; ++d) {
            const std::vector<Cx>& row = Y[static_cast<std::size_t>(first + d)];
            double w = kq;
            if (med > 0 && se[static_cast<std::size_t>(d)] > 3 * med) w *= med / se[static_cast<std::size_t>(d)];  // impulses
            for (int g = 0; g < G; ++g) {
                double top = -1e300;
                for (int k = 0; k < M; ++k) {
                    e[static_cast<std::size_t>(k)] = std::norm(row[static_cast<std::size_t>(g + G * k)]) * w;
                    top = std::max(top, e[static_cast<std::size_t>(k)]);
                }
                for (int b = 0; b < mi.bits; ++b) {
                    double s0 = 0, s1 = 0;
                    for (int k = 0; k < M; ++k) {
                        const double v = std::exp(e[static_cast<std::size_t>(k)] - top);
                        if ((k >> (mi.bits - 1 - b)) & 1)
                            s1 += v;
                        else
                            s0 += v;
                    }
                    slot_llr[static_cast<std::size_t>(at++)] = std::log(std::max(s0, 1e-300)) - std::log(std::max(s1, 1e-300));
                }
            }
        }
    }
    // ---- deinterleave, combine repeats, decode
    const std::vector<long> perm = frame_permutation(L.slots, mode);
    LdpcCode code(L.z);
    const int K = code.infoBits();
    f.payload.assign(bytes, 0);
    f.cw_ok.assign(static_cast<std::size_t>(L.n_cw), 0);
    std::vector<float> llr(static_cast<std::size_t>(L.nb));
    std::vector<std::uint8_t> info;
    std::vector<std::uint8_t> block(static_cast<std::size_t>(K / 8));
    for (int i = 0; i < L.n_cw; ++i) {
        for (int j = 0; j < L.nb; ++j) {
            double s = 0;
            for (int rr = 0; rr < mi.rep; ++rr) {
                const long t = (static_cast<long>(rr) * L.n_cw + i) * L.nb + j;
                s += slot_llr[static_cast<std::size_t>(perm[static_cast<std::size_t>(t)])];
            }
            llr[static_cast<std::size_t>(j)] = static_cast<float>(std::max(-1e6, std::min(1e6, s)));
        }
        // decoder diversity: sum-product first at rates <= 1/2 (where it gains ~1.5 dB), normalised min-sum first above
        // (insensitive to the LLRs' scale); a codeword that fails is retried with the other decoder, then with the
        // other channel estimate (QAM) under both decoders
        const bool sp_first = o_.sum_product && 2 * mi.num <= mi.den;
        bool ok = false;
        std::vector<float> llr2(static_cast<std::size_t>(L.nb));
        for (int attempt = 0; attempt < 4 && !ok; ++attempt) {
            const bool use_alt = attempt >= 2;
            if (use_alt && alt_llr.empty()) break;
            const bool sp = (attempt % 2 == 0) ? sp_first : !sp_first;
            if (!o_.sum_product && sp) continue;
            code.setAlgorithm(sp ? LdpcCode::Algorithm::SumProduct : LdpcCode::Algorithm::MinSum);
            const float* in = &llr[0];
            if (use_alt) {
                for (int j = 0; j < L.nb; ++j) {
                    double s2 = 0;
                    for (int rr = 0; rr < mi.rep; ++rr)
                        s2 += alt_llr[static_cast<std::size_t>(perm[static_cast<std::size_t>((static_cast<long>(rr) * L.n_cw + i) * L.nb + j)])];
                    llr2[static_cast<std::size_t>(j)] = static_cast<float>(std::max(-1e6, std::min(1e6, s2)));
                }
                in = &llr2[0];
            }
            std::vector<std::uint8_t> trial;
            if (code.decode(in, static_cast<std::size_t>(L.nb), trial, o_.max_iterations)) {
                ok = true;
                info.swap(trial);
            } else if (attempt == 0) {
                info.swap(trial);  // keep the first attempt's bits for a frame that fails
            }
        }
        std::fill(block.begin(), block.end(), 0);
        for (int b = 0; b < K; ++b)
            block[static_cast<std::size_t>(b / 8)] = static_cast<std::uint8_t>(
                block[static_cast<std::size_t>(b / 8)] | ((info[static_cast<std::size_t>(b)] ^ scramble_bit(i, b)) << (7 - b % 8)));
        const std::uint16_t c = crc16(&block[0], static_cast<std::size_t>(L.cw_bytes));
        const bool good = ok && c == ((block[static_cast<std::size_t>(L.cw_bytes)] << 8) | block[static_cast<std::size_t>(L.cw_bytes) + 1]);
        f.cw_ok[static_cast<std::size_t>(i)] = good ? 1 : 0;
        if (good) ++f.n_cw_ok;
        const std::size_t off = static_cast<std::size_t>(i) * static_cast<std::size_t>(L.cw_bytes);
        for (int b = 0; b < L.cw_bytes && off + static_cast<std::size_t>(b) < bytes; ++b) f.payload[off + static_cast<std::size_t>(b)] = block[static_cast<std::size_t>(b)];
    }
    f.ok = f.n_cw_ok == f.n_cw;

    // ---- SNR (decision-directed when the frame decoded; else from pilots / tone contrast)
    double snr_cell = 0;
    if (f.ok) {
        std::vector<std::uint8_t> stream;
        payload_stream(L, f.payload, stream);
        std::vector<std::uint8_t> sl(static_cast<std::size_t>(L.slots));
        for (long t = 0; t < L.slots; ++t) sl[static_cast<std::size_t>(perm[static_cast<std::size_t>(t)])] = stream[static_cast<std::size_t>(t)];
        long at = 0;
        double S = 0, Nn = 0;
        if (mi.kind == Kind::qam) {
            for (int d = 0; d < L.data_symbols; ++d) {
                const int q = 1 + H + d;
                for (int c = 0; c < C; ++c) {
                    if (is_pilot(p_, q, c)) continue;
                    const Cx xs = qam_map(&sl[static_cast<std::size_t>(at)], mi.bits);
                    at += mi.bits;
                    const Cx hx = Hq[static_cast<std::size_t>(q)][static_cast<std::size_t>(c)] * xs;
                    S += std::norm(Hq[static_cast<std::size_t>(q)][static_cast<std::size_t>(c)]);
                    Nn += std::norm(Y[static_cast<std::size_t>(q)][static_cast<std::size_t>(c)] - hx);
                }
            }
            snr_cell = Nn > 0 ? S / Nn : 1e9;
        } else {
            const int M = 1 << mi.bits, G = C / M;
            double ea = 0, ei = 0;
            long na = 0, ni = 0;
            for (int d = 0; d < L.data_symbols; ++d) {
                const std::vector<Cx>& row = Y[static_cast<std::size_t>(1 + H + d)];
                for (int g = 0; g < G; ++g) {
                    int m = 0;
                    for (int b = 0; b < mi.bits; ++b) m = (m << 1) | sl[static_cast<std::size_t>(at++)];
                    for (int k = 0; k < M; ++k) {
                        if (k == m) {
                            ea += std::norm(row[static_cast<std::size_t>(g + G * k)]);
                            ++na;
                        } else {
                            ei += std::norm(row[static_cast<std::size_t>(g + G * k)]);
                            ++ni;
                        }
                    }
                }
            }
            ea /= std::max<long>(na, 1);
            ei /= std::max<long>(ni, 1);
            snr_cell = ei > 0 ? std::max(1e-6, (ea - ei) / ei) * G / C : 1e9;
        }
    } else if (mi.kind == Kind::qam) {
        double S = 0;
        long n = 0;
        for (int q = 1 + H; q < Q; ++q)
            for (int c = 0; c < C; ++c, ++n) S += std::norm(Hq[static_cast<std::size_t>(q)][static_cast<std::size_t>(c)]);
        snr_cell = n && sigma2 > 0 ? S / n / sigma2 : 0;
    }
    f.snr_db = snr_cell > 0 ? 10 * std::log10(snr_cell * C * p_.spacing_hz() / kSnrRefHz) : -99;
    return true;
}

std::vector<RxFrame> Demodulator::demodulate(const std::vector<float>& audio) const {
    std::vector<double> x(audio.begin(), audio.end());
    const int Ns = p_.symbol_len();
    if (o_.noise_blanker && x.size() > static_cast<std::size_t>(Ns)) {
        const std::size_t nb = x.size() / static_cast<std::size_t>(Ns);
        std::vector<double> rms(nb);
        for (std::size_t b = 0; b < nb; ++b) {
            double s = 0;
            for (int i = 0; i < Ns; ++i) s += x[b * static_cast<std::size_t>(Ns) + static_cast<std::size_t>(i)] * x[b * static_cast<std::size_t>(Ns) + static_cast<std::size_t>(i)];
            rms[b] = std::sqrt(s / Ns);
        }
        std::vector<char> blank(x.size(), 0);
        for (std::size_t b = 0; b < nb; ++b) {
            std::vector<double> nbh;
            for (long k = static_cast<long>(b) - 8; k <= static_cast<long>(b) + 8; ++k)
                if (k >= 0 && k < static_cast<long>(nb)) nbh.push_back(rms[static_cast<std::size_t>(k)]);
            // the 75th percentile, not the median: at a frame's edges half the neighbours are silence, and a median
            // there would fall on the half-empty edge block and blank the signal's own peaks
            std::sort(nbh.begin(), nbh.end());
            const double ref = nbh[(nbh.size() * 3) / 4];
            if (ref <= 0) continue;
            const double thr = 4.5 * ref;
            const std::size_t end = (b + 1 == nb) ? x.size() : (b + 1) * static_cast<std::size_t>(Ns);
            for (std::size_t i = b * static_cast<std::size_t>(Ns); i < end; ++i)
                if (std::fabs(x[i]) > thr)
                    for (std::size_t k = (i >= 2 ? i - 2 : 0); k <= std::min(x.size() - 1, i + 2); ++k) blank[k] = 1;
        }
        for (std::size_t i = 0; i < x.size(); ++i)
            if (blank[i]) x[i] = 0;
    }
    const std::vector<Candidate> cands = acquire(x);
    // The analytic signal of the modem's band: a complex band-pass (Blackman-windowed sinc shifted to the band's
    // centre) removes the negative-frequency image, without which the CP correlation cannot see the offset's sign.
    std::vector<Cx> xa(x.size());
    {
        const double fs = p_.fs, centre = 0.5 * (p_.low_hz() + p_.high_hz());
        const double half = 0.5 * p_.bandwidth_hz() + 2 * p_.spacing_hz() + p_.max_cfo_hz;
        const int taps = (static_cast<int>(127 * fs / 8000) | 1);
        const std::vector<double> lp = design_bandpass(fs, 0, half, taps);
        const int m = taps / 2;
        std::vector<Cx> hc(static_cast<std::size_t>(taps));
        for (int k = 0; k < taps; ++k) hc[static_cast<std::size_t>(k)] = lp[static_cast<std::size_t>(k)] * std::polar(1.0, 2 * kPi * centre / fs * (k - m));
        const long n = static_cast<long>(x.size());
        for (long i = 0; i < n; ++i) {
            Cx s(0, 0);
            for (int k = 0; k < taps; ++k) {
                const long j = i + m - k;
                if (j >= 0 && j < n) s += hc[static_cast<std::size_t>(k)] * x[static_cast<std::size_t>(j)];
            }
            xa[static_cast<std::size_t>(i)] = s;
        }
    }
    std::vector<RxFrame> frames;
    for (std::size_t i = 0; i < cands.size(); ++i) {
        const long s = cands[i].sample;
        bool inside = false;
        for (std::size_t k = 0; k < frames.size() && !inside; ++k) {
            const long a = static_cast<long>(frames[k].start) - Ns, b = static_cast<long>(frames[k].start + frames[k].length);
            if (s >= a && s < b) inside = true;
        }
        // inside another frame only a strong Costas match is tried: a second station starting over a weaker one
        // (capture).  Data symbols look like noise to the Costas metric (about 1), a real array scores far higher.
        if (inside && cands[i].metric < 2.0) continue;
        RxFrame f;
        const bool got = decode_at(xa, cands[i], f);
        if (std::getenv("HS_DEBUG"))
            std::fprintf(stderr, "cand %ld (%.3f s) cfo %.1f metric %.2f robust %d -> %s\n", s, static_cast<double>(s) / p_.fs, cands[i].cfo,
                         cands[i].metric, cands[i].robust, got ? "frame" : "no header");
        if (got) frames.push_back(f);
    }
    std::sort(frames.begin(), frames.end(), [](const RxFrame& a, const RxFrame& b) { return a.start < b.start; });
    return frames;
}

}  // namespace hs
}  // namespace unlimited
