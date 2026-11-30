#include "amxxmodule.h"

#include "pdata.h"
#include "kz_player.h"
#include "kz_ws.h"
#include "kz_util.h"
#include "kz_cvars.h"
#include "kz_replay.h"
#include "kz_run_state.h"
#include "kz_storage.h"
#include "kz_map_whitelist.h"
#include "kz_map_approval_state.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <filesystem>

#include "krp_codec.h"
#include "krp_start_events.h"

#ifdef _WIN32
    #include <winsock2.h>
#else
    #include <arpa/inet.h>
#endif 

static krp_header g_header; // guarded by g_header_mtx; use kz_rp_get_header()
static std::mutex g_header_mtx;
krp_packet g_current_frame[33];
static KzRunState g_capture_state[33]; // game thread only
static bool g_capture_has_frame[33];
static bool g_capture_lost_event[33];
static std::string g_capture_generation[33];
static uint64_t g_capture_map_load[33];
std::atomic<bool> g_krp_running;

kz::queue<log_entry> g_replay_writer_log(64);
kz::queue<log_entry> g_replay_upload_log(64);
kz::queue<log_entry> g_replay_compress_log(64);

kz::queue<krp_packet> g_replay_writer_queue(4096); // (32 players * 100 fps each = 3096 + some additonal room)
kz::queue<ws_upload> g_replay_upload_queue(64);
kz::queue<std::filesystem::path> g_replay_compress_queue(32);

std::mutex g_replay_writer_mtx;
std::mutex g_replay_upload_mtx;
std::mutex g_replay_compress_mtx;
std::condition_variable g_replay_writer_cv;
std::condition_variable g_replay_upload_cv;
std::condition_variable g_replay_compress_cv;

static std::thread g_replay_writer_thread;
static std::thread g_replay_upload_thread;
static std::thread g_replay_compress_thread;
static void kz_rp_writer_thread(void);
static void kz_rp_upload_thread(void);
static void kz_rp_compress_thread(void);

#define CHUNK_SIZE (64*1024) // 64KB


int kz_rp_run_started(int id) 
{
    krp_packet item = {};
    item.player_index = id;
    item.type = KRP_SIGNAL_START;
    
    krp_signal* sig = reinterpret_cast<krp_signal*>(item.data);
    sig->ts = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    snprintf(sig->steamid_short, sizeof(sig->steamid_short), "%s", g_players[id].steamid_short);
    snprintf(sig->nickname, sizeof(sig->nickname), "%s", g_players[id].nickname);

    g_current_frame[id].player_index = id;
    if (!g_replay_writer_queue.try_push(item))
    {
        kz_log(nullptr, "[KRP] The queue is full");
        return 0;
    }
    g_capture_state[id] = KzRunState::Recording;
    const auto approval = kz_map_current_approval();
    g_capture_generation[id] = approval.generation;
    g_capture_map_load[id] = approval.load;
    g_capture_has_frame[id] = false;
    g_capture_lost_event[id] = false;
    auto reset_checkpoints = reinterpret_cast<void (*)(int)>(MF_RequestFunction("kz_base_reset_checkpoints"));
    if (reset_checkpoints)
    {
        reset_checkpoints(id);
    }
    g_replay_writer_cv.notify_one();
    return 1;
}
int kz_rp_run_checkpoint(int id)
{
    if (!kz_run_accepts_events(g_capture_state[id]))
    {
        return 0;
    }
    krp_packet item = {};
    item.player_index = id;
    item.type = KRP_SIGNAL_EVENT;

    krp_signal* sig = reinterpret_cast<krp_signal*>(item.data);
    sig->event = KRP_EVENT_CHECKPOINT;

    g_current_frame[id].player_index = id;
    if (!g_replay_writer_queue.try_push(item))
    {
        g_capture_lost_event[id] = true;
        kz_log(nullptr, "[KRP] Run cannot be submitted after losing a replay event");
        return 0;
    }
    return 1;
}
int kz_rp_run_gocheck(int id)
{
    if (!kz_run_accepts_events(g_capture_state[id]))
    {
        return 0;
    }
    krp_packet item = {};
    item.player_index = id;
    item.type = KRP_SIGNAL_EVENT;

    krp_signal* sig = reinterpret_cast<krp_signal*>(item.data);
    sig->event = KRP_EVENT_GOCHECK;

    g_current_frame[id].player_index = id;
    if (!g_replay_writer_queue.try_push(item))
    {
        g_capture_lost_event[id] = true;
        kz_log(nullptr, "[KRP] Run cannot be submitted after losing a replay event");
        return 0;
    }
    return 1;
}
int kz_rp_run_paused(int id)
{
    if (!kz_run_can_pause(g_capture_state[id], g_capture_has_frame[id]))
    {
        return 0;
    }
    if (!kz_api_allow_pause || kz_api_allow_pause->value <= 0.0f)
    {
        kz_log(nullptr, "[KRP] Pause is disabled on global API servers (kz_api_allow_pause 0).");
        return 0;
    }

    krp_packet item = {};
    item.player_index = id;
    item.type = KRP_SIGNAL_PAUSE;

    g_current_frame[id].player_index = id;
    if (!g_replay_writer_queue.try_push(item))
    {
        kz_log(nullptr, "[KRP] The queue is full");
        return 0;
    }
    g_capture_state[id] = KzRunState::Paused;
    g_replay_writer_cv.notify_one();
    return 1;
}
int kz_rp_run_unpaused(int id)
{
    if (!kz_api_allow_pause || kz_api_allow_pause->value <= 0.0f)
    {
        return 0;
    }

    krp_packet item = {};
    item.player_index = id;
    item.type = KRP_SIGNAL_UNPAUSE;

    krp_signal* sig = reinterpret_cast<krp_signal*>(item.data);
    snprintf(sig->steamid_short, sizeof(sig->steamid_short), "%s", g_players[id].steamid_short);
    snprintf(sig->nickname, sizeof(sig->nickname), "%s", g_players[id].nickname);

    g_current_frame[id].player_index = id;
    if (!g_replay_writer_queue.try_push(item))
    {
        kz_log(nullptr, "[KRP] The queue is full");
        return 0;
    }
    g_capture_state[id] = KzRunState::Recording;
    const auto approval = kz_map_current_approval();
    g_capture_generation[id] = approval.generation;
    g_capture_map_load[id] = approval.load;
    g_capture_has_frame[id] = false;
    g_replay_writer_cv.notify_one();
    return 1;
}
int kz_rp_run_rejected(int id, bool delete_file)
{
    if (g_capture_state[id] == KzRunState::Idle)
    {
        return 0;
    }
    g_capture_state[id] = KzRunState::Idle;
    krp_packet item = {};
    item.player_index = id;
    item.type = KRP_SIGNAL_REJECT;

    krp_signal* sig = reinterpret_cast<krp_signal*>(item.data);
    sig->delete_file = delete_file;

    g_current_frame[id].player_index = id;
    if (!g_replay_writer_queue.try_push(item))
    {
        kz_log(nullptr, "[KRP] The queue is full");
        return 0;
    }
    g_replay_writer_cv.notify_one();
    return 1;
}

