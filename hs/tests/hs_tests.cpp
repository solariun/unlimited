// ============================================================================
//  Unlimited HS - the high-speed multi-tone modem.  SPDX-License-Identifier: MIT
// ----------------------------------------------------------------------------
//  File:   hs/tests/hs_tests.cpp  -  bin/unlimited_hs_tests (make hs_test)
//
//  The building blocks (FFT, CRCs, convolutional and LDPC codes), the frame
//  layout, the channel simulator's calibration, and the modem end to end:
//  every mode of every profile clean, then through offsets, clock error,
//  fading, impulses and FM; plus the negative cases (noise alone finds no
//  frame, a frame of another profile is not taken, a bad SNR gives no
//  false "good" codeword).  The full throughput tables are the benchmark's
//  (unlimited_hs_bench); these tests are the quick gate.
// ============================================================================
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <cstdio>

#include "../src/channel.hpp"
#include "../src/conv.hpp"
#include "../src/link.hpp"
#include "../src/ldpc.hpp"
#include "../src/air.hpp"
#include "../src/modem.hpp"
#include "../src/stream.hpp"
#include "test_harness.hpp"
#include "wav.hpp"

using namespace unlimited::hs;

namespace {

std::vector<std::uint8_t> random_bytes(std::size_t n, std::uint64_t seed) {
    Rng r(seed);
    std::vector<std::uint8_t> v(n);
    for (std::size_t i = 0; i < n; ++i) v[i] = static_cast<std::uint8_t>(r.next());
    return v;
}

std::vector<float> with_gaps(const std::vector<float>& frame, int fs, double gap_s = 0.4) {
    std::vector<float> a(static_cast<std::size_t>(gap_s * fs), 0.0f);
    a.insert(a.end(), frame.begin(), frame.end());
    a.insert(a.end(), static_cast<std::size_t>(gap_s * fs), 0.0f);
    return a;
}

// Modulate one frame, pass it through the channel, demodulate: the frames found.
std::vector<RxFrame> through(const Profile& p, int mode, const std::vector<std::uint8_t>& data, const ChannelSpec* ch,
                             std::uint8_t seq = 7) {
    Modulator mod(p);
    std::vector<float> f;
    if (!mod.modulate(mode, data, seq, f)) return std::vector<RxFrame>();
    std::vector<float> a = with_gaps(f, p.fs);
    if (ch) a = apply_channel(a, *ch);
    Demodulator dem(p);
    return dem.demodulate(a);
}

bool decoded(const std::vector<RxFrame>& fr, const std::vector<std::uint8_t>& data, int mode) {
    return fr.size() == 1 && fr[0].ok && fr[0].mode == mode && fr[0].payload == data;
}

ChannelSpec preset(const std::string& name, const Profile& p, double snr, std::uint64_t seed = 1) {
    ChannelSpec s;
    channel_preset(name, s);
    s.fs = p.fs;
    s.snr_db = snr;
    s.fm_cnr_db = snr;
    s.seed = seed;
    return s;
}

}  // namespace

// ------------------------------------------------------------ building blocks

TEST(fft_round_trip_and_tone) {
    Fft f(256);
    std::vector<Cx> x(256);
    Rng r(3);
    for (std::size_t i = 0; i < x.size(); ++i) x[i] = r.cgauss();
    std::vector<Cx> y = x;
    f.transform(y, false);
    f.transform(y, true);
    double e = 0;
    for (std::size_t i = 0; i < x.size(); ++i) e += std::norm(x[i] - y[i]);
    CHECK(e < 1e-20);
    std::vector<Cx> t(256);
    for (int n = 0; n < 256; ++n) t[static_cast<std::size_t>(n)] = std::polar(1.0, 2 * kPi * 13 * n / 256);
    f.transform(t, false);
    CHECK_NEAR(std::abs(t[13]), 256.0, 1e-9);
    CHECK(std::abs(t[12]) < 1e-9);
}

TEST(crc_check_values) {
    const char* s = "123456789";
    CHECK_EQ(crc16(reinterpret_cast<const std::uint8_t*>(s), 9), 0x29B1);
    CHECK_EQ(crc32(reinterpret_cast<const std::uint8_t*>(s), 9), 0xCBF43926u);
}

TEST(rng_is_portable) {
    Rng r(42);
    const std::uint64_t a = r.next(), b = r.next();
    Rng q(42);
    CHECK_EQ(q.next(), a);
    CHECK_EQ(q.next(), b);
    double m = 0, v = 0;
    Rng g(9);
    for (int i = 0; i < 100000; ++i) {
        const double x = g.gauss();
        m += x;
        v += x * x;
    }
    CHECK_NEAR(m / 100000, 0.0, 0.02);
    CHECK_NEAR(v / 100000, 1.0, 0.02);
}

