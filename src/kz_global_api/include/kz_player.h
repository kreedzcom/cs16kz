#ifndef KZ_PLAYER_H
#define KZ_PLAYER_H

#include <atomic>
#include <cstdint>
#include <cstring>
#include <string>

struct player_t {
    char nickname[32]{};
    char steamid[35]{};
    char steamid_short[35]{};
    bool is_bot = false;
    std::atomic<bool> no_submit{false};

    // Game thread only. A new WebSocket must receive its own roster after HELLO.
    uint64_t joined_epoch = 0;

    bool replaced_by(const char* auth) const
    {
        return steamid[0] && std::strcmp(steamid, auth) != 0;
    }

    bool needs_join(uint64_t epoch, bool nickname_changed = false) const
    {
        return !is_bot && steamid[0] && epoch && (joined_epoch != epoch || nickname_changed);
    }

    // Consume the old identity even during intermission or while the socket is down.
    std::string disconnect(uint64_t epoch)
    {
        std::string leaving;
        if (!is_bot && joined_epoch && joined_epoch == epoch) leaving = steamid;

        nickname[0] = steamid[0] = steamid_short[0] = '\0';
        is_bot = false;
        no_submit.store(false, std::memory_order_relaxed);
        joined_epoch = 0;
        return leaving;
    }
};

extern player_t g_players[33];
#endif
