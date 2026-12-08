// ============================================================================
//  Unlimited HS - the high-speed multi-tone modem.  SPDX-License-Identifier: MIT
// ----------------------------------------------------------------------------
//  File:   hs/tools/hs_figures.cpp  -  unlimited_hs_figures (make hs_docs)
//
//  The figures of hs/README.md, drawn from the real modem and the measured
//  data, never by hand:
//    frame.svg          a real frame's cells (FFT of the transmitted audio):
//                       Costas array, reference, header, data with pilots; and
//                       a robust MFSK frame
//    constellations.svg equalized cells the receiver decoded, through channels
//    throughput_ssb.svg net bit/s against SNR (docs/hs/bench_ssb.csv)
//    throughput_fm.svg  net bit/s against CNR (docs/hs/bench_fm.csv)
//    multiuser.svg      four stations on one channel: no listening, random
//                       slotted backoff and ordered turns (air.hpp)
//    bands.svg          the audio bands of the profiles and of VARA
//  usage: unlimited_hs_figures [OUT_DIR docs/hs/images] [DATA_DIR docs/hs]
// ============================================================================
#include <cmath>
#include <cstdio>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "../src/air.hpp"
#include "../src/channel.hpp"
#include "../src/modem.hpp"

using namespace unlimited::hs;

namespace {

// The reference palette (light): text inks, surface, categorical slots in fixed order.
const char* const kText = "#191919";
const char* const kText2 = "#666666";
const char* const kGrid = "#e6e6e6";
const char* const kSurface = "#ffffff";
const char* const kSeries[8] = {"#257de0", "#f47230", "#00b894", "#f2a600", "#ee7fac", "#008a17", "#6a4ce2", "#ec4647"};
const char* const kFont = "font-family=\"-apple-system,Segoe UI,Helvetica,Arial,sans-serif\"";

struct Svg {
    std::ostringstream o;
    int w, h;
    Svg(int W, int H, const std::string& title) : w(W), h(H) {
        o << "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 " << W << " " << H << "\" width=\"" << W << "\" height=\"" << H << "\" "
          << kFont << ">\n<title>" << title << "</title>\n<rect width=\"100%\" height=\"100%\" fill=\"" << kSurface << "\"/>\n";
    }
    void text(double x, double y, const std::string& t, int size = 12, const char* fill = kText, const char* anchor = "start",
              const char* weight = "normal") {
        o << "<text x=\"" << x << "\" y=\"" << y << "\" font-size=\"" << size << "\" fill=\"" << fill << "\" text-anchor=\"" << anchor
          << "\" font-weight=\"" << weight << "\">" << t << "</text>\n";
    }
    void line(double x1, double y1, double x2, double y2, const char* stroke, double wdt = 1, const char* dash = 0) {
        o << "<line x1=\"" << x1 << "\" y1=\"" << y1 << "\" x2=\"" << x2 << "\" y2=\"" << y2 << "\" stroke=\"" << stroke << "\" stroke-width=\"" << wdt
          << "\"" << (dash ? std::string(" stroke-dasharray=\"") + dash + "\"" : std::string()) << "/>\n";
    }
    void rect(double x, double y, double ww, double hh, const std::string& fill, double rx = 0, const char* stroke = 0) {
        o << "<rect x=\"" << x << "\" y=\"" << y << "\" width=\"" << ww << "\" height=\"" << hh << "\" fill=\"" << fill << "\"";
        if (rx > 0) o << " rx=\"" << rx << "\"";
        if (stroke) o << " stroke=\"" << stroke << "\" stroke-width=\"2\"";
        o << "/>\n";
    }
    void circle(double x, double y, double r, const std::string& fill, double op = 1) {
        o << "<circle cx=\"" << x << "\" cy=\"" << y << "\" r=\"" << r << "\" fill=\"" << fill << "\" fill-opacity=\"" << op << "\"/>\n";
    }
    void path(const std::vector<std::pair<double, double> >& pts, const char* stroke, double wdt = 2, const char* dash = 0) {
        if (pts.empty()) return;
        o << "<path fill=\"none\" stroke=\"" << stroke << "\" stroke-width=\"" << wdt << "\" stroke-linejoin=\"round\" stroke-linecap=\"round\"";
        if (dash) o << " stroke-dasharray=\"" << dash << "\"";
        o << " d=\"";
        for (std::size_t i = 0; i < pts.size(); ++i) o << (i ? " L" : "M") << pts[i].first << " " << pts[i].second;
        o << "\"/>\n";
    }
    bool save(const std::string& path) {
        o << "</svg>\n";
        std::ofstream f(path.c_str());
        f << o.str();
        std::printf("wrote %s\n", path.c_str());
        return static_cast<bool>(f);
    }
};

std::string fmt(double v, int prec = 0) {
    char b[32];
    std::snprintf(b, sizeof b, "%.*f", prec, v);
    return b;
}
std::string thousands(double v) {
    const long n = static_cast<long>(v + 0.5);
    std::string s = std::to_string(n), out;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (i && (s.size() - i) % 3 == 0) out += ",";
        out += s[i];
    }
    return out;
}