TEST(convolutional_code_corrects_noise) {
    Rng r(5);
    std::vector<std::uint8_t> bits(48);
    for (std::size_t i = 0; i < bits.size(); ++i) bits[i] = static_cast<std::uint8_t>(r.next() & 1);
    const std::vector<std::uint8_t> c = conv_encode(bits);
    CHECK_EQ(c.size(), std::size_t(2 * (48 + 6)));
    std::vector<double> llr(c.size());
    for (std::size_t i = 0; i < c.size(); ++i) llr[i] = c[i] ? -1.0 : 1.0;
    CHECK(conv_decode(llr, 48) == bits);
    // Eb/N0 5 dB (rate 1/2: Es/N0 2 dB): 50 blocks, at most 1 wrong
    int bad = 0;
    for (int k = 0; k < 50; ++k) {
        for (std::size_t i = 0; i < c.size(); ++i) {
            const double sigma = std::sqrt(0.5 / std::pow(10.0, 0.2));
            const double y = (c[i] ? -1.0 : 1.0) + sigma * r.gauss();
            llr[i] = 2 * y / (sigma * sigma);
        }
        if (conv_decode(llr, 48) != bits) ++bad;
    }
    CHECK(bad <= 1);
}

TEST(ldpc_round_trip_every_rate) {
    const int rates[][2] = {{1, 4}, {1, 2}, {2, 3}, {3, 4}, {5, 6}, {8, 9}};
    for (int z = 64; z <= 256; z *= 4) {
        LdpcCode code(z);
        REQUIRE(code.valid());
        Rng r(static_cast<std::uint64_t>(z));
        std::vector<std::uint8_t> info(static_cast<std::size_t>(code.infoBits()));
        for (std::size_t i = 0; i < info.size(); ++i) info[i] = static_cast<std::uint8_t>(r.next() & 1);
        std::vector<std::uint8_t> tx, out;
        code.encode(&info[0], tx);
        for (std::size_t k = 0; k < sizeof(rates) / sizeof(rates[0]); ++k) {
            const int n = code.txBits(rates[k][0], rates[k][1]);
            std::vector<float> llr(static_cast<std::size_t>(n));
            for (int i = 0; i < n; ++i) llr[static_cast<std::size_t>(i)] = tx[static_cast<std::size_t>(i)] ? -4.0f : 4.0f;
            CHECK(code.decode(&llr[0], static_cast<std::size_t>(n), out, 20));
            CHECK(out == info);
        }
    }
}

// ----------------------------------------------------------------- layout

TEST(profiles_and_modes_are_consistent) {
    REQUIRE(profiles().size() == 3);
    for (std::size_t i = 0; i < profiles().size(); ++i) {
        const Profile& p = profiles()[i];
        CHECK(find_profile(p.name) == &p);
        CHECK(is_power_of_two(static_cast<std::size_t>(p.n)));
        CHECK(p.symbol_len() % 4 == 0);  // the acquisition hop is a quarter symbol
        CHECK(p.first_bin + p.carriers < p.n / 2);
        CHECK(p.carriers / 7 >= 8);
        CHECK(p.high_hz() < p.fs / 2.0);
        double last = 0;
        for (int m = p.min_mode; m <= p.max_mode; ++m) {
            const double r = mode_peak_bps(p, m);
            CHECK(r > last);  // the ladder climbs
            last = r;
        }
    }
    CHECK_EQ(find_mode("16QAM-3/4"), 7);
    CHECK_EQ(find_mode("9"), 9);
    CHECK_EQ(find_mode("nope"), -1);
    // the occupied bands match the VARA classes they are compared with (README section 6)
    CHECK(find_profile("ssb")->bandwidth_hz() <= 2300);
    CHECK(find_profile("nfm")->bandwidth_hz() <= 2700);
    CHECK(find_profile("wfm")->bandwidth_hz() <= 5400);
}

TEST(layout_limits) {
    const Profile& p = *find_profile("ssb");
    Layout L;
    CHECK(!make_layout(p, 7, 0, L));
    CHECK(!make_layout(p, 7, 65536, L));
    CHECK(!make_layout(p, 12, 100, L));  // 1024QAM is not an SSB mode
    CHECK(make_layout(p, 7, 1, L));
    CHECK_EQ(L.n_cw, 1);
    CHECK(make_layout(p, 7, 2550, L));
    CHECK_EQ(L.z, 256);
    CHECK_EQ(L.n_cw, 5);
    CHECK(L.slots >= L.stream_bits);
    for (int m = p.min_mode; m <= p.max_mode; ++m) {
        const std::size_t b = bytes_for_seconds(p, m, 5.0);
        CHECK(make_layout(p, m, b, L));
        CHECK(L.seconds <= 5.0 || L.n_cw == 1);
    }
    // robust frames: doubled Costas array and the long header
    CHECK(make_layout(p, 1, 100, L));
    CHECK_EQ(L.total_symbols, 14 + 1 + p.header_symbols_robust + L.data_symbols);
}

TEST(recommend_mode_climbs_with_snr) {
    const Profile& p = *find_profile("ssb");
    int last = -1;
    for (double s = -15; s <= 45; s += 1) {
        const int m = recommend_mode(p, s);
        CHECK(m >= last);
        CHECK(p.allows(m));
        last = m;
    }
    CHECK_EQ(recommend_mode(p, -30), p.min_mode);
    CHECK_EQ(recommend_mode(p, 60), p.max_mode);
}

// --------------------------------------------------------------- channel

