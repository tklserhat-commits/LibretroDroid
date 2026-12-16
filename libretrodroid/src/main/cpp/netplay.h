// Minimal two-player LAN transport for RETRO_ENVIRONMENT_SET_NETPACKET_INTERFACE. GPLv3.
#ifndef LIBRETRODROID_NETPLAY_H
#define LIBRETRODROID_NETPLAY_H

#include <atomic>
#include <memory>
#include <string>
#include <vector>
#include "../../libretro-common/include/libretro.h"

namespace libretrodroid {

// Not thread safe: every method must be called from the emulation thread (or under coreLock).
class Netplay {
public:
    static Netplay& get();
    void setInterface(const retro_netpacket_callback* callbacks);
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

    retro_netpacket_callback cb{};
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