// sequential ramp (one hue, light -> dark) for cell magnitudes
std::string ramp(double t) {
    t = std::max(0.0, std::min(1.0, t));
    const double r0 = 0xf3, g0 = 0xf7, b0 = 0xfd, r1 = 0x0b, g1 = 0x3d, b1 = 0x91;
    char b[8];
    std::snprintf(b, sizeof b, "#%02x%02x%02x", static_cast<int>(r0 + (r1 - r0) * t), static_cast<int>(g0 + (g1 - g0) * t),
                  static_cast<int>(b0 + (b1 - b0) * t));
    return b;
}

// ---------------------------------------------------------------- frame.svg
void frame_panel(Svg& s, const Profile& p, int mode, std::size_t bytes, double x0, double y0, double W, double H, const std::string& title,
                 int max_symbols) {
    Modulator mod(p);
    std::vector<std::uint8_t> d(bytes);
    Rng r(5);
    for (std::size_t i = 0; i < d.size(); ++i) d[i] = static_cast<std::uint8_t>(r.next());
    std::vector<float> a;
    mod.modulate(mode, d, 1, a);
    const int Ns = p.symbol_len(), N = p.n, C = p.carriers;
    const int S = std::min(max_symbols, static_cast<int>(a.size()) / Ns);
    Fft fft(static_cast<std::size_t>(N));
    std::vector<std::vector<double> > m(static_cast<std::size_t>(S), std::vector<double>(static_cast<std::size_t>(C)));
    double mx = 0;
    for (int k = 0; k < S; ++k) {
        std::vector<Cx> b(static_cast<std::size_t>(N));
        for (int n = 0; n < N; ++n) b[static_cast<std::size_t>(n)] = Cx(a[static_cast<std::size_t>(k * Ns + p.cp + n)], 0);
        fft.transform(b, false);
        for (int c = 0; c < C; ++c) {
            m[static_cast<std::size_t>(k)][static_cast<std::size_t>(c)] = std::abs(b[static_cast<std::size_t>(p.first_bin + c)]);
            mx = std::max(mx, m[static_cast<std::size_t>(k)][static_cast<std::size_t>(c)]);
        }
    }
    s.text(x0, y0 - 10, title, 13, kText, "start", "bold");
    const double cw = W / S, ch = H / C;
    for (int k = 0; k < S; ++k)
        for (int c = 0; c < C; ++c)
            s.rect(x0 + k * cw, y0 + H - (c + 1) * ch, cw + 0.3, ch + 0.3, ramp(m[static_cast<std::size_t>(k)][static_cast<std::size_t>(c)] / mx));
    // regions
    const int P0 = robust_mode(mode) ? 14 : 7, Hh = robust_mode(mode) ? p.header_symbols_robust : p.header_symbols;
    struct Reg {
        int a, b;
        const char* name;
    } regs[] = {{0, P0, robust_mode(mode) ? "Costas x2 (reversed)" : "Costas"}, {P0, P0 + 1, "ref"}, {P0 + 1, P0 + 1 + Hh, "header"},
                {P0 + 1 + Hh, S, robust_mode(mode) ? "data: 8-FSK groups" : "data + scattered pilots"}};
    for (int i = 0; i < 4; ++i) {
        const double xa = x0 + regs[i].a * cw, xb = x0 + std::min(S, regs[i].b) * cw;
        s.line(xa, y0 + H + 4, xa, y0 + H + 14, kText2);
        s.text((xa + xb) / 2, y0 + H + 26, regs[i].name, 11, kText2, "middle");
    }
    s.line(x0 + S * cw, y0 + H + 4, x0 + S * cw, y0 + H + 14, kText2);
    s.text(x0 - 8, y0 + 4, fmt(p.high_hz()) + " Hz", 11, kText2, "end");
    s.text(x0 - 8, y0 + H, fmt(p.low_hz()) + " Hz", 11, kText2, "end");
    s.text(x0 + W, y0 + H + 42, "time: one column per symbol (" + fmt(1000 * p.symbol_seconds(), 1) + " ms); one row per carrier (" +
                                    fmt(p.spacing_hz(), 2) + " Hz)",
           11, kText2, "end");
}

