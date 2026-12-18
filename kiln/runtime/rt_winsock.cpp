// PocketKiln - Winsock (wsock32 / ws2_32) on the host's own sockets
// SPDX-License-Identifier: MIT
//
// A Windows SOCKET here is the host's file descriptor. Addresses (sockaddr_in) have the same layout on Windows and
// Linux; what differs is translated: socket option numbers and some of their values, fd_set (a count and a list on
// Windows) for select, error codes (WSAE*, per thread), and the host lookups, whose results are built in game memory.
// Only IPv4 is offered, as Winsock 1.1 games expect.
#include "rt_host.h"
#include "platform.h"
#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <map>
#include <mutex>
#include <string>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include <vector>

namespace krt {

#define A(n) arg(c, n)

static const uint32_t INVALID = 0xFFFFFFFFu;      // INVALID_SOCKET, and SOCKET_ERROR (-1)
static thread_local int t_err = 0;                // WSAGetLastError

static int wsa_from_errno(int e) {
    switch (e) {
    case EWOULDBLOCK: return 10035;               // WSAEWOULDBLOCK (EAGAIN is the same on Linux)
    case EINPROGRESS: return 10035;               // a non-blocking connect: WSAEWOULDBLOCK on Windows
    case EALREADY: return 10037;
    case ENOTSOCK: case EBADF: return 10038;
    case EDESTADDRREQ: return 10039;
    case EMSGSIZE: return 10040;
    case EPROTOTYPE: return 10041;
    case ENOPROTOOPT: return 10042;
    case EPROTONOSUPPORT: return 10043;
    case EOPNOTSUPP: return 10045;
    case EAFNOSUPPORT: return 10047;
    case EADDRINUSE: return 10048;
    case EADDRNOTAVAIL: return 10049;
    case ENETDOWN: return 10050;
    case ENETUNREACH: return 10051;
    case ECONNABORTED: return 10053;
    case ECONNRESET: case EPIPE: return 10054;
    case ENOBUFS: return 10055;
    case EISCONN: return 10056;
    case ENOTCONN: return 10057;
    case ETIMEDOUT: return 10060;
    case ECONNREFUSED: return 10061;
    case EHOSTUNREACH: return 10065;
    case EINTR: return 10004;
    case EACCES: return 10013;
    case EFAULT: return 10014;
    case EMFILE: return 10024;
    default: return 10022;                        // WSAEINVAL
    }
}
static void fail(KCpu* c, int n) { t_err = wsa_from_errno(errno); ret(c, n, INVALID); }
static void done(KCpu* c, int n, uint32_t v) { t_err = 0; ret(c, n, v); }

// sockaddr_in in game memory -> the host's (only AF_INET)
static bool host_addr(uint32_t p, uint32_t len, sockaddr_in& a) {
    if (!p || len < 8) return false;
    memset(&a, 0, sizeof a);
    if (rd16(p) != 2) return false;               // AF_INET (2 on both)
    a.sin_family = AF_INET;
    memcpy(&a.sin_port, KMEM + p + 2, 2);
    memcpy(&a.sin_addr, KMEM + p + 4, 4);
    return true;
}
// the host's sockaddr -> game memory (addr, *addrlen)
static void game_addr(const sockaddr_in& a, uint32_t p, uint32_t lenp) {
    if (!p) return;
    uint8_t out[16] = {};
    out[0] = 2;
    memcpy(out + 2, &a.sin_port, 2);
    memcpy(out + 4, &a.sin_addr, 4);
    uint32_t room = lenp ? rd32(lenp) : 16;
    memcpy(KMEM + p, out, room < 16 ? room : 16);
    if (lenp) wr32(lenp, 16);
}

static void WSAStartup(KCpu* c) {
    uint32_t p = A(1);
    if (p) { memset(KMEM + p, 0, 400); wr16(p, 0x0202); wr16(p + 2, 0x0202); gputs(p + 4, "PocketKiln"); wr16(p + 390, 1024); }
    ret(c, 2, 0);
}
static void WSACleanup(KCpu* c) { ret(c, 0, 0); }
static void WSAGetLastError(KCpu* c) { ret(c, 0, (uint32_t)t_err); }
static void WSASetLastError(KCpu* c) { t_err = (int)A(0); ret(c, 1, 0); }

// ------------------------------------------------------------------ WSAAsyncSelect
// A socket given to WSAAsyncSelect is non-blocking, and what happens to it comes as window messages (wParam the
// socket, lParam the event and an error code). As on Windows, FD_READ / FD_ACCEPT come again only once the game
// has read / accepted, and FD_WRITE once at first and again only after a send would have blocked.
enum : uint32_t { FD_READ_ = 1, FD_WRITE_ = 2, FD_OOB_ = 4, FD_ACCEPT_ = 8, FD_CONNECT_ = 16, FD_CLOSE_ = 32 };
struct AsyncSock { uint32_t hwnd = 0, msg = 0, events = 0; bool read_sent = false, write_sent = false, close_sent = false, connecting = false; };
static std::map<int, AsyncSock> g_async;
static std::mutex g_async_mu;
static void async_rearm(int fd, uint32_t ev) {   // the game read (FD_READ / FD_ACCEPT) or a send blocked (FD_WRITE)
    std::lock_guard<std::mutex> lk(g_async_mu);
    auto it = g_async.find(fd);
    if (it == g_async.end()) return;
    if (ev & (FD_READ_ | FD_ACCEPT_)) it->second.read_sent = false;
    if (ev & FD_WRITE_) it->second.write_sent = false;
}
static void async_connecting(int fd) {
    std::lock_guard<std::mutex> lk(g_async_mu);
    auto it = g_async.find(fd);
    if (it != g_async.end()) { it->second.connecting = true; it->second.write_sent = false; }
}
void winsock_async_poll() {
    struct Post { uint32_t hwnd, msg, wp, lp; };
    std::vector<Post> posts;
    {
        std::lock_guard<std::mutex> lk(g_async_mu);
        if (g_async.empty()) return;
        for (auto& entry : g_async) {
            const int fd = entry.first;
            AsyncSock& a = entry.second;
            pollfd p{fd, 0, 0};
            if (a.events & (FD_READ_ | FD_ACCEPT_ | FD_CLOSE_)) p.events |= POLLIN;
            if ((a.events & (FD_WRITE_ | FD_CONNECT_)) && (!a.write_sent || a.connecting)) p.events |= POLLOUT;
            if (!p.events || ::poll(&p, 1, 0) <= 0) continue;
            auto post = [&](uint32_t ev, int err) { posts.push_back({a.hwnd, a.msg, (uint32_t)fd, ev | (uint32_t)err << 16}); };
            if (a.connecting && (p.revents & (POLLOUT | POLLERR | POLLHUP))) {
                int e = 0;
                socklen_t l = sizeof e;
                ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &e, &l);
                a.connecting = false;
                if (a.events & FD_CONNECT_) post(FD_CONNECT_, e ? wsa_from_errno(e) : 0);
                if (e) continue;
            }
            if ((p.revents & POLLOUT) && (a.events & FD_WRITE_) && !a.write_sent) { a.write_sent = true; post(FD_WRITE_, 0); }
            if (p.revents & (POLLIN | POLLERR | POLLHUP)) {
                int listening = 0, type = 0;
                socklen_t l = sizeof listening;
                ::getsockopt(fd, SOL_SOCKET, SO_ACCEPTCONN, &listening, &l);
                l = sizeof type;
                ::getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &l);
                if (listening) {
                    if ((a.events & FD_ACCEPT_) && !a.read_sent) { a.read_sent = true; post(FD_ACCEPT_, 0); }
                    continue;
                }
                bool closed = false;
                if (type == SOCK_STREAM) {
                    char b;
                    ssize_t n = ::recv(fd, &b, 1, MSG_PEEK | MSG_DONTWAIT);
                    closed = n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK);
                }
                if (closed) {
                    if ((a.events & FD_CLOSE_) && !a.close_sent) { a.close_sent = true; post(FD_CLOSE_, 0); }
                } else if ((a.events & FD_READ_) && !a.read_sent) {
                    a.read_sent = true;
                    post(FD_READ_, 0);
                }
            }
        }
    }
    for (auto& p : posts) post_window_message(p.hwnd, p.msg, p.wp, p.lp);
}
// WSAAsyncSelect(s, hWnd, wMsg, lEvent)
static void WSAAsyncSelect(KCpu* c) {
    int fd = (int)A(0);
    uint32_t ev = A(3);
    {
        std::lock_guard<std::mutex> lk(g_async_mu);
        if (!ev) g_async.erase(fd);
        else {
            AsyncSock a;
            a.hwnd = A(1); a.msg = A(2); a.events = ev;
            g_async[fd] = a;
        }
    }
    int fl = fcntl(fd, F_GETFL);
    if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0) { fail(c, 4); return; }
    done(c, 4, 0);
}

