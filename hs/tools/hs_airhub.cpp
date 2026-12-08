// ============================================================================
//  Unlimited HS - the high-speed multi-tone modem.  SPDX-License-Identifier: MIT
// ----------------------------------------------------------------------------
//  File:   hs/tools/hs_airhub.cpp  -  unlimited_hs_airhub
//
//  A pretend radio channel, in real time, for several unlimited_hs_modem
//  processes on one machine (protocol in hs_net.hpp).  Every block it sends
//  each modem what its receiver hears: the other modems' transmissions of the
//  block before, each through its own mistuning (a Hilbert-transform
//  frequency shift) and level, plus white noise at --snr (2500 Hz, for a
//  0 dB station).  A keyed modem hears nothing of itself.
// ============================================================================
#include <poll.h>
#include <signal.h>
#include <sys/time.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <thread>

#include "../src/modem.hpp"
#include "hs_cli.hpp"
#include "hs_net.hpp"

using namespace unlimited::hs;

namespace {

volatile sig_atomic_t g_stop = 0;
void on_signal(int) { g_stop = 1; }

// x -> Re{ (x + j H{x}) e^{j 2 pi f n / fs} }: a frequency shift of a real signal, block by block.
class Shifter {
public:
    Shifter(double f, double fs) : w_(2 * kPi * f / fs), ph_(0), h_(kTaps), hist_(kTaps, 0.0), pos_(0) {
        const int m = kTaps / 2;
        for (int k = 0; k < kTaps; ++k) {
            const int n = k - m;
            const double win = 0.42 - 0.5 * std::cos(2 * kPi * k / (kTaps - 1)) + 0.08 * std::cos(4 * kPi * k / (kTaps - 1));
            h_[static_cast<std::size_t>(k)] = (n % 2 != 0) ? win * 2.0 / (kPi * n) : 0.0;
        }
    }
    float run(float x) {
        hist_[pos_] = x;
        double q = 0;
        std::size_t j = pos_;
        for (int k = 0; k < kTaps; ++k) {
            q += h_[static_cast<std::size_t>(k)] * hist_[j];
            j = j == 0 ? kTaps - 1 : j - 1;
        }
        const double i = hist_[(pos_ + kTaps - kTaps / 2) % kTaps];
        pos_ = (pos_ + 1) % kTaps;
        const double y = i * std::cos(ph_) - q * std::sin(ph_);
        ph_ += w_;
        if (ph_ > kPi) ph_ -= 2 * kPi;
        if (ph_ < -kPi) ph_ += 2 * kPi;
        return static_cast<float>(y);
    }

private:
    static const int kTaps = 101;
    double w_, ph_;
    std::vector<double> h_, hist_;
    std::size_t pos_;
};

struct Client {
    int fd;
    std::string name;
    int index;
    double cfo, gain_db;
    Shifter* shift;
    std::vector<float> tx;  // its transmission of the last block, through its path
    bool keyed;
};

}  // namespace