void figure_frame(const std::string& dir) {
    const Profile& p = *find_profile("ssb");
    Svg s(980, 560, "Unlimited HS frames on the SSB profile: the cells of the transmitted audio");
    s.text(20, 26, "Two real SSB frames, as the transmitter sends them (FFT of its audio, symbol by symbol)", 15, kText, "start", "bold");
    frame_panel(s, p, 7, 900, 90, 70, 860, 180, "16QAM-3/4, 900 bytes: every carrier a QAM point; the darkest cells are the pilots (amplitude 4/3)", 60);
    frame_panel(s, p, 1, 60, 90, 330, 860, 180, "MFSK8-1/4 (robust): one tone of 8 on in each group, the FT8 idea on many groups at once", 60);
    s.save(dir + "/frame.svg");
}

// ---------------------------------------------------------- constellations
void figure_constellations(const std::string& dir) {
    const Profile& p = *find_profile("ssb");
    struct Case {
        int mode;
        const char* chan;
        double snr;
        const char* label;
    } cases[] = {{6, "ssb", 20, "16QAM, AWGN + SSB filter, 20 dB"}, {8, "moderate", 30, "64QAM, CCIR moderate fading, 30 dB"},
                 {10, "ssb", 32, "256QAM, AWGN + SSB filter, 32 dB"}};
    Svg s(980, 400, "Equalized cells the receiver decoded");
    s.text(20, 26, "Equalized data cells of frames the receiver decoded (every codeword good), through the channel simulator", 15, kText, "start",
           "bold");
    for (int i = 0; i < 3; ++i) {
        std::vector<std::uint8_t> d(1500);
        Rng r(9 + i);
        for (std::size_t k = 0; k < d.size(); ++k) d[k] = static_cast<std::uint8_t>(r.next());
        std::vector<float> a;
        Modulator(p).modulate(cases[i].mode, d, 1, a);
        std::vector<float> g(4000, 0.0f);
        g.insert(g.end(), a.begin(), a.end());
        g.insert(g.end(), 4000, 0.0f);
        ChannelSpec cs;
        channel_preset(cases[i].chan, cs);
        cs.snr_db = cases[i].snr;
        cs.seed = 3;
        cs.cfo_hz = 23;
        std::vector<Cx> pts;
        RxOptions o;
        o.constellation = &pts;
        const std::vector<RxFrame> fr = Demodulator(p, o).demodulate(apply_channel(g, cs));
        const bool ok = fr.size() == 1 && fr[0].ok;
        const double x0 = 30 + i * 320, y0 = 60, W = 290;
        s.rect(x0, y0, W, W, "#fafafa");
        s.line(x0 + W / 2, y0, x0 + W / 2, y0 + W, kGrid);
        s.line(x0, y0 + W / 2, x0 + W, y0 + W / 2, kGrid);
        const double sc = W / 2 / 1.45;
        for (std::size_t k = 0; k < pts.size() && k < 6000; k += (pts.size() / 6000 + 1)) {
            const double x = x0 + W / 2 + pts[k].real() * sc, y = y0 + W / 2 - pts[k].imag() * sc;
            if (x > x0 && x < x0 + W && y > y0 && y < y0 + W) s.circle(x, y, 1.2, kSeries[0], 0.55);
        }
        s.text(x0 + W / 2, y0 + W + 22, cases[i].label, 12, kText, "middle");
        s.text(x0 + W / 2, y0 + W + 40, ok ? ("decoded: " + fmt(fr[0].n_cw_ok) + "/" + fmt(fr[0].n_cw) + " codewords, SNR " + fmt(fr[0].snr_db, 1) + " dB")
                                           : std::string("not decoded"),
               11, kText2, "middle");
    }
    s.save(dir + "/constellations.svg");
}