static void socket_(KCpu* c) {
    int af = (int)A(0), type = (int)A(1), proto = (int)A(2);
    if (af != 2) { t_err = 10047; ret(c, 3, INVALID); return; }
    if (type != SOCK_STREAM && type != SOCK_DGRAM) { t_err = 10044; ret(c, 3, INVALID); return; }
    int fd = ::socket(AF_INET, type | SOCK_CLOEXEC, proto);
    if (fd < 0) { fail(c, 3); return; }
    done(c, 3, (uint32_t)fd);
}
static void closesocket_(KCpu* c) {
    { std::lock_guard<std::mutex> lk(g_async_mu); g_async.erase((int)A(0)); }
    if (::close((int)A(0)) < 0) fail(c, 1); else done(c, 1, 0);
}
static void bind_(KCpu* c) {
    sockaddr_in a;
    if (!host_addr(A(1), A(2), a)) { t_err = 10047; ret(c, 3, INVALID); return; }
    if (::bind((int)A(0), (sockaddr*)&a, sizeof a) < 0) fail(c, 3); else done(c, 3, 0);
}
static void connect_(KCpu* c) {
    sockaddr_in a;
    if (!host_addr(A(1), A(2), a)) { t_err = 10047; ret(c, 3, INVALID); return; }
    if (::connect((int)A(0), (sockaddr*)&a, sizeof a) < 0) {
        if (errno == EINPROGRESS) async_connecting((int)A(0));
        fail(c, 3);
    } else done(c, 3, 0);
}
static void listen_(KCpu* c) { if (::listen((int)A(0), (int)A(1)) < 0) fail(c, 2); else done(c, 2, 0); }
static void accept_(KCpu* c) {
    sockaddr_in a{};
    socklen_t l = sizeof a;
    async_rearm((int)A(0), FD_ACCEPT_);
    int fd = ::accept4((int)A(0), (sockaddr*)&a, &l, SOCK_CLOEXEC);
    if (fd < 0) { fail(c, 3); return; }
    game_addr(a, A(1), A(2));
    done(c, 3, (uint32_t)fd);
}
static int msg_flags(uint32_t f) { return (int)(f & 3) | MSG_NOSIGNAL; }   // MSG_OOB, MSG_PEEK (same values)
static void send_(KCpu* c) {
    ssize_t n = ::send((int)A(0), KMEM + A(1), A(2), msg_flags(A(3)));
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) async_rearm((int)A(0), FD_WRITE_);
    if (n < 0) fail(c, 4); else done(c, 4, (uint32_t)n);
}
static void recv_(KCpu* c) {
    async_rearm((int)A(0), FD_READ_);
    ssize_t n = ::recv((int)A(0), KMEM + A(1), A(2), msg_flags(A(3)) & ~MSG_NOSIGNAL);
    if (n < 0) fail(c, 4); else done(c, 4, (uint32_t)n);
}
static void sendto_(KCpu* c) {
    sockaddr_in a;
    bool to = A(4) && host_addr(A(4), A(5), a);
    ssize_t n = ::sendto((int)A(0), KMEM + A(1), A(2), msg_flags(A(3)), to ? (sockaddr*)&a : nullptr, to ? sizeof a : 0);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) async_rearm((int)A(0), FD_WRITE_);
    if (n < 0) fail(c, 6); else done(c, 6, (uint32_t)n);
}
static void recvfrom_(KCpu* c) {
    sockaddr_in a{};
    socklen_t l = sizeof a;
    async_rearm((int)A(0), FD_READ_);
    ssize_t n = ::recvfrom((int)A(0), KMEM + A(1), A(2), msg_flags(A(3)) & ~MSG_NOSIGNAL, (sockaddr*)&a, &l);
    if (n < 0) { fail(c, 6); return; }
    game_addr(a, A(4), A(5));
    done(c, 6, (uint32_t)n);
}
static void shutdown_(KCpu* c) { if (::shutdown((int)A(0), (int)A(1)) < 0) fail(c, 2); else done(c, 2, 0); }
static void ioctlsocket_(KCpu* c) {
    int fd = (int)A(0);
    uint32_t cmd = A(1), p = A(2);
    if (cmd == 0x8004667Eu) {                     // FIONBIO
        int fl = fcntl(fd, F_GETFL);
        if (fl < 0) { fail(c, 3); return; }
        fl = p && rd32(p) ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK);
        if (fcntl(fd, F_SETFL, fl) < 0) fail(c, 3); else done(c, 3, 0);
    } else if (cmd == 0x4004667Fu) {              // FIONREAD
        int n = 0;
        if (::ioctl(fd, FIONREAD, &n) < 0) { fail(c, 3); return; }
        if (p) wr32(p, (uint32_t)n);
        done(c, 3, 0);
    } else if (cmd == 0x40047307u) {              // SIOCATMARK: no urgent data
        if (p) wr32(p, 1);
        done(c, 3, 0);
    } else {
        t_err = 10022;
        ret(c, 3, INVALID);
    }
}

