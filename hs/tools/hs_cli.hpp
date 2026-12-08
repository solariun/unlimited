// ============================================================================
//  Unlimited HS - the high-speed multi-tone modem.  SPDX-License-Identifier: MIT
// ----------------------------------------------------------------------------
//  File:   hs/tools/hs_cli.hpp
//
//  Tiny shared helpers of the hs programs: option parsing and WAV I/O.
// ============================================================================
#ifndef UNLIMITED_HS_CLI_HPP
#define UNLIMITED_HS_CLI_HPP

#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>

#include "wav.hpp"

namespace unlimited {
namespace hs {

// --name value / --flag ; positional arguments kept in order.
struct Args {
    std::map<std::string, std::string> opt;
    std::vector<std::string> pos;
    Args(int argc, char** argv, const std::vector<std::string>& flags) {
        for (int i = 1; i < argc; ++i) {
            const std::string a = argv[i];
            if (a.size() > 2 && a[0] == '-' && a[1] == '-') {
                const std::string k = a.substr(2);
                bool flag = false;
                for (std::size_t f = 0; f < flags.size(); ++f)
                    if (flags[f] == k) flag = true;
                if (flag || i + 1 >= argc)
                    opt[k] = "1";
                else
                    opt[k] = argv[++i];
            } else {
                pos.push_back(a);
            }
        }
    }
    bool has(const std::string& k) const { return opt.count(k) != 0; }
    std::string str(const std::string& k, const std::string& d) const { return has(k) ? opt.find(k)->second : d; }
    double num(const std::string& k, double d) const { return has(k) ? std::atof(opt.find(k)->second.c_str()) : d; }
};

inline bool load_wav(const std::string& path, std::vector<float>& s, int& rate) {
    std::uint32_t r = 0;
    std::string err;
    if (!wav::read_wav(path, s, r, err)) {
        std::fprintf(stderr, "%s: %s\n", path.c_str(), err.c_str());
        return false;
    }
    rate = static_cast<int>(r);
    return true;
}

inline bool save_wav(const std::string& path, const std::vector<float>& s, int rate) {
    std::string err;
    std::vector<float> c(s);
    for (std::size_t i = 0; i < c.size(); ++i) c[i] = c[i] > 1.0f ? 1.0f : (c[i] < -1.0f ? -1.0f : c[i]);
    if (!wav::write_wav(path, c, static_cast<std::uint32_t>(rate), err)) {
        std::fprintf(stderr, "%s: %s\n", path.c_str(), err.c_str());
        return false;
    }
    return true;
}

}  // namespace hs
}  // namespace unlimited

#endif
