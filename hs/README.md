# Unlimited HS — the fast multi-tone modem

**FT8's idea, stretched across the whole channel.** FT8 and FT4 send one tone at a time and find the signal by a
Costas pattern of tones. Unlimited HS keeps the Costas search but fills every slot of the channel at once: the
audio passband is cut into 72 to 115 carriers. At the bottom of the ladder each group of carriers is an FT8-like
8-tone FSK. Above that, every carrier carries a QPSK … 1024-QAM point. The wider and cleaner the channel, the more
carriers and the more bits per tone. Everything is simulated: the transmitter writes a WAV file, a channel
simulator degrades it the way a radio path does, and the receiver decodes the WAV. No radio has carried it yet.

> **Status (2026-12-08): built and measured in simulation only.** `make hs_test` passes 32 of 32 tests, also under
> AddressSanitizer and UndefinedBehaviorSanitizer. `make hs_bench` gives the tables below, `make hs_docs` the figures.
> Several stations share one channel by ordered turns (§9); `unlimited_hs_modem` is a KISS TNC, and AX.25 sessions,
> TCP forwarding and IPv4 run over it end to end with AX25Net through a simulated real-time channel (§11). No radio has
> carried it yet; `unlimited_hs_radio` and `hs/integration/on_air_test.sh` are ready for the first on-air test
> (§12.1). HS is a separate modem from Unlimited's byte-window modem (the main [README](../README.md)); it
> shares only the WAV reader and writer and the PC audio layer, and is not compatible with it on the air.

**The proof, in one place.** Every claim below comes from code in this repository that anyone can rerun:

| Claim | Evidence | Rerun with |
|---|---|---|
| Faster than VARA HF 2300's top rate (7,050) | 11,247 bit/s on AWGN + SSB filter; > 7,050 on CCIR good/moderate/poor fading (§6.1) | `make hs_bench` → `docs/hs/bench_ssb.csv` |
| Faster than VARA FM Narrow / Wide (12,750 / 25,210) | 18,250 / 38,156 bit/s (§6.3) | `make hs_bench` → `docs/hs/bench_fm.csv` |
| Works in bad conditions | CCIR fading, drift, ±140 Hz mistuning, ±120 ppm clocks, QRN crashes; a link down to −6 dB SNR (§6) | `make hs_bench`, `make hs_test` |
| Many stations share a channel without collisions | 0 overlaps in steady state, 4 stations: 0 of 20 vs 7 of 20 random backoff (§9) | `bin/unlimited_hs_air`, `make hs_docs` |
| AX.25 and TCP/IP work over it | connected sessions, TCP echo byte for byte, ICMP ping (§11) | `hs/integration/ax25net_link.py` |
| No false frames | 0 frames accepted with a payload nobody sent, in every run | the tests, `unlimited_hs_air` |

## Contents

