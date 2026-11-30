#include "amxxmodule.h"
#include "kz_map_whitelist.h"
#include "kz_path_validate.h"
#include "kz_storage.h"
#include "kz_ws.h"
#include <thread>
#include "kz_util.h"

#include <algorithm>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <mbedtls/sha256.h>

namespace {
struct MapJob {
    std::string map;
    std::string path;
    std::string api;
    uint64_t load;
};

std::mutex map_mutex;
std::condition_variable map_cv;
std::thread map_worker;
bool map_stopping;
uint64_t map_load;
std::string map_path;
std::string map_name;
std::string api_url;
std::optional<MapJob> next_job;
std::optional<KzMapApproval> completed;
KzMapApproval current;

KzBsp hash_bsp(const MapJob& job)
{
    KzBsp bsp{job.map, {}, 0};
    std::unique_ptr<FILE, decltype(&fclose)> file(fopen(job.path.c_str(), "rb"), fclose);
    if (!file) return bsp;

    mbedtls_sha256_context sha;
    mbedtls_sha256_init(&sha);
    int result = mbedtls_sha256_starts(&sha, 0);
    uint32_t crc = 0xffffffffU;
    uint8_t buffer[8192];
    size_t count;
    while (result == 0 && (count = fread(buffer, 1, sizeof(buffer), file.get())) != 0)
    {
        crc = UTIL_CRC32_Incremental(buffer, count, crc);
        result = mbedtls_sha256_update(&sha, buffer, count);
    }
    uint8_t digest[32];
    if (result == 0 && !ferror(file.get())) result = mbedtls_sha256_finish(&sha, digest);
    else result = -1;
    mbedtls_sha256_free(&sha);
    if (result != 0) return bsp;

    static constexpr char hex[] = "0123456789abcdef";
    for (uint8_t byte : digest)
    {
        bsp.sha256 += hex[byte >> 4];
        bsp.sha256 += hex[byte & 0xf];
    }
    bsp.crc32 = ~crc;
    return bsp;
}

void run_worker()
{
    for (;;)
    {
        std::unique_lock<std::mutex> lock(map_mutex);
        map_cv.wait(lock, [] { return map_stopping || next_job.has_value(); });
        if (map_stopping) break;
        MapJob job = std::move(*next_job);
        next_job.reset();
        lock.unlock();

        KzMapApproval result{hash_bsp(job), {}, job.api, job.load};
        if (!result.bsp.sha256.empty() && !job.api.empty())
        {
            result.generation = kz_storage_map_approval(job.api, result.bsp);
        }

        lock.lock();
        if (job.load == map_load) completed = std::move(result);
    }
    kz_storage_uninit();
}
}

bool kz_valid_bsp_sha256(const std::string& sha256)
{
    return sha256.size() == 64 && std::all_of(sha256.begin(), sha256.end(), [](char ch) {
        return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
    });
}

KzBsp kz_map_read_bsp(JSON_Object* data)
{
    const char* map = json_object_get_string(data, "map_name");
    const char* sha = json_object_dotget_string(data, "bsp.sha256");
    const double crc = json_object_dotget_number(data, "bsp.crc32");
    if (!map || !kz_ws_valid_replay_segment(map) || strlen(map) >= 64 ||
        !sha || !kz_valid_bsp_sha256(sha) ||
        !json_object_dothas_value_of_type(data, "bsp.crc32", JSONNumber) ||
        !(crc >= 0 && crc <= UINT32_MAX) || static_cast<uint32_t>(crc) != crc)
    {
        return {};
    }
    return {map, sha, static_cast<uint32_t>(crc)};
}

void kz_map_write_bsp(JSON_Object* data, const KzBsp& bsp)
{
    json_object_set_string(data, "map_name", bsp.map.c_str());
    if (bsp.sha256.empty()) return;
    JSON_Value* value = json_value_init_object();
    JSON_Object* identity = json_value_get_object(value);
    json_object_set_string(identity, "sha256", bsp.sha256.c_str());
    json_object_set_number(identity, "crc32", bsp.crc32);
    json_object_set_value(data, "bsp", value);
}

void kz_map_worker_start()
{
    std::lock_guard<std::mutex> lock(map_mutex);
    map_stopping = false;
    if (!map_worker.joinable()) map_worker = std::thread(run_worker);
}

void kz_map_worker_stop()
{
    {
        std::lock_guard<std::mutex> lock(map_mutex);
        map_stopping = true;
        next_job.reset();
    }
    map_cv.notify_one();
    if (map_worker.joinable()) map_worker.join();
}

void kz_map_begin(const char* map, const char* bsp_path, const char* api)
{
    std::lock_guard<std::mutex> lock(map_mutex);
    map_name = map;
    map_path = bsp_path;
    api_url = api;
    ++map_load;
    current = {{map_name, {}, 0}, {}, api_url, map_load};
    completed.reset();
    next_job = MapJob{map_name, map_path, api_url, map_load};
    map_cv.notify_one();
}

void kz_map_set_api(const char* api)
{
    std::lock_guard<std::mutex> lock(map_mutex);
    if (api_url == api) return;
    api_url = api;
    ++map_load;
    current.api = api;
    current.load = map_load;
    current.generation.clear();
    completed.reset();
    if (!map_name.empty())
    {
        next_job = MapJob{map_name, map_path, api_url, map_load};
        map_cv.notify_one();
    }
}

bool kz_map_poll()
{
    std::lock_guard<std::mutex> lock(map_mutex);
    if (!completed) return false;
    current = std::move(*completed);
    completed.reset();
    return true;
}

void kz_map_announce(JSON_Object* data)
{
    std::lock_guard<std::mutex> lock(map_mutex);
    kz_map_write_bsp(data, current.bsp);
    json_object_set_string(data, "map_load", std::to_string(map_load).c_str());
}

KzMapApproval kz_map_current_approval()
{
    std::lock_guard<std::mutex> lock(map_mutex);
    return current;
}

bool kz_map_matches_load(const KzBsp& bsp, const std::string& load)
{
    std::lock_guard<std::mutex> lock(map_mutex);
    return current.bsp == bsp && load == std::to_string(map_load);
}

bool kz_map_apply_approval(const KzBsp& bsp, const std::string& load, const std::string& generation)
{
    std::lock_guard<std::mutex> lock(map_mutex);
    if (!(current.bsp == bsp) || load != std::to_string(map_load)) return false;
    current.generation = generation;
    return true;
}

std::filesystem::path kz_map_global_replay_dir(const char* map)
{
    const auto approval = kz_map_current_approval();
    if (approval.generation.empty() || approval.bsp.map != map) return {};
    return g_data_dir / "kz_global" / "replays" / map / ".global" / approval.bsp.sha256;
}