// Windows socket options -> the host's (level, option); false: not one the host has (taken as done)
static bool host_opt(uint32_t level, uint32_t opt, int& hl, int& ho) {
    if (level == 0xFFFF) {                        // SOL_SOCKET
        hl = SOL_SOCKET;
        switch (opt) {
        case 0x0002: ho = SO_ACCEPTCONN; return true;
        case 0x0004: ho = SO_REUSEADDR; return true;
        case 0x0008: ho = SO_KEEPALIVE; return true;
        case 0x0010: ho = SO_DONTROUTE; return true;
        case 0x0020: ho = SO_BROADCAST; return true;
        case 0x0080: ho = SO_LINGER; return true;
        case 0x0100: ho = SO_OOBINLINE; return true;
        case 0x1001: ho = SO_SNDBUF; return true;
        case 0x1002: ho = SO_RCVBUF; return true;
        case 0x1005: ho = SO_SNDTIMEO; return true;
        case 0x1006: ho = SO_RCVTIMEO; return true;
        case 0x1007: ho = SO_ERROR; return true;
        case 0x1008: ho = SO_TYPE; return true;
        default: return false;                    // SO_DEBUG, SO_DONTLINGER, SO_EXCLUSIVEADDRUSE...
        }
    }
    if (level == 6 && opt == 1) { hl = IPPROTO_TCP; ho = TCP_NODELAY; return true; }
    return false;
}
static void setsockopt_(KCpu* c) {
    int fd = (int)A(0), hl, ho;
    uint32_t p = A(3), len = A(4);
    if (!host_opt(A(1), A(2), hl, ho)) { done(c, 5, 0); return; }
    int r;
    if (ho == SO_LINGER && hl == SOL_SOCKET) {    // Windows: two u_shorts
        linger l{p ? rd16(p) : 0, p ? rd16(p + 2) : 0};
        r = ::setsockopt(fd, hl, ho, &l, sizeof l);
    } else if ((ho == SO_SNDTIMEO || ho == SO_RCVTIMEO) && hl == SOL_SOCKET) {   // Windows: milliseconds
        uint32_t ms = p ? rd32(p) : 0;
        timeval tv{(time_t)(ms / 1000), (suseconds_t)(ms % 1000 * 1000)};
        r = ::setsockopt(fd, hl, ho, &tv, sizeof tv);
    } else {
        int v = 0;
        if (p && len >= 4) v = (int)rd32(p); else if (p && len >= 1) v = KMEM[p];
        r = ::setsockopt(fd, hl, ho, &v, sizeof v);
    }
    if (r < 0) fail(c, 5); else done(c, 5, 0);
}
static void getsockopt_(KCpu* c) {
    int fd = (int)A(0), hl, ho;
    uint32_t p = A(3), lenp = A(4);
    if (!host_opt(A(1), A(2), hl, ho)) {
        if (p) wr32(p, 0);
        if (lenp) wr32(lenp, 4);
        done(c, 5, 0);
        return;
    }
    if (ho == SO_LINGER && hl == SOL_SOCKET) {
        linger l{};
        socklen_t sl = sizeof l;
        if (::getsockopt(fd, hl, ho, &l, &sl) < 0) { fail(c, 5); return; }
        if (p) { wr16(p, (uint16_t)l.l_onoff); wr16(p + 2, (uint16_t)l.l_linger); }
        if (lenp) wr32(lenp, 4);
        done(c, 5, 0);
        return;
    }
    if ((ho == SO_SNDTIMEO || ho == SO_RCVTIMEO) && hl == SOL_SOCKET) {
        timeval tv{};
        socklen_t sl = sizeof tv;
        if (::getsockopt(fd, hl, ho, &tv, &sl) < 0) { fail(c, 5); return; }
        if (p) wr32(p, (uint32_t)(tv.tv_sec * 1000 + tv.tv_usec / 1000));
        if (lenp) wr32(lenp, 4);
        done(c, 5, 0);
        return;
    }
    int v = 0;
    socklen_t sl = sizeof v;
    if (::getsockopt(fd, hl, ho, &v, &sl) < 0) { fail(c, 5); return; }
    if (ho == SO_ERROR && hl == SOL_SOCKET && v) v = wsa_from_errno(v);
    if (p) wr32(p, (uint32_t)v);
    if (lenp) wr32(lenp, 4);
    done(c, 5, 0);
}
static void sockname(KCpu* c, bool peer) {
    sockaddr_in a{};
    socklen_t l = sizeof a;
    int r = peer ? ::getpeername((int)A(0), (sockaddr*)&a, &l) : ::getsockname((int)A(0), (sockaddr*)&a, &l);
    if (r < 0) { fail(c, 3); return; }
    game_addr(a, A(1), A(2));
    done(c, 3, 0);
}
static void getsockname_(KCpu* c) { sockname(c, false); }
static void getpeername_(KCpu* c) { sockname(c, true); }