1. [The profiles](#1-the-profiles)
2. [The mode ladder](#2-the-mode-ladder)
3. [The frame](#3-the-frame)
4. [The receiver](#4-the-receiver)
5. [The channel simulator](#5-the-channel-simulator)
6. [Results](#6-results)
7. [Against VARA](#7-against-vara)
8. [Where it is weak](#8-where-it-is-weak)
9. [Many stations on one channel](#9-many-stations-on-one-channel)
10. [The KISS modem](#10-the-kiss-modem)
11. [AX.25 and TCP/IP over HS (AX25Net)](#11-ax25-and-tcpip-over-hs-ax25net)
12. [Running it](#12-running-it)
13. [Files](#13-files)

---

## 1. The profiles

A profile is the kind of radio channel. Both stations use the same one; the receiver rejects other profiles' frames.

| Profile | Radio path | Sample rate | FFT N / guard | Carriers × spacing | Audio band | Symbol | Modes |
|---|---|---|---|---|---|---|---|
| `ssb` | HF SSB, USB or LSB, mic/speaker audio | 8000 Hz | 256 / 32 (4 ms) | 72 × 31.25 Hz | 359–2609 Hz (2.25 kHz) | 36.0 ms | 0–11 |
| `nfm` | VHF/UHF FM, mic/speaker audio (pre-/de-emphasis) | 8000 Hz | 256 / 16 (2 ms) | 86 × 31.25 Hz | 328–3016 Hz (2.69 kHz) | 34.0 ms | 3–13 |
| `wfm` | VHF/UHF FM, the flat 9600-baud data port | 24000 Hz | 512 / 32 (1.3 ms) | 115 × 46.875 Hz | 258–5648 Hz (5.39 kHz) | 22.7 ms | 3–13 |

The SSB guard interval (4 ms) covers HF multipath of up to 4 ms. FM has no multipath worth the name after the
discriminator, so its guards are shorter. `wfm` uses the same audio band as VARA FM Wide on the data port.

## 2. The mode ladder

Every frame says its mode in its header, so the receiver needs no setting. `recommend_mode()` picks the fastest
mode whose measured threshold is at least 3 dB below the SNR the receiver reports.

| # | Mode | Modulation | LDPC rate | SSB peak bit/s | NFM peak | WFM peak |
|---|---|---|---|---|---|---|
| 0 | MFSK8-1/4x2 | multi-group 8-FSK, noncoherent, sent twice | 1/4 | 94 | — | — |
| 1 | MFSK8-1/4 | multi-group 8-FSK, noncoherent | 1/4 | 188 | — | — |
| 2 | MFSK8-1/2 | multi-group 8-FSK, noncoherent | 1/2 | 375 | — | — |
| 3 | QPSK-1/4 | QPSK on every carrier, scattered pilots | 1/4 | 892 | 1,132 | 2,289 |
| 4 | QPSK-1/2 | | 1/2 | 1,785 | 2,265 | 4,577 |
| 5 | QPSK-3/4 | | 3/4 | 2,677 | 3,397 | 6,866 |
| 6 | 16QAM-1/2 | | 1/2 | 3,569 | 4,529 | 9,154 |
| 7 | 16QAM-3/4 | | 3/4 | 5,354 | 6,794 | 13,732 |
| 8 | 64QAM-2/3 | | 2/3 | 7,139 | 9,059 | 18,309 |
| 9 | 64QAM-5/6 | | 5/6 | 8,924 | 11,324 | 22,886 |
| 10 | 256QAM-3/4 | | 3/4 | 10,708 | 13,588 | 27,463 |
| 11 | 256QAM-8/9 | | 8/9 | 12,691 | 16,105 | 32,549 |
| 12 | 1024QAM-5/6 | | 5/6 | — | 18,873 | 38,143 |
| 13 | 1024QAM-8/9 | | 8/9 | — | 20,131 | 40,686 |

*Peak* is the coded rate of the data symbols alone, before pilots, sync and header; the net rates in §6 are what
arrives intact divided by the whole airtime.

**The bottom (modes 0–2): many FT8s side by side.** The carriers are split into G groups of 8; in each symbol every
group sends one of its 8 tones (tone m of group g sits on carrier g + G·m, so a group's tones are spread across the
band against selective fading). The receiver measures each tone's energy and needs no phase, so it survives fast
fading, drift and mistuning that would break QAM. Mode 0 sends every coded bit twice.

**The top (modes 3–13): OFDM.** Every carrier carries a Gray-coded QAM point. Scattered pilots (carrier 0, the last
carrier and every 12th carrier, shifted by 3 each symbol, at 4/3 amplitude) let the receiver follow the channel.

**FEC.** A rate-compatible quasi-cyclic LDPC code (from SpeedX, vendored in `hs/src/ldpc*`): K = 1,024 information
bits (lifting 64) for the robust modes and short payloads, K = 4,096 (lifting 256) otherwise, at rates 1/4 to 8/9.
Each codeword carries its own CRC-16, so a bad codeword costs only its bytes. All coded bits of a frame are scrambled
and then interleaved together across time and frequency, so a fade or a burst of noise is spread over every codeword.

## 3. The frame

```
| Costas ×7 | reference | header ×H | data symbols with scattered pilots ................ |
  (robust: Costas ×7 reversed, twice; longer header)
```

- **Costas (7 symbols).** In each group of 7 carriers one tone is on, hopping in FT8's Costas order
  {3,1,4,0,6,5,2}. The receiver finds the frame's time and its frequency offset by matching this pattern on a
  spectrogram (hop of a quarter symbol, FFT twice as long as the symbol: half-carrier resolution), the way an FT8
  decoder does. The robust modes (0–3) send the reversed array {2,5,6,0,4,1,3} twice, so the receiver knows before
  the header that the frame is slow and can integrate twice as long.
- **Reference.** Every carrier a known BPSK point: the first channel estimate.
- **Header.** 32 bits (profile, mode, length in bytes, sequence number) plus a CRC-16, coded with a K = 7 rate-1/2
  convolutional code, spread over 6 symbols (SSB) or 4 (FM), 18 or 12 in a robust frame, and decoded by Viterbi. The
  header is never the weak point: it decodes below every data mode's threshold.
- **Data.** The payload codewords; a frame's length is chosen by its sender (the tools default to about 5 s).

![Two real frames, cell by cell](../docs/hs/images/frame.svg)

The figure is the FFT of a real transmission, one column per symbol (`make hs_docs`): the Costas tones hop across
the band, the reference and header fill every carrier, then the data. In the QAM frame every carrier carries a point
and the scattered pilots are the darkest cells; in the MFSK frame each group of 8 carriers has one tone on at a time.

## 4. The receiver

In plain words: find the Costas pattern, measure the timing and the frequency offset precisely, read the header,
estimate how the channel bends every carrier over time, then decode.

1. **Noise blanker.** Samples far above the signal's usual level (4.5 × the 75th percentile of block levels) are
   cut, against static crashes (QRN).
2. **Acquisition.** Both Costas patterns are scored on a spectrogram over ±`max_cfo_hz` (±150 Hz on SSB, ±60 Hz on FM); candidates
   above a normalized threshold go on.
3. **Analytic band-pass filter.** The receiver works on the complex (analytic) signal: a real mix lets the mirror
   image cancel the guard-interval phase, and the frequency estimate fails.
4. **Fine timing and frequency** from the guard-interval correlation (the centre of the noncoherent plateau), then a
   per-carrier pilot periodogram for what is left of the offset.
5. **Header.** Derotated, smoothed against the reference, Viterbi, CRC, profile and robust-mark checks.
6. **Whole-frame timing and clock.** A joint search over frequency error and sample-clock error (sound cards differ
   by up to ±100 ppm), accepted only when it is significant; for QAM a second, pilot-based clock estimate. Drift is
   followed from pilot pairs 4 symbols apart.
7. **Channel estimate.** A 2-D (time × frequency) kernel smoother over the pilots whose window size is chosen by
   leave-one-out cross-validation: wide when the channel is still and the noise high, narrow when the channel moves
   fast. A cubic Lagrange interpolation over the pilot lattice is the second estimate.
8. **Soft bits.** Max-log QAM demapping with each carrier's own noise; for MFSK the Rayleigh-fading quadratic metric.
9. **LDPC with diversity.** Sum-product first at low rates, min-sum first at high rates; a failed codeword is tried
   with the other decoder and then with the other channel estimate. Each codeword's CRC decides.
10. **SNR report** from the decided symbols, in 2,500 Hz, for the sender's next choice of mode.

```mermaid
flowchart TD
    A[audio] --> B[noise blanker]
    B --> C["Costas search on a spectrogram<br/>±150 Hz SSB, ±60 Hz FM"]
    C --> D[analytic band-pass]
    D --> E["fine time + frequency<br/>guard correlation, pilot periodogram"]
    E --> F{"header: Viterbi + CRC"}
    F -- bad --> X[next candidate]
    F -- good --> G["clock + drift search<br/>(±100 ppm)"]
    G --> H["2-D channel estimate<br/>(cross-validated smoother; Lagrange as 2nd)"]
    H --> I["soft bits<br/>(QAM max-log / MFSK Rayleigh)"]
    I --> J["LDPC: sum-product / min-sum,<br/>both estimates"]
    J --> K["CRC per codeword"]
    K --> L["payload + SNR report"]
```

![Equalized constellations](../docs/hs/images/constellations.svg)

The constellations are the equalized data cells of frames the receiver decoded through the channel simulator (a
23 Hz mistuning included), straight from the decoder (`RxOptions::constellation`).

## 5. The channel simulator

`unlimited_hs_channel` (and the benchmark, in memory) applies, in this order:

| Effect | How |
|---|---|
| Frequency offset and drift | on the analytic signal (`--cfo` Hz, `--drift` Hz/s) |
| HF fading | Watterson two-path model: two equal paths `--delay` ms apart, each with Gaussian Doppler of spread `--spread` Hz (48 sinusoids per path) |
| Sound card clock | resampling by `--ppm`, windowed sinc |
| QRN | impulses at `--qrn` per second, `--qrn-db` above the signal |
| Noise | white Gaussian, SNR measured in 2,500 Hz (`--snr`) |
| SSB filter | 300–2700 Hz band-pass, as the transmitter and receiver filters |
| FM (`nfm`, `wfm` presets) | pre-emphasis, deviation, limiter, splatter filter, RF FM, noise at CNR in the IF bandwidth, IF filter, discriminator, de-emphasis, audio filter |

Presets (`--preset`): `awgn`, `ssb` (AWGN + SSB filter), `good` (0.5 ms, 0.1 Hz), `moderate` (1 ms, 0.5 Hz),
`poor` (2 ms, 1 Hz), `flutter` (0.5 ms, 10 Hz) — the CCIR/ITU-R F.1487 classes — and `nfm` (750 Hz rms deviation,
2.5 kHz peak, 11 kHz IF, 750 µs emphasis), `wfm` (24 kHz, 1.05 kHz rms, 3.5 kHz peak, 16 kHz IF, flat).

## 6. Results

How it was measured: `make hs_bench` (`unlimited_hs_bench`, 10 frames of about 5 s per point, payload random,
every frame through its own channel seed). **Net bit/s** = payload bits of the codewords that decoded and passed
their CRC ÷ the whole airtime of the frames (sync, reference, header, pilots and partly filled codewords included; the
0.3 s gaps between frames excluded). For each SNR the table shows **the best mode in hindsight**: the most net bit/s
any one mode gave at that point. An adaptive link gets close to it only if it picks well (`recommend_mode()` with a
3 dB margin, §2) and resends lost codewords (no ARQ yet, §8). SNR is in 2,500 Hz, as for VARA and the CCIR/ITU
channels; FM is in CNR, the carrier-to-noise ratio in the receiver's IF bandwidth. The full per-mode data are in
[`docs/hs/bench_ssb.csv`](../docs/hs/bench_ssb.csv) and [`docs/hs/bench_fm.csv`](../docs/hs/bench_fm.csv) (`make hs_bench` writes `hs_bench.csv`).

### 6.1 HF SSB: best net bit/s per channel

| SNR dB | AWGN + SSB filter | good (0.5 ms, 0.1 Hz) | moderate (1 ms, 0.5 Hz) | poor (2 ms, 1 Hz) | poor+ ¹ | flutter (0.5 ms, 10 Hz) | impaired ² |
|---|---|---|---|---|---|---|---|
| -8 | — | 8 | 8 | — | — | — | — |
| -6 | 66 | 174 | 50 | 42 | 17 | 8 | 75 |
| -4 | 136 | 76 | 87 | 91 | 91 | 91 | 151 |
| -2 | 651 | 304 | 239 | 260 | 136 | 106 | 651 |
| 0 | 651 | 521 | 586 | 564 | 391 | 180 | 651 |
| 2 | 1,453 | 726 | 586 | 629 | 726 | 391 | 1,453 |
| 4 | 2,153 | 1,308 | 1,308 | 872 | 1,162 | 651 | 2,153 |
| 6 | 3,091 | 1,700 | 1,453 | 1,308 | 1,453 | 629 | 2,782 |
| 8 | 3,091 | 1,855 | 1,813 | 1,453 | 1,453 | 651 | 3,091 |
| 10 | 4,683 | 2,473 | 2,782 | 2,782 | 3,091 | 1,162 | 3,840 |
| 12 | 4,683 | 2,679 | 3,091 | 3,091 | 3,091 | 1,308 | 4,683 |
| 14 | 6,296 | 3,747 | 3,934 | 3,091 | 3,091 | 1,308 | 6,026 |
| 16 | 6,296 | 4,215 | 3,559 | 3,185 | 4,215 | 1,308 | 6,296 |
| 18 | 7,907 | 5,937 | 5,217 | 4,683 | 4,215 | 1,453 | 7,731 |
| 20 | 8,911 | 6,326 | 6,296 | 5,937 | 6,116 | 1,453 | 7,907 |
| 22 | 9,517 | 7,380 | 5,667 | 5,667 | 6,026 | 1,162 | 7,907 |
| 24 | **11,247** | 6,748 | 7,028 | 5,847 | 6,296 | 1,308 | 8,997 |
| 26 | 11,247 | 8,132 | 7,907 | 6,589 | 6,296 | 1,453 | 9,603 |
| 28 | 11,247 | 9,257 | 7,907 | **7,731** | 6,296 | 1,453 | 10,901 |
| 30 | 11,247 | 9,517 | 9,344 | 6,206 | 6,238 | 1,453 | 9,517 |
| 32 | 11,247 | **11,247** | **9,430** | 6,853 | 6,853 | 1,453 | **11,160** |
| 34 | 11,247 | 10,122 | 8,565 | 7,613 | **7,204** | 1,308 | 10,814 |
| 36 | 11,247 | 10,122 | 9,430 | 6,296 | 6,662 | 1,453 | 10,036 |

¹ poor+: the poor channel plus a −35 Hz mistuning, 0.05 Hz/s drift and a −60 ppm sound-card clock.
² impaired: AWGN + SSB filter plus a 47 Hz mistuning, 0.05 Hz/s drift, +60 ppm clock and QRN (2 crashes a second,
20 dB above the signal).

With 10 frames per point a row moves by about 10 % between neighbours; a dip (moderate at 22 dB, poor at 30 dB) is a
lost frame or two of the fastest mode, not a trend.

### 6.2 Mode thresholds

The lowest SNR (CNR for FM) from which a mode loses at most 1 frame in 10 at every point above, in 2 dB steps.

| # | Mode | AWGN + SSB filter | good | moderate | poor | flutter | NFM (CNR) | WFM (CNR) |
|---|---|---|---|---|---|---|---|---|
| 0 | MFSK8-1/4x2 | −4 | −2 | −2 | 0 | 0 | — | — |
| 1 | MFSK8-1/4 | −4 | 0 | 0 | 0 | 2 | — | — |
| 2 | MFSK8-1/2 | −2 | 4 | 2 | 2 | 2 | — | — |
| 3 | QPSK-1/4 | −2 | 6 | 0 | 2 | 4 | 6 | 6 |
| 4 | QPSK-1/2 | 2 | 8 | 4 | 6 | 24 | 6 | 8 |
| 5 | QPSK-3/4 | 4 | 10 | 12 | 10 | — | 8 | 12 |
| 6 | 16QAM-1/2 | 6 | 14 | 10 | 10 | — | 10 | 12 |
| 7 | 16QAM-3/4 | 10 | 16 | 18 | 18 | — | 14 | 16 |
| 8 | 64QAM-2/3 | 14 | 20 | 20 | 34 | — | 18 | 22 |
| 9 | 64QAM-5/6 | 18 | 26 | 26 | — | — | 20 | 24 |
| 10 | 256QAM-3/4 | 22 | 28 | 32 | — | — | 24 | 28 |
| 11 | 256QAM-8/9 | 24 | 32 | — | — | — | 28 | 32 |
| 12 | 1024QAM-5/6 | — | — | — | — | — | 32 | 36 |
| 13 | 1024QAM-8/9 | — | — | — | — | — | — ³ | 40 |

— : never reached "at most 1 lost frame in 10" up to the top of the sweep (36 dB SSB, 44 dB FM).
³ NFM 1024QAM-8/9 loses about 1 % of its codewords even at 40–44 dB CNR: the FM path's own distortion (the reported
SNR saturates near 31.5 dB) is the floor, not the noise. It still gives the most net bit/s from 38 dB (§6.3), because a
lost codeword costs only its own bytes.

![HF SSB throughput](../docs/hs/images/throughput_ssb.svg)

`profile.cpp`'s `threshold_db` (what `recommend_mode()` reads) holds the AWGN rows, expressed in the SNR **the
receiver reports** (for FM the audio SNR after the discriminator, not the CNR), so a station can choose a mode from
the last report it heard.

### 6.3 VHF/UHF FM: best net bit/s per CNR

| CNR dB | NFM net bit/s | best mode | reported SNR | WFM net bit/s | best mode | reported SNR |
|---|---|---|---|---|---|---|
| 4 | — | | | 1,518 | QPSK-1/4 | 0.5 |
| 6 | 1,815 | QPSK-1/2 | 2.7 | 1,952 | QPSK-1/4 | 3.3 |
| 8 | 3,025 | QPSK-3/4 | 5.8 | 3,857 | QPSK-1/2 | 5.7 |
| 10 | 4,137 | 16QAM-1/2 | 8.0 | 5,482 | QPSK-3/4 | 7.8 |
| 12 | 5,167 | 16QAM-3/4 | 10.0 | 8,571 | 16QAM-1/2 | 9.9 |
| 16 | 7,613 | 64QAM-2/3 | 14.1 | 12,771 | 16QAM-3/4 | 14.0 |
| 20 | 10,285 | 64QAM-5/6 | 18.0 | 16,936 | 64QAM-2/3 | 18.0 |
| 24 | 12,328 | 256QAM-3/4 | 21.7 | 21,467 | 64QAM-5/6 | 21.9 |
| 28 | 14,693 | 256QAM-8/9 | 25.1 | **25,714** | 256QAM-3/4 | 25.7 |
| 32 | **17,061** | 1024QAM-5/6 | 28.0 | 30,550 | 256QAM-8/9 | 29.2 |
| 36 | 17,142 | 1024QAM-5/6 | 30.1 | 35,833 | 1024QAM-5/6 | 32.2 |
| 40 | 18,166 | 1024QAM-8/9 | 31.1 | 38,073 | 1024QAM-8/9 | 34.7 |
| 42 | 18,250 | 1024QAM-8/9 | 31.3 | **38,156** | 1024QAM-8/9 | 35.5 |

The FM channel: pre-emphasis (NFM), deviation, hard limiter, splatter filter, FM at RF, noise at the CNR in the IF
bandwidth (11 kHz NFM, 16 kHz WFM), IF filter, discriminator, de-emphasis, audio filter. A full-quieting FM signal is
30–40 dB CNR; the top modes need it. The data are in [`docs/hs/bench_fm.csv`](../docs/hs/bench_fm.csv), the SSB data
in [`docs/hs/bench_ssb.csv`](../docs/hs/bench_ssb.csv).

![FM throughput](../docs/hs/images/throughput_fm.svg)


## 7. Against VARA

VARA (EA5HVK) is closed source; its numbers here are its **published nominal rates** (the rate of its fastest
level, what it reaches on a clean channel), not a measurement. Unlimited HS's numbers are **measured in simulation**
(§6). The two are not the same kind of number, so read the table as "where each one tops out", not as a race run on
one track.

| Channel | VARA, top level (nominal) | Unlimited HS, measured net | HS reaches VARA's top rate at |
|---|---|---|---|
| HF SSB, 2.3–2.4 kHz | VARA HF 2300: **7,050** bit/s, 32QAM on 49 carriers [L] (the 2018 spec: 7,536 [S]) | **11,247** bit/s (256QAM-8/9, AWGN + SSB filter, from 24 dB) | 18 dB AWGN; 22 dB good, 26 dB moderate fading; 28 dB poor (that point only) |
| HF SSB, 2.75 kHz | VARA "Tactical" 8,489 bit/s (one secondary source only [T]) | — (HS ssb stays inside 359–2609 Hz) | |
| FM, mic/speaker, ~3 kHz | VARA FM Narrow: **12,750** bit/s, 256QAM on 58 carriers [L] | **17,061** bit/s at 32 dB CNR, 18,250 at 42 dB (1024QAM) | 28 dB CNR (14,693; 26 dB gives 12,328) |
| FM, 9600 data port, ~6 kHz | VARA FM Wide: **25,210** bit/s, 256QAM on 116 carriers [L] | **25,714** at 28 dB CNR, **38,156** at 42 dB (1024QAM-8/9) | 28 dB CNR |

How it gets there, against VARA's published design:

- **More carriers in the same band.** VARA HF 2300 uses 49 data carriers at 42 baud [L][S]; HS ssb uses 72 at 31.25 Hz
  spacing with a 4 ms guard (27.8 symbols/s). FM Wide: VARA 116 carriers at 46.875 Hz [D]; HS wfm 115 at the same
  spacing but a 1.3 ms guard instead of VARA's longer symbol overhead.
- **Denser constellations with a stronger code.** VARA HF tops out at 32QAM and VARA FM at 256QAM with a turbo code
  [S][L]; HS goes to 256QAM on HF and 1024QAM on FM, with a QC-LDPC code at rates up to 8/9 and a CRC per codeword, so
  a frame that loses one codeword keeps the others.
- **A channel estimate that adapts to the fading** (§4.7), so 64QAM and 256QAM survive the CCIR moderate channel.

Where VARA is ahead, honestly:

- **It is on the air.** VARA has years of real HF and FM use, an ARQ protocol, Winlink integration and independent
  tests (N5TW's simulator comparison [W] measured VARA 2300 at about 44 kB/min, ≈ 5.9 kbit/s, at 30 dB SNR WGN). HS has
  run only in simulation.
- **ARQ and connection management.** VARA's ACK frames (FSK, 2 × 48 tones [S]) and its speed-level negotiation run
  on the air; HS has the link reports and per-peer mode choice (§10) but leaves acknowledgements to AX.25 above it.
- **Weak-signal floor.** VARA HF's bottom level (18 bit/s FSK [L]) is for SNRs where HS's floor (66 bit/s MFSK8-1/4x2
  at about −6 dB) is already gone.

Sources: [S] EA5HVK, *VARA HF Modem Specification* rev. 2.0.0 (2018),
<https://sbcara.org/wp-content/uploads/2025/08/VARA-Specification.pdf>; [L] WA8LMF's VARA HF and FM speed tables,
<http://wa8lmf.net/VARA/index.htm>; [D] Digirig, *Software modems in ham radio, part 1* (observed band edges and
spacing), <https://digirig.net/software-modems-in-ham-radio-part-1-two-kinds-of-burst/>; [T] <https://hamradio.my/?p=11653>;
[W] N5TW, *A Winlink digital mode performance comparison based on the IONIS SIM HF/VHF channel simulator* (2020),
<https://winlink.org/sites/default/files/a_winlink_digital_mode_performance_comparison_based_on_the_ionis_sim_hf_vhf_channel_simulator_-_july_5_2020_0.pdf>;
the SEAPAC 2025 VARA FM slides confirm the FM audio paths,
<https://seapac.org/workshop-presentations_files/2025/SEAPAC%202025%20VARA%20FM%20SETUP%20(3).pdf>.

![Audio bands](../docs/hs/images/bands.svg)

## 8. Where it is weak

Everything below is known and measured, not guessed.

- **No radio has carried it.** Every number is from the channel simulator (§5) or the simulated air (§9). Real
  transmitters add things the simulator does not model: PA compression and intermodulation, AGC pumping, audio-chain
  ripple, phase noise. The modulator limits its own peaks to 3.2 × RMS (a 10.1 dB crest factor, measured on the WAV
  output of every mode), and all the results include that clipping; a linear PA must still be run about 10 dB below
  its peak power for the average, as for VARA and any OFDM mode.
- **Flutter.** CCIR flutter (10 Hz Doppler) caps HS at about 1.45 kbit/s: the channel moves faster than the pilot
  lattice can follow, and only QPSK-1/4 and MFSK work there.
- **Poor HF fading at the top.** On the CCIR poor channel the curve is flat at 6–7.7 kbit/s above 20 dB and does not
  climb with SNR: the estimate error, not the noise, limits it.
- **FM's top modes need a strong signal.** 1024QAM needs 32–40 dB CNR, a full-quieting signal; NFM's 1024QAM-8/9
  never got below 1 % codeword loss (§6.2 note ³).
- **"Best mode in hindsight".** §6 shows the best mode at each point; the real link picks from the SNR report with a
  3 dB margin (§2) and will sit a step lower at times.
- **10 frames per point.** About ±10 % between neighbouring points; a dip is a frame or two.
- **Weak-signal floor.** −6 dB (MFSK8-1/4x2, 66 bit/s); below that, VARA HF's 18 bit/s FSK and FT8-class modes win.
- **Multi-user (§9).** The simulated air has every station hearing every other (no hidden stations); its stations do
  not drift in clock during a run; FM mixing of two carriers is a sum of audio, without FM's capture effect. The
  ordered turns collide while stations first meet (0–6 overlapped transmissions of 16–48 in the sweep), never after.
  Two stations that collide with frames of the same length cannot tell, and both draw again.
- **Sender id is 8 bits.** Two stations whose 16-bit link ids map to the same 1–255 header id share a turn.
- **IP was proven with socket pairs, not a TUN device** (§11): creating a TUN interface needs root, which the test
  machine did not give. AX25Net's own TUN code is the path for real use.
- **AX.25 timers must suit HS.** T1 has to cover the longest HS frame twice plus the turnaround (20 s for 8 s frames,
  §11); AX.25's default 3 s retransmits everything and snowballs.
- **The sound-card path (unlimited_hs_modem -d) is untested on hardware.** It builds on Unlimited's own audio and PTT
  layer, which is tested, but not with HS.

## 9. Many stations on one channel

Every frame carries its own Costas sync, so a receiver finds each station's timing, frequency offset, clock error and
level afresh for each frame: nothing is carried over from the station before. Two stations 113 Hz apart, 135 ppm
apart and 8 dB apart decode back to back (`stations_back_to_back_each_with_its_own_offset_clock_and_level`). Taking
turns is the stations' job, and **synchronization** is what makes it work: every listener hears the same frame end at
the same instant, so they can all count the same slots from it.

```mermaid
flowchart LR
    A[audio in] --> B[StreamReceiver]
    B --> C{"header heard?<br/>(Costas + header decode)"}
    C -- yes --> D["NAV: busy until the frame's end<br/>(length from the header)"]
    C -- yes --> E["sender id<br/>(header seq byte)"]
    B --> F["energy detector<br/>(6 dB over the noise floor)"]
    D --> G((DCD))
    F --> G
    G --> H[ChannelAccess]
    E --> H
    R["link reports:<br/>who hears whom"] --> H
    H -->|key up| T[transmitter]
```

- **DCD** is busy while the band holds energy 6 dB above the noise floor (a 20th percentile of 20 ms blocks heard while
  free), and also **from a frame's header to its end**: the header gives the frame's length, so a listener knows how long
  the channel stays taken even through a fade (802.11's NAV). `dcd_holds_through_a_fade_until_the_frame_ends`.
- **The sender id** travels in the header's sequence byte (1..255), so it is known when the header decodes, before
  the frame is over. Link reports (§10) say which stations each station hears.
- **Ordered turns** (`--access ordered`, the default): after a frame from station L ends, every station computes the
  same rotation — the active ids in order, starting after L. Station k of the rotation keys up in slot k (slot = 200
  ms ≥ TX delay + 100 ms, so slot k+1 always hears slot k), slots with nothing to send pass empty, and the last
  sender comes last, so the station it addressed answers first. Stations nobody has reported hearing yet
  (newcomers) draw a random slot in a newcomer region (doubling on each try); the region follows the ordered slots,
  except once per cycle of the rotation (the last sender was the highest id) when it comes first, so a newcomer
  cannot starve on a busy channel. When the last sender is unknown — a collision, or nothing heard yet — every station
  falls back to a random slotted backoff (`--access slotted` is that alone).
- **A collision is noticed** by its sender when the channel is still busy the instant its own frame ends (sooner
  than anyone could answer): it then does not trust the rotation either.

```mermaid
stateDiagram-v2
    [*] --> Busy: DCD (energy or NAV)
    Busy --> Free: DCD drops (frame end)
    Free --> Ordered: last sender known and this station registered
    Free --> Newcomer: last sender known, not registered yet
    Free --> Random: last sender unknown (collision) for 1 s
    Ordered --> Keyed: slot = position in rotation
    Newcomer --> Keyed: random newcomer slot
    Random --> Keyed: random slot 0..cw-1
    Ordered --> Busy: another station keys first
    Newcomer --> Busy
    Random --> Busy
    Keyed --> Busy: transmit (own audio muted)
```

**Measured** with `unlimited_hs_air` (`hs/src/air.cpp`): N stations, each with its own mistuning (+42, −71, +13, −28 Hz
…), sound-card clock (+80, −55, +20, −95 ppm …) and level (0, −8, +5, −3 dB …), on one SSB channel at 20 dB; every
receiver hears the sum of the others plus its own noise and decodes it with the streaming receiver; a keyed station
hears nothing. 8 frames of 400 bytes (16QAM-1/2, 1.66 s) per station, **all queued at once** (the worst case), three
seeds each:

| Access | Stations | Overlapped (3 seeds) | Delivered | Net bit/s heard by all (mean) |
|---|---|---|---|---|
| ALOHA (no listening) | 2 | 48 of 48 (16, 16, 16) | 0 % | 0 |
| ALOHA (no listening) | 3 | 72 of 72 (24, 24, 24) | 0 % | 0 |
| ALOHA (no listening) | 4 | 96 of 96 (32, 32, 32) | 0 % | 0 |
| ALOHA (no listening) | 6 | 144 of 144 (48, 48, 48) | 0 % | 0 |
| KISS p-persistent (p = 0.25) | 2 | 16 of 48 (8, 4, 4) | 67 % | 1,115 |
| KISS p-persistent (p = 0.25) | 3 | 37 of 72 (13, 12, 12) | 58 % | 993 |
| KISS p-persistent (p = 0.25) | 4 | 68 of 96 (25, 20, 23) | 40 % | 730 |
| KISS p-persistent (p = 0.25) | 6 | 128 of 144 (41, 43, 44) | 21 % | 381 |
| random slotted backoff | 2 | 4 of 48 (0, 0, 4) | 92 % | 1,361 |
| random slotted backoff | 3 | 28 of 72 (6, 10, 12) | 65 % | 1,117 |
| random slotted backoff | 4 | 39 of 96 (14, 9, 16) | 64 % | 1,091 |
| random slotted backoff | 6 | 55 of 144 (20, 18, 17) | 68 % | 1,099 |
| **ordered turns** | 2 | 6 of 48 (0, 2, 4) | 88 % | 1,168 |
| **ordered turns** | 3 | 16 of 72 (4, 6, 6) | 80 % | 1,234 |
| **ordered turns** | 4 | 0 of 96 (0, 0, 0) | 100 % | 1,436 |
| **ordered turns** | 6 | 4 of 144 (2, 0, 2) | 98 % | 1,403 |

"Overlapped": transmissions that shared air time with another. "Delivered": (frame, receiver) pairs decoded with
every codeword good. Not one frame decoded "ok" with a payload nobody sent (false frames: 0 in every run). The ordered
turns' overlaps all happen while the stations first meet; once each has been heard and reported, none — doubling the
frames per station adds no overlap. With only two stations there is little to order and the random backoff does as
well (its 2-station runs happened to start cleanly); from three stations up the ordered turns deliver the most, and
with four or six they deliver 98–100 % while random backoff stays near 65 % and KISS p-persistence falls to 21 %.
Net bit/s is low next to §6 because these are short 1.66 s frames of 16QAM-1/2 with 200 ms slots and a 100 ms TX
delay between them, chosen to make the contention hard, not to be fast.

![Four stations on one channel](../docs/hs/images/multiuser.svg)

## 10. The KISS modem

`unlimited_hs_modem` is a KISS TNC: any AX.25 program that speaks KISS (Direwolf's clients, AX25Net, Linux `kissattach`
through `--pty`) uses HS as its radio.

```mermaid
flowchart TB
    subgraph host["the computer"]
      APP["TCP/IP application"] --> IP["IP router (AX25Net)"]
      APP2["AX.25 sessions, node, gateway (AX25Net / AX25Toolkit)"]
      IP --> APP2
    end
    APP2 -- "KISS over TCP :8001 or a pty" --> M["unlimited_hs_modem"]
    subgraph M2["unlimited_hs_modem"]
      Q["queue of AX.25 frames"] --> PK["pack: link report + length-prefixed frames"]
      PK --> MOD["Modulator: mode from the peers' reports"]
      RX["StreamReceiver"] --> UP["unpack: frames before the first bad codeword"]
      ACC["ChannelAccess (ordered turns)"]
    end
    M --> Q
    MOD -- "audio + PTT" --> RADIO["radio (sound card) or unlimited_hs_airhub"]
    RADIO --> RX
    UP -- KISS --> APP2
```

- **Framing.** Every AX.25 frame waiting goes into one HS frame (up to `--max-seconds`, 8 s) as length-prefixed
  records, after a small **link report**: the sender's id and, for each station it hears, the SNR it hears it at. A
  frame that loses a codeword still delivers the AX.25 frames before it.
- **Link adaptation per peer.** A station picks its mode from how the others hear *it* (their reports), the worst of
  the stations heard in the last 120 s, with the 3 dB margin; with no report yet it uses how it hears them less 10 dB. So an
  asymmetric path (one side 8 dB weaker) gets a mode each side can decode.
- **KISS commands.** TXDELAY, P and SLOTTIME are honoured (the slot is never shorter than TX delay + 100 ms).
- **Radio.** A sound card and PTT (`-d`, `--input`, `--output`, `--ptt …`, Unlimited's audio layer), or the simulated
  air of `unlimited_hs_airhub` (`--air host:port`): a real-time hub that mixes every station's audio with its own
  frequency offset and level, adds noise, and paces blocks of 20 ms in lockstep.

## 11. AX.25 and TCP/IP over HS (AX25Net)

[AX25Net](https://github.com/solariun/AX25Net) (built on AX25Toolkit) runs unchanged on top of the KISS modem.
`hs/integration/ax25net_link.py` builds the whole chain on one machine and checks it end to end:

```mermaid
sequenceDiagram
    participant C as TCP client
    participant W as ax25net W1AW
    participant MA as hs_modem A
    participant Air as airhub (SSB, 25 dB)
    participant MB as hs_modem B
    participant N as ax25net N0CALL
    participant S as TCP echo server
    C->>W: connect 127.0.0.1:forward port
    W->>MA: KISS: SABM
    MA->>Air: HS frame (report + SABM)
    Air->>MB: audio (+42 Hz, noise)
    MB->>N: KISS: SABM
    N->>MB: UA
    MB->>Air: HS frame (B's turn: answers first)
    Air->>MA: audio (-71 Hz, -8 dB)
    MA->>W: UA
    N->>S: TCP connect (gateway service)
    C->>W: bytes
    W->>MA: I frames (window 7, paclen 1024)
    MA->>Air: one HS frame, up to 8 s
    Air->>MB: audio
    MB->>N: I frames
    N->>S: bytes
    S->>N: echo
    N->>MB: RR + I frames
    MB->>Air: HS frame
    Air->>MA: audio
    MA->>W: I frames
    W->>C: echo, byte for byte
```

Results (SSB profile, 25 dB, `--mode auto`, ordered access):

| Check | Result |
|---|---|
| 1. AX.25 connect W1AW → N0CALL, node prompt back | OK in 2.9 s |
| 2. TCP → AX.25 → HS → AX.25 → TCP echo server and back, 4,000 bytes | byte for byte |
| 3. that echo's rate | 1,549 bit/s each way at once (3,097 bit/s on the channel) |
| 4. one-way bulk, 30,000 bytes into a TCP sink | 5,291 bit/s of TCP payload |
| 5. IPv4 over AX.25 (AX25Net IP router), ICMP echo of 500 bytes | 10 of 10 replies, mean round trip 4.3 s |
| HS frames on the air | 31 from each modem for all five checks |

The TCP rates are well under HS's raw rate because AX.25 is a stop-and-wait protocol at heart: a window of 7 frames
of 1,024 bytes, then the acknowledgement has to cross the channel back, each crossing costing a TX delay, a turn and
an HS frame of its own. One-way bulk (5.3 kbit/s) is the closest to the modem's rate. The first version of this run
took 44 s to connect: B answered in 64QAM assuming the path back was as good as the one it heard, but B is 8 dB weaker
at A; with no report from a peer yet, the modem now assumes the path back is 10 dB worse.

AX.25 settings that suit HS: **T1 ≥ 2 × the longest HS frame + the turnaround** (20 s for 8 s frames: with AX.25's
3 s the sender retransmits while its first frame is still on the air and the queue snowballs), paclen 1024, window 7,
and a link speed hint near HS's real rate (20,000) so AX25Net paces sensibly. IP runs over AX.25 UI frames (PID 0xCC)
with AX25Net's IP router; the test joins two routers through socket pairs because a TUN interface needs root
(`make hs_ax25net` builds `bin/unlimited_hs_ax25net_ip`).

## 12. Running it

```bash
make hs            # bin/unlimited_hs_tx, _rx, _channel, _bench, _air, _airhub, _figures, _modem, _radio
make hs_test       # the 32 tests
make hs_bench      # the full benchmark (about 20 minutes on 8 cores); BENCH_ARGS="--quick" for a short one
make hs_docs       # the figures of this README, into docs/hs/images/
```

A round trip through a simulated radio:

```bash
bin/unlimited_hs_tx --profile ssb --mode 8 --random 4000 --out tx.wav
bin/unlimited_hs_channel tx.wav rx.wav --preset moderate --snr 24 --cfo 37 --ppm 40
bin/unlimited_hs_rx --profile ssb rx.wav --out data.bin
```

`unlimited_hs_tx` splits the input (`--in FILE` or `--random N`) into frames of about `--frame-seconds` (5) with
`--gap` (0.5 s) of silence between them; `--list` prints every profile and mode. `unlimited_hs_rx` prints one line per
frame: mode, sequence number, codewords decoded, frequency offset, clock error and SNR. The benchmark writes
`--csv` and `--markdown` tables; `--quick` uses 4 dB steps and 3 frames per point.

Several stations on one channel, in simulation (prints who keyed up when, and who heard what):

```bash
bin/unlimited_hs_air --stations 4 --snr 20 --frames 8 --access ordered     # or slotted, persistent, aloha
```

The KISS modem, on the simulated air (two terminals' worth; any KISS client connects to 8001 / 8002):

```bash
bin/unlimited_hs_airhub --profile ssb --snr 25 &
bin/unlimited_hs_modem --air 127.0.0.1:8100 --kiss 127.0.0.1:8001 --name A &
bin/unlimited_hs_modem --air 127.0.0.1:8100 --kiss 127.0.0.1:8002 --name B &
```

or on a radio: `bin/unlimited_hs_modem --profile ssb -d --ptt …` (the sound-card and PTT options of
`unlimited_modem`). AX.25 and TCP/IP end to end, with an AX25Net checkout built next to this one:

```bash
make hs_ax25net && hs/integration/ax25net_link.py
```

### 12.1 On a radio: the on-air test

`unlimited_hs_radio` sends a known test pattern through a real sound card and radio and checks every byte that
comes back. `hs/integration/on_air_test.sh` runs the whole procedure for SSB, NFM and WFM in one go.

```bash
make bin/unlimited_hs_radio bin/unlimited_hs_channel
hs/integration/on_air_test.sh --call N0CALL --dry-run            # rehearsal, no radio: files and the channel simulator
bin/unlimited_hs_radio --list-devices                             # find the radio's sound card
hs/integration/on_air_test.sh --call N0CALL -- -d "coreaudio:USB Audio CODEC" \
    --ptt icom --ptt-device /dev/cu.usbserial-110 --cat-rate 115200
```

For each profile the script stops before every step, so the radio can be set up (Enter goes on, `s` skips the step,
`q` stops):

| Step | On the air | What to set |
|---|---|---|
| 1. `levels`, 15 s | nothing | radio on a quiet channel, USB/line receive level so the noise reads −40…−30 dBFS |
| 2. `tune`, 10 s | frames back to back | ALC at zero at the power you want; if the tool says *clipped*, rerun with `--level -3` |
| 3. `tx` the ladder | every mode once, most robust first, `--frame-seconds` (5) each | nothing; it records the input meanwhile |

After step 3, `rx` decodes the recording and checks it. Everything lands in `on_air_<date>_<time>/`:
`<profile>_sent.wav` (the audio sent), `<profile>_heard.wav` (the audio heard), `<profile>_report.md` and `summary.md`.
The report has one row per mode with the frames heard, the codewords good, the bytes checked against the test
content, the bytes **wrong** (0, or there is a bug), the mean SNR, frequency offset and clock error, and the net bit/s
that mode really delivered. The fastest mode with all its codewords good is the speed of that path.

**The test content.** Each frame's payload is `UNLIMITED HS TEST DE <CALL> <profile> <mode> #k` followed by bytes
from a hash of (seed, mode, frame, position), so the receiver knows every byte after that line without being told
(the line itself is printed, not checked). The receiver
needs the same `--seed` (1) as the sender, nothing else: an `rx` on another computer, or on a recording made
anywhere, checks the same way. `rx --input wav:FILE` takes a recording at any sample rate.

**One radio, its own loopback.** The script records the radio's receive audio while it transmits. That only works if
the radio puts something there while it transmits: most radios mute the receiver on TX, and some (with MONITOR on)
send the transmit monitor to the USB audio instead. If `<profile>_heard.wav` is silent, turn MONITOR on, or point
`--input` at a second receiver (an SDR, a handheld) tuned to the same frequency. What a one-radio loopback shows is the
transmit chain (sound card, levels, ALC, clipping, the radio's filters), not a radio channel: its SNR is the ceiling
of that station, and the speeds of §6 still need a second station at a distance.

**Before going on the air.** Every frame carries the callsign as text in its payload. Identify as your licence
requires, use a dummy load for the first `tune`, and check the band plan for the width: SSB needs 359…2609 Hz of
audio (2.25 kHz), NFM 328…3016 Hz inside a 12.5 kHz channel, and WFM 258…5648 Hz of flat audio at 24 kHz, which
needs a 25 kHz channel and a flat (data-port, no pre-emphasis) audio path where wide data is allowed. Keying never
lasts longer than 60 s, and Ctrl-C stops between frames with the radio unkeyed.

The rehearsal (`--dry-run --frame-seconds 3`) on 2026-12-08: SSB through moderate CCIR fading at 26 dB, NFM and
WFM through the simulator's FM links, every profile with +37 Hz and 40 ppm. Every codeword that passed its CRC
matched the test content byte for byte (0 wrong), and the fastest mode with every codeword good was:

| Profile | Fastest clean mode | Net bit/s | Mean SNR |
|---|---|---|---|
| ssb | 64QAM-2/3 | 5,812 | 24 dB (fading) |
| nfm | 256QAM-8/9 | 13,793 | 26 dB |
| wfm | 256QAM-3/4 | 24,733 | 27 dB |

With no channel (the sent WAV decoded as is) every mode of every profile decodes, up to 10,303 (ssb), 17,143 (nfm)
and 36,818 bit/s (wfm) with 3-second frames. A 48 kHz recording decodes the same as an 8 kHz one.

## 13. Files

```
hs/src/modem.hpp, modem.cpp     the frame, the transmitter and the receiver
hs/src/profile.cpp              the profiles, the mode table, layouts, thresholds and the mode recommendation
hs/src/ldpc*.{hpp,cpp}          the QC-LDPC code (vendored from SpeedX)
hs/src/conv.hpp, conv.cpp       the header's K=7 convolutional code and Viterbi decoder
hs/src/dsp.hpp, dsp.cpp         FFT, CRCs, the portable random generator, FIR design
hs/src/channel.hpp, channel.cpp the channel simulator
hs/src/stream.hpp, stream.cpp   the streaming receiver, DCD with NAV, channel access (ordered, slotted, persistent)
hs/src/air.hpp, air.cpp         several stations on one simulated channel
hs/src/link.hpp, link.cpp       KISS framing, AX.25 frames in an HS frame, the link report
hs/tools/                       unlimited_hs_tx, _rx, _channel, _bench, _air, _airhub, _figures, unlimited_hs_modem,
                                unlimited_hs_radio (the on-air test)
hs/tests/hs_tests.cpp           the tests (make hs_test)
hs/integration/                 AX.25 and TCP/IP over HS with AX25Net (ax25net_link.py, ax25net_ip.cpp);
                                on_air_test.sh, the on-air test on a real radio (§12.1)
docs/hs/                        the measured data (bench_ssb.csv, bench_fm.csv) and the figures (images/)
```

Strict C++11, no third-party code. The specification is [`spec.md` §15](../spec.md#15-unlimited-hs-the-multi-tone-modem).
