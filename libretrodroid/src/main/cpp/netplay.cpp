// Minimal two-player LAN transport for RETRO_ENVIRONMENT_SET_NETPACKET_INTERFACE. GPLv3.
#include "netplay.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <dlfcn.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <thread>

namespace libretrodroid {

namespace {

constexpr uint16_t PORT = 55436;
constexpr char MAGIC[6] = {'A', 'L', 'N', 'P', '1', '\n'};
constexpr size_t MAX_PACKET = 65536;
constexpr size_t MAX_QUEUED = 4 * 1024 * 1024;

void prepare(int fd) {
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
}

bool isPrivate(uint32_t hostOrder) {
    return (hostOrder >> 24) == 10 || (hostOrder >> 24) == 127 ||
           (hostOrder >> 20) == 0xAC1 || (hostOrder >> 16) == 0xC0A8;
}

int openListener() {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(PORT);
    if (bind(fd, (sockaddr*) &addr, sizeof(addr)) < 0 || listen(fd, 2) < 0) {
        close(fd);
        return -1;
    }
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    return fd;
}

std::vector<uint32_t> candidates() {
    std::vector<uint32_t> result;
    if (const char* forced = getenv("ALPHA_NETPLAY_TEST_IP")) {
        return { ntohl(inet_addr(forced)) };
    }
    ifaddrs* list = nullptr;
    // getifaddrs only exists from Android 7 (API 24); minSdk is 21, so resolve it at runtime.
    auto getAddrs = (int (*)(ifaddrs**)) dlsym(RTLD_DEFAULT, "getifaddrs");
    auto freeAddrs = (void (*)(ifaddrs*)) dlsym(RTLD_DEFAULT, "freeifaddrs");
    if (!getAddrs || !freeAddrs || getAddrs(&list) != 0) return result;
    for (auto* it = list; it; it = it->ifa_next) {
        if (!it->ifa_addr || it->ifa_addr->sa_family != AF_INET) continue;
        if (!(it->ifa_flags & IFF_UP) || (it->ifa_flags & IFF_LOOPBACK)) continue;
        uint32_t own = ntohl(((sockaddr_in*) it->ifa_addr)->sin_addr.s_addr);
        if (!isPrivate(own)) continue;
        for (uint32_t i = 1; i < 255; i++) {
            uint32_t ip = (own & 0xFFFFFF00u) | i;
            if (ip != own) result.push_back(ip);
        }
    }
    freeAddrs(list);
    return result;
}

// Connects to all candidates in parallel; returns the first one that answers with MAGIC.
int findHost(const std::atomic<bool>& cancel) {
    std::vector<pollfd> fds;
    for (uint32_t ip : candidates()) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) break;
        prepare(fd);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(PORT);
        addr.sin_addr.s_addr = htonl(ip);
        if (connect(fd, (sockaddr*) &addr, sizeof(addr)) == 0 || errno == EINPROGRESS) {
            fds.push_back({fd, POLLIN, 0});
        } else {
            close(fd);
        }
    }
    int found = -1;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (found < 0 && !cancel && !fds.empty() && std::chrono::steady_clock::now() < deadline) {
        if (poll(fds.data(), fds.size(), 100) <= 0) continue;
        for (auto& p : fds) {
            if (p.fd < 0 || !p.revents) continue;
            char buf[sizeof(MAGIC)];
            ssize_t n = recv(p.fd, buf, sizeof(buf), MSG_PEEK);
            if (n == (ssize_t) sizeof(buf) && memcmp(buf, MAGIC, sizeof(buf)) == 0) {
                recv(p.fd, buf, sizeof(buf), 0);
                found = p.fd;
                p.fd = -1;
                break;
            }
            if (n > 0 && n < (ssize_t) sizeof(buf)) continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) continue;
            close(p.fd);
            p.fd = -1;
        }
    }
    for (auto& p : fds) if (p.fd >= 0) close(p.fd);
    return found;
}

} // namespace

Netplay::Search::~Search() {
    int left = fd.exchange(-1);
    if (left >= 0) close(left);
}

std::atomic<int> Netplay::status{0};

Netplay& Netplay::get() {
    static Netplay instance;
    return instance;
}

void Netplay::setInterface(const netpacket::callbacks* callbacks) {
    shutdown();
    available = callbacks != nullptr && callbacks->start && callbacks->receive;
    cb = available ? *callbacks : netpacket::callbacks{};
}