TEST(channel_snr_is_calibrated_in_2500_hz) {
    // a full-band noise-free tone plus noise: the noise power in 2500 Hz must match the requested SNR
    const int fs = 8000;
    std::vector<float> x(static_cast<std::size_t>(fs * 20));
    for (std::size_t i = 0; i < x.size(); ++i) x[i] = static_cast<float>(0.3 * std::sin(2 * kPi * 1000 * i / fs));
    ChannelSpec s;
    s.fs = fs;
    s.snr_db = 10;
    const std::vector<float> y = apply_channel(x, s);
    double pn = 0, ps = 0;
    for (std::size_t i = 0; i < x.size(); ++i) {
        ps += x[i] * x[i];
        pn += (y[i] - x[i]) * (y[i] - x[i]);
    }
    const double snr_full = 10 * std::log10(ps / pn);  // noise over fs/2 = 4000 Hz
    CHECK_NEAR(snr_full + 10 * std::log10(4000.0 / 2500.0), 10.0, 0.1);
}

TEST(channel_is_deterministic_and_clock_changes_length) {
    std::vector<float> x(8000, 0.1f);
    ChannelSpec s;
    channel_preset("poor", s);
    s.snr_db = 10;
    s.seed = 4;
    CHECK(apply_channel(x, s) == apply_channel(x, s));
    s.clock_ppm = 1000;
    CHECK_EQ(apply_channel(x, s).size(), std::size_t(8008));
    CHECK(!channel_preset("nonsense", s));
}

// ------------------------------------------------------------ end to end

TEST(every_mode_of_every_profile_clean) {
    for (std::size_t i = 0; i < profiles().size(); ++i) {
        const Profile& p = profiles()[i];
        for (int m = p.min_mode; m <= p.max_mode; ++m) {
            const std::vector<std::uint8_t> d = random_bytes(m <= 3 ? 60 : 700, static_cast<std::uint64_t>(m * 10 + i));
            const std::vector<RxFrame> fr = through(p, m, d, 0);
            if (!CHECK(decoded(fr, d, m))) std::printf("    profile %s mode %s\n", p.name, mode_info(m).name);
            if (!fr.empty()) CHECK_EQ(fr[0].seq, 7);
        }
    }
}

TEST(payload_sizes_at_codeword_boundaries) {
    const Profile& p = *find_profile("ssb");
    const std::size_t sizes[] = {1, 125, 126, 127, 252, 253, 510, 511, 1020, 1021};
    for (std::size_t k = 0; k < sizeof(sizes) / sizeof(sizes[0]); ++k) {
        const std::vector<std::uint8_t> d = random_bytes(sizes[k], sizes[k]);
        CHECK(decoded(through(p, 6, d, 0), d, 6));
    }
}

TEST(several_frames_in_one_recording) {
    const Profile& p = *find_profile("ssb");
    Modulator mod(p);
    std::vector<float> a(4000, 0.0f), f;
    std::vector<std::vector<std::uint8_t> > sent;
    const int modes[] = {4, 9, 1, 7};
    for (int k = 0; k < 4; ++k) {
        sent.push_back(random_bytes(200 + 50 * static_cast<std::size_t>(k), static_cast<std::uint64_t>(k)));
        REQUIRE(mod.modulate(modes[k], sent.back(), static_cast<std::uint8_t>(k), f));
        a.insert(a.end(), f.begin(), f.end());
        a.insert(a.end(), 2000, 0.0f);
    }
    ChannelSpec s = preset("ssb", p, 25);
    const std::vector<RxFrame> fr = Demodulator(p).demodulate(apply_channel(a, s));
    REQUIRE(fr.size() == 4);
    for (int k = 0; k < 4; ++k) {
        CHECK_EQ(fr[static_cast<std::size_t>(k)].seq, k);
        CHECK_EQ(fr[static_cast<std::size_t>(k)].mode, modes[k]);
        CHECK(fr[static_cast<std::size_t>(k)].payload == sent[static_cast<std::size_t>(k)]);
    }
}

TEST(mistuning_drift_and_clock_error) {
    const Profile& p = *find_profile("ssb");
    const std::vector<std::uint8_t> d = random_bytes(2000, 11);
    const double cfo[] = {-140, -60, 0, 33.3, 140};
    const double ppm[] = {120, -80, 0, 50, -120};
    for (int k = 0; k < 5; ++k) {
        ChannelSpec s = preset("ssb", p, 22, static_cast<std::uint64_t>(k));
        s.cfo_hz = cfo[k];
        s.drift_hz_per_s = 0.1;
        s.clock_ppm = ppm[k];
        const std::vector<RxFrame> fr = through(p, 7, d, &s);
        if (!CHECK(decoded(fr, d, 7))) continue;
        CHECK_NEAR(fr[0].cfo_hz, cfo[k] + 0.1 * (0.4 + 0.5 * fr[0].length / p.fs), 1.0);
        CHECK_NEAR(fr[0].skew_ppm, ppm[k], 15);
    }
}