// select: Windows fd_set is { u_int count; SOCKET list[64] }; timeval is two 32-bit longs
static void select_(KCpu* c) {
    uint32_t sets[3] = {A(1), A(2), A(3)};
    uint32_t tvp = A(4);
    std::vector<pollfd> fds;
    std::vector<int> owner;                       // fds[i] -> bit 1 read, 2 write, 4 except wanted
    auto add = [&](uint32_t set, int bit) {
        if (!set) return;
        uint32_t n = rd32(set);
        for (uint32_t i = 0; i < n && i < 64; ++i) {
            int fd = (int)rd32(set + 4 + 4 * i);
            size_t k = 0;
            while (k < fds.size() && fds[k].fd != fd) ++k;
            if (k == fds.size()) { fds.push_back({fd, 0, 0}); owner.push_back(0); }
            owner[k] |= bit;
            fds[k].events |= bit == 1 ? POLLIN : bit == 2 ? POLLOUT : POLLPRI;
        }
    };
    add(sets[0], 1); add(sets[1], 2); add(sets[2], 4);
    int ms = tvp ? (int)(rd32(tvp) * 1000 + rd32(tvp + 4) / 1000) : -1;
    int r = fds.empty() ? (ms > 0 ? (usleep((useconds_t)ms * 1000), 0) : 0) : ::poll(fds.data(), fds.size(), ms);
    if (r < 0) { fail(c, 5); return; }
    // the sets now hold only the ready sockets
    uint32_t total = 0;
    for (int bit : {1, 2, 4}) {
        uint32_t set = sets[bit == 1 ? 0 : bit == 2 ? 1 : 2];
        if (!set) continue;
        uint32_t out = 0;
        for (size_t k = 0; k < fds.size(); ++k) {
            if (!(owner[k] & bit)) continue;
            short re = fds[k].revents;
            bool ready = bit == 1 ? (re & (POLLIN | POLLHUP | POLLERR)) != 0
                       : bit == 2 ? (re & POLLOUT) != 0 && !(re & POLLERR)
                                  : (re & (POLLPRI | POLLERR)) != 0;   // a failed connect shows here on Windows
            if (ready && out < 64) wr32(set + 4 + 4 * out++, (uint32_t)fds[k].fd);
        }
        wr32(set, out);
        total += out;
    }
    done(c, 5, total);
}
static void WSAFDIsSet(KCpu* c) {
    uint32_t s = A(0), set = A(1), n = set ? rd32(set) : 0;
    for (uint32_t i = 0; i < n && i < 64; ++i) if (rd32(set + 4 + 4 * i) == s) { ret(c, 2, 1); return; }
    ret(c, 2, 0);
}