int main(int argc, char** argv) {
    std::vector<std::string> flags;
    Args a(argc, argv, flags);
    if (a.has("help")) {
        std::fprintf(stderr,
                     "usage: unlimited_hs_airhub [--profile ssb|nfm|wfm] [--listen 127.0.0.1:8100] [--snr DB]\n"
                     "       [--block-ms 20] [--station CFO_HZ,GAIN_DB ...in join order, e.g. --stations 42,0:-71,-8:13,5]\n");
        return 2;
    }
    const Profile* p = find_profile(a.str("profile", "ssb"));
    if (!p) {
        std::fprintf(stderr, "unknown profile\n");
        return 2;
    }
    std::string host;
    int port = 0;
    if (!net::split_host_port(a.str("listen", "127.0.0.1:8100"), host, port)) {
        std::fprintf(stderr, "bad --listen\n");
        return 2;
    }
    const double snr = a.num("snr", 25);
    const int B = static_cast<int>(a.num("block-ms", 20) * p->fs / 1000);
    // per join order: mistuning and level
    std::vector<std::pair<double, double> > paths;
    {
        std::string s = a.str("stations", "42,0:-71,-8:13,5:-28,-3:95,-12:-110,2:60,-6:-5,8");
        std::size_t at = 0;
        while (at < s.size()) {
            std::size_t e = s.find(':', at);
            if (e == std::string::npos) e = s.size();
            const std::string one = s.substr(at, e - at);
            const std::size_t c = one.find(',');
            paths.push_back(std::make_pair(std::atof(one.c_str()), c == std::string::npos ? 0.0 : std::atof(one.c_str() + c + 1)));
            at = e + 1;
        }
    }
    std::string err;
    const int lfd = net::listen_tcp(host, port, err);
    if (lfd < 0) {
        std::fprintf(stderr, "unlimited_hs_airhub: %s\n", err.c_str());
        return 1;
    }
    ::signal(SIGINT, on_signal);
    ::signal(SIGTERM, on_signal);
    ::signal(SIGPIPE, SIG_IGN);
    const double sig = p->tx_rms * p->tx_rms;
    const double sigma = std::sqrt(sig / std::pow(10.0, snr / 10) * (p->fs / 2.0) / 2500.0);
    std::fprintf(stderr, "unlimited_hs_airhub: %s, %d Hz, %d-sample blocks, SNR %.1f dB, listening on %s:%d\n", p->name, p->fs, B, snr,
                 host.c_str(), port);

    std::vector<Client> cl;
    int joined = 0;
    Rng rng(12345);
    std::vector<float> rx(static_cast<std::size_t>(B)), in(static_cast<std::size_t>(B));
    const std::chrono::microseconds tick(static_cast<long long>(1e6 * B / p->fs));
    std::chrono::steady_clock::time_point next = std::chrono::steady_clock::now();
    long long blocks = 0;
    while (!g_stop) {
        // new stations
        for (;;) {
            const int fd = ::accept(lfd, 0, 0);
            if (fd < 0) break;
            int fl = ::fcntl(fd, F_GETFL, 0);
            ::fcntl(fd, F_SETFL, fl & ~O_NONBLOCK);
            net::set_nodelay(fd);
            timeval tv = {2, 0};
            ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
            std::string line;
            if (!net::read_line(fd, line) || line.compare(0, 7, "HSAIR1 ") != 0) {
                ::close(fd);
                continue;
            }
            Client c;
            c.fd = fd;
            c.name = line.substr(7);
            c.index = joined++;
            const std::pair<double, double> pa = paths[static_cast<std::size_t>(c.index) % paths.size()];
            c.cfo = pa.first;
            c.gain_db = pa.second;
            c.shift = new Shifter(c.cfo, p->fs);
            c.tx.assign(static_cast<std::size_t>(B), 0.0f);
            c.keyed = false;
            const std::string hello = "HSAIR1 " + std::to_string(p->fs) + " " + std::to_string(B) + " " + std::to_string(c.index) + "\n";
            if (!net::write_all(fd, hello.data(), hello.size())) {
                ::close(fd);
                delete c.shift;
                continue;
            }
            std::fprintf(stderr, "station %d \"%s\" joined: %+.0f Hz, %+.0f dB\n", c.index, c.name.c_str(), c.cfo, c.gain_db);
            cl.push_back(c);
        }
        // every station hears the others' last block, plus its own noise
        for (std::size_t i = 0; i < cl.size(); ++i) {
            for (int k = 0; k < B; ++k) rx[static_cast<std::size_t>(k)] = static_cast<float>(sigma * rng.gauss());
            for (std::size_t j = 0; j < cl.size(); ++j)
                if (j != i)
                    for (int k = 0; k < B; ++k) rx[static_cast<std::size_t>(k)] += cl[j].tx[static_cast<std::size_t>(k)];
            if (!net::write_all(cl[i].fd, &rx[0], rx.size() * sizeof(float))) cl[i].fd = -cl[i].fd - 1;
        }
        // and answers with what it sends now
        for (std::size_t i = 0; i < cl.size(); ++i) {
            if (cl[i].fd < 0) continue;
            if (!net::read_all(cl[i].fd, &in[0], in.size() * sizeof(float))) {
                cl[i].fd = -cl[i].fd - 1;
                continue;
            }
            const float g = static_cast<float>(std::pow(10.0, cl[i].gain_db / 20));
            bool on = false;
            for (int k = 0; k < B; ++k) {
                if (in[static_cast<std::size_t>(k)] != 0.0f) on = true;
                cl[i].tx[static_cast<std::size_t>(k)] = g * cl[i].shift->run(in[static_cast<std::size_t>(k)]);
            }
            if (on != cl[i].keyed)
                std::fprintf(stderr, "%9.2f s  station %d \"%s\" %s\n", static_cast<double>(blocks) * B / p->fs, cl[i].index,
                             cl[i].name.c_str(), on ? "on the air" : "off");
            cl[i].keyed = on;
        }
        for (std::size_t i = 0; i < cl.size();)
            if (cl[i].fd < 0) {
                std::fprintf(stderr, "station %d \"%s\" left\n", cl[i].index, cl[i].name.c_str());
                ::close(-cl[i].fd - 1);
                delete cl[i].shift;
                cl.erase(cl.begin() + static_cast<long>(i));
            } else {
                ++i;
            }
        ++blocks;
        next += tick;
        const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
        if (next > now)
            std::this_thread::sleep_until(next);
        else if (now - next > std::chrono::seconds(1))
            next = now;  // fell behind (a slow modem): do not race to catch up
    }
    for (std::size_t i = 0; i < cl.size(); ++i) ::close(cl[i].fd);
    ::close(lfd);
    return 0;
}