// ------------------------------------------------------------ throughput
struct Row {
    std::string profile, channel;
    double snr;
    int mode;
    double bps;
};
std::vector<Row> read_csv(const std::string& path) {
    std::vector<Row> v;
    std::ifstream f(path.c_str());
    std::string line;
    std::getline(f, line);
    while (std::getline(f, line)) {
        std::vector<std::string> c;
        std::stringstream ss(line);
        std::string x;
        while (std::getline(ss, x, ',')) c.push_back(x);
        if (c.size() < 11) continue;
        Row r;
        r.profile = c[0];
        r.channel = c[1];
        r.snr = std::atof(c[2].c_str());
        r.mode = std::atoi(c[3].c_str());
        r.bps = std::atof(c[10].c_str());
        v.push_back(r);
    }
    return v;
}
// best net bit/s per SNR for one channel
std::vector<std::pair<double, double> > best_curve(const std::vector<Row>& rows, const std::string& prof, const std::string& ch) {
    std::map<double, double> m;
    for (std::size_t i = 0; i < rows.size(); ++i)
        if (rows[i].profile == prof && rows[i].channel == ch) m[rows[i].snr] = std::max(m[rows[i].snr], rows[i].bps);
    return std::vector<std::pair<double, double> >(m.begin(), m.end());
}

struct Ref {
    double y;
    std::string label;
};

void line_chart(const std::string& path, const std::string& title, const std::string& xlabel, double xmin, double xmax, double ymax, double ystep,
                const std::vector<std::string>& names, const std::vector<std::vector<std::pair<double, double> > >& curves,
                const std::vector<Ref>& refs, const std::string& note) {
    Svg s(980, 534, title);
    const double L = 80, T = 84, W = 700, H = 360;
    s.text(20, 28, title, 15, kText, "start", "bold");
    s.text(20, 48, note, 12, kText2);
    for (double y = 0; y <= ymax + 1e-9; y += ystep) {
        const double py = T + H - y / ymax * H;
        s.line(L, py, L + W, py, kGrid);
        s.text(L - 8, py + 4, thousands(y), 11, kText2, "end");
    }
    for (double x = xmin; x <= xmax + 1e-9; x += 4) {
        const double px = L + (x - xmin) / (xmax - xmin) * W;
        s.line(px, T + H, px, T + H + 5, kText2);
        s.text(px, T + H + 20, fmt(x), 11, kText2, "middle");
    }
    s.line(L, T + H, L + W, T + H, kText2);
    s.text(L + W / 2, T + H + 42, xlabel, 12, kText2, "middle");
    s.text(L - 8, T - 14, "net bit/s", 12, kText2, "end");
    for (std::size_t i = 0; i < refs.size(); ++i) {
        const double py = T + H - refs[i].y / ymax * H;
        s.line(L, py, L + W, py, kText2, 1.5, "6 4");
        s.text(L + 6, py - 6, refs[i].label, 11, kText2);
    }
    for (std::size_t k = 0; k < curves.size(); ++k) {
        std::vector<std::pair<double, double> > pts;
        for (std::size_t i = 0; i < curves[k].size(); ++i)
            if (curves[k][i].first >= xmin && curves[k][i].first <= xmax)
                pts.push_back(std::make_pair(L + (curves[k][i].first - xmin) / (xmax - xmin) * W, T + H - curves[k][i].second / ymax * H));
        s.path(pts, kSeries[k], 2);
        for (std::size_t i = 0; i < pts.size(); ++i) s.circle(pts[i].first, pts[i].second, 2.5, kSeries[k]);
        // legend (right)
        const double ly = T + 10 + 24 * static_cast<double>(k);
        s.line(L + W + 20, ly, L + W + 44, ly, kSeries[k], 2);
        s.text(L + W + 52, ly + 4, names[k], 12, kText);
    }
    s.save(path);
}