static void htonl_(KCpu* c) { ret(c, 1, __builtin_bswap32(A(0))); }
static void htons_(KCpu* c) { ret(c, 1, __builtin_bswap16((uint16_t)A(0))); }
static void inet_addr_(KCpu* c) {
    in_addr a;
    std::string s = gstr(A(0));
    ret(c, 1, inet_aton(s.c_str(), &a) ? a.s_addr : INVALID);
}
static void inet_ntoa_(KCpu* c) {
    static thread_local uint32_t buf = 0;
    if (!buf) buf = galloc(32, true);
    uint32_t a = A(0);
    char s[32];
    snprintf(s, sizeof s, "%u.%u.%u.%u", a & 255, a >> 8 & 255, a >> 16 & 255, a >> 24);
    gputs(buf, s);
    ret(c, 1, buf);
}

// This device's own name, which looks itself up to its network addresses (Wi-Fi first): games find the address
// they're reached at, for hosting, from gethostname + gethostbyname.
static const char* const k_host = "pocketkiln";
static std::vector<uint32_t> own_addresses() {
    std::vector<uint32_t> wifi, other;
    ifaddrs* list = nullptr;
    if (getifaddrs(&list) == 0) {
        for (ifaddrs* i = list; i; i = i->ifa_next) {
            if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || !(i->ifa_flags & IFF_UP) || (i->ifa_flags & IFF_LOOPBACK)) continue;
            uint32_t a = ((sockaddr_in*)i->ifa_addr)->sin_addr.s_addr;
            (strncmp(i->ifa_name, "wlan", 4) == 0 || strncmp(i->ifa_name, "eth", 3) == 0 ? wifi : other).push_back(a);
        }
        freeifaddrs(list);
    }
    wifi.insert(wifi.end(), other.begin(), other.end());
    if (wifi.empty()) wifi.push_back(htonl(INADDR_LOOPBACK));
    return wifi;
}
static void gethostname_(KCpu* c) {
    if (A(1) <= strlen(k_host)) { t_err = 10014; ret(c, 2, INVALID); return; }
    gputs(A(0), k_host);
    done(c, 2, 0);
}
static std::map<std::string, std::string> g_aliases;   // GameConfig::host_aliases (lower-case names)
void winsock_host_aliases(const std::map<std::string, std::string>& a) { g_aliases = a; }