int kz_rp_run_finished(int id, float time, bool submit_run, uint8_t char_prefix)
{
    if (g_capture_state[id] == KzRunState::Idle)
    {
        return 0;
    }
    g_capture_state[id] = KzRunState::Idle;
    krp_packet item = {};
    item.player_index = id;
    item.type = KRP_SIGNAL_FINISH;

    krp_signal* sig = reinterpret_cast<krp_signal*>(item.data);
    sig->time = time;

    // Sample no_submit on the game thread. The writer runs later, after disconnect
    // may have cleared the flag or reused the slot.
    const bool no_submit = g_capture_lost_event[id] || g_players[id].no_submit.load(std::memory_order_relaxed);
    const auto approval = kz_map_current_approval();
    sig->submit = submit_run && !no_submit && g_capture_map_load[id] == approval.load &&
        kz_same_approval(g_capture_generation[id], approval.generation);
    if (sig->submit)
    {
        snprintf(sig->approval_generation, sizeof(sig->approval_generation), "%s", approval.generation.c_str());
        snprintf(sig->bsp_sha256, sizeof(sig->bsp_sha256), "%s", approval.bsp.sha256.c_str());
        sig->bsp_crc32 = approval.bsp.crc32;
    }
    sig->prefix = no_submit ? static_cast<uint8_t>('x') : kz_replay_filename_prefix(char_prefix);
    snprintf(sig->steamid_short, sizeof(sig->steamid_short), "%s", g_players[id].steamid_short);
    snprintf(sig->nickname, sizeof(sig->nickname), "%s", g_players[id].nickname);

    g_current_frame[id].player_index = id;
    if (!g_replay_writer_queue.try_push(item))
    {
        kz_log(nullptr, "[KRP] The queue is full");
        return 0;
    }
    g_replay_writer_cv.notify_one();
    return 1;
}
/***************************************************************************************************************/
/***************************************************************************************************************/
void kz_rp_init(void)
{
    kz_log_addq(&g_replay_writer_log);
    kz_log_addq(&g_replay_upload_log);
    kz_log_addq(&g_replay_compress_log);
    g_krp_running.store(true);

    g_replay_writer_thread   = std::thread(kz_rp_writer_thread);
    g_replay_upload_thread   = std::thread(kz_rp_upload_thread);
    g_replay_compress_thread = std::thread(kz_rp_compress_thread);
}
krp_header kz_rp_get_header(void)
{
    std::lock_guard<std::mutex> lock(g_header_mtx);
    return g_header;
}
void kz_rp_set_map_crc(uint32_t crc)
{
    std::lock_guard<std::mutex> lock(g_header_mtx);
    g_header.map.checksum = crc;
}

void kz_rp_update_header(void)
{
    char szIP[16];
    char szPort[16];
    const char* addr = CVAR_GET_STRING("net_address");
    split_net_address(addr, szIP, sizeof(szIP), szPort, sizeof(szPort));

    if (FStrEq(szIP, "0.0.0.0"))
    {
        snprintf(szIP, sizeof(szIP), "%s", CVAR_GET_STRING("ip"));
        snprintf(szPort, sizeof(szPort), "%s", CVAR_GET_STRING("port"));
    }

    {
        std::lock_guard<std::mutex> lock(g_header_mtx);

        g_header.magic          = KRP_MAGIC;
        g_header.version        = KRP_CURRENT_VERSION;
        g_header.server_ip      = inet_addr(szIP);
        g_header.server_port    = static_cast<uint16_t>(atoi(szPort));

        g_header.map.checksum = 0;
        snprintf(g_header.map.name, sizeof(g_header.map.name), "%s", STRING(gpGlobals->mapname));
        snprintf(g_header.community_name, sizeof(g_header.community_name), "%s",
            (kz_api_community_name && kz_api_community_name->string) ? kz_api_community_name->string : "");
    }

    const char* map = STRING(gpGlobals->mapname);
    if (!kz_ws_valid_replay_segment(map) || strlen(map) >= sizeof(g_header.map.name)) return;
    std::filesystem::path dir = g_data_dir / "kz_global" / "replays" / map;
    if (!std::filesystem::exists(dir))
    {
        std::error_code ec;
        if (std::filesystem::create_directories(dir, ec))
        {
            kz_log(nullptr, "Directory created: %s", std::filesystem::relative(dir, g_data_dir).string().c_str());
        }
        else
        {
            kz_log(nullptr, "Failed to create directory (%s): %s", std::filesystem::relative(dir, g_data_dir).string().c_str(), ec.message().c_str());
            return;
        }
    }
    kz_rp_prune_replays(STRING(gpGlobals->mapname), nullptr, kz_replay_prune_reason::MapLoad);
}
void kz_rp_prune_replays(const char* mapname, kz::queue<log_entry>* log_queue, kz_replay_prune_reason reason)
{
    if (!kz_ws_valid_replay_segment(mapname)) return;
    kz_rp_prune_replay_dir(g_data_dir / "kz_global" / "replays" / mapname, log_queue, reason);
}