void figure_throughput(const std::string& dir, const std::string& data) {
    const std::vector<Row> ssb = read_csv(data + "/bench_ssb.csv"), fm = read_csv(data + "/bench_fm.csv");
    {
        const char* ch[] = {"ssb", "good", "moderate", "poor", "flutter"};
        const char* nm[] = {"AWGN + SSB filter", "CCIR good", "CCIR moderate", "CCIR poor", "CCIR flutter"};
        std::vector<std::string> names;
        std::vector<std::vector<std::pair<double, double> > > curves;
        for (int i = 0; i < 5; ++i) {
            names.push_back(nm[i]);
            curves.push_back(best_curve(ssb, "ssb", ch[i]));
        }
        std::vector<Ref> refs;
        refs.push_back(Ref{7050, "VARA HF 2300, top level 7,050 bit/s (nominal, WA8LMF table)"});
        line_chart(dir + "/throughput_ssb.svg", "HF SSB: net bit/s of the best mode at each SNR", "SNR in 2,500 Hz (dB)", -8, 36, 12000, 2000,
                   names, curves, refs, "10 frames of ~5 s per point; payload bits that arrived intact / whole airtime. Data: docs/hs/bench_ssb.csv");
    }
    {
        std::vector<std::string> names;
        names.push_back("NFM (mic/speaker)");
        names.push_back("WFM (9600 data port)");
        std::vector<std::vector<std::pair<double, double> > > curves;
        curves.push_back(best_curve(fm, "nfm", "nfm"));
        curves.push_back(best_curve(fm, "wfm", "wfm"));
        std::vector<Ref> refs;
        refs.push_back(Ref{12750, "VARA FM Narrow 12,750 bit/s (nominal)"});
        refs.push_back(Ref{25210, "VARA FM Wide 25,210 bit/s (nominal)"});
        line_chart(dir + "/throughput_fm.svg", "VHF/UHF FM: net bit/s of the best mode at each CNR", "CNR in the receiver's IF bandwidth (dB)", 2,
                   44, 40000, 5000, names, curves, refs,
                   "FM path simulated: emphasis, deviation, limiter, IF filter, discriminator. Data: docs/hs/bench_fm.csv");
    }
}

// ------------------------------------------------------------- multiuser
void figure_multiuser(const std::string& dir) {
    const Profile& p = *find_profile("ssb");
    std::vector<StationSpec> st(4);
    const double cfo[] = {+42, -71, +13, -28}, ppm[] = {+80, -55, +20, -95}, gain[] = {0, -8, +5, -3};
    for (int i = 0; i < 4; ++i) {
        StationSpec& x = st[static_cast<std::size_t>(i)];
        x.name = std::string(1, static_cast<char>('A' + i));
        x.cfo_hz = cfo[i];
        x.clock_ppm = ppm[i];
        x.gain_db = gain[i];
        x.mode = 6;
        x.frames = 5;
        x.bytes = 400;
        x.first_s = 0.15 * i;
    }
    const char* title[3] = {"No listening (ALOHA)", "Random slotted backoff on DCD", "Ordered turns (sender id in the header)"};
    AirResult r[3];
    double tmax = 0;
    for (int panel = 0; panel < 3; ++panel) {
        AirSpec a;
        a.snr_db = 20;
        a.csma = panel > 0;
        a.access.mode = panel == 2 ? AccessOptions::ordered : AccessOptions::slotted;
        a.access.cw = 6;
        a.seed = 2;
        r[panel] = run_air(p, st, a);
        for (std::size_t k = 0; k < r[panel].tx.size(); ++k) tmax = std::max(tmax, r[panel].tx[k].end / static_cast<double>(p.fs));
    }
    tmax = std::ceil(tmax / 5) * 5;
    Svg s(980, 660, "Four stations on one SSB channel");
    s.text(20, 26, "Four stations, 5 frames each, all queued at once on one SSB channel (SNR 20 dB): who was on the air, who heard it", 15, kText,
           "start", "bold");
    for (int panel = 0; panel < 3; ++panel) {
        const double x0 = 120, y0 = 70 + panel * 190, W = 820;
        int heard_all = 0;
        for (std::size_t k = 0; k < r[panel].tx.size(); ++k) {
            bool all = true;
            for (int i = 0; i < 4; ++i)
                if (i != r[panel].tx[k].station && !r[panel].heard[static_cast<std::size_t>(i)][k]) all = false;
            heard_all += all;
        }
        s.text(20, y0 - 8,
               std::string(title[panel]) + ": " + fmt(static_cast<double>(r[panel].collisions)) + " of " + fmt(static_cast<double>(r[panel].tx.size())) +
                   " transmissions overlapped; " + fmt(heard_all) + " heard by every other station",
               13, kText, "start", "bold");
        for (int i = 0; i < 4; ++i) {
            const double y = y0 + 8 + i * 30;
            s.text(x0 - 10, y + 16, std::string("station ") + st[static_cast<std::size_t>(i)].name, 12, kText2, "end");
            s.line(x0, y + 22, x0 + W, y + 22, kGrid);
        }
        for (std::size_t k = 0; k < r[panel].tx.size(); ++k) {
            const double xs = x0 + r[panel].tx[k].start / static_cast<double>(p.fs) / tmax * W,
                         xe = x0 + r[panel].tx[k].end / static_cast<double>(p.fs) / tmax * W;
            bool all = true;
            for (int i = 0; i < 4; ++i)
                if (i != r[panel].tx[k].station && !r[panel].heard[static_cast<std::size_t>(i)][k]) all = false;
            const double y = y0 + 8 + r[panel].tx[k].station * 30;
            s.rect(xs, y + 3, std::max(2.0, xe - xs - 2), 18, all ? kSeries[2] : kSeries[7], 4);
        }
        for (int t = 0; t <= static_cast<int>(tmax); t += 5) {
            const double px = x0 + t / tmax * W;
            s.text(px, y0 + 142, fmt(t) + " s", 10, kText2, "middle");
        }
    }
    const double ly = 640;
    s.rect(120, ly - 11, 24, 12, kSeries[2], 3);
    s.text(150, ly, "heard by every other station", 12, kText);
    s.rect(360, ly - 11, 24, 12, kSeries[7], 3);
    s.text(390, ly, "lost by at least one (overlapped)", 12, kText);
    s.save(dir + "/multiuser.svg");
}

