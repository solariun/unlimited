// ============================================================================
//  Unlimited HS - the high-speed multi-tone modem.  SPDX-License-Identifier: MIT
// ----------------------------------------------------------------------------
//  File:   hs/tools/hs_net.hpp
//
//  Small POSIX socket helpers for unlimited_hs_modem and unlimited_hs_airhub,
//  and the air hub's protocol:
//
//    client -> hub   "HSAIR1 <name>\n"
//    hub -> client   "HSAIR1 <fs> <block> <index>\n"
//    then, every block (real time, paced by the hub):
//      hub -> client  <block> float32 little-endian samples: what the client's receiver hears
//      client -> hub  <block> float32 samples: what it transmits (zeros when not keyed)
//    The hub mixes every other client's transmission of the block before
//    (through that client's mistuning and level) and adds the noise.
// ============================================================================
#ifndef UNLIMITED_HS_NET_HPP
#define UNLIMITED_HS_NET_HPP

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace unlimited {
namespace hs {
namespace net {

inline bool split_host_port(const std::string& s, std::string& host, int& port) {
    const std::size_t c = s.rfind(':');
    if (c == std::string::npos) {
        host = "127.0.0.1";
        port = std::atoi(s.c_str());
    } else {
        host = s.substr(0, c);
        port = std::atoi(s.c_str() + c + 1);
    }
    return port > 0 && port < 65536;
}

inline void set_nonblock(int fd) { ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL, 0) | O_NONBLOCK); }

inline void set_nodelay(int fd) {
    int one = 1;
    ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
}

inline int listen_tcp(const std::string& host, int port, std::string& err) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        err = std::strerror(errno);
        return -1;
    }
    int one = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in a;
    std::memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(static_cast<std::uint16_t>(port));
    if (::inet_pton(AF_INET, host.c_str(), &a.sin_addr) != 1) {
        err = "bad address " + host;
        ::close(fd);
        return -1;
    }
    if (::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) < 0 || ::listen(fd, 16) < 0) {
        err = std::string(std::strerror(errno)) + " (" + host + ":" + std::to_string(port) + ")";
        ::close(fd);
        return -1;
    }
    set_nonblock(fd);
    return fd;
}

inline int connect_tcp(const std::string& host, int port, std::string& err) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a;
    std::memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(static_cast<std::uint16_t>(port));
    if (::inet_pton(AF_INET, host.c_str(), &a.sin_addr) != 1 || ::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) < 0) {
        err = std::string(std::strerror(errno)) + " (" + host + ":" + std::to_string(port) + ")";
        ::close(fd);
        return -1;
    }
    set_nodelay(fd);
    return fd;
}

// Blocking, whole buffer; false on error or EOF.
inline bool write_all(int fd, const void* p, std::size_t n) {
    const char* c = static_cast<const char*>(p);
    while (n > 0) {
        const ssize_t w = ::send(fd, c, n, 0);
        if (w < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        if (w <= 0) return false;
        c += w;
        n -= static_cast<std::size_t>(w);
    }
    return true;
}

inline bool read_all(int fd, void* p, std::size_t n) {
    char* c = static_cast<char*>(p);
    while (n > 0) {
        const ssize_t r = ::recv(fd, c, n, 0);
        if (r < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        if (r <= 0) return false;
        c += r;
        n -= static_cast<std::size_t>(r);
    }
    return true;
}

inline bool read_line(int fd, std::string& line) {
    line.clear();
    char c;
    while (line.size() < 256) {
        const ssize_t r = ::recv(fd, &c, 1, 0);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return false;
        if (c == '\n') return true;
        line += c;
    }
    return false;
}

}  // namespace net
}  // namespace hs
}  // namespace unlimited

#endif
