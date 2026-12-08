// ============================================================================
//  Unlimited HS - the high-speed multi-tone modem.  SPDX-License-Identifier: MIT
// ----------------------------------------------------------------------------
//  File:   hs/src/modem.hpp
//
//  What this is
//  ------------
//  FT8's idea - data carried by tones, found by a Costas-array tone pattern -
//  stretched from one tone to every tone of the channel at once:
//
//    * the audio passband is cut into C carriers, Delta-f apart (an OFDM grid);
//    * every frame starts with 7 Costas symbols: in each group of 7 carriers
//      one tone is on, hopping in FT8's Costas order {3,1,4,0,6,5,2}; the
//      receiver finds time and frequency (any mistuning within +-max_cfo_hz)
//      by matching that pattern, exactly as an FT8 decoder does;
//    * a reference symbol (every carrier a known tone) and a header (BPSK,
//      K=7 convolutional code, repeated) say the mode and the length; the
//      slow, robust modes use the reversed Costas array and a longer header,
//      so the header is never the weak point;
//    * the payload uses one of the modes below: at the bottom, multi-group
//      8-FSK (many FT8-like tone groups side by side, decoded without phase:
//      survives fast fading and drift); above it, every carrier carries a
//      QPSK ... 1024-QAM point, with scattered pilots for the channel;
//    * the payload is coded with a rate-compatible QC-LDPC code (1/4 ... 8/9)
//      and bit-interleaved across the whole frame (time and frequency).
//
//  Profiles are the channel types (SSB, NFM, WFM data port): the wider and
//  cleaner the channel, the more carriers and the more bits per tone.
// ============================================================================
#ifndef UNLIMITED_HS_MODEM_HPP
#define UNLIMITED_HS_MODEM_HPP

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "dsp.hpp"

namespace unlimited {
namespace hs {

// ---------------------------------------------------------------- modes ----
enum class Kind { mfsk, qam };

struct ModeInfo {
    const char* name;  // e.g. "16QAM-3/4"
    Kind kind;
    int bits;          // bits per cell: log2(M) of the MFSK group or of the QAM constellation
    int num, den;      // LDPC code rate
    int rep;           // whole-codeword repetition (1 = none)
};
int mode_count();
const ModeInfo& mode_info(int mode);
int find_mode(const std::string& name);  // -1 when unknown

// ------------------------------------------------------------- profiles ----
struct Profile {
    const char* name;
    const char* description;
    int id;              // 0..3, sent in the header
    int fs;              // audio sample rate
    int n;               // FFT size (power of two)
    int cp;              // cyclic prefix, samples
    int first_bin;       // FFT bin of carrier 0
    int carriers;        // C
    int header_symbols;  // H: header symbols of a fast frame
    int header_symbols_robust;  // of a robust frame (modes <= kLastRobustMode), marked by the second Costas array
    int min_mode, max_mode;
    double max_cfo_hz;   // acquisition range (+-)
    double tx_rms;       // output RMS (full scale = 1)
    double clip;         // peak / RMS limit of the transmitter (crest factor)
    std::vector<double> threshold_db;  // per mode: SNR (2500 Hz) for <= 10 % frame loss, AWGN (measured)