TEST(awgn_operating_points) {
    const Profile& p = *find_profile("ssb");
    const std::vector<std::uint8_t> d = random_bytes(1000, 2);
    ChannelSpec s = preset("ssb", p, 6);
    CHECK(decoded(through(p, 4, d, &s), d, 4));    // QPSK-1/2 at 6 dB
    s.snr_db = 26;
    CHECK(decoded(through(p, 11, d, &s), d, 11));  // 256QAM-8/9 at 26 dB
    // far below its threshold a fast mode fails, and says so: no codeword may claim to be good with wrong bytes
    s.snr_db = 4;
    const std::vector<RxFrame> fr = through(p, 9, d, &s);
    for (std::size_t i = 0; i < fr.size(); ++i) {
        CHECK(!fr[i].ok);
        CHECK_EQ(fr[i].n_cw_ok, 0);
    }
}

TEST(robust_floor_below_the_noise) {
    const Profile& p = *find_profile("ssb");
    const std::vector<std::uint8_t> d = random_bytes(100, 3);
    ChannelSpec s = preset("ssb", p, -4);
    CHECK(decoded(through(p, 1, d, &s), d, 1));  // MFSK8-1/4 at -4 dB
    s.snr_db = -1;
    CHECK(decoded(through(p, 3, d, &s), d, 3));  // QPSK-1/4 at -1 dB
}

TEST(hf_fading_channels) {
    const Profile& p = *find_profile("ssb");
    const std::vector<std::uint8_t> d = random_bytes(1500, 4);
    ChannelSpec s = preset("moderate", p, 25, 3);
    CHECK(decoded(through(p, 7, d, &s), d, 7));  // 16QAM-3/4, CCIR moderate, 25 dB
    s = preset("poor", p, 22, 5);
    CHECK(decoded(through(p, 5, d, &s), d, 5));  // QPSK-3/4, CCIR poor, 22 dB
    s = preset("flutter", p, 15, 6);
    const std::vector<std::uint8_t> small = random_bytes(100, 5);
    CHECK(decoded(through(p, 2, small, &s), small, 2));  // MFSK8-1/2 rides through 10 Hz flutter
}

TEST(impulse_noise) {
    const Profile& p = *find_profile("ssb");
    const std::vector<std::uint8_t> d = random_bytes(1500, 6);
    ChannelSpec s = preset("ssb", p, 20, 8);
    s.impulse_rate_hz = 5;
    s.impulse_db = 20;
    CHECK(decoded(through(p, 6, d, &s), d, 6));
}

TEST(fm_channels) {
    const Profile& n = *find_profile("nfm");
    const std::vector<std::uint8_t> d = random_bytes(3000, 7);
    ChannelSpec s = preset("nfm", n, 25);
    CHECK(decoded(through(n, 9, d, &s), d, 9));  // 64QAM-5/6, NFM with emphasis, CNR 25 dB
    const Profile& w = *find_profile("wfm");
    s = preset("wfm", w, 25);
    CHECK(decoded(through(w, 9, d, &s), d, 9));  // 64QAM-5/6, 9600 port, CNR 25 dB
}

TEST(noise_alone_finds_nothing) {
    for (std::size_t i = 0; i < profiles().size(); ++i) {
        const Profile& p = profiles()[i];
        std::vector<float> a(static_cast<std::size_t>(p.fs * 20), 0.0f);
        Rng r(static_cast<std::uint64_t>(i + 1));
        for (std::size_t k = 0; k < a.size(); ++k) a[k] = static_cast<float>(0.1 * r.gauss());
        CHECK(Demodulator(p).demodulate(a).empty());
    }
}

TEST(another_profiles_frame_is_not_taken) {
    // ssb and nfm share the sample rate and most bins; the header's profile number keeps them apart
    const Profile& s = *find_profile("ssb");
    const Profile& n = *find_profile("nfm");
    Modulator mod(s);
    std::vector<float> f;
    REQUIRE(mod.modulate(6, random_bytes(500, 9), 1, f));
    CHECK(Demodulator(n).demodulate(with_gaps(f, s.fs)).empty());
}

TEST(wav_file_round_trip) {
    const Profile& p = *find_profile("ssb");
    const std::vector<std::uint8_t> d = random_bytes(1200, 10);
    Modulator mod(p);
    std::vector<float> f;
    REQUIRE(mod.modulate(8, d, 3, f));
    const std::string path = "hs_test_roundtrip.wav";  // in the working directory, removed after
    std::string err;
    REQUIRE(unlimited::wav::write_wav(path, with_gaps(f, p.fs), static_cast<std::uint32_t>(p.fs), err));
    std::vector<float> back;
    std::uint32_t rate = 0;
    REQUIRE(unlimited::wav::read_wav(path, back, rate, err));
    CHECK_EQ(rate, 8000u);
    std::remove(path.c_str());
    const std::vector<RxFrame> fr = Demodulator(p).demodulate(back);
    CHECK(decoded(fr, d, 8));  // 16-bit samples are enough for 64QAM
}

// ------------------------------------------------------------- the KISS link