// ------------------------------------------------------------------ bands
void figure_bands(const std::string& dir) {
    Svg s(980, 330, "Audio bands");
    s.text(20, 26, "Audio bands used: Unlimited HS profiles and VARA (VARA's from the cited sources)", 15, kText, "start", "bold");
    const double L = 200, W = 740, fmax = 6000;
    struct B {
        const char* name;
        double lo, hi;
        int color;
    } bands[] = {{"HS ssb: 72 carriers", 0, 0, 0}, {"VARA HF 2300", 0, 0, 1}, {"HS nfm: 86 carriers", 0, 0, 0},
                 {"VARA FM Narrow", 470, 3140, 1}, {"HS wfm: 115 carriers", 0, 0, 0}, {"VARA FM Wide", 280, 5670, 1}};
    const Profile* ps[3] = {find_profile("ssb"), find_profile("nfm"), find_profile("wfm")};
    bands[0].lo = ps[0]->low_hz();
    bands[0].hi = ps[0]->high_hz();
    bands[1].lo = 1500 - 1150;  // 2.3 kHz centred at 1500 Hz
    bands[1].hi = 1500 + 1150;
    bands[2].lo = ps[1]->low_hz();
    bands[2].hi = ps[1]->high_hz();
    bands[4].lo = ps[2]->low_hz();
    bands[4].hi = ps[2]->high_hz();
    for (int i = 0; i < 6; ++i) {
        const double y = 50 + i * 38;
        s.text(L - 10, y + 15, bands[i].name, 12, kText, "end");
        s.rect(L + bands[i].lo / fmax * W, y + 2, (bands[i].hi - bands[i].lo) / fmax * W, 20, kSeries[bands[i].color], 4);
        s.text(L + bands[i].hi / fmax * W + 6, y + 16, fmt(bands[i].lo) + "-" + fmt(bands[i].hi) + " Hz", 11, kText2);
    }
    for (int f = 0; f <= 6000; f += 1000) {
        const double px = L + f / fmax * W;
        s.line(px, 280, px, 286, kText2);
        s.text(px, 300, fmt(f), 11, kText2, "middle");
    }
    s.line(L, 280, L + W, 280, kText2);
    s.text(L + W / 2, 320, "audio frequency (Hz)", 12, kText2, "middle");
    s.save(dir + "/bands.svg");
}

}  // namespace

int main(int argc, char** argv) {
    const std::string dir = argc > 1 ? argv[1] : "docs/hs/images", data = argc > 2 ? argv[2] : "docs/hs";
    figure_frame(dir);
    figure_constellations(dir);
    figure_throughput(dir, data);
    figure_multiuser(dir);
    figure_bands(dir);
    return 0;
}