    int symbol_len() const { return n + cp; }
    double spacing_hz() const { return static_cast<double>(fs) / n; }
    double symbol_seconds() const { return static_cast<double>(symbol_len()) / fs; }
    double low_hz() const { return (first_bin - 0.5) * spacing_hz(); }
    double high_hz() const { return (first_bin + carriers - 0.5) * spacing_hz(); }
    double bandwidth_hz() const { return carriers * spacing_hz(); }
    bool allows(int mode) const { return mode >= min_mode && mode <= max_mode; }
};
const std::vector<Profile>& profiles();
const Profile* find_profile(const std::string& name);

const int kCostasSymbols = 7;
const int kCostas[kCostasSymbols] = {3, 1, 4, 0, 6, 5, 2};        // FT8's 7x7 Costas array: fast frames
const int kCostasRobust[kCostasSymbols] = {2, 5, 6, 0, 4, 1, 3};  // the same array reversed: robust frames
const int kLastRobustMode = 3;  // modes 0..3 (the MFSK floor and QPSK-1/4) send the long header
const int kHeaderBits = 48;                                  // 32 data + CRC-16
const double kSnrRefHz = 2500.0;                             // SNR reference bandwidth

// ---------------------------------------------------------- frame layout ----
struct Layout {
    int mode;
    std::size_t bytes;      // payload
    int z;                  // LDPC lifting size (64 or 256)
    int cw_bytes;           // payload bytes per codeword (K/8 - 2 for the CRC-16)
    int n_cw;               // codewords
    int nb;                 // coded bits sent per codeword
    long stream_bits;       // n_cw * nb * rep
    long slots;             // bit slots in the data cells (>= stream_bits)
    int data_symbols;
    int total_symbols;      // 7 (robust: 14) Costas + 1 reference + H header + data
    long samples;
    double seconds;
    double net_bps() const { return seconds > 0 ? 8.0 * static_cast<double>(bytes) / seconds : 0; }
};
bool make_layout(const Profile& p, int mode, std::size_t bytes, Layout& out);
inline bool robust_mode(int mode) { return mode <= kLastRobustMode; }
inline int header_symbols_for(const Profile& p, int mode) { return robust_mode(mode) ? p.header_symbols_robust : p.header_symbols; }
// Robust frames send their Costas array twice (14 symbols): found 3 dB further down in the noise.
inline int costas_symbols_for(int mode) { return robust_mode(mode) ? 2 * kCostasSymbols : kCostasSymbols; }
// The largest payload (whole codewords, at least one) whose frame lasts at most `seconds`.
std::size_t bytes_for_seconds(const Profile& p, int mode, double seconds);
// The payload rate of a mode ignoring frame overhead, bit/s.
double mode_peak_bps(const Profile& p, int mode);
// The fastest mode whose AWGN threshold + margin is at most snr_db (2500 Hz); min_mode when none.
int recommend_mode(const Profile& p, double snr_db, double margin_db = 3.0);

// ------------------------------------------------------------ transmitter ----
class Modulator {
public:
    explicit Modulator(const Profile& p);
    // One frame of audio (no leading or trailing silence).  false when the
    // mode is not allowed by the profile or the payload is empty or too long.
    bool modulate(int mode, const std::vector<std::uint8_t>& payload, std::uint8_t seq, std::vector<float>& audio) const;

private:
    const Profile& p_;
    Fft ifft_;
};

// --------------------------------------------------------------- receiver ----
struct RxOptions {
    int max_iterations = 60;   // LDPC
    bool sum_product = true;  // sum-product at rates <= 1/2 (min-sum above); false: min-sum only (faster, ~1.5 dB worse at 1/4)
    double sync_threshold = 1.45;
    bool noise_blanker = true;
    bool verbose = false;
    // When set, QAM frames append their equalized data cells (unit-power constellation units) here: for figures
    // and diagnostics, not used by the decoder.
    std::vector<Cx>* constellation = 0;
};

struct RxFrame {
    int mode = -1;
    int seq = 0;
    std::size_t start = 0;   // sample where the frame begins
    std::size_t length = 0;  // samples
    std::vector<std::uint8_t> payload;   // every byte, good or not
    std::vector<std::uint8_t> cw_ok;     // per codeword: 1 = CRC and LDPC good
    int n_cw = 0, n_cw_ok = 0;
    bool ok = false;         // every codeword good
    double cfo_hz = 0;       // frequency offset found
    double skew_ppm = 0;     // sample-clock offset found
    double snr_db = -99;     // SNR in 2500 Hz (decision-directed)
    double sync_metric = 0;
};

class Demodulator {
public:
    explicit Demodulator(const Profile& p, const RxOptions& o = RxOptions());
    // Every frame in the audio, in time order.  A frame whose header decodes is
    // reported even when its payload does not (ok = false, cw_ok says which).
    std::vector<RxFrame> demodulate(const std::vector<float>& audio) const;

private:
    struct Candidate {
        long sample;
        double cfo;
        double metric;
        int robust;  // which Costas array matched
    };
    std::vector<Candidate> acquire(const std::vector<double>& x) const;
    bool decode_at(const std::vector<Cx>& x, const Candidate& c, RxFrame& f) const;

    const Profile& p_;
    RxOptions o_;
};

}  // namespace hs
}  // namespace unlimited

#endif