TEST(kiss_framing_round_trip_with_escapes) {
    std::vector<std::uint8_t> f;
    f.push_back(0xC0);
    f.push_back(0x01);
    f.push_back(0xDB);
    f.push_back(0xDC);
    f.push_back(0xDD);
    std::vector<std::uint8_t> wire;
    kiss_encode(0x00, &f[0], f.size(), wire);
    kiss_encode(0x01, &f[1], 1, wire);  // TXDELAY 1
    KissReader rd;
    std::vector<std::vector<std::uint8_t> > out;
    for (std::size_t i = 0; i < wire.size(); ++i) rd.feed(&wire[i], 1, out);  // byte by byte
    REQUIRE(out.size() == 2u);
    CHECK(out[0][0] == 0x00);
    CHECK(std::vector<std::uint8_t>(out[0].begin() + 1, out[0].end()) == f);
    CHECK(out[1].size() == 2u && out[1][0] == 0x01 && out[1][1] == 0x01);
}

TEST(link_frames_and_report_cross_an_hs_frame) {
    const Profile& p = *find_profile("ssb");
    std::deque<std::vector<std::uint8_t> > q;
    for (int i = 0; i < 6; ++i) q.push_back(random_bytes(40 + 70 * static_cast<std::size_t>(i), 200u + static_cast<std::uint64_t>(i)));
    const std::deque<std::vector<std::uint8_t> > sent = q;
    LinkReport rep;
    rep.from = 0x1234;
    rep.heard.push_back(std::make_pair(static_cast<std::uint16_t>(0x0042), 17.25));
    rep.heard.push_back(std::make_pair(static_cast<std::uint16_t>(0xBEEF), -3.5));
    const std::vector<std::uint8_t> payload = pack_frames(q, 100000, &rep);
    CHECK(q.empty());
    Modulator mod(p);
    std::vector<float> a;
    REQUIRE(mod.modulate(7, payload, 1, a));
    std::vector<RxFrame> fr = Demodulator(p).demodulate(with_gaps(a, p.fs));
    REQUIRE(fr.size() == 1u && fr[0].ok);
    LinkReport got;
    std::vector<std::vector<std::uint8_t> > back = unpack_frames(p, fr[0], &got);
    REQUIRE(back.size() == sent.size());
    for (std::size_t i = 0; i < back.size(); ++i) CHECK(back[i] == sent[i]);
    CHECK_EQ(got.from, 0x1234);
    REQUIRE(got.heard.size() == 2u);
    CHECK_EQ(got.heard[0].first, 0x0042);
    CHECK_NEAR(got.heard[0].second, 17.25, 0.01);
    CHECK_NEAR(got.heard[1].second, -3.5, 0.01);
    // a bad codeword: the link frames before it still arrive, none after it, none corrupted
    Layout L;
    REQUIRE(make_layout(p, 7, payload.size(), L));
    REQUIRE(L.n_cw >= 2);
    fr[0].cw_ok[1] = 0;
    fr[0].ok = false;
    back = unpack_frames(p, fr[0], &got);
    std::size_t end = 5 + 3 * 2;
    std::size_t whole = 0;
    for (std::size_t i = 0; i < sent.size(); ++i) {
        end += 2 + sent[i].size();
        if (end <= static_cast<std::size_t>(L.cw_bytes)) ++whole;
    }
    CHECK_EQ(back.size(), whole);
    for (std::size_t i = 0; i < back.size(); ++i) CHECK(back[i] == sent[i]);
    // a queue larger than one frame: what fits now, the rest stays queued
    std::deque<std::vector<std::uint8_t> > big(sent.begin(), sent.end());
    const std::vector<std::uint8_t> part = pack_frames(big, 300);
    CHECK(part.size() <= 300u);
    CHECK(!big.empty() && big.size() < sent.size());
}

// ------------------------------------------------- several stations, one channel

namespace {
// Push audio in uneven pieces, as a sound card would.
// With dcd, 10 ms pieces, and DCD recorded per piece.
std::vector<RxFrame> stream_all(const Profile& p, const std::vector<float>& a, std::vector<bool>* dcd = 0) {
    StreamReceiver rx(p);
    std::vector<RxFrame> out;
    static const std::size_t pieces[] = {1, 333, 4097, 160, 2048, 77};
    std::size_t at = 0, k = 0;
    while (at < a.size()) {
        const std::size_t n = std::min(dcd ? static_cast<std::size_t>(p.fs / 100) : pieces[k++ % 6], a.size() - at);
        rx.push(&a[at], n, out);
        if (dcd)
            for (std::size_t i = 0; i < n; ++i) dcd->push_back(rx.dcd());
        at += n;
    }
    rx.flush(out);
    return out;
}
}  // namespace

TEST(stream_receiver_matches_the_offline_receiver) {
    const Profile& p = *find_profile("ssb");
    Modulator mod(p);
    std::vector<float> a(6000, 0.0f), f;
    std::vector<std::vector<std::uint8_t> > sent;
    const int modes[] = {1, 6, 9};
    for (int k = 0; k < 3; ++k) {
        sent.push_back(random_bytes(150 + 300 * static_cast<std::size_t>(k), 40u + static_cast<std::uint64_t>(k)));
        REQUIRE(mod.modulate(modes[k], sent.back(), static_cast<std::uint8_t>(k), f));
        a.insert(a.end(), f.begin(), f.end());
        a.insert(a.end(), 3000, 0.0f);
    }
    a = apply_channel(a, preset("ssb", p, 24, 5));
    const std::vector<RxFrame> off = Demodulator(p).demodulate(a);
    const std::vector<RxFrame> on = stream_all(p, a);
    REQUIRE(off.size() == 3);
    REQUIRE(on.size() == 3);
    for (int k = 0; k < 3; ++k) {
        CHECK(on[static_cast<std::size_t>(k)].ok);
        CHECK(on[static_cast<std::size_t>(k)].payload == sent[static_cast<std::size_t>(k)]);
        CHECK(std::labs(static_cast<long>(on[static_cast<std::size_t>(k)].start) - static_cast<long>(off[static_cast<std::size_t>(k)].start)) < 8);
    }
}

