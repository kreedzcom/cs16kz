#include "amxxmodule.h"
#include "resdk/mod_rehlds_api.h"

#include "pdata.h"
#include "kz_player.h"
#include "kz_ws.h"
#include "kz_map_whitelist.h"
#include "kz_map_approval_state.h"
#include <optional>
#include <tuple>
#include "kz_util.h"
#include "kz_cvars.h"
#include "kz_replay.h"
#include "kz_storage.h"
#include "kz_natives.h"
#include "kz_path_validate.h"
#include "kz_replay_uid.h"
#include "kz_upload_attempts.h"

#include <algorithm>
#include <chrono>
#include <array>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <ixwebsocket/IXHttpClient.h>
#include <map>
#include <set>
#include <thread>
#include <vector>

extern bool g_initialized;
extern bool g_early_mapchange;
extern float g_wait_after_load;

#define ACK_CHECK_MISSING(X) \
    do { \
        if (!json_object_dotget_value(obj, #X)) { \
            kz_log(&g_ws_log, "[%s] Error: missing %s.", __FUNCTION__, #X); \
            return nullptr; \
        } \
    } while(0)

static const char* kz_json_dot_string(JSON_Object* obj, const char* key)
{
    const char* value = json_object_dotget_string(obj, key);
    return value ? value : "";
}

static KzUploadAttempts g_upload_attempts;

void kz_ws_release_active_upload(const char* local_uid, uint64_t attempt)
{
    g_upload_attempts.release(local_uid, attempt);
}

bool kz_ws_is_active_upload(const ws_upload& upload)
{
    return g_websocket_state.load() == WSState::Connected &&
        g_upload_attempts.is_current(upload.local_uid, upload.id);
}

void kz_ws_wait_for_file_ack(const ws_upload& upload)
{
    g_upload_attempts.sent(upload.local_uid, upload.id,
        std::chrono::steady_clock::now() + std::chrono::seconds(30));
}

void kz_ws_cancel_active_uploads()
{
    g_upload_attempts.clear();
}

size_t kz_ws_active_upload_count()
{
    return g_upload_attempts.size();
}

static std::mutex g_replay_fetch_mtx;
static uint64_t g_download_map_generation = 0; // game thread only
static int64_t g_latest_replay_request_id = 0;
static int64_t g_replay_map_request_floor = 0;
static std::map<std::string, int64_t> g_replay_invalidations; // game thread only
static std::set<std::string> g_replay_fetch_pending;
static std::set<std::string> g_replay_pro_upgrade_failed;
static std::atomic_bool g_session_sync_pending{false};
static std::string g_preferred_replay_uid; // game thread

namespace {
struct ApprovalCheck {
    std::optional<std::string> generation;
    std::chrono::steady_clock::time_point requested;
    int64_t request_id = 0;
};
using BspKey = std::tuple<std::string, std::string, uint32_t>;
std::map<BspKey, ApprovalCheck> approval_checks; // game thread
int64_t next_approval_request = -1;

BspKey approval_key(const KzBsp& bsp)
{
    return {bsp.map, bsp.sha256, bsp.crc32};
}

KzQueueApproval check_pending_approval(const retry_msg& pending)
{
    const auto& request = pending.table == StorageTable::upload_queue ? pending.approval_request : pending.message;
    if (!request) return KzQueueApproval::Retire;
    std::unique_ptr<JSON_Value, decltype(&json_value_free)> parsed(json_parse_string(request->c_str()), json_value_free);
    auto* data = json_object_get_object(json_value_get_object(parsed.get()), "data");
    const auto bsp = kz_map_read_bsp(data);
    const char* generation = json_object_get_string(data, "approval_generation");
    if (bsp.sha256.empty() || !generation || !generation[0]) return KzQueueApproval::Retire;

    auto& check = approval_checks[approval_key(bsp)];
    const auto now = std::chrono::steady_clock::now();
    if (check.generation && now - check.requested < std::chrono::seconds(30))
    {
        return kz_queue_approval(generation, std::string_view(*check.generation));
    }
    if (now - check.requested >= std::chrono::seconds(5))
    {
        check.generation.reset();
        check.requested = now;
        check.request_id = next_approval_request--;
        auto* value = json_value_init_object();
        kz_map_write_bsp(json_value_get_object(value), bsp);
        std::string message;
        kz_ws_build_msg(WSMsgOut::CHECK_MAP_APPROVAL, value, message, check.request_id);
        kz_ws_send_msg(message, check.request_id);
    }
    return KzQueueApproval::Waiting;
}

void reset_global_replays()
{
    g_current_map_info = {};
    g_preferred_replay_uid.clear();
    ++g_download_map_generation;
    g_replay_map_request_floor = g_latest_replay_request_id;
    kz_pb_stop_global();
}
}

static bool kz_ws_map_has_pro_wr(void)
{
    return g_current_map_info.updated && g_current_map_info.szWR_Pro[0] != '\0';
}

std::filesystem::path kz_ws_find_cached_wr(const char* mapname)
{
    const auto dir = kz_map_global_replay_dir(mapname);
    if (dir.empty() || g_preferred_replay_uid.empty()) return {};
    auto file = dir / g_preferred_replay_uid;
    file.replace_extension(KRP_EXT_COMPRESSED);
    std::error_code ec;
    return std::filesystem::is_regular_file(file, ec) ? file : std::filesystem::path{};
}

static void kz_ws_clear_replay_pro_upgrade_failed(const char* mapname)
{
    if (!mapname || !mapname[0])
    {
        g_replay_pro_upgrade_failed.clear();
        return;
    }
    g_replay_pro_upgrade_failed.erase(mapname);
}

struct replay_download_retry
{
    std::string mapname;
    int64_t     timestamp;
    int32_t     retry_count;
};

static std::mutex g_replay_download_retry_mtx;
static std::vector<replay_download_retry> g_replay_download_retries;

static void kz_ws_clear_replay_fetch_pending(const char* mapname)
{
    if (!mapname || !mapname[0])
    {
        return;
    }
    std::lock_guard<std::mutex> lock(g_replay_fetch_mtx);
    g_replay_fetch_pending.erase(mapname);
}

static void kz_ws_clear_all_replay_fetch_pending()
{
    std::lock_guard<std::mutex> lock(g_replay_fetch_mtx);
    g_replay_fetch_pending.clear();
}

static ix::SocketTLSOptions kz_ws_replay_download_tls_options(void)
{
    ix::SocketTLSOptions tls_options;
    tls_options.caFile = std::filesystem::path("cstrike/addons/amxmodx/data/kz_global/cacert.pem").string();
    return tls_options;
}

static void kz_ws_schedule_replay_download_retry(const std::string& mapname)
{
    const int max_retries = kz_api_retries_max ? static_cast<int>(kz_api_retries_max->value) : 4;
    const int delay_sec   = kz_api_retries_delay ? static_cast<int>(kz_api_retries_delay->value) : 5;

    std::lock_guard<std::mutex> lock(g_replay_download_retry_mtx);

    for (auto& entry : g_replay_download_retries)
    {
        if (entry.mapname == mapname)
        {
            entry.retry_count++;
            if (entry.retry_count > max_retries)
            {
                kz_log(&g_ws_log, "[GET_REPLAY] Download retries exhausted for map=%s", mapname.c_str());
                kz_ws_clear_replay_fetch_pending(mapname.c_str());
                g_replay_download_retries.erase(
                    std::remove_if(g_replay_download_retries.begin(), g_replay_download_retries.end(),
                        [&mapname](const replay_download_retry& r) { return r.mapname == mapname; }),
                    g_replay_download_retries.end());
                return;
            }
            auto now = std::chrono::system_clock::now();
            entry.timestamp = std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count() + delay_sec;
            kz_ws_clear_replay_fetch_pending(mapname.c_str());
            return;
        }
    }

    replay_download_retry entry = {};
    entry.mapname     = mapname;
    entry.retry_count = 1;
    auto now = std::chrono::system_clock::now();
    entry.timestamp = std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count() + delay_sec;
    g_replay_download_retries.push_back(std::move(entry));
    kz_ws_clear_replay_fetch_pending(mapname.c_str());
}

static void kz_ws_process_replay_download_retries(void)
{
    if (g_websocket_state.load() != WSState::Connected)
    {
        return;
    }

    const int delay_sec = kz_api_retries_delay ? static_cast<int>(kz_api_retries_delay->value) : 5;
    auto now_ts = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();

    std::vector<std::string> due_maps;
    {
        std::lock_guard<std::mutex> lock(g_replay_download_retry_mtx);
        for (const auto& entry : g_replay_download_retries)
        {
            if (entry.timestamp <= now_ts)
            {
                due_maps.push_back(entry.mapname);
            }
        }
    }

    for (const auto& mapname : due_maps)
    {
        if (!FStrEq(mapname.c_str(), STRING(gpGlobals->mapname)))
        {
            std::lock_guard<std::mutex> lock(g_replay_download_retry_mtx);
            g_replay_download_retries.erase(
                std::remove_if(g_replay_download_retries.begin(), g_replay_download_retries.end(),
                    [&mapname](const replay_download_retry& r) { return r.mapname == mapname; }),
                g_replay_download_retries.end());
            continue;
        }

        if (!kz_ws_find_cached_wr(mapname.c_str()).empty())
        {
            std::lock_guard<std::mutex> lock(g_replay_download_retry_mtx);
            g_replay_download_retries.erase(
                std::remove_if(g_replay_download_retries.begin(), g_replay_download_retries.end(),
                    [&mapname](const replay_download_retry& r) { return r.mapname == mapname; }),
                g_replay_download_retries.end());
            continue;
        }

        kz_ws_try_fetch_replay(mapname.c_str());

        std::lock_guard<std::mutex> lock(g_replay_download_retry_mtx);
        for (auto& entry : g_replay_download_retries)
        {
            if (entry.mapname == mapname)
            {
                entry.timestamp = now_ts + delay_sec;
                break;
            }
        }
    }
}

void kz_ws_on_map_loaded(bool force)
{
    if (!g_initialized)
    {
        return;
    }

    const char* mapname = STRING(gpGlobals->mapname);
    if (!mapname) mapname = "";

    static char s_last_map_loaded[64] = {0};
    if (!force && strcmp(mapname, s_last_map_loaded) == 0)
    {
        return;
    }

    snprintf(s_last_map_loaded, sizeof(s_last_map_loaded), "%s", mapname);
    ++g_download_map_generation;
    g_replay_map_request_floor = g_latest_replay_request_id;
    g_replay_invalidations.clear();

    g_early_mapchange = false;
    g_wait_after_load = 1.0f;

    kz_ws_clear_all_replay_fetch_pending();
    kz_ws_clear_replay_pro_upgrade_failed(mapname);

    const bool was_approved = !kz_map_current_approval().generation.empty();
    char path[512] = {};
    if (strlen(mapname) < 64 && kz_ws_valid_replay_segment(mapname))
    {
        MF_BuildPathnameR(path, sizeof(path), "maps/%s.bsp", mapname);
    }
    kz_map_begin(mapname, path, kz_api_url->string);
    kz_rp_update_header();
    reset_global_replays();
    if (was_approved) kz_api_notify_map_approval(false);

    if (g_websocket_state.load() == WSState::Connected)
    {
        kz_ws_event_map_change();
    }
}

static constexpr size_t KZ_MAX_REPLAY_DOWNLOAD_BYTES = 104857600ULL;

static bool kz_ws_has_zstd_magic(const uint8_t* data, size_t len)
{
    return len >= 4 && data[0] == 0x28 && data[1] == 0xB5 && data[2] == 0x2F && data[3] == 0xFD;
}

static void kz_ws_delete_replay_files(const char* local_uid, const char* mapname);

void kz_ws_delete_record_replay(const char* mapname, const char* local_uid, const char* record_id)
{
    if (!mapname || !local_uid || !mapname[0] || !local_uid[0]
        || !kz_ws_valid_replay_segment(mapname) || !kz_ws_valid_replay_segment(local_uid))
    {
        return;
    }

    const std::string local_record_id = kz_storage_get_record_id(local_uid);
    const std::string target_id = record_id ? record_id : local_record_id;
    const std::string cache_uid = target_id.empty() ? std::string(local_uid) : kz_replay_cache_uid(local_uid, target_id);
    if (cache_uid.empty())
    {
        return;
    }
    if (!record_id || local_record_id == target_id)
    {
        kz_ws_release_active_upload(local_uid);
        kz_storage_delete_by_value(local_uid, StorageTable::upload_queue);
        kz_ws_delete_replay_files(local_uid, nullptr);
    }

    const auto directory = target_id.empty()
        ? g_data_dir / "kz_global" / "replays" / mapname
        : kz_map_global_replay_dir(mapname);
    if (directory.empty()) return;
    auto path = directory / cache_uid;
    path.replace_extension(KRP_EXT_COMPRESSED);
    if (FStrEq(mapname, STRING(gpGlobals->mapname)))
    {
        g_replay_invalidations.insert_or_assign(cache_uid, g_latest_replay_request_id);
        kz_ws_clear_replay_fetch_pending(mapname);
    }
    std::error_code ec;
    std::filesystem::remove(path, ec);
    kz_pb_drop_parsed_replay(path);
    kz_pb_stop_if_playing(path);

    kz_pb_reload_sr_bot(mapname);
}

bool kz_ws_try_fetch_replay(const char* mapname)
{
    if (kz_api_replays_download->value <= 0.0f)
    {
        return false;
    }
    if (!mapname || !mapname[0] || !kz_ws_valid_replay_segment(mapname))
    {
        return false;
    }
    if (g_websocket_state.load() != WSState::Connected || g_preferred_replay_uid.empty() ||
        kz_map_global_replay_dir(mapname).empty())
    {
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(g_replay_fetch_mtx);
        if (g_replay_fetch_pending.find(mapname) != g_replay_fetch_pending.end())
        {
            return false;
        }
        if (g_replay_pro_upgrade_failed.find(mapname) != g_replay_pro_upgrade_failed.end())
        {
            return false;
        }
        if (!kz_ws_find_cached_wr(mapname).empty())
        {
            return false;
        }
        g_replay_fetch_pending.insert(mapname);
    }

    JSON_Value* data_val = json_value_init_object();
    JSON_Object* data_obj = json_value_get_object(data_val);
    json_object_set_string(data_obj, "map_name", mapname);

    const auto entry = kz_ws_store_msg(WSMsgOut::GET_REPLAY, data_val);
    if (entry.message)
    {
        g_latest_replay_request_id = entry.msg_id;
        kz_ws_queue_msg(entry.message, entry.msg_id);
    }
    else
    {
        kz_ws_clear_replay_fetch_pending(mapname);
        return false;
    }
    return true;
}

struct ReplayDownload
{
    std::string url;
    std::string mapname;
    std::string uid;
    std::filesystem::path target;
    std::filesystem::path temporary;
    uint64_t map_generation;
    int64_t request_id;
    bool downloaded = false;
};

static constexpr size_t KZ_DOWNLOAD_QUEUE_CAPACITY = 16;
static std::mutex g_download_mtx;
static std::condition_variable g_download_cv;
static std::deque<ReplayDownload> g_download_pending;
static std::deque<ReplayDownload> g_download_complete;
static ix::HttpRequestArgsPtr g_download_request;
static std::thread g_download_worker;
static bool g_download_accepting = false;
static uint64_t g_download_sequence = 0;

static bool kz_ws_fetch_to_file(const ReplayDownload& job, const ix::HttpRequestArgsPtr& args)
{
    std::error_code ec;
    std::filesystem::create_directories(job.target.parent_path(), ec);
    if (ec)
    {
        return false;
    }
    std::unique_ptr<FILE, decltype(&fclose)> output(fopen(job.temporary.string().c_str(), "wb"), fclose);
    if (!output)
    {
        return false;
    }

    ix::HttpClient client;
    client.setTLSOptions(kz_ws_replay_download_tls_options());
    args->connectTimeout = 10;
    args->transferTimeout = 60;
    args->followRedirects = false;
    args->compress = false;
    std::array<uint8_t, 4> magic{};
    size_t written = 0;
    args->onChunkCallback = [&](const std::string& chunk) {
        if (chunk.size() > KZ_MAX_REPLAY_DOWNLOAD_BYTES - written ||
            fwrite(chunk.data(), 1, chunk.size(), output.get()) != chunk.size())
        {
            args->cancel.store(true);
            return;
        }
        if (written < magic.size())
        {
            const size_t prefix = (std::min)(magic.size() - written, chunk.size());
            memcpy(magic.data() + written, chunk.data(), prefix);
        }
        written += chunk.size();
    };
    const auto response = client.get(job.url, args);
    const bool closed = fclose(output.release()) == 0;
    return closed && !args->cancel.load() && response &&
        response->errorCode == ix::HttpErrorCode::Ok && response->statusCode == 200 &&
        written >= magic.size() && kz_ws_has_zstd_magic(magic.data(), magic.size());
}

static void kz_ws_download_worker_loop()
{
    for (;;)
    {
        std::unique_lock<std::mutex> lock(g_download_mtx);
        g_download_cv.wait(lock, [] { return !g_download_accepting || !g_download_pending.empty(); });
        if (!g_download_accepting)
        {
            return;
        }
        ReplayDownload job = std::move(g_download_pending.front());
        g_download_pending.pop_front();
        const auto args = std::make_shared<ix::HttpRequestArgs>();
        args->cancel.store(false);
        g_download_request = args;
        lock.unlock();

        try
        {
            job.downloaded = kz_ws_fetch_to_file(job, args);
        }
        catch (const std::exception&)
        {
            job.downloaded = false;
        }
        args->onChunkCallback = {};
        if (!job.downloaded)
        {
            std::error_code ec;
            std::filesystem::remove(job.temporary, ec);
        }

        lock.lock();
        g_download_request.reset();
        g_download_complete.push_back(std::move(job));
    }
}

void kz_ws_start_download_worker()
{
    std::lock_guard<std::mutex> lock(g_download_mtx);
    g_download_accepting = true;
    g_download_worker = std::thread(kz_ws_download_worker_loop);
}

void kz_ws_stop_download_worker()
{
    {
        std::lock_guard<std::mutex> lock(g_download_mtx);
        g_download_accepting = false;
        g_download_pending.clear();
        if (g_download_request)
        {
            g_download_request->cancel.store(true);
        }
    }
    g_download_cv.notify_one();
    if (g_download_worker.joinable())
    {
        g_download_worker.join();
    }
    for (const auto& job : g_download_complete)
    {
        std::error_code ec;
        std::filesystem::remove(job.temporary, ec);
    }
    g_download_complete.clear();
}

static bool kz_ws_download_replay_async(std::string url, std::string mapname, std::string local_uid, int64_t request_id)
{
    std::lock_guard<std::mutex> lock(g_download_mtx);
    if (!g_download_accepting || url.rfind("https://", 0) != 0 ||
        g_download_pending.size() + g_download_complete.size() + (g_download_request ? 1 : 0) >= KZ_DOWNLOAD_QUEUE_CAPACITY)
    {
        return false;
    }
    const auto directory = kz_map_global_replay_dir(mapname.c_str());
    if (directory.empty()) return false;
    auto target = directory / local_uid;
    target.replace_extension(KRP_EXT_COMPRESSED);
    auto temporary = target;
    temporary += ".part." + std::to_string(++g_download_sequence);
    g_download_pending.push_back({std::move(url), std::move(mapname), std::move(local_uid),
                                  std::move(target), std::move(temporary), g_download_map_generation, request_id});
    g_download_cv.notify_one();
    return true;
}

static void kz_ws_process_download_completion()
{
    ReplayDownload job;
    {
        std::lock_guard<std::mutex> lock(g_download_mtx);
        if (g_download_complete.empty())
        {
            return;
        }
        job = std::move(g_download_complete.front());
        g_download_complete.pop_front();
    }

    std::error_code ec;
    const auto invalidation = g_replay_invalidations.find(job.uid);
    if (job.map_generation != g_download_map_generation || job.uid != g_preferred_replay_uid ||
        (invalidation != g_replay_invalidations.end() && job.request_id <= invalidation->second) ||
        !FStrEq(job.mapname.c_str(), STRING(gpGlobals->mapname)))
    {
        std::filesystem::remove(job.temporary, ec);
        return;
    }

    if (job.downloaded && !std::filesystem::exists(job.target, ec))
    {
        std::filesystem::rename(job.temporary, job.target, ec);
        job.downloaded = !ec;
    }
    std::filesystem::remove(job.temporary, ec);
    if (!job.downloaded)
    {
        kz_log(nullptr, "[GET_REPLAY] Download failed for map=%s uid=%s", job.mapname.c_str(), job.uid.c_str());
        kz_ws_schedule_replay_download_retry(job.mapname);
        return;
    }

    kz_ws_clear_replay_fetch_pending(job.mapname.c_str());
    kz_ws_clear_replay_pro_upgrade_failed(job.mapname.c_str());
    {
        std::lock_guard<std::mutex> lock(g_replay_download_retry_mtx);
        g_replay_download_retries.erase(
            std::remove_if(g_replay_download_retries.begin(), g_replay_download_retries.end(),
                [&](const replay_download_retry& retry) { return retry.mapname == job.mapname; }),
            g_replay_download_retries.end());
    }
    kz_pb_parse_file_async(job.target);
}

static void kz_ws_delete_replay_files(const char* local_uid, const char* mapname)
{
    if (!local_uid || !local_uid[0])
    {
        return;
    }

    std::error_code ec;
    for (const char* ext : {".krpr", ".krpz"})
    {
        std::filesystem::path path;
        if (mapname && mapname[0])
        {
            path = g_data_dir / "kz_global" / "replays" / mapname / local_uid;
        }
        else
        {
            path = g_data_dir / "kz_global" / "replays" / local_uid;
        }
        path.replace_extension(ext);
        std::filesystem::remove(path, ec);
    }
}

static void kz_ws_format_time(char* buf, size_t sz, int64_t time_ms)
{
    if (time_ms < 0) time_ms = 0;
    int64_t minutes  = time_ms / 60000;
    int64_t seconds  = (time_ms % 60000) / 1000;
    int64_t millis   = time_ms % 1000;
    snprintf(buf, sz, "%lld:%02lld.%03lld", (long long)minutes, (long long)seconds, (long long)millis);
}

void kz_ws_run_tasks(int max_tasks_per_frame)
{
    int tasks_done = 0;
    static uint64_t connection_epoch = 0;
    const auto epoch = g_ws_connection_epoch.load();
    if (connection_epoch != epoch)
    {
        connection_epoch = epoch;
        approval_checks.clear();
    }
    if (kz_map_poll())
    {
        const auto approval = kz_map_current_approval();
        kz_rp_set_map_crc(approval.bsp.crc32);
        reset_global_replays();
        if (!approval.generation.empty()) kz_api_notify_map_approval(true);
        if (g_websocket_state.load() == WSState::Connected) kz_ws_event_map_change();
    }

    while (g_incoming_queue.front() && tasks_done < max_tasks_per_frame)
    {
        std::function<void()>* fn = g_incoming_queue.front();
        if (fn && *fn)
        {
            (*fn)();
        }

        g_incoming_queue.pop();
        tasks_done++;
    }
    kz_ws_process_download_completion();
    kz_ws_process_replay_download_retries();
    if (g_websocket_state.load() != WSState::Connected || g_websocket.getReadyState() != ix::ReadyState::Open)
    {
        return;
    }
    if (g_session_sync_pending.exchange(false))
    {
        kz_ws_event_map_change();
        for (int id = 1; id <= gpGlobals->maxClients; ++id)
        {
            if (!g_players[id].is_bot && MF_IsPlayerIngame(id))
            {
                kz_ws_event_client_connect(INDEXENT(id));
            }
        }
    }
    while (g_outgoing_queue.front() && tasks_done < max_tasks_per_frame)
    {
        std::shared_ptr<std::string> message = *g_outgoing_queue.front();
        kz_ws_send_msg(*message, 0);

        g_outgoing_queue.pop();
        tasks_done++;
    }
    if (!g_outgoing_queue.empty() || tasks_done >= max_tasks_per_frame)
    {
        return;
    }
    std::vector<std::pair<int64_t, StorageTable>> retired;
    {
        std::lock_guard<std::mutex> lock(g_retry_mtx);

        const auto now = std::chrono::system_clock::now().time_since_epoch();
        const auto ts = std::chrono::duration_cast<std::chrono::seconds>(now).count();
        for (auto& pending : g_retry_queue)
        {
            if (ts - pending.timestamp <= static_cast<int>(kz_api_retries_delay->value) ||
                pending.retry_count > static_cast<int>(kz_api_retries_max->value) ||
                pending.message->empty())
            {
                continue;
            }

            if (pending.msg_type == WSMsgOut::ADD_RECORD || pending.table == StorageTable::upload_queue)
            {
                const auto approval = check_pending_approval(pending);
                if (approval == KzQueueApproval::Waiting) continue;
                if (approval == KzQueueApproval::Retire)
                {
                    if (pending.table == StorageTable::upload_queue) kz_ws_release_active_upload(pending.message->c_str());
                    retired.emplace_back(pending.msg_id, pending.table);
                    continue;
                }
            }
            if (pending.table == StorageTable::outgoing_queue)
            {
                kz_ws_send_msg(*pending.message, pending.msg_id);
            }
            else
            {
                const auto& uid = *pending.message;
                if (!kz_ws_valid_replay_segment(uid.c_str()) || uid.size() >= sizeof(ws_upload::local_uid))
                {
                    continue;
                }
                const auto attempt = g_upload_attempts.start(uid, std::chrono::steady_clock::now());
                if (!attempt)
                {
                    continue;
                }

                std::filesystem::path replay = g_data_dir / "kz_global" / "replays" / uid;
                std::error_code ec;
                replay.replace_extension(KRP_EXT_COMPRESSED);
                if (!std::filesystem::exists(replay, ec))
                {
                    replay.replace_extension(KRP_EXT_RAW);
                }
                const auto path = replay.string();
                ws_upload metadata{};
                if (path.size() >= sizeof(metadata.filepath) || !std::filesystem::exists(replay, ec))
                {
                    g_upload_attempts.release(uid, attempt);
                }
                else
                {
                    metadata.id = attempt;
                    snprintf(metadata.local_uid, sizeof(metadata.local_uid), "%s", uid.c_str());
                    snprintf(metadata.filepath, sizeof(metadata.filepath), "%s", path.c_str());
                    if (!kz_rp_compress_and_upload_async(metadata))
                    {
                        g_upload_attempts.release(uid, attempt);
                    }
                }
            }

            pending.timestamp = ts;
            ++pending.retry_count;
            break;
        }
    }
    for (const auto& [id, table] : retired) kz_storage_delete(id, table);
}
void kz_ws_register(int type, WSMessageFunc pfn)
{
    g_callback_map[type] = pfn;
}
void kz_ws_event_client_connect(edict_t* pEntity)
{
    int id = indexOfEdict(pEntity);
    if (!g_players[id].steamid[0])
    {
        return;
    }

    JSON_Value* data_val = json_value_init_object();
    JSON_Object* data_obj = json_value_get_object(data_val);


    json_object_set_string(data_obj, "nickname", g_players[id].nickname);
    json_object_set_string(data_obj, "steamid",  g_players[id].steamid);

    std::string event;
    kz_ws_build_msg(WSMsgOut::PLAYER_JOIN, data_val, event, 0);
    kz_ws_send_msg(event, 0);
}
void kz_ws_event_client_disconnect(edict_t* pEntity)
{
    int id = indexOfEdict(pEntity);
    if (!g_players[id].steamid[0])
    {
        return;
    }

    JSON_Value* data_val = json_value_init_object();
    JSON_Object* data_obj = json_value_get_object(data_val);


    json_object_set_string(data_obj, "steamid", g_players[id].steamid);

    std::string event;
    kz_ws_build_msg(WSMsgOut::PLAYER_LEAVE, data_val, event, 0);
    kz_ws_send_msg(event, 0);
}
void kz_ws_event_map_change(void)
{
    JSON_Value* data_val = json_value_init_object();
    JSON_Object* data_obj = json_value_get_object(data_val);


    kz_map_announce(data_obj);

    std::string event;
    kz_ws_build_msg(WSMsgOut::MAP_CHANGE, data_val, event, 0);
    kz_ws_send_msg(event, 0);
}
std::function<void()> kz_ws_ack_invalid(JSON_Object* obj)
{
    kz_log(&g_ws_log,"[kz_ws_ack_invalid] Unhandled msg_type: %d", (int)json_object_get_number(obj, "msg_type"));
    return nullptr;
}
std::function<void()> kz_ws_ack_error(JSON_Object* obj)
{
    const char* message = json_object_dotget_string(obj, "data.message");
    int64_t msg_id = (int64_t)json_object_get_number(obj, "msg_id");

    kz_log(&g_ws_log, "[kz_ws_ack_error] INFO: %s", message ? message : "(no message)");

    if (msg_id <= 0 || !message)
    {
        return nullptr;
    }

    int64_t msg_type = 0;
    std::string stored;

    if (!kz_storage_try_get_outgoing(msg_id, &msg_type, &stored))
    {
        kz_log(&g_ws_log, "[kz_ws_ack_error] Failed to find msg_id (%lld) in storage", static_cast<long long>(msg_id));
        return nullptr;
    }

    JSON_Value* stored_val = json_parse_string(stored.c_str());

    if (!stored_val)
    {
        return nullptr;
    }

    std::function<void()> callback = nullptr;

    if (msg_type == WSMsgOut::ADD_RECORD)
    {
        const char* r_uid = json_object_dotget_string(json_value_get_object(stored_val), "data.local_uid");
        const int retryable = json_object_dotget_boolean(obj, "data.retryable");
        if (retryable == 0 && r_uid && kz_ws_valid_replay_segment(r_uid))
        {
            const char* code = json_object_dotget_string(obj, "data.code");
            const bool obsolete = code && strcmp(code, "map_approval_obsolete") == 0;
            callback = [msg_id, msg = std::string(message), uid = std::string(r_uid), obsolete]() {
                kz_storage_delete(msg_id, StorageTable::outgoing_queue);
                if (!obsolete) kz_ws_delete_replay_files(uid.c_str(), nullptr);
                kz_storage_delete_by_value(uid, StorageTable::upload_queue);
                kz_ws_release_active_upload(uid.c_str());
                kz_log(nullptr, "[kz_ws_ack_error] Retired submission for uid=%s (%s)", uid.c_str(), msg.c_str());
            };
        }
    }
    else if (msg_type == WSMsgOut::WANT_MAP_INFO)
    {
        callback = [msg_id]() { kz_api_cancel_map_callback(msg_id); };
    }
    else if (msg_type == WSMsgOut::GET_REPLAY)
    {
        const char* map_name = json_object_dotget_string(json_value_get_object(stored_val), "data.map_name");
        if (map_name && map_name[0])
        {
            callback = [map = std::string(map_name), msg_id]() {
                if (msg_id != g_latest_replay_request_id || msg_id <= g_replay_map_request_floor)
                {
                    return;
                }
                if (kz_ws_map_has_pro_wr() && kz_ws_find_cached_wr(map.c_str()).empty())
                {
                    g_replay_pro_upgrade_failed.insert(map);
                }
                kz_ws_clear_replay_fetch_pending(map.c_str());
            };
        }
    }
    json_value_free(stored_val);
    return callback;
}
std::function<void()> kz_ws_ack_map_approval(JSON_Object* obj)
{
    auto* data = json_object_get_object(obj, "data");
    const char* name = json_object_get_string(data, "map_name");
    if (!name || !kz_ws_valid_replay_segment(name)) return nullptr;
    auto bsp = kz_map_read_bsp(data);
    const char* load = json_object_get_string(data, "map_load");
    const char* generation = json_object_get_string(data, "generation");
    const auto id = static_cast<int64_t>(json_object_get_number(obj, "msg_id"));
    return [bsp = std::move(bsp), map = std::string(name), load = std::string(load ? load : ""),
            generation = std::string(generation ? generation : ""), id, epoch = g_ws_connection_epoch.load()] {
        if (epoch != g_ws_connection_epoch.load()) return;
        if (id < 0)
        {
            const auto found = approval_checks.find(approval_key(bsp));
            if (found == approval_checks.end() || found->second.request_id != id) return;
            found->second.generation = generation;
            found->second.requested = std::chrono::steady_clock::now();
            const auto current = kz_map_current_approval();
            if (!current.api.empty()) kz_storage_set_map_approval(current.api, bsp, generation);
            return;
        }
        for (auto it = approval_checks.begin(); it != approval_checks.end();)
        {
            if (std::get<0>(it->first) == map) it = approval_checks.erase(it);
            else ++it;
        }
        if (bsp.sha256.empty()) return;
        const auto previous = kz_map_current_approval();
        if (!kz_map_apply_approval(bsp, load, generation)) return;
        approval_checks[approval_key(bsp)] = {generation, std::chrono::steady_clock::now(), 0};
        if (!previous.api.empty()) kz_storage_set_map_approval(previous.api, bsp, generation);
        if (previous.generation == generation) return;
        reset_global_replays();
        kz_ws_clear_all_replay_fetch_pending();
        kz_ws_clear_replay_pro_upgrade_failed(bsp.map.c_str());
        kz_api_notify_map_approval(!generation.empty());
    };
}

std::function<void()> kz_ws_ack_hello(JSON_Object* obj)
{
    if (!json_object_dothas_value_of_type(obj, "data.heartbeat_interval", JSONNumber))
    {
        return nullptr;
    }
    const double interval = json_object_dotget_number(obj, "data.heartbeat_interval");
    if (!(interval >= 1 && interval <= INT32_MAX))
    {
        return nullptr;
    }
    const int heartbeat_interval = static_cast<int>(interval);
    WSState expected = WSState::Admitting;
    if (!g_websocket_state.compare_exchange_strong(expected, WSState::Connected))
    {
        return nullptr;
    }
    kz_storage_requeue_all_pending();
    g_session_sync_pending.store(true);
    g_websocket.setPingInterval(heartbeat_interval);
    g_websocket.setMinWaitBetweenReconnectionRetries(5000);
    g_websocket.setMaxWaitBetweenReconnectionRetries(15000);
    kz_log(&g_ws_log,"[kz_ws_ack_hello] Heartbeat interval: %d", heartbeat_interval);

    std::function<void()> update_map;
    std::function<void()> update_approval;
    if (auto* approval = json_object_dotget_value(obj, "data.approval"))
    {
        auto* temp_root = json_value_init_object();
        json_object_set_value(json_value_get_object(temp_root), "data", json_value_deep_copy(approval));
        update_approval = kz_ws_ack_map_approval(json_value_get_object(temp_root));
        json_value_free(temp_root);
    }
    JSON_Value* map_info_val = json_object_dotget_value(obj, "data.map_info");

    if (map_info_val != nullptr && json_value_get_type(map_info_val) == JSONObject)
    {
        JSON_Value* temp_root = json_value_init_object();
        json_object_set_value(json_value_get_object(temp_root), "data", json_value_deep_copy(map_info_val));

        // bit of a hack because im too lazy to do proper parsing
        update_map = kz_ws_ack_map_info(json_value_get_object(temp_root));
        json_value_free(temp_root);
    }

    if (!update_map && !update_approval)
    {
        return nullptr;
    }
    return [update_map = std::move(update_map), update_approval = std::move(update_approval)]() {
        if (g_websocket_state.load() == WSState::Connected)
        {
            if (update_approval) update_approval();
            if (update_map) update_map();
        }
    };
}
std::function<void()> kz_ws_ack_map_info(JSON_Object* obj)
{
    ACK_CHECK_MISSING(data.map_name);

    char szMap[64];
    snprintf(szMap, sizeof(szMap), "%s", kz_json_dot_string(obj, "data.map_name"));

    char szWR_Pro[128]  = {0};
    char szWR_Noob[128] = {0};

    const char* wr_pro_steamid = json_object_dotget_string(obj, "data.wr_pro_steamid");
    double wr_pro_time_ms      = json_object_dotget_number(obj, "data.wr_pro_time_ms");
    if (wr_pro_steamid && wr_pro_steamid[0])
    {
        char time_str[32];
        kz_ws_format_time(time_str, sizeof(time_str), (int64_t)wr_pro_time_ms);
        snprintf(szWR_Pro, sizeof(szWR_Pro), "%s (%s)", wr_pro_steamid, time_str);
    }

    const char* wr_nub_steamid = json_object_dotget_string(obj, "data.wr_nub_steamid");
    double wr_nub_time_ms      = json_object_dotget_number(obj, "data.wr_nub_time_ms");
    if (wr_nub_steamid && wr_nub_steamid[0])
    {
        char time_str[32];
        kz_ws_format_time(time_str, sizeof(time_str), (int64_t)wr_nub_time_ms);
        snprintf(szWR_Noob, sizeof(szWR_Noob), "%s (%s)", wr_nub_steamid, time_str);
    }

    int map_props[3] = {-1, -1, -1};
    if (json_object_dothas_value_of_type(obj, "data.type", JSONNumber))
    {
        map_props[0] = json_object_dotget_number(obj, "data.type");
    }
    if (json_object_dothas_value_of_type(obj, "data.length", JSONNumber))
    {
        map_props[1] = json_object_dotget_number(obj, "data.length");
    }
    if (json_object_dothas_value_of_type(obj, "data.difficulty", JSONNumber))
    {
        map_props[2] = json_object_dotget_number(obj, "data.difficulty");
    }

    int64_t msg_id = (int64_t)json_object_get_number(obj, "msg_id");
    const auto bsp = kz_map_read_bsp(json_object_get_object(obj, "data"));
    const char* load = json_object_dotget_string(obj, "data.map_load");
    const char* uid = json_object_dotget_string(obj, "data.preferred_replay_uid");
    const std::string preferred = uid && kz_ws_valid_replay_segment(uid) ? uid : "";
    return [szWR_Pro, szWR_Noob, szMap, map_props, msg_id, bsp, preferred, load = std::string(load ? load : ""),
            epoch = g_ws_connection_epoch.load()]() mutable {
        if (epoch != g_ws_connection_epoch.load()) return;
        const int fwd = kz_api_take_map_callback(msg_id);
        if (fwd != -1)
        {
            kz_call_map_info_forward(fwd, szMap, szWR_Pro, szWR_Noob, map_props, ARRAYSIZE(map_props));
        }
        else if (kz_map_matches_load(bsp, load) && !kz_map_current_approval().generation.empty())
        {
            if (g_preferred_replay_uid != preferred)
            {
                reset_global_replays();
                kz_ws_clear_all_replay_fetch_pending();
                kz_ws_clear_replay_pro_upgrade_failed(szMap);
                g_preferred_replay_uid = preferred;
            }
            g_current_map_info.map_props[0] = map_props[0];
            g_current_map_info.map_props[1] = map_props[1];
            g_current_map_info.map_props[2] = map_props[2];

            snprintf(g_current_map_info.szWR_Pro, sizeof(szWR_Pro), "%s", szWR_Pro);
            snprintf(g_current_map_info.szWR_Noob, sizeof(szWR_Noob), "%s", szWR_Noob);

            g_current_map_info.updated = true;

            kz_pb_reload_sr_bot(szMap);
        }
        else
        {
            kz_log(nullptr,"[kz_ws_ack_map_info] Failed to find %lld in g_plugin_callbacks", msg_id);
        }
    };
}
std::function<void()> kz_ws_ack_player_join(JSON_Object* obj)
{
    ACK_CHECK_MISSING(data.is_banned);
    ACK_CHECK_MISSING(data.steamid);

    const int banned = json_object_dotget_boolean(obj, "data.is_banned");
    if (!kz_ws_valid_boolean(banned))
    {
        return nullptr;
    }
    const bool is_banned = banned == 1;

    const char* steamid = json_object_dotget_string(obj, "data.steamid");
    if (!steamid || !steamid[0])
    {
        return nullptr;
    }

    char szAuth[35] = {0};
    snprintf(szAuth, sizeof(szAuth), "%s", steamid);

    return [szAuth, is_banned]() {
        edict_t* pEntity = find_player_by_authid(szAuth);
        if (FNullEnt(pEntity) || !is_banned)
        {
            return;
        }

        const int action = kz_api_ban_action ? static_cast<int>(kz_api_ban_action->value) : 3;

        if (action == 3)
        {
            g_players[indexOfEdict(pEntity)].no_submit.store(true, std::memory_order_relaxed);
            return;
        }

        char buff[192];
        snprintf(buff, sizeof(buff), "kick #%d \"You've been cross-community banned\"\n", GETPLAYERUSERID(pEntity));
        SERVER_COMMAND(buff);

        if (action != 2)
        {
            return;
        }
        if (!kz_ws_valid_steam_authid(szAuth))
        {
            kz_log(&g_ws_log, "[kz_ws_ack_player_join] Skipping banid: invalid steamid.");
            return;
        }

        snprintf(buff, sizeof(buff), "banid 5 %s\n", szAuth);
        SERVER_COMMAND(buff);
    };
}
std::function<void()> kz_ws_ack_record_ack(JSON_Object* obj)
{
    const auto msg_id = static_cast<int64_t>(json_object_get_number(obj, "msg_id"));
    const char* record_id = json_object_dotget_string(obj, "data.id");
    const char* local_uid = json_object_dotget_string(obj, "data.local_uid");
    if (!local_uid || !local_uid[0])
    {
        kz_log(&g_ws_log, "[kz_ws_ack_record_ack] Empty local_uid.");
        return nullptr;
    }
    if (!kz_ws_valid_replay_segment(local_uid))
    {
        kz_log(&g_ws_log, "[kz_ws_ack_record_ack] Invalid local_uid.");
        return nullptr;
    }

    int64_t request_type = 0;
    std::string request;
    if (!record_id || kz_replay_cache_uid(local_uid, record_id).empty() || msg_id <= 0 ||
        !kz_storage_try_get_outgoing(msg_id, &request_type, &request) ||
        request_type != WSMsgOut::ADD_RECORD)
    {
        return nullptr;
    }
    std::unique_ptr<JSON_Value, decltype(&json_value_free)> stored(json_parse_string(request.c_str()), json_value_free);
    const char* expected_uid = json_object_dotget_string(json_value_get_object(stored.get()), "data.local_uid");
    if (!expected_uid || strcmp(local_uid, expected_uid) != 0)
    {
        return nullptr;
    }

    auto replay = g_data_dir / "kz_global" / "replays" / local_uid;
    replay.replace_extension(KRP_EXT_RAW);
    std::error_code ec;
    if (std::filesystem::exists(replay, ec) &&
        kz_storage_save(0, StorageTable::upload_queue, [&](int64_t) { return std::string(local_uid); }, record_id, request).message)
    {
        kz_storage_delete(msg_id, StorageTable::outgoing_queue);
    }
    return nullptr;
}
std::function<void()> kz_ws_ack_file_ack(JSON_Object* obj)
{
    ACK_CHECK_MISSING(data.local_uid);

    char local_uid[64] = {0};
    const int acknowledgment = json_object_dotget_boolean(obj, "data.status");
    if (!kz_ws_valid_boolean(acknowledgment))
    {
        return nullptr;
    }
    const bool status = acknowledgment == 1;

    const char* uid_ptr = json_object_dotget_string(obj, "data.local_uid");
    if (!uid_ptr || !uid_ptr[0])
    {
        kz_log(&g_ws_log, "[kz_ws_ack_file_ack] Empty local_uid.");
        return nullptr;
    }
    if (!kz_ws_valid_replay_segment(uid_ptr))
    {
        kz_log(&g_ws_log, "[kz_ws_ack_file_ack] Invalid local_uid.");
        return nullptr;
    }
    snprintf(local_uid, sizeof(local_uid), "%s", uid_ptr);
    if (status)
    {
        const bool has_playable = json_object_dotget_value(obj, "data.playable") != nullptr;
        const int playable = json_object_dotget_boolean(obj, "data.playable");
        if (has_playable && !kz_ws_valid_boolean(playable))
        {
            return nullptr;
        }

        // Always clean up the upload queue and active-uploads set — the server
        // accepted the upload regardless of whether local file operations succeed.
        auto cleanup = [&]() {
            kz_ws_release_active_upload(local_uid);
            kz_storage_delete_by_value(local_uid, StorageTable::upload_queue);
        };
        if (!kz_ws_replay_ack_is_playable(has_playable, playable))
        {
            if (strcmp(kz_json_dot_string(obj, "data.code"), "map_approval_obsolete") != 0)
                kz_ws_delete_replay_files(local_uid, nullptr);
            cleanup();
            return nullptr;
        }

        std::string mapname;
        bool file_moved = false;
        {
            std::filesystem::path filepath = g_data_dir / "kz_global" / "replays" / local_uid;
            filepath.replace_extension(".krpr");

            FILE* fp = fopen(filepath.string().c_str(), "rb");
            if (!fp)
            {
                kz_log(&g_ws_log, "[ACK] Upload accepted but .krpr missing for: %s", local_uid);
                cleanup();
                return nullptr;
            }

            mapname = kz_rp_mapname_from_header(fp);
            fclose(fp);
            fp = nullptr;

            if (mapname.empty() || !kz_ws_valid_replay_segment(mapname.c_str()))
            {
                kz_log(&g_ws_log, "[ACK] Invalid map name in replay header for: %s", local_uid);
                cleanup();
                return nullptr;
            }

            filepath.replace_extension(".krpz");
            if (!std::filesystem::exists(filepath))
            {
                kz_log(&g_ws_log, "[ACK] Compressed replay not found: %s", std::filesystem::relative(filepath, g_data_dir).string().c_str());
                cleanup();
                return nullptr;
            }

            const auto cache_uid = kz_replay_cache_uid(local_uid, kz_storage_get_record_id(local_uid));
            if (cache_uid.empty())
            {
                kz_log(&g_ws_log, "[ACK] Missing record identity for %s", local_uid);
                cleanup();
                return nullptr;
            }
            const auto request = kz_storage_get_upload_approval(local_uid);
            std::unique_ptr<JSON_Value, decltype(&json_value_free)> approval(json_parse_string(request.c_str()), json_value_free);
            const auto bsp = kz_map_read_bsp(json_object_get_object(json_value_get_object(approval.get()), "data"));
            if (bsp.sha256.empty() || bsp.map != mapname)
            {
                cleanup();
                return nullptr;
            }
            auto directory = g_data_dir / "kz_global" / "replays" / bsp.map / ".global" / bsp.sha256;
            std::filesystem::path n_filepath = directory / cache_uid;
            n_filepath.replace_extension(".krpz");

            std::error_code ec;
            std::filesystem::create_directories(n_filepath.parent_path(), ec);
            if (ec)
            {
                kz_log(&g_ws_log, "[ACK] Failed to create replay directory: %s", ec.message().c_str());
                cleanup();
                return nullptr;
            }

            std::filesystem::rename(filepath, n_filepath, ec);
            if (ec)
            {
                kz_log(&g_ws_log, "[ACK] Failed to move replay %s -> %s: %s",
                    std::filesystem::relative(filepath, g_data_dir).string().c_str(),
                    std::filesystem::relative(n_filepath, g_data_dir).string().c_str(),
                    ec.message().c_str());
                cleanup();
                return nullptr;
            }

            std::filesystem::path raw_path = g_data_dir / "kz_global" / "replays" / local_uid;
            raw_path.replace_extension(".krpr");
            std::filesystem::remove(raw_path, ec);
            file_moved = true;

            kz_rp_prune_replay_dir(directory, &g_ws_log, kz_replay_prune_reason::Upload);
        }

        cleanup();

        if (file_moved && !mapname.empty())
        {
            return [mapname]() {
                if (FStrEq(mapname.c_str(), STRING(gpGlobals->mapname)))
                {
                    std::filesystem::path file = kz_pb_find_sr_replay(mapname.c_str());
                    if (!file.empty())
                    {
                        if (!g_pb_bot_data || !FStrEq(file.filename().string().c_str(), g_pb_bot_data->filepath.filename().string().c_str()))
                        {
                            kz_pb_parse_file_async(file);
                        }
                    }
                }
            };
        }
    }

    else
    {
        kz_log(&g_ws_log, "[ACK] Upload rejected for uid=%s", local_uid);
        kz_ws_release_active_upload(local_uid);
    }
    return nullptr;
}

std::function<void()> kz_ws_ack_get_replay(JSON_Object* obj)
{
    const char* map_name = json_object_dotget_string(obj, "data.map_name");

    if (!json_object_dotget_value(obj, "data.url"))
    {
        kz_log(&g_ws_log, "[kz_ws_ack_get_replay] Error: missing data.url.");
        kz_ws_clear_replay_fetch_pending(map_name ? map_name : "");
        return nullptr;
    }
    if (!json_object_dotget_value(obj, "data.local_uid"))
    {
        kz_log(&g_ws_log, "[kz_ws_ack_get_replay] Error: missing data.local_uid.");
        kz_ws_clear_replay_fetch_pending(map_name ? map_name : "");
        return nullptr;
    }
    if (!json_object_dotget_value(obj, "data.map_name"))
    {
        kz_log(&g_ws_log, "[kz_ws_ack_get_replay] Error: missing data.map_name.");
        return nullptr;
    }

    const char* url = json_object_dotget_string(obj, "data.url");
    const char* local_uid = json_object_dotget_string(obj, "data.local_uid");
    map_name = json_object_dotget_string(obj, "data.map_name");

    if (!url || !local_uid || !map_name)
    {
        kz_ws_clear_replay_fetch_pending(map_name ? map_name : "");
        return nullptr;
    }
    if (!kz_ws_valid_replay_segment(map_name) || !kz_ws_valid_replay_segment(local_uid))
    {
        kz_log(&g_ws_log, "[GET_REPLAY_ACK] Invalid map_name or local_uid.");
        kz_ws_clear_replay_fetch_pending(map_name);
        return nullptr;
    }
    const char* record_id = json_object_dotget_string(obj, "data.record_id");
    const auto cache_uid = record_id ? kz_replay_cache_uid(local_uid, record_id) : std::string();
    if (cache_uid.empty())
    {
        kz_ws_clear_replay_fetch_pending(map_name);
        return nullptr;
    }

    const double msg_id = json_object_get_number(obj, "msg_id");
    if (!(msg_id >= 1 && msg_id <= 9007199254740991.0))
    {
        return nullptr;
    }
    const auto request_id = static_cast<int64_t>(msg_id);
    return [url = std::string(url), mapname = std::string(map_name), uid = cache_uid, request_id,
            epoch = g_ws_connection_epoch.load()]() {
        if (epoch != g_ws_connection_epoch.load() || uid != g_preferred_replay_uid ||
            kz_map_global_replay_dir(mapname.c_str()).empty()) return;
        const auto invalidation = g_replay_invalidations.find(uid);
        if (request_id <= g_replay_map_request_floor ||
            (invalidation != g_replay_invalidations.end() && request_id <= invalidation->second))
        {
            return;
        }
        if (!FStrEq(mapname.c_str(), STRING(gpGlobals->mapname)))
        {
            kz_ws_clear_replay_fetch_pending(mapname.c_str());
            return;
        }
        if (kz_ws_map_has_pro_wr() && uid.compare(0, 2, "1_") == 0)
        {
            g_replay_pro_upgrade_failed.insert(mapname);
            kz_ws_clear_replay_fetch_pending(mapname.c_str());
            return;
        }
        if (!kz_ws_download_replay_async(url, mapname, uid, request_id))
        {
            kz_ws_schedule_replay_download_retry(mapname);
        }
    };
}

std::function<void()> kz_ws_ack_del_record_notify(JSON_Object* obj)
{
    const char* record_id = json_object_dotget_string(obj, "data.record_id");
    const char* map_name = json_object_dotget_string(obj, "data.map_name");
    const char* local_uid = json_object_dotget_string(obj, "data.local_uid");

    if (!map_name || !local_uid || !record_id || kz_replay_cache_uid(local_uid, record_id).empty())
    {
        kz_log(&g_ws_log, "[DEL_RECORD_NOTIFY] Missing or invalid replay identity.");
        return nullptr;
    }
    if (!kz_ws_valid_replay_segment(map_name) || !kz_ws_valid_replay_segment(local_uid))
    {
        kz_log(&g_ws_log, "[DEL_RECORD_NOTIFY] Invalid map_name or local_uid.");
        return nullptr;
    }

    return [map = std::string(map_name), uid = std::string(local_uid), rid = std::string(record_id)]() {
        kz_log(&g_ws_log, "[DEL_RECORD_NOTIFY] record=%s map=%s uid=%s", rid.c_str(), map.c_str(), uid.c_str());
        kz_ws_delete_record_replay(map.c_str(), uid.c_str(), rid.c_str());
    };
}