void Netplay::sendFn(int, const void* buf, size_t len, uint16_t) {
    Netplay& self = get();
    if (self.peer < 0) return;
    if (buf && len > 0 && len <= MAX_PACKET && self.out.size() < MAX_QUEUED) {
        uint32_t header = htonl((uint32_t) len);
        auto* h = (const uint8_t*) &header;
        self.out.insert(self.out.end(), h, h + 4);
        self.out.insert(self.out.end(), (const uint8_t*) buf, (const uint8_t*) buf + len);
    }
    self.flush();
}

void Netplay::pollFn() {
    get().pump();
}

void Netplay::flush() {
    while (peer >= 0 && !out.empty()) {
        ssize_t n = send(peer, out.data(), out.size(), MSG_NOSIGNAL);
        if (n <= 0) return;  // a dead peer is detected in pump()
        out.erase(out.begin(), out.begin() + n);
    }
}

void Netplay::dropPeer() {
    if (peer < 0) return;
    close(peer);
    peer = -1;
    in.clear();
    out.clear();
    if (current == "host") {
        if (cb.disconnected) cb.disconnected(1);
    } else if (started) {
        started = false;
        if (cb.stop) cb.stop();
    }
}

void Netplay::pump() {
    if (peer < 0) return;
    flush();
    uint8_t buf[4096];
    bool dead = false;
    while (in.size() < MAX_QUEUED) {
        ssize_t n = recv(peer, buf, sizeof(buf), 0);
        if (n > 0) { in.insert(in.end(), buf, buf + n); continue; }
        if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) dead = true;
        break;
    }
    while (in.size() >= 4) {
        uint32_t len;
        memcpy(&len, in.data(), 4);
        len = ntohl(len);
        if (len == 0 || len > MAX_PACKET) { dead = true; break; }
        if (in.size() < 4 + (size_t) len) break;
        // Remove the frame first: receive() may re-enter pump() through pollFn().
        std::vector<uint8_t> packet(in.begin() + 4, in.begin() + 4 + len);
        in.erase(in.begin(), in.begin() + 4 + len);
        cb.receive(packet.data(), packet.size(), current == "host" ? 1 : 0);
    }
    if (dead) dropPeer();
}

void Netplay::startSearch() {
    search = std::make_shared<Search>();
    std::thread([s = search]() {
        int fd = findHost(s->cancel);
        if (fd >= 0) s->fd.store(fd);
    }).detach();
}

void Netplay::shutdown() {
    if (search) { search->cancel = true; search = nullptr; }
    dropPeer();
    if (listener >= 0) { close(listener); listener = -1; }
    if (started) {
        started = false;
        if (cb.stop) cb.stop();
    }
    current = "off";
    retryFrames = 0;
    status = 0;
}

void Netplay::tick(const std::string& mode) {
    if (!available) return;
    if (mode != current) {
        shutdown();
        current = (mode == "host" || mode == "join") ? mode : "off";
    }
    if (current == "off") return;

    if (current == "host") {
        if (listener < 0) {
            if (retryFrames-- > 0) return;
            listener = openListener();
            if (listener < 0) { retryFrames = 120; return; }
            started = true;
            cb.start(0, &Netplay::sendFn, &Netplay::pollFn);
        }
        sockaddr_in from{};
        socklen_t fromLen = sizeof(from);
        int fd = accept(listener, (sockaddr*) &from, &fromLen);
        if (fd >= 0) {
            if (peer >= 0 || !isPrivate(ntohl(from.sin_addr.s_addr))) {
                close(fd);
            } else {
                prepare(fd);
                if (send(fd, MAGIC, sizeof(MAGIC), MSG_NOSIGNAL) == (ssize_t) sizeof(MAGIC)
                    && (!cb.connected || cb.connected(1))) {
                    peer = fd;
                } else {
                    close(fd);
                }
            }
        }
    } else if (peer < 0) {
        if (search && search->fd.load() >= 0) {
            peer = search->fd.exchange(-1);
            search = nullptr;
            started = true;
            cb.start(1, &Netplay::sendFn, &Netplay::pollFn);
        } else if (retryFrames-- <= 0) {
            if (search) search->cancel = true;
            startSearch();
            retryFrames = 300;
        }
    }

    pump();
    if (started && cb.poll) cb.poll();
    status = peer >= 0 ? 3 : (current == "host" ? (listener >= 0 ? 1 : 0) : 2);
}

}