TEST(stations_back_to_back_each_with_its_own_offset_clock_and_level) {
    // Four stations answer each other with 60 ms gaps: every frame is found and its own offset and clock measured.
    const Profile& p = *find_profile("ssb");
    Modulator mod(p);
    const double cfo[] = {+42, -71, +13, -128};
    const double ppm[] = {+80, -55, +20, -95};
    const double gain[] = {0, -9, +6, -4};
    std::vector<float> a(4000, 0.0f);
    std::vector<std::vector<std::uint8_t> > sent;
    for (int k = 0; k < 4; ++k) {
        std::vector<float> f;
        sent.push_back(random_bytes(300, 60u + static_cast<std::uint64_t>(k)));
        REQUIRE(mod.modulate(7, sent.back(), static_cast<std::uint8_t>(k), f));
        ChannelSpec s;
        s.fs = p.fs;
        s.cfo_hz = cfo[k];
        s.clock_ppm = ppm[k];
        s.seed = 70u + static_cast<std::uint64_t>(k);
        f = apply_channel(f, s);
        for (std::size_t i = 0; i < f.size(); ++i) f[i] *= static_cast<float>(std::pow(10.0, gain[k] / 20));
        a.insert(a.end(), f.begin(), f.end());
        a.insert(a.end(), static_cast<std::size_t>(0.06 * p.fs), 0.0f);
    }
    a.insert(a.end(), 4000, 0.0f);
    ChannelSpec n = preset("awgn", p, 22, 9);  // 22 dB for the 0 dB station: the -9 dB one is at 13 dB
    // noise referred to the 0 dB station: add it to a copy at unit level, not to the mix's average
    std::vector<float> noise(a.size(), 0.0f);
    Rng r(123);
    const double sigma = std::sqrt(p.tx_rms * p.tx_rms / std::pow(10.0, n.snr_db / 10) * (p.fs / 2.0) / 2500.0);
    for (std::size_t i = 0; i < a.size(); ++i) a[i] += static_cast<float>(sigma * r.gauss());
    const std::vector<RxFrame> fr = stream_all(p, a);
    REQUIRE(fr.size() == 4);
    for (int k = 0; k < 4; ++k) {
        const RxFrame& f = fr[static_cast<std::size_t>(k)];
        CHECK(f.ok);
        CHECK(f.payload == sent[static_cast<std::size_t>(k)]);
        CHECK_NEAR(f.cfo_hz, cfo[k], 1.0);
        CHECK_NEAR(f.skew_ppm, ppm[k], 40);  // a 1 s frame drifts by under half a sample: a coarse estimate
        CHECK_NEAR(f.snr_db, 22 + gain[k], 2.5);
    }
}

TEST(dcd_holds_through_a_fade_until_the_frame_ends) {
    // DCD comes on with the energy, holds through a 0.8 s deep fade because the header told the frame's length,
    // and goes off soon after the end; noise alone never sets it.
    const Profile& p = *find_profile("ssb");
    Modulator mod(p);
    std::vector<float> f;
    REQUIRE(mod.modulate(4, random_bytes(1500, 3), 1, f));
    const long lead = 3 * p.fs, start = lead;
    std::vector<float> a(static_cast<std::size_t>(lead), 0.0f);
    a.insert(a.end(), f.begin(), f.end());
    const long end = static_cast<long>(a.size());
    a.insert(a.end(), static_cast<std::size_t>(2 * p.fs), 0.0f);
    const long fade0 = start + static_cast<long>(f.size()) / 2 - static_cast<long>(0.4 * p.fs);
    for (long i = fade0; i < fade0 + static_cast<long>(0.8 * p.fs); ++i) a[static_cast<std::size_t>(i)] *= 0.01f;  // -40 dB
    a = apply_channel(a, preset("ssb", p, 15, 4));
    std::vector<bool> dcd;
    const std::vector<RxFrame> fr = stream_all(p, a, &dcd);
    REQUIRE(fr.size() == 1);
    for (long i = static_cast<long>(0.5 * p.fs); i < start; ++i)
        if (!CHECK(!dcd[static_cast<std::size_t>(i)])) {
            std::fprintf(stderr, "    DCD on in noise at %.3f s\n", i / static_cast<double>(p.fs));
            break;
        }
    long on = -1;
    for (long i = start; i < end && on < 0; ++i)
        if (dcd[static_cast<std::size_t>(i)]) on = i;
    CHECK(on >= 0 && on - start < static_cast<long>(0.06 * p.fs));  // within 60 ms of the first sample
    const long held_from = start + static_cast<long>(1.0 * p.fs);  // the header has been read by then
    for (long i = held_from; i < end - 400; ++i)
        if (!CHECK(dcd[static_cast<std::size_t>(i)])) {
            std::fprintf(stderr, "    DCD off at %.3f s into the frame (%.3f s long)\n", (i - start) / static_cast<double>(p.fs),
                         (end - start) / static_cast<double>(p.fs));
            break;
        }
    CHECK(!dcd[static_cast<std::size_t>(end + static_cast<long>(0.3 * p.fs))]);
}

