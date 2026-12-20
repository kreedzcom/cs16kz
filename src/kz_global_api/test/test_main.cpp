#include <cstdio>
#include "kz_playback_buttons.h"
static_assert(kz_playback_without_use(0, 32) == 0);
static_assert(kz_playback_without_use(32, 32) == 0);
static_assert(kz_playback_without_use(34, 32) == 2);
static_assert(kz_playback_without_use(7, 32) == 7);
#include "kz_publish_replay.h"
#include <fstream>
#include "kz_worker_queue.h"
#include <cstdlib>
#include <future>
#include "kz_ws_protocol.h"
#include "kz_run_state.h"
#include "kz_player.h"
#include "kz_upload_attempts.h"

static_assert(!kz_run_accepts_events(KzRunState::Finalizing));
static_assert(!kz_run_can_pause(KzRunState::Finalizing, true));
static_assert(!kz_run_accepts_events(KzRunState::Idle));
static_assert(kz_run_accepts_events(KzRunState::Recording));
static_assert(!kz_run_accepts_events(KzRunState::Paused));
static_assert(!kz_run_can_pause(KzRunState::Recording, false));
static_assert(kz_run_can_pause(KzRunState::Recording, true));
static_assert(!kz_run_can_pause(KzRunState::Paused, true));

static_assert(!kz_ws_valid_boolean(-1));
static_assert(kz_ws_valid_boolean(0));
static_assert(kz_ws_valid_boolean(1));
static_assert(kz_ws_replay_ack_is_playable(false, -1));
static_assert(kz_ws_replay_ack_is_playable(true, 1));
static_assert(!kz_ws_replay_ack_is_playable(true, 0));
static_assert(kz_ws_matches_ack(WSMsgOut::ADD_RECORD, WSMsgIn::RECORD_ACK));
static_assert(!kz_ws_matches_ack(WSMsgOut::ADD_RECORD, WSMsgIn::FILE_ACK));
static_assert(kz_ws_matches_ack(WSMsgOut::WANT_MAP_INFO, WSMsgIn::MAP_INFO));
static_assert(!kz_ws_matches_ack(WSMsgOut::MAP_CHANGE, WSMsgIn::MAP_INFO));
static_assert(!kz_ws_matches_ack(WSMsgOut::WANT_MAP_INFO, WSMsgIn::GET_REPLAY_ACK));

extern int run_path_validate_tests(void);
extern int run_krp_validate_tests(void);
extern int run_replay_uid_tests(void);

static int test_player_presence()
{
    int failures = 0;
    auto expect = [&](bool ok) { if (!ok) ++failures; };
    player_t player;
    expect(!player.needs_join(1));
    expect(player.disconnect(1).empty());

    std::strcpy(player.steamid, "STEAM_0:1:42");
    std::strcpy(player.steamid_short, "0142");
    std::strcpy(player.nickname, "Runner");
    expect(!player.needs_join(0));
    expect(player.needs_join(1));
    player.joined_epoch = 1;
    player.no_submit.store(true);
    expect(!player.needs_join(1));
    expect(player.needs_join(1, true));
    expect(!player.replaced_by("STEAM_0:1:42"));
    expect(player.replaced_by("STEAM_0:0:5"));
    expect(player.replaced_by(""));

    // Map change followed by repeated drops of the same slot.
    expect(player.disconnect(1) == "STEAM_0:1:42");
    for (int i = 0; i < 10; ++i) expect(player.disconnect(1).empty());
    expect(!player.steamid[0] && !player.nickname[0] && !player.steamid_short[0]);
    expect(!player.no_submit.load() && !player.needs_join(1));

    // A real rejoin is announced again. Only the current socket owns the leave.
    std::strcpy(player.steamid, "STEAM_0:1:42");
    expect(player.needs_join(1));
    player.joined_epoch = 1;
    expect(player.needs_join(2));
    expect(player.disconnect(2).empty());
    expect(!player.needs_join(2));

    std::strcpy(player.steamid, "STEAM_0:0:5");
    expect(player.needs_join(2));
    player.joined_epoch = 2;
    expect(!player.needs_join(2));
    expect(player.disconnect(2) == "STEAM_0:0:5");
    player.is_bot = true;
    expect(!player.needs_join(2));
    expect(player.disconnect(2).empty());
    return failures;
}

static int test_upload_attempts()
{
    KzUploadAttempts attempts;
    const auto now = std::chrono::steady_clock::time_point{};
    const auto first = attempts.start("run", now);
    if (!first || attempts.start("run", now))
    {
        return 1;
    }
    attempts.sent("run", first, now + std::chrono::seconds(30));
    if (attempts.start("run", now + std::chrono::seconds(29)))
    {
        return 1;
    }
    const auto retry = attempts.start("run", now + std::chrono::seconds(30));
    attempts.release("run", first);
    if (!retry || retry == first || !attempts.is_current("run", retry))
    {
        return 1;
    }
    attempts.release("run");
    if (attempts.is_current("run", retry))
    {
        return 1;
    }
    const auto reconnect = attempts.start("run", now);
    attempts.clear();
    return !reconnect || attempts.is_current("run", reconnect);
}

