#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <parson.h>

struct KzBsp {
    std::string map;
    std::string sha256;
    uint32_t crc32 = 0;

    bool operator==(const KzBsp& other) const {
        return map == other.map && sha256 == other.sha256 && crc32 == other.crc32;
    }
};

struct KzMapApproval {
    KzBsp bsp;
    std::string generation;
    std::string api;
    uint64_t load = 0;
};

bool kz_valid_bsp_sha256(const std::string& sha256);
KzBsp kz_map_read_bsp(JSON_Object* data);
void kz_map_write_bsp(JSON_Object* data, const KzBsp& bsp);
void kz_map_worker_start();
void kz_map_worker_stop();
void kz_map_begin(const char* map, const char* bsp_path, const char* api);
bool kz_map_poll();
void kz_map_set_api(const char* api);
void kz_map_announce(JSON_Object* data);
KzMapApproval kz_map_current_approval();
bool kz_map_matches_load(const KzBsp& bsp, const std::string& load);
bool kz_map_apply_approval(const KzBsp& bsp, const std::string& load, const std::string& generation);
std::filesystem::path kz_map_global_replay_dir(const char* map);