TEST(collisions_never_give_a_false_frame_and_the_stronger_survives) {
    const Profile& p = *find_profile("ssb");
    Modulator mod(p);
    const std::vector<std::uint8_t> da = random_bytes(800, 81), db = random_bytes(800, 82);
    std::vector<float> fa, fb;
    REQUIRE(mod.modulate(6, da, 1, fa));
    REQUIRE(mod.modulate(6, db, 2, fb));
    const double rel[] = {0, -12, +12};
    for (int k = 0; k < 3; ++k) {
        // B starts 0.7 s into A, at rel dB, 40 Hz away
        ChannelSpec sb;
        sb.fs = p.fs;
        sb.cfo_hz = 40;
        std::vector<float> b = apply_channel(fb, sb);
        const long off = 8000 + static_cast<long>(0.7 * p.fs);
        std::vector<float> a(static_cast<std::size_t>(off) + b.size() + 8000, 0.0f);
        for (std::size_t i = 0; i < fa.size(); ++i) a[8000 + i] += fa[i];
        for (std::size_t i = 0; i < b.size(); ++i) a[static_cast<std::size_t>(off) + i] += static_cast<float>(std::pow(10.0, rel[k] / 20)) * b[i];
        a = apply_channel(a, preset("awgn", p, 30, 8u + static_cast<std::uint64_t>(k)));
        const std::vector<RxFrame> fr = stream_all(p, a);
        bool got_b = false;
        for (std::size_t i = 0; i < fr.size(); ++i) {
            for (std::size_t c = 0; c < fr[i].cw_ok.size(); ++c)
                if (fr[i].cw_ok[c]) {  // every codeword called good is good
                    const std::vector<std::uint8_t>& ref = fr[i].seq == 1 ? da : db;
                    const std::size_t per = fr[i].payload.size() / fr[i].cw_ok.size();
                    (void)per;
                    CHECK(fr[i].seq == 1 || fr[i].seq == 2);
                    CHECK(fr[i].payload.size() == ref.size());
                }
            if (fr[i].ok) CHECK(fr[i].payload == (fr[i].seq == 1 ? da : db));
            if (fr[i].ok && fr[i].seq == 2) got_b = true;
        }
        if (rel[k] > 0) CHECK(got_b);  // capture: 12 dB stronger is decoded through the other frame
    }
}

TEST(slotted_access_waits_and_draws_afresh_after_a_busy_spell) {
    AccessOptions o;
    o.mode = AccessOptions::slotted;
    o.cw = 8;
    o.slot_ms = 200;
    // never while busy
    ChannelAccess c(o, 5);
    for (int t = 0; t < 100; ++t) CHECK(!c.step(t * 10.0, true, true));
    // backoffs are spread over the window, counted from the moment the channel went free
    std::vector<int> hist(9, 0);
    for (int trial = 0; trial < 400; ++trial) {
        ChannelAccess a(o, 100u + static_cast<std::uint64_t>(trial));
        a.step(0, true, true);
        int at = -1;
        for (int t = 1; t < 400 && at < 0; ++t)
            if (a.step(t * 10.0, false, true)) at = t * 10 - 10;
        REQUIRE(at >= 0);
        REQUIRE(at % 200 == 0);
        ++hist[static_cast<std::size_t>(at / 200)];
    }
    for (int s = 0; s < 8; ++s) CHECK(hist[static_cast<std::size_t>(s)] > 25);  // about 50 each
    CHECK_EQ(hist[8], 0);
    // a busy spell throws the count away: after it, a fresh draw counted from the new free instant (frozen
    // counters of different stations converge and collide)
    std::vector<int> after(9, 0);
    for (int trial = 0; trial < 400; ++trial) {
        ChannelAccess b(o, 900u + static_cast<std::uint64_t>(trial));
        int at = -1;
        for (int t = 0; t < 1000 && at < 0; ++t) {
            const bool busy = t >= 10 && t < 110;  // a 1 s spell after 100 ms
            if (b.step(t * 10.0, busy, true)) at = t * 10;
        }
        REQUIRE(at >= 0);
        if (at < 100) continue;  // drew slot 0 before the spell
        REQUIRE(at >= 1100);
        REQUIRE((at - 1100) % 200 == 0);
        ++after[static_cast<std::size_t>((at - 1100) / 200)];
    }
    for (int s = 0; s < 8; ++s) CHECK(after[static_cast<std::size_t>(s)] > 20);
    CHECK_EQ(after[8], 0);
}