// hostent { char* h_name; char** h_aliases; short h_addrtype, h_length; char** h_addr_list; }, one per thread
static void gethostbyname_(KCpu* c) {
    std::string name = A(0) ? gstr(A(0)) : "";
    std::vector<uint32_t> addrs;
    std::string lookup = name;
    for (auto& ch : lookup) ch = (char)tolower((unsigned char)ch);
    if (auto a = g_aliases.find(lookup); a != g_aliases.end()) {
        if (a->second.empty()) {   // a game's own server that's gone: not found at once, so it goes offline quickly
            log("winsock: %s isn't looked up (its server is gone)", name.c_str());
            t_err = 11001; ret(c, 1, 0); return;
        }
        log("winsock: %s looked up as %s", name.c_str(), a->second.c_str());
        lookup = a->second;
    }
    in_addr literal;
    if (name.empty() || name == k_host) addrs = own_addresses();
    else if (inet_aton(lookup.c_str(), &literal)) addrs.push_back(literal.s_addr);
    else {
        addrinfo hints{}, *res = nullptr;
        hints.ai_family = AF_INET;
        if (getaddrinfo(lookup.c_str(), nullptr, &hints, &res) == 0) {
            for (addrinfo* r = res; r && addrs.size() < 8; r = r->ai_next)
                addrs.push_back(((sockaddr_in*)r->ai_addr)->sin_addr.s_addr);
            freeaddrinfo(res);
        }
    }
    if (addrs.empty()) { t_err = 11001; ret(c, 1, 0); return; }   // WSAHOST_NOT_FOUND
    static thread_local uint32_t mem = 0;
    if (!mem) mem = galloc(512, true);
    if (addrs.size() > 8) addrs.resize(8);
    uint32_t he = mem, nm = mem + 16, aliases = mem + 272, list = mem + 280, data = mem + 320;
    std::string shown = name.empty() ? k_host : name;
    if (shown.size() > 250) shown.resize(250);
    gputs(nm, shown);
    wr32(aliases, 0);
    for (size_t i = 0; i < addrs.size(); ++i) { wr32(data + 4 * (uint32_t)i, addrs[i]); wr32(list + 4 * (uint32_t)i, data + 4 * (uint32_t)i); }
    wr32(list + 4 * (uint32_t)addrs.size(), 0);
    wr32(he, nm); wr32(he + 4, aliases); wr16(he + 8, 2); wr16(he + 10, 4); wr32(he + 12, list);
    done(c, 1, he);
}