void kz_rp_prune_replay_dir(const std::filesystem::path& map_dir, kz::queue<log_entry>* log_queue, kz_replay_prune_reason reason)
{
    const int max_replays = static_cast<int>(kz_api_replays_max->value);
    if (max_replays < 0)
    {
        return;
    }

    const int prune_trigger = kz_api_replays_prune_trigger
        ? static_cast<int>(kz_api_replays_prune_trigger->value)
        : 0;
    if (!kz_replay_should_prune(prune_trigger, reason))
    {
        return;
    }

    std::error_code ec;
    if (!std::filesystem::is_directory(map_dir, ec))
    {
        return;
    }

    std::vector<std::filesystem::path> replays;
    for (const auto& entry : std::filesystem::directory_iterator(map_dir, ec))
    {
        if (entry.is_regular_file(ec) && entry.path().extension() == ".krpz")
        {
            replays.push_back(entry.path());
        }
    }
    if (replays.size() <= static_cast<size_t>(max_replays))
    {
        return;
    }

    std::sort(replays.begin(), replays.end(),
        [](const std::filesystem::path& a, const std::filesystem::path& b) {
            return a.filename().string() < b.filename().string();
        });

    for (size_t i = static_cast<size_t>(max_replays); i < replays.size(); ++i)
    {
        if (std::filesystem::remove(replays[i], ec))
        {
            kz_log(log_queue, "[KRP] Pruned replay (%zu > %d): %s", i + 1, max_replays, replays[i].filename().string().c_str());
        }
        else if (ec)
        {
            kz_log(log_queue, "[KRP] Failed to prune replay %s: %s", replays[i].filename().string().c_str(), ec.message().c_str());
        }
    }
}
void kz_rp_uninit()
{
    g_krp_running.store(false);

    g_replay_writer_cv.notify_all();
    g_replay_upload_cv.notify_all();
    g_replay_compress_cv.notify_all();

    g_replay_writer_thread.join();
    g_replay_upload_thread.join();
    g_replay_compress_thread.join();
}
void kz_rp_set_cmd(int id, const usercmd_t* cmd)
{
    krp_frame* frame = reinterpret_cast<krp_frame*>(g_current_frame[id].data);
    frame->cmd.lerp_msec        = cmd->lerp_msec;
    frame->cmd.msec             = cmd->msec;

    frame->cmd.viewangles.x     = cmd->viewangles.x;
    frame->cmd.viewangles.y     = cmd->viewangles.y;
    frame->cmd.viewangles.z     = cmd->viewangles.z;

    frame->cmd.forwardmove      = cmd->forwardmove;
    frame->cmd.sidemove         = cmd->sidemove;
    frame->cmd.upmove           = cmd->upmove;
    frame->cmd.lightlevel       = cmd->lightlevel;
    frame->cmd.buttons          = cmd->buttons;
    frame->cmd.impulse          = cmd->impulse;
    frame->cmd.weaponselect     = cmd->weaponselect;

    frame->cmd.impact_index     = cmd->impact_index;

    frame->cmd.impact_position.x  = cmd->impact_position.x;
    frame->cmd.impact_position.y  = cmd->impact_position.y;
    frame->cmd.impact_position.z  = cmd->impact_position.z;
}
void kz_rp_set_vars(int id, const entvars_t* vars)
{
    krp_frame* frame = reinterpret_cast<krp_frame*>(g_current_frame[id].data);

    frame->vars.origin.x      = vars->origin.x;
    frame->vars.origin.y      = vars->origin.y;
    frame->vars.origin.z      = vars->origin.z;

    frame->vars.velocity.x    = vars->velocity.x;
    frame->vars.velocity.y    = vars->velocity.y;
    frame->vars.velocity.z    = vars->velocity.z;

    frame->vars.v_angle.x     = vars->v_angle.x;
    frame->vars.v_angle.y     = vars->v_angle.y;
    frame->vars.v_angle.z     = vars->v_angle.z;

    frame->vars.fixangle      = vars->fixangle;
    frame->vars.movetype      = vars->movetype;
    frame->vars.flags         = vars->flags;
    frame->vars.button        = vars->button;
    frame->vars.oldbuttons    = vars->oldbuttons;
    frame->vars.fuser2        = vars->fuser2;
}
void kz_rp_write_frame(int id)
{
    if (!kz_run_accepts_events(g_capture_state[id]))
    {
        return;
    }
    g_current_frame[id].player_index = id;
    g_current_frame[id].type = KRP_SIGNAL_FRAME;

    krp_frame* frame = reinterpret_cast<krp_frame*>(g_current_frame[id].data);
    frame->glb.frametime = gpGlobals->frametime;
    frame->glb.gametime  = gpGlobals->time;

    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    frame->glb.realtime  = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(now).count());

    if (!g_replay_writer_queue.try_push(g_current_frame[id]))
    {
        assert(!"This is not supposed to happend.");
    }
    else
    {
        g_capture_has_frame[id] = true;
        g_replay_writer_cv.notify_one();
    }
}
bool kz_rp_compress_and_upload_async(ws_upload upr)
{
    if (!g_replay_upload_queue.try_push(upr))
    {
        kz_log(nullptr, "[KRP] The queue is full");
        return false;
    }
    g_replay_upload_cv.notify_one();
    return true;
}
/***************************************************************************************************************/
/***************************************************************************************************************/
static uint64_t kz_rp_timestamp_from_header(FILE* fp)
{
    if (!fp)
    {
        return 0;
    }

    long current_pos = ftell(fp);
    if (current_pos < 0)
    {
        return 0;
    }

    size_t ts_offset = offsetof(krp_header, timestamp);
    uint64_t ts = 0;

    if (fseek(fp, (long)ts_offset, SEEK_SET) == 0)
    {
        if (fread(&ts, sizeof(uint64_t), 1, fp) != 1)
        {
            ts = 0;
        }
    }
    fseek(fp, current_pos, SEEK_SET);
    return ts;
}
std::string kz_rp_mapname_from_header(FILE* fp)
{
    if (!fp)
    {
        return "";
    }

    long current_pos = ftell(fp);
    if (current_pos < 0)
    {
        return "";
    }

    size_t name_offset = offsetof(krp_header, map.name);
    char buffer[64] = {0};

    if (fseek(fp, (long)name_offset, SEEK_SET) != 0 || fread(buffer, sizeof(char), 63, fp) == 0)
    {
        fseek(fp, current_pos, SEEK_SET);
        return "";
    }
    fseek(fp, current_pos, SEEK_SET);

    return std::string(buffer);
}
static void kz_rp_write_run_to_header(FILE *fp, uint32_t checkpoints, uint32_t teleports)
{
    if (!fp)
    {
        return;
    }

    long current_pos = ftell(fp);
    if (current_pos < 0)
    {
        return;
    }

    size_t cp_offset = offsetof(krp_header, run.checkpoints);
    size_t tp_offset = offsetof(krp_header, run.teleports);

    if (fseek(fp, (long)cp_offset, SEEK_SET) == 0)
    {
        fwrite(&checkpoints, sizeof(uint32_t), 1, fp);
    }
    if (fseek(fp, (long)tp_offset, SEEK_SET) == 0)
    {
        fwrite(&teleports, sizeof(uint32_t), 1, fp);
    }

    fseek(fp, current_pos, SEEK_SET);
    return;
}
static void kz_rp_run_from_header(FILE *fp, uint32_t *checkpoints, uint32_t *teleports)
{
    if (!fp || !checkpoints || !teleports)
    {
        return;
    }

    long current_pos = ftell(fp);
    if (current_pos < 0)
    {
        return;
    }

    size_t cp_offset = offsetof(krp_header, run.checkpoints);
    size_t tp_offset = offsetof(krp_header, run.teleports);
    bool success = false;

    if (fseek(fp, (long)cp_offset, SEEK_SET) == 0 && fread(checkpoints, sizeof(uint32_t), 1, fp) == 1)
    {
        if (fseek(fp, (long)tp_offset, SEEK_SET) == 0 && fread(teleports, sizeof(uint32_t), 1, fp) == 1)
        {
            success = true;
        }
    }
    if (!success)
    {
        *checkpoints = 0;
        *teleports = 0;
    }

    fseek(fp, current_pos, SEEK_SET);
    return;
}
static void kz_rp_write_frametype(FILE* fp, krp_packet* curr, uint8_t frametype)
{
    fwrite(&frametype, sizeof(frametype), 1, fp);

    if (frametype == KRP_FRAMETYPE_KEYFRAME)
    {
        krp_mask mask = {};
        memset(&mask, 0xFF, sizeof(mask));
        fwrite(&mask, sizeof(mask), 1, fp);
    }
}
static void kz_rp_write_event(FILE* fp, uint8_t event)
{
    fputc(KRP_FRAMETYPE_EVENT, fp);
    fputc(event, fp);
}
static void kz_rp_write_keyframe(FILE* fp, krp_packet* curr)
{
    krp_frame* frame = reinterpret_cast<krp_frame*>(curr->data);
    fwrite(&frame->cmd, sizeof(frame->cmd), 1, fp);
    fwrite(&frame->vars, sizeof(frame->vars), 1, fp);
    fwrite(&frame->glb, sizeof(frame->glb), 1, fp);
}
static void kz_rp_write_delta(FILE* fp, krp_packet* curr, krp_packet* last)
{
    krp_mask mask = {};
    const size_t size = sizeof(krp_frame);

    uint8_t buffer[size];
    size_t idx = 0;

    uint8_t* pCurr = reinterpret_cast<uint8_t*>(curr->data); // krp_frame
    uint8_t* pLast = reinterpret_cast<uint8_t*>(last->data); // krp_frame

    uint8_t* pMask  = reinterpret_cast<uint8_t*>(&mask);
    uint8_t diff = 0;
    size_t block = 0;
    size_t bit = 0;

    for (size_t i = 0; i < size; ++i)
    {
        diff = pCurr[i] ^ pLast[i];
        if (diff != 0)
        {
            block = (i / 8);
            bit = (i & 7);

            pMask[block] |= (1ULL << bit);
            buffer[idx++] = diff;
        }
    }
    fwrite(&mask, sizeof(mask), 1, fp);
    if (idx > 0)
    {
        fwrite(buffer, idx, 1, fp);
    }
}
static bool kz_rp_read_file(const char* file, std::vector<uint8_t>& out)
{
    FILE* fp = fopen(file, "rb");
    if (!fp)
    {
        return false;
    }

    fseek(fp, 0, SEEK_END);
    long size = ftell(fp);
    rewind(fp);

    if (size <= 0)
    {
        fclose(fp);
        return false;
    }

    out.resize(static_cast<size_t>(size));
    size_t read_bytes = fread(out.data(), 1, out.size(), fp);
    fclose(fp);

    return (read_bytes == out.size());
}
static FILE* kz_rp_compress_file(const char* file)
{
    std::vector<uint8_t> src_buffer;
    if (!kz_rp_read_file(file, src_buffer))
    {
        return nullptr;
    }

    const int c_level = static_cast<int>(kz_api_replays_clevel->value);

    std::vector<uint8_t> dst_buffer;
    const krp::error err = krp::compress(src_buffer, dst_buffer, c_level);
    if (err != krp::error::ok)
    {
        kz_log(&g_replay_upload_log, "[KRP] Compression failed (%s): %s", krp::error_str(err), file);
        return nullptr;
    }

    std::filesystem::path compressed_path(file);
    compressed_path.replace_extension(KRP_EXT_COMPRESSED);

    FILE* out_fp = fopen(compressed_path.string().c_str(), "wb+");
    if (!out_fp)
    {
        return nullptr;
    }

    fwrite(dst_buffer.data(), 1, dst_buffer.size(), out_fp);
    rewind(out_fp);
    return out_fp;
}
bool kz_rp_compress_replay(const std::filesystem::path& file)
{
    FILE* fp = kz_rp_compress_file(file.string().c_str());
    if (!fp)
    {
        return false;
    }
    fclose(fp);
    return true;
}
bool kz_rp_decompress_replay(const std::filesystem::path& file)
{
    std::vector<uint8_t> src;
    if (!kz_rp_read_file(file.string().c_str(), src))
    {
        return false;
    }

    std::vector<uint8_t> restored;
    if (krp::decompress(src, restored) != krp::error::ok)
    {
        return false;
    }

    std::filesystem::path out_path(file);
    out_path.replace_extension(KRP_EXT_RAW);

    FILE* out_fp = fopen(out_path.string().c_str(), "wb");
    if (!out_fp)
    {
        return false;
    }
    size_t written = fwrite(restored.data(), 1, restored.size(), out_fp);
    fclose(out_fp);
    return (written == restored.size());
}
static void kz_rp_writer_thread(void)
{
    static FILE* s_fd[33];
    static krp_packet s_last[33];
    static size_t s_counter[33];
    static KrpStartEvents s_start_events[33];
    static uint32_t s_checkpoints[33];
    static uint32_t s_gochecks[33];

    static char s_filepath[33][255];

    kz_storage_init();
    while (g_krp_running.load() || !g_replay_writer_queue.empty())
    {
        while (krp_packet* s_curr = g_replay_writer_queue.front())
        {
            int id = s_curr->player_index;
            switch (s_curr->type)
            {
                case KRP_SIGNAL_START:
                {
                    s_start_events[id].reset();
                    s_checkpoints[id] = 0;
                    s_gochecks[id] = 0;

                    if(s_fd[id])
                    {
                        fclose(s_fd[id]);
                        s_fd[id] = nullptr;

                        kz_log(&g_replay_writer_log, "[KRP] run_start: closing active file descriptor for player (%d)", id);
                    }

                    krp_signal* sig     = reinterpret_cast<krp_signal*>(s_curr->data);
                    krp_header header   = kz_rp_get_header();
                    const char* mapname = header.map.name;

                    if (!kz_ws_valid_replay_segment(sig->steamid_short) || !kz_ws_valid_replay_segment(mapname))
                    {
                        kz_log(&g_replay_writer_log, "[KRP] ERROR: Invalid steamid or map name for player (%d)", id);
                        break;
                    }

                    header.timestamp = sig->ts;
                    header.run = {};

                    std::filesystem::path path = g_data_dir / "kz_global" / "replays" / mapname / sig->steamid_short;
                    snprintf(s_filepath[id], sizeof(s_filepath[0]), "%s.tmp", path.string().c_str());
                    snprintf(header.player.name, sizeof(header.player.name), "%s", sig->nickname);
                    snprintf(header.player.steamid, sizeof(header.player.steamid), "STEAM_%c:%c:%s", sig->steamid_short[0], sig->steamid_short[1], sig->steamid_short + 2);

                    s_fd[id] = fopen(s_filepath[id], "wb+");
                    if (s_fd[id])
                    {
                        fwrite(&header, sizeof(header), 1, s_fd[id]);
                    }
                    else
                    {
                        kz_log(&g_replay_writer_log, "[KRP] ERROR: Could not create %s.tmp (%s)", std::filesystem::relative(path, g_data_dir).string().c_str(), strerror(errno));
                    }
                    memset(&s_last[id], 0, sizeof(s_last[0]));
                    s_counter[id] = 0;
                    break;
                }
                case KRP_SIGNAL_EVENT:
                {
                    if (!s_fd[id])
                    {
                        break;
                    }
                    const auto event = reinterpret_cast<krp_signal*>(s_curr->data)->event;
                    if (!s_start_events[id].defer_until_keyframe(event))
                    {
                        kz_rp_write_event(s_fd[id], event);
                    }
                    if (event == KRP_EVENT_CHECKPOINT)
                    {
                        s_checkpoints[id]++;
                    }
                    else if (event == KRP_EVENT_GOCHECK)
                    {
                        s_gochecks[id]++;
                    }
                    break;
                }
                case KRP_SIGNAL_FRAME:
                {
                    if (s_fd[id])
                    {
                        // TODO: write in chunks, less i/o
                        if (!s_counter[id])
                        {
                            // We write a full frame (no delta) when the run just started or got unpaused (savepos)
                            kz_rp_write_frametype(s_fd[id], s_curr, KRP_FRAMETYPE_KEYFRAME);
                            kz_rp_write_keyframe(s_fd[id], s_curr);
                            s_start_events[id].after_keyframe([fp = s_fd[id]](uint8_t event) {
                                kz_rp_write_event(fp, event);
                            });
                        }
                        else
                        {
                            kz_rp_write_frametype(s_fd[id], s_curr, KRP_FRAMETYPE_DELTA);
                            kz_rp_write_delta(s_fd[id], s_curr, &s_last[id]);
                        }
                        memcpy(&s_last[id], s_curr, sizeof(s_last[0]));
                        s_counter[id]++;
                    }
                    break;
                }
                case KRP_SIGNAL_PAUSE:
                {
                    if (s_fd[id])
                    {
                        kz_rp_write_run_to_header(s_fd[id], s_checkpoints[id], s_gochecks[id]);

                        fclose(s_fd[id]);
                        s_fd[id] = nullptr;
                    }
                    else
                    {
                        kz_log(&g_replay_writer_log, "[KRP] run_pause: no file descriptor for player (%d)", id);
                    }
                    break;
                }
                case KRP_SIGNAL_UNPAUSE:
                {
                    krp_signal* sig     = reinterpret_cast<krp_signal*>(s_curr->data);
                    krp_header header   = kz_rp_get_header();
                    const char* mapname = header.map.name;

                    if (!kz_ws_valid_replay_segment(sig->steamid_short) || !kz_ws_valid_replay_segment(mapname))
                    {
                        kz_log(&g_replay_writer_log, "[KRP] ERROR: Invalid steamid or map name for player (%d)", id);
                        break;
                    }

                    std::filesystem::path path = g_data_dir / "kz_global" / "replays" / mapname / sig->steamid_short;
                    snprintf(s_filepath[id], sizeof(s_filepath[0]), "%s.tmp", path.string().c_str());

                    if (s_fd[id])
                    {
                        fclose(s_fd[id]);
                        s_fd[id] = nullptr;

                        kz_log(&g_replay_writer_log, "[KRP] run_unpause: closing active file descriptor for player (%d)", id);
                    }
                    if (!s_fd[id])
                    {
                        s_fd[id] = fopen(s_filepath[id], "rb+");
                        s_counter[id] = 0;

                        if (s_fd[id])
                        {
                            fseek(s_fd[id], 0, SEEK_END);
                            s_start_events[id].has_frame = ftell(s_fd[id]) > static_cast<long>(sizeof(krp_header));
                            kz_rp_run_from_header(s_fd[id], &s_checkpoints[id], &s_gochecks[id]);
                        }
                    }
                    if (!s_fd[id])
                    {
                        kz_log(&g_replay_writer_log, "[KRP] ERROR: Could not open %s.tmp (%s)", std::filesystem::relative(path, g_data_dir).string().c_str(), strerror(errno));
                    }
                    break;
                }
                case KRP_SIGNAL_REJECT:
                {
                    s_start_events[id].reset();
                    if (s_fd[id])
                    {
                        fclose(s_fd[id]);
                        s_fd[id] = nullptr;

                        krp_signal* sig = reinterpret_cast<krp_signal*>(s_curr->data);
                        if(sig->delete_file)
                        {
                            unlink(s_filepath[id]);
                        }
                    }
                    else
                    {
                        kz_log(&g_replay_writer_log, "[KRP] run_reject: no file descriptor for player (%d)", id);
                    }
                    s_checkpoints[id] = 0;
                    s_gochecks[id] = 0;
                    break;
                }
                case KRP_SIGNAL_FINISH:
                {
                    if (s_fd[id])
                    {
                        if (!s_start_events[id].has_frame)
                        {
                            kz_log(&g_replay_writer_log, "[KRP] Discarding finish without a captured frame for player (%d)", id);
                            fclose(s_fd[id]);
                            s_fd[id] = nullptr;
                            unlink(s_filepath[id]);
                            s_start_events[id].reset();
                            break;
                        }
                        char new_path[255];
                        krp_signal* sig     = reinterpret_cast<krp_signal*>(s_curr->data);
                        std::string mapname = kz_rp_mapname_from_header(s_fd[id]);

                        if (!kz_ws_valid_replay_segment(sig->steamid_short) || !kz_ws_valid_replay_segment(mapname.c_str()))
                        {
                            kz_log(&g_replay_writer_log, "[KRP] ERROR: Invalid steamid or map name for player (%d)", id);
                            fclose(s_fd[id]);
                            s_fd[id] = nullptr;
                            unlink(s_filepath[id]);
                            break;
                        }

                        char uid_str[64];
                        char ts_str[16];

                        to_base36(kz_rp_timestamp_from_header(s_fd[id]), ts_str, sizeof(ts_str));
                        snprintf(uid_str, sizeof(uid_str), "%d_%08u_%s_%s", (s_gochecks[id] > 0 ? 1:0), static_cast<uint32_t>(sig->time * 1000.0f), sig->steamid_short, ts_str);

                        const uint8_t prefix = kz_replay_filename_prefix(sig->prefix);
                        if (prefix != 0)
                        {
                            uid_str[0] = static_cast<char>(prefix);
                        }

                        std::filesystem::path npath = g_data_dir / "kz_global" / "replays" / uid_str;
                        npath.replace_extension(KRP_EXT_RAW);
                        snprintf(new_path, sizeof(new_path), "%s", npath.string().c_str());

                        fseek(s_fd[id], 0, SEEK_SET);

                        krp_header temp_header;
                        if (fread(&temp_header, sizeof(krp_header), 1, s_fd[id]) == 1)
                        {
                            strncpy(temp_header.player.name, sig->nickname, sizeof(temp_header.player.name) - 1);
                            temp_header.player.name[sizeof(temp_header.player.name) - 1] = '\0';

                            if (sig->submit) temp_header.map.checksum = sig->bsp_crc32;
                            temp_header.run.checkpoints = s_checkpoints[id];
                            temp_header.run.teleports   = s_gochecks[id];

                            fseek(s_fd[id], 0, SEEK_SET);
                            fwrite(&temp_header, sizeof(krp_header), 1, s_fd[id]);
                            fflush(s_fd[id]);
                        }

                        fclose(s_fd[id]);
                        s_fd[id] = nullptr;

                        if (rename(s_filepath[id], new_path) == 0)
                        {
                            kz_log(&g_replay_writer_log, "[KRP] Saved replay: %s", std::filesystem::relative(npath, g_data_dir).string().c_str());
                        }
                        else
                        {
                            kz_log(&g_replay_writer_log, "[KRP] ERROR: Rename failed (%s)", strerror(errno));
                            break;
                        }
                        if (!sig->submit)
                        {
                            // Records that don't go through the submission process don't have a lazy compression which is during upload
                            // kz_rp_prune_replays() goes through only replays/<map> directories. Files that are not compressed - live outside the map directory and await upload

                            if (!g_replay_compress_queue.try_push(npath))
                            {
                                kz_log(&g_replay_writer_log, "[KRP] The queue is full");
                            }
                            g_replay_compress_cv.notify_one();
                        }
                        else
                        {
                            JSON_Value* data_val = json_value_init_object();
                            JSON_Object* data_obj = json_value_get_object(data_val);

                            char steamid[35];
                            snprintf(steamid, sizeof(steamid), "STEAM_%c:%c:%s", sig->steamid_short[0], sig->steamid_short[1], sig->steamid_short + 2);

                            json_object_set_string(data_obj, "steamid",     steamid);
                            kz_map_write_bsp(data_obj, {mapname, sig->bsp_sha256, sig->bsp_crc32});
                            json_object_set_string(data_obj, "approval_generation", sig->approval_generation);
                            json_object_set_number(data_obj, "time_ms",     (double)(int64_t)(sig->time * 1000.0f));
                            json_object_set_number(data_obj, "checkpoints", s_checkpoints[id]);
                            json_object_set_number(data_obj, "gochecks",    s_gochecks[id]);
                            json_object_set_string(data_obj, "local_uid",   uid_str);

                            const auto entry = kz_ws_store_msg(WSMsgOut::ADD_RECORD, data_val, &g_replay_writer_log);
                            if (!entry.message)
                            {
                                kz_log(&g_replay_writer_log, "[KRP] Submission not queued. Raw replay retained for %s", uid_str);
                            }
                        }
                    }
                    else
                    {
                        kz_log(&g_replay_writer_log, "[KRP] run_finish: no file descriptor for player (%d)", id);
                    }
                    break;
                }
            }
            g_replay_writer_queue.pop();
        }
        std::unique_lock<std::mutex> lock(g_replay_writer_mtx);
        g_replay_writer_cv.wait(lock, []{ return (!g_replay_writer_queue.empty() || !g_krp_running.load()); });
    }
    for (int i = 0; i < 33; i++)
    {
        if (s_fd[i])
        {
            fclose(s_fd[i]);
            s_fd[i] = nullptr;
        }
    }
    kz_storage_uninit();
}
static void kz_rp_upload_thread(void)
{
    while (g_krp_running.load() || !g_replay_upload_queue.empty())
    {
        while (ws_upload* item = g_replay_upload_queue.front())
        {
            if (!kz_ws_is_active_upload(*item))
            {
                kz_ws_release_active_upload(item->local_uid, item->id);
                g_replay_upload_queue.pop();
                continue;
            }
            std::filesystem::path pathname = item->filepath;
            FILE* fp = nullptr;

            if (pathname.extension() == KRP_EXT_COMPRESSED)
            {
                fp = fopen(pathname.string().c_str(), "rb");
            }
            else
            {
                fp = kz_rp_compress_file(pathname.string().c_str());
                if (!fp)
                {
                    kz_log(&g_replay_upload_log, "[UPLOAD] Failed to compress file: %s", std::filesystem::relative(pathname, g_data_dir).string().c_str());
                    kz_ws_release_active_upload(item->local_uid, item->id);
                    g_replay_upload_queue.pop();
                    continue;
                }
            }
            if (!fp)
            {
                kz_log(&g_replay_upload_log, "[UPLOAD] fopen failure: %s", strerror(errno));
                kz_ws_release_active_upload(item->local_uid, item->id);
                g_replay_upload_queue.pop();
                continue;
            }

            const size_t max_data_per_chunk = (CHUNK_SIZE - sizeof(ws_uchunk_header));
            const long file_size = fseek(fp, 0, SEEK_END) == 0 ? ftell(fp) : -1;
            const uint32_t total_chunks = file_size > 0
                ? (static_cast<uint64_t>(file_size) + max_data_per_chunk - 1) / max_data_per_chunk
                : 0;
            rewind(fp);

            if (kz_api_log_upload->value > 0.0f)
            {
                kz_log(&g_replay_upload_log, "[UPLOAD] Starting: (id: %llu) - (%u chunks)", item->id, total_chunks);
            }

            ws_uchunk_header* header = nullptr;

            char buffer[CHUNK_SIZE];
            char* data_ptr = buffer + sizeof(ws_uchunk_header);
            size_t bytes = 0;

            auto last_log_time = std::chrono::steady_clock::now();
            bool sent_all = total_chunks > 0;
            for (uint32_t i = 0; i < total_chunks; ++i)
            {
                bytes = fread(data_ptr, 1, max_data_per_chunk, fp);
                if (!bytes || !kz_ws_is_active_upload(*item))
                {
                    sent_all = false;
                    break;
                }
                {
                    header = reinterpret_cast<ws_uchunk_header*>(buffer);
                    memset(header, 0, sizeof(*header));

                    header->id             = 0;
                    header->chunk_index    = i;
                    header->chunk_checksum = UTIL_CRC32(data_ptr, bytes);
                    header->chunk_total    = static_cast<uint64_t>(total_chunks);
                    memcpy(header->local_uid, item->local_uid, sizeof(header->local_uid));

                    if (!g_websocket.sendBinary(std::string(buffer, sizeof(*header) + bytes)).success)
                    {
                        sent_all = false;
                        break;
                    }
                    // Stay under API replay byte rate limit (~5 MiB/s per server).
                    std::this_thread::sleep_for(std::chrono::milliseconds(13));
                }
                if (kz_api_log_upload->value > 0.0f)
                {
                    auto now     = std::chrono::steady_clock::now();
                    auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(now - last_log_time).count();
                    if (elapsed > 1 || i >= (total_chunks - 1) || i == 0)
                    {
                        float p = (static_cast<float>(i + 1) / static_cast<float>(total_chunks)) * 100.0f;
                        kz_log(&g_replay_upload_log, "[UPLOAD] (id: %llu): %u/%u chunks (%0.1f%%) complete.", item->id, (i + 1), total_chunks, p);
                        last_log_time = now;
                    }
                }
            }
            if (sent_all)
            {
                kz_ws_wait_for_file_ack(*item);
            }
            else
            {
                kz_ws_release_active_upload(item->local_uid, item->id);
            }
            g_replay_upload_queue.pop();
            fclose(fp);
        }
        {
            std::unique_lock<std::mutex> lock(g_replay_upload_mtx);
            g_replay_upload_cv.wait(lock, []{ return (!g_replay_upload_queue.empty() || !g_krp_running.load()); });
        }
    }
}
static void kz_rp_compress_thread(void)
{
    while (g_krp_running.load() || !g_replay_compress_queue.empty())
    {
        while (std::filesystem::path* item = g_replay_compress_queue.front())
        {
            std::filesystem::path src = *item;
            g_replay_compress_queue.pop();

            FILE* fp = kz_rp_compress_file(src.string().c_str());
            if (!fp)
            {
                kz_log(&g_replay_compress_log, "[COMPRESS] Failed to compress: %s", src.filename().string().c_str());
                continue;
            }
            fclose(fp);

            std::filesystem::path compressed = src;
            compressed.replace_extension(KRP_EXT_COMPRESSED);

            fp = fopen(src.string().c_str(), "rb");
            if (!fp)
            {
                kz_log(&g_replay_compress_log, "[COMPRESS] fopen failure: %s", strerror(errno));
                std::error_code rm_ec;
                std::filesystem::remove(compressed, rm_ec);
                continue;
            }

            std::string mapname = kz_rp_mapname_from_header(fp);
            fclose(fp);

            if (mapname.empty() || !kz_ws_valid_replay_segment(mapname.c_str()))
            {
                kz_log(&g_replay_compress_log, "[COMPRESS] Invalid map name in header: %s", src.filename().string().c_str());
                std::error_code rm_ec;
                std::filesystem::remove(compressed, rm_ec);
                continue;
            }

            std::filesystem::path dst = g_data_dir / "kz_global" / "replays" / mapname / compressed.filename();
            std::error_code ec;
            std::filesystem::create_directories(dst.parent_path(), ec);

            if (!ec)
            {
                std::filesystem::rename(compressed, dst, ec);
            }
            if (ec)
            {
                kz_log(&g_replay_compress_log, "[COMPRESS] Move failed (%s): %s", ec.message().c_str(), compressed.filename().string().c_str());
                std::filesystem::remove(compressed, ec);
                continue;
            }
            std::filesystem::remove(src, ec);
        }
        {
            std::unique_lock<std::mutex> lock(g_replay_compress_mtx);
            g_replay_compress_cv.wait_for(lock, std::chrono::seconds(1), []{ return !g_replay_compress_queue.empty() || !g_krp_running.load(); });
        }
    }
}