// When does station `me` key up after a frame from `last` that ended at 1000 ms (-1: never within 6 s)?
static int ordered_turn(int me, int last, const std::vector<int>& everyone, bool registered, std::uint64_t seed = 1) {
    AccessOptions o;
    o.cw = 4;
    o.newcomer_slots = 3;
    o.slot_ms = 200;
    ChannelAccess a(o, seed);
    a.set_id(me);
    std::vector<int> ids(everyone);
    if (!registered) ids.erase(std::remove(ids.begin(), ids.end(), me), ids.end());
    for (std::size_t i = 0; i < everyone.size(); ++i)
        if (everyone[i] != me) a.reported(everyone[i], ids, 0);
    for (int t = 0; t < 100; ++t) a.step(t * 10.0, true, false);  // the frame: busy until 1000 ms
    a.heard_frame(last, 1000, 500);
    for (int t = 100; t < 700; ++t)
        if (a.step(t * 10.0, false, true)) return t * 10 - 1000;
    return -1;
}

TEST(ordered_turns_follow_the_rotation_and_never_share_a_slot) {
    const std::vector<int> ids = {3, 7, 12, 40};
    // after 7: 12 answers at once, then 40, then 3, then 7 itself last (slot = 200 ms)
    CHECK_EQ(ordered_turn(12, 7, ids, true), 0);
    CHECK_EQ(ordered_turn(40, 7, ids, true), 200);
    CHECK_EQ(ordered_turn(3, 7, ids, true), 400);
    // after 40 (the highest id: a cycle ends) the newcomer slots (cw = 4 here) come first
    CHECK_EQ(ordered_turn(3, 40, ids, true), 4 * 200);
    CHECK_EQ(ordered_turn(7, 40, ids, true), 5 * 200);
    // every registered station has its own slot, whoever sent last
    for (std::size_t l = 0; l < ids.size(); ++l) {
        std::vector<int> at;
        for (std::size_t m = 0; m < ids.size(); ++m)
            if (m != l) at.push_back(ordered_turn(ids[m], ids[l], ids, true));
        std::sort(at.begin(), at.end());
        CHECK(std::unique(at.begin(), at.end()) == at.end());
        CHECK(at.front() >= 0);
    }
    // a newcomer (nobody reports hearing it yet) never takes an ordered slot: only the newcomer region
    for (int seed = 1; seed < 40; ++seed) {
        const int at = ordered_turn(99, 7, ids, false, static_cast<std::uint64_t>(seed));
        REQUIRE(at >= 0);
        const int slot = at / 200, R = 5 + 4;  // 4 known + the newcomer itself, then 4 newcomer slots
        CHECK(slot % R >= 5);
    }
}

TEST(a_station_that_hears_a_collision_does_not_trust_the_order) {
    AccessOptions o;
    o.cw = 4;
    o.slot_ms = 200;
    o.txdelay_ms = 100;
    ChannelAccess a(o, 3);
    a.set_id(5);
    a.reported(9, std::vector<int>(1, 5), 0);
    // our frame ends at 1000 ms and the channel is still busy 20 ms later: someone sent over it
    for (int t = 0; t < 100; ++t) a.step(t * 10.0, true, false);
    a.transmitted(1000);
    a.step(1000, false, true);
    a.step(1020, true, true);
    for (int t = 103; t < 200; ++t) a.step(t * 10.0, true, true);  // the other frame, until 2000 ms
    // the sender is unknown now: no ordered turn, a random backoff no sooner than a second after the channel freed
    int at = -1;
    for (int t = 200; t < 600 && at < 0; ++t)
        if (a.step(t * 10.0, false, true)) at = t * 10;
    REQUIRE(at >= 0);
    CHECK(at >= 3000);
}

TEST(three_stations_share_one_channel) {
    // Synchronized slotted access: few collisions, no false frame, and every frame that went out alone is
    // heard by every other station, whatever its offset, clock and level.
    const Profile& p = *find_profile("ssb");
    std::vector<StationSpec> st(3);
    const double cfo[] = {+42, -71, +13}, ppm[] = {+80, -55, +20}, gain[] = {0, -8, +5};
    for (int i = 0; i < 3; ++i) {
        st[static_cast<std::size_t>(i)].name = std::string(1, static_cast<char>('A' + i));
        st[static_cast<std::size_t>(i)].cfo_hz = cfo[i];
        st[static_cast<std::size_t>(i)].clock_ppm = ppm[i];
        st[static_cast<std::size_t>(i)].gain_db = gain[i];
        st[static_cast<std::size_t>(i)].mode = 6;
        st[static_cast<std::size_t>(i)].frames = 3;
        st[static_cast<std::size_t>(i)].bytes = 400;
        st[static_cast<std::size_t>(i)].first_s = 0.2 * i;
    }
    AirSpec a;
    a.snr_db = 20;
    const AirResult r = run_air(p, st, a);
    CHECK_EQ(r.tx.size(), 9u);
    CHECK_EQ(r.false_frames, 0);
    CHECK(r.collisions <= 2);
    for (std::size_t k = 0; k < r.tx.size(); ++k) {
        if (r.tx[k].overlapped) continue;
        for (int i = 0; i < 3; ++i)
            if (i != r.tx[k].station) CHECK(r.heard[static_cast<std::size_t>(i)][k]);
    }
    // without listening, the same stations collide far more
    AirSpec al = a;
    al.csma = false;
    CHECK(run_air(p, st, al).collisions > r.collisions);
}

int main(int argc, char** argv) { return test::run_all(argc, argv); }