// ws2_32 stays offline: in the games here only in-game advert clients use it (SWAT 4's m4d.dll and
// MassiveAdClient.dll, whose servers are long gone, and which crash once they can reach the network). Sockets can't
// be made, and names aren't found; the rest just answers.
static void offline_socket(KCpu* c) { t_err = 10050; ret(c, 3, INVALID); }               // WSAENETDOWN
static void offline_lookup(KCpu* c) { t_err = 11001; ret(c, 1, 0); }

static void register_ws2_offline();
static bool g_ws2_real = false;
void winsock_ws2_sockets(bool on) { g_ws2_real = on; }

void register_winsock() {
    // the games' own networking: real sockets (wsock32 always; ws2_32 when the game's config says so)
    // the two DLLs number inet_addr, inet_ntoa and ioctlsocket differently: Winsock 1.1's wsock32 10, 11, 12;
    // ws2_32 11, 12, 10 (games import them by number, and a wrong one pops the wrong number of arguments)
    auto real_sockets = [](const char* d) {
        bool ws1 = strcmp(d, "wsock32.dll") == 0;
        struct { const char* ord; const char* name; HostFn fn; } fns[] = {
            {"#1", "accept", accept_}, {"#2", "bind", bind_}, {"#3", "closesocket", closesocket_}, {"#4", "connect", connect_},
            {"#5", "getpeername", getpeername_}, {"#6", "getsockname", getsockname_}, {"#7", "getsockopt", getsockopt_},
            {"#8", "htonl", htonl_}, {"#9", "htons", htons_},
            {ws1 ? "#10" : "#11", "inet_addr", inet_addr_}, {ws1 ? "#11" : "#12", "inet_ntoa", inet_ntoa_},
            {ws1 ? "#12" : "#10", "ioctlsocket", ioctlsocket_}, {"#13", "listen", listen_}, {"#14", "ntohl", htonl_}, {"#15", "ntohs", htons_},
            {"#16", "recv", recv_}, {"#17", "recvfrom", recvfrom_}, {"#18", "select", select_}, {"#19", "send", send_},
            {"#20", "sendto", sendto_}, {"#21", "setsockopt", setsockopt_}, {"#22", "shutdown", shutdown_}, {"#23", "socket", socket_},
            {"#52", "gethostbyname", gethostbyname_}, {"#57", "gethostname", gethostname_},
            {"#101", "WSAAsyncSelect", WSAAsyncSelect},
            {"#111", "WSAGetLastError", WSAGetLastError}, {"#112", "WSASetLastError", WSASetLastError},
            {"#115", "WSAStartup", WSAStartup}, {"#116", "WSACleanup", WSACleanup}, {"#151", "__WSAFDIsSet", WSAFDIsSet},
        };
        for (auto& f : fns) { reg_import(d, f.ord, f.fn); reg_import(d, f.name, f.fn); }
    };
    if (g_ws2_real) {
        real_sockets("ws2_32.dll");
        log("ws2_32: real sockets");
    } else register_ws2_offline();
    real_sockets("wsock32.dll");
    {
        const char* d = "wsock32.dll";
        // lookups only the editor uses: nothing found
        struct { const char* n; int args; } none[] = {{"#51", 3}, {"gethostbyaddr", 3}, {"#55", 2}, {"getservbyname", 2},
                                                      {"#53", 1}, {"getprotobyname", 1}};
        for (auto& x : none) reg_import_stub(d, x.n, x.args, 0);
    }
}