static int test_writer_idle_wake()
{
    using namespace std::chrono_literals;
    KzIdleWake wake;
    std::atomic<bool> has_work{true};
    // Work published while the writer is active must still be seen when it
    // arms the wait. There is no notification to consume in this case.
    wake.notify();
    wake.wait([&] { return has_work.load(); });
    has_work.store(false);

    // Run once for work arriving at the wait boundary and once for shutdown.
    for (const bool stopping : {false, true})
    {
        std::atomic<bool> stop{false};
        std::promise<void> checked_empty;
        auto boundary = checked_empty.get_future();
        auto writer = std::async(std::launch::async, [&] {
            bool first_check = true;
            wake.wait([&] {
                const bool ready = has_work.load() || stop.load();
                if (first_check)
                {
                    first_check = false;
                    checked_empty.set_value();
                }
                return ready;
            });
        });
        if (boundary.wait_for(5s) != std::future_status::ready) std::abort();
        (stopping ? stop : has_work).store(true);
        wake.notify();
        if (writer.wait_for(5s) != std::future_status::ready) std::abort();
        writer.get();
        has_work.store(false);
    }
    return 0;
}

static int test_terminal_retry()
{
    for (const auto initial : {KzRunState::Recording, KzRunState::Paused})
    {
        const int action = initial == KzRunState::Recording ? 1 : 2;
        const int other_action = 3 - action;
        auto state = initial;
        int pending = 0;
        int delivered = 0;
        auto full = [](int) { return false; };
        auto enqueue = [&](int packet) { delivered += packet; return true; };

        if (!kz_accept_terminal(state, pending, action, full) ||
            state != KzRunState::Finalizing ||
            kz_accept_terminal(state, pending, other_action, enqueue) ||
            kz_flush_terminal(state, pending, full) ||
            state != KzRunState::Finalizing || delivered != 0)
        {
            return 1;
        }
        if (!kz_flush_terminal(state, pending, enqueue) ||
            state != KzRunState::Idle || delivered != action ||
            !kz_flush_terminal(state, pending, enqueue) ||
            kz_accept_terminal(state, pending, other_action, enqueue) || delivered != action)
        {
            return 1;
        }
        state = KzRunState::Recording;
        if (!kz_accept_terminal(state, pending, other_action, enqueue) ||
            state != KzRunState::Idle || delivered != 3)
        {
            return 1;
        }
    }
    return 0;
}

int main(void)
{
    int failures = 0;
    KzCaptureIntegrity capture;
    if (capture.incomplete || !capture.mark_incomplete() || capture.mark_incomplete() || !capture.incomplete)
        ++failures;
    capture = {};
    if (capture.incomplete) ++failures;
    const auto target = std::filesystem::temp_directory_path() /
        ("kz-publish-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::ofstream(target) << "old";
    auto write = [](FILE* fp) { return fputs("new", fp) >= 0; };
    if (kz_publish_replay(target, [](FILE*) { return false; }, fclose) ||
        kz_publish_replay(target, write, [](FILE* fp) { fclose(fp); return EOF; }))
        ++failures;
    std::string contents;
    std::ifstream(target) >> contents;
    if (contents != "old" || !kz_publish_replay(target, write, fclose)) ++failures;
    std::ifstream(target) >> contents;
    if (contents != "new") ++failures;
    std::filesystem::remove(target);
    std::filesystem::create_directory(target);
    if (kz_publish_replay(target, write, fclose)) ++failures;
    std::filesystem::remove(target);
    struct Slot {
        int value = 0;
        bool try_push(int item) {
            if (value) return false;
            value = item;
            return true;
        }
    } slot;
    std::mutex mutex;
    std::condition_variable ready;
    std::promise<void> checking;
    auto consumer = std::async(std::launch::async, [&] {
        std::unique_lock<std::mutex> lock(mutex);
        checking.set_value();
        return ready.wait_for(lock, std::chrono::seconds(5), [&] { return slot.value == 1; });
    });
    checking.get_future().wait();
    if (!kz_enqueue_and_wake(slot, mutex, ready, 1) || !consumer.get() ||
        kz_enqueue_and_wake(slot, mutex, ready, 2)) ++failures;
    failures += run_path_validate_tests();
    failures += run_krp_validate_tests();
    failures += run_replay_uid_tests();
    failures += test_player_presence();
    failures += test_upload_attempts();
    failures += test_writer_idle_wake();
    failures += test_terminal_retry();

    if (failures != 0)
    {
        std::fprintf(stderr, "%d test assertion(s) failed\n", failures);
        return 1;
    }

    std::fprintf(stdout, "All tests passed\n");
    return 0;
}
