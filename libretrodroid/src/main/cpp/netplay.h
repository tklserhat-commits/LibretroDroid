// Minimal two-player LAN transport for RETRO_ENVIRONMENT_SET_NETPACKET_INTERFACE. GPLv3.
#ifndef LIBRETRODROID_NETPLAY_H
#define LIBRETRODROID_NETPLAY_H

#include <atomic>
#include <memory>
#include <string>
#include <vector>
#include <cstdint>

namespace libretrodroid {

// The bundled libretro.h predates the final netpacket API (env 78), so it is declared here.
namespace netpacket {
constexpr unsigned ENV_SET_INTERFACE = 78;
typedef void (*send_t)(int flags, const void* buf, size_t len, uint16_t client_id);
typedef void (*poll_receive_t)();
struct callbacks {
    void (*start)(uint16_t client_id, send_t send_fn, poll_receive_t poll_receive_fn);
    void (*receive)(const void* buf, size_t len, uint16_t client_id);
    void (*stop)(void);
    void (*poll)(void);
    bool (*connected)(uint16_t client_id);
    void (*disconnected)(uint16_t client_id);
    const char* protocol_version;
};
}

// Not thread safe: every method must be called from the emulation thread (or under coreLock).
class Netplay {
public:
    // 0 = off, 1 = hosting and waiting, 2 = searching for a host, 3 = connected. Safe from any thread.
    static std::atomic<int> status;
    static Netplay& get();
    void setInterface(const netpacket::callbacks* callbacks);
    // Call once per frame with "off", "host" or "join".
    void tick(const std::string& mode);
    // Must be called before the core is unloaded.
    void shutdown();
    bool isConnected() const { return peer >= 0; }

private:
    struct Search {
        std::atomic<bool> cancel{false};
        std::atomic<int> fd{-1};
        ~Search();
    };

    static void sendFn(int flags, const void* buf, size_t len, uint16_t clientId);
    static void pollFn();
    void pump();
    void flush();
    void dropPeer();
    void startSearch();

    netpacket::callbacks cb{};
    bool available = false;
    bool started = false;
    std::string current = "off";
    int listener = -1;
    int peer = -1;
    std::vector<uint8_t> in, out;
    std::shared_ptr<Search> search;
    int retryFrames = 0;
};

}
#endif