static void register_ws2_offline() {
    for (const char* n : {"#23", "socket"}) reg_import("ws2_32.dll", n, offline_socket);
    for (const char* n : {"#52", "gethostbyname"}) reg_import("ws2_32.dll", n, offline_lookup);
    struct { const char* ord; const char* name; HostFn fn; } ws2[] = {
        {"#8", "htonl", htonl_}, {"#9", "htons", htons_}, {"#11", "inet_addr", inet_addr_}, {"#12", "inet_ntoa", inet_ntoa_},
        {"#14", "ntohl", htonl_}, {"#15", "ntohs", htons_}, {"#57", "gethostname", gethostname_},
        {"#111", "WSAGetLastError", WSAGetLastError}, {"#112", "WSASetLastError", WSASetLastError},
        {"#115", "WSAStartup", WSAStartup}, {"#116", "WSACleanup", WSACleanup}, {"#151", "__WSAFDIsSet", WSAFDIsSet},
    };
    for (auto& f : ws2) { reg_import("ws2_32.dll", f.ord, f.fn); reg_import("ws2_32.dll", f.name, f.fn); }
    // (no socket is ever made through ws2_32, so its socket calls only fail): ordinal, name, arguments, value
    static const struct { const char* ord; const char* name; int args; uint32_t v; } fails[] = {
        {"#1", "accept", 3, INVALID}, {"#2", "bind", 3, INVALID}, {"#3", "closesocket", 1, 0}, {"#4", "connect", 3, INVALID},
        {"#5", "getpeername", 3, INVALID}, {"#6", "getsockname", 3, INVALID}, {"#7", "getsockopt", 5, INVALID},
        {"#10", "ioctlsocket", 3, INVALID}, {"#13", "listen", 2, INVALID}, {"#16", "recv", 4, INVALID}, {"#17", "recvfrom", 6, INVALID},
        {"#18", "select", 5, 0}, {"#19", "send", 4, INVALID}, {"#20", "sendto", 6, INVALID}, {"#21", "setsockopt", 5, INVALID},
        {"#22", "shutdown", 2, INVALID},
        // name lookups: offline (WSAHOST_NOT_FOUND)
        {"getaddrinfo", "getaddrinfo", 4, 11001}, {"freeaddrinfo", "freeaddrinfo", 1, 0}, {"getnameinfo", "getnameinfo", 7, 11001},
    };
    for (auto& f : fails) { reg_import_stub("ws2_32.dll", f.ord, f.args, f.v); reg_import_stub("ws2_32.dll", f.name, f.args, f.v); }
}

#undef A

} // namespace krt
