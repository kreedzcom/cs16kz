#include "amxxmodule.h"

#include "pdata.h"
#include "kz_ws.h"
#include "kz_map_whitelist.h"
#include "kz_util.h"
#include "kz_cvars.h"
#include "kz_replay.h"
#include "kz_replay_uid.h"
#include "kz_storage.h"
#include "kz_natives.h"

extern bool g_initialized; // main.cpp; false = module disabled (no ReHLDS / gamedata hooks)

map_info_t g_current_map_info;
static std::map<int64_t, int> g_plugin_callbacks;
void kz_call_map_info_forward(int fwd, const char* map, const char* pro, const char* noob, int* map_props, size_t map_props_size)
{
    auto props = MF_PrepareCellArray(map_props, map_props_size);

    MF_ExecuteForward(fwd, map, pro, noob, props);
    MF_UnregisterSPForward(fwd);
}

static inline int validate_active(AMX* amx)
{
    if (!g_initialized)
    {
        MF_LogError(amx, AMX_ERR_NATIVE, "KZ Global API module is disabled (no ReHLDS and no usable gamedata signatures)");
        return 0;
    }
    return 1;
}
static inline int validate_params(AMX* amx, cell* params, int min_params)
{
    int total_params = (params[0] / sizeof(cell));
    if (total_params < min_params)
    {
        MF_LogError(amx, AMX_ERR_NATIVE, "Expected at least %d params, got %d", min_params, total_params);
        return 0;
    }
    return 1;
}
static inline int validate_player(AMX* amx, int id) 
{
    if (id < 1 || id > gpGlobals->maxClients)
    {
        MF_LogError(amx, AMX_ERR_NATIVE, "Invalid player index %d", id);
        return 0;
    }
    if (!MF_IsPlayerIngame(id))
    {
        MF_LogError(amx, AMX_ERR_NATIVE, "Player not in-game");
        return 0;
    }
    if (MF_IsPlayerBot(id)) 
    {
        MF_LogError(amx, AMX_ERR_NATIVE, "Bots can't make records!");
        return 0;
    }
    if (!MF_IsPlayerAlive(id)) 
    {
        MF_LogError(amx, AMX_ERR_NATIVE, "Player not alive");
        return 0;
    }
    return id;
}

/* native kz_api_get_map_details(mapname[], handler[]); */
static cell AMX_NATIVE_CALL kz_api_get_map_details(AMX* amx, cell* params)
{
    if (!validate_active(amx) || !validate_params(amx, params, 2))
    {
        return 0;
    }

    int len = 0;
    char* mapname = MF_GetAmxString(amx, params[1], 0, &len);
    char* handler = MF_GetAmxString(amx, params[2], 1, &len);

    int fwd = MF_RegisterSPForwardByName(amx, handler, FP_STRING, FP_STRING, FP_STRING, FP_ARRAY, FP_DONE);
    if (fwd == -1)
    {
        MF_LogError(amx, AMX_ERR_NATIVE, "Function is not present \"%s\"", handler);
        return 0;
    }
    if (FStrEq(mapname, STRING(gpGlobals->mapname)) && g_current_map_info.updated)
    {
        kz_call_map_info_forward(fwd, mapname, g_current_map_info.szWR_Pro, g_current_map_info.szWR_Noob, g_current_map_info.map_props, ARRAYSIZE(g_current_map_info.map_props));
        return 1;
    }

    JSON_Value* data_val = json_value_init_object();
    JSON_Object* data_obj = json_value_get_object(data_val);
    json_object_set_string(data_obj, "map_name", mapname);

    const auto entry = kz_ws_store_msg(WSMsgOut::WANT_MAP_INFO, data_val);
    if (!entry.message)
    {
        MF_UnregisterSPForward(fwd);
        return 0;
    }
    g_plugin_callbacks.emplace(entry.msg_id, fwd);
    kz_ws_queue_msg(entry.message, entry.msg_id);
    return 1;
}

/* native kz_api_run_started(id) */
static cell AMX_NATIVE_CALL kz_api_is_map_approved(AMX* amx, cell*)
{
    return validate_active(amx) && !kz_map_current_approval().generation.empty();
}

static int g_fwd_map_approval = -1;

void kz_api_notify_map_approval(bool approved)
{
    if (g_fwd_map_approval != -1) MF_ExecuteForward(g_fwd_map_approval, static_cast<cell>(approved));
}

static cell AMX_NATIVE_CALL kz_api_run_started(AMX* amx, cell* params)
{
    if (!validate_active(amx) || !validate_params(amx, params, 1))
    {
        return 0;
    }

    int id = validate_player(amx, params[1]);
    return (id ? kz_rp_run_started(id) : 0);
}

/* native kz_api_run_checkpoint(id) */
static cell AMX_NATIVE_CALL kz_api_run_checkpoint(AMX* amx, cell* params)
{
    if (!validate_active(amx) || !validate_params(amx, params, 1))
    {
        return 0;
    }

    int id = validate_player(amx, params[1]);
    return (id ? kz_rp_run_checkpoint(id) : 0);
}

/* native kz_api_run_gocheck(id) */
static cell AMX_NATIVE_CALL kz_api_run_gocheck(AMX* amx, cell* params)
{
    if (!validate_active(amx) || !validate_params(amx, params, 1))
    {
        return 0;
    }

    int id = validate_player(amx, params[1]);
    return (id ? kz_rp_run_gocheck(id) : 0);
}

/* native kz_api_run_paused(id) */
static cell AMX_NATIVE_CALL kz_api_run_paused(AMX* amx, cell* params)
{
    if (!validate_active(amx) || !validate_params(amx, params, 1))
    {
        return 0;
    }

    int id = params[1];
    if (id < 1 || id > gpGlobals->maxClients)
    {
        MF_LogError(amx, AMX_ERR_NATIVE, "Invalid player index %d", id);
        return 0;
    }
    return kz_rp_run_paused(id);
}

/* native kz_api_run_unpaused(id) */
static cell AMX_NATIVE_CALL kz_api_run_unpaused(AMX* amx, cell* params)
{
    if (!validate_active(amx) || !validate_params(amx, params, 1))
    {
        return 0;
    }

    int id = validate_player(amx, params[1]);
    return (id ? kz_rp_run_unpaused(id) : 0);
}

/* native kz_api_run_rejected(id, bool:delete_file) */
static cell AMX_NATIVE_CALL kz_api_run_rejected(AMX* amx, cell* params)
{
    if (!validate_active(amx) || !validate_params(amx, params, 2))
    {
        return 0;
    }

    int id = params[1];

    if (id < 1 || id > gpGlobals->maxClients)
    {
        MF_LogError(amx, AMX_ERR_NATIVE, "Invalid player index %d", id);
        return 0;
    }
    if (!MF_IsPlayerIngame(id))
    {
        MF_LogError(amx, AMX_ERR_NATIVE, "Player not in-game");
        return 0;
    }
    if (MF_IsPlayerBot(id)) 
    {
        MF_LogError(amx, AMX_ERR_NATIVE, "Bots can't make records!");
        return 0;
    }
    return kz_rp_run_rejected(id, static_cast<bool>(params[2]));
}
/* native kz_api_run_finished(id, Float:time, bool:submit_run = true, char_prefix = 0) */
static cell AMX_NATIVE_CALL kz_api_run_finished(AMX* amx, cell* params)
{
    if (!validate_active(amx) || !validate_params(amx, params, 2))
    {
        return 0;
    }

    // Defaults live in the .inc, so plugins compiled before those arguments
    // existed still pass only (id, time). Do not read past params[0].
    const int argc = params[0] / sizeof(cell);
    const bool submit_run = (argc >= 3) ? (params[3] != 0) : true;
    const uint8_t char_prefix = (argc >= 4) ? static_cast<uint8_t>(params[4]) : 0;

    int id = validate_player(amx, params[1]);
    return (id ? kz_rp_run_finished(id, amx_ctof(params[2]), submit_run, char_prefix) : 0);
}

static cell AMX_NATIVE_CALL kz_api_del_record(AMX* amx, cell* params)
{
    if (!validate_active(amx) || !validate_params(amx, params, 2))
    {
        return 0;
    }

    int len = 0;
    char* mapname_ptr = MF_GetAmxString(amx, params[1], 0, &len);
    char* local_uid_ptr = MF_GetAmxString(amx, params[2], 1, &len);

    if (!mapname_ptr || !local_uid_ptr || !mapname_ptr[0] || !local_uid_ptr[0])
    {
        return 0;
    }

    char mapname[64] = {0};
    char local_uid[64] = {0};
    snprintf(mapname, sizeof(mapname), "%s", mapname_ptr);
    snprintf(local_uid, sizeof(local_uid), "%s", local_uid_ptr);

    if (!kz_ws_valid_replay_segment(mapname) || !kz_ws_valid_replay_segment(local_uid))
    {
        return 0;
    }

    const char* record_id = nullptr;
    if (params[0] / sizeof(cell) >= 3)
    {
        const char* value = MF_GetAmxString(amx, params[3], 2, &len);
        if (value && value[0])
        {
            if (kz_replay_cache_uid(local_uid, value).empty())
            {
                return 0;
            }
            record_id = value;
        }
    }
    kz_ws_delete_record_replay(mapname, local_uid, record_id);
    return 1;
}

static cell AMX_NATIVE_CALL kz_api_get_replay(AMX* amx, cell* params)
{
    if (!validate_active(amx) || !validate_params(amx, params, 1))
    {
        return 0;
    }

    int len = 0;
    char* mapname = MF_GetAmxString(amx, params[1], 0, &len);
    if (!mapname || !mapname[0])
    {
        return 0;
    }

    return kz_ws_try_fetch_replay(mapname) ? 1 : 0;
}

AMX_NATIVE_INFO kz_api_natives[] =
{
    {"kz_api_get_map_details",  kz_api_get_map_details},
    {"kz_api_is_map_approved",  kz_api_is_map_approved},
    {"kz_api_run_started",      kz_api_run_started},
    {"kz_api_run_checkpoint",   kz_api_run_checkpoint},
    {"kz_api_run_gocheck",      kz_api_run_gocheck},
    {"kz_api_run_paused",       kz_api_run_paused},
    {"kz_api_run_unpaused",     kz_api_run_unpaused},
    {"kz_api_run_rejected",     kz_api_run_rejected},
    {"kz_api_run_finished",     kz_api_run_finished},
    {"kz_api_del_record",       kz_api_del_record},
    {"kz_api_get_replay",       kz_api_get_replay},
    {NULL, NULL},
};

int g_fwd_bot_run_started = -1;
int g_fwd_bot_run_finished = -1;

int kz_api_take_map_callback(int64_t msg_id)
{
    const auto entry = g_plugin_callbacks.extract(msg_id);
    return entry.empty() ? -1 : entry.mapped();
}

void kz_api_cancel_map_callback(int64_t msg_id)
{
    const int fwd = kz_api_take_map_callback(msg_id);
    if (fwd != -1)
    {
        MF_UnregisterSPForward(fwd);
    }
}

void kz_api_clear_map_callbacks()
{
    for (const auto& entry : g_plugin_callbacks)
    {
        MF_UnregisterSPForward(entry.second);
    }
    g_plugin_callbacks.clear();
}

void kz_api_add_forwards(void)
{
    int fwd = MF_RegisterForward("__kz_global_api_version_check", ET_IGNORE, FP_CELL, FP_CELL, FP_DONE);
    MF_ExecuteForward(fwd, MODULE_VERSION_MAJOR, MODULE_VERSION_MINOR);

    g_fwd_map_approval = MF_RegisterForward("kz_api_map_approval_changed", ET_IGNORE, FP_CELL, FP_DONE);
    g_fwd_bot_run_started      = MF_RegisterForward("kz_bot_run_started", ET_IGNORE, FP_CELL, FP_DONE);
    g_fwd_bot_run_finished     = MF_RegisterForward("kz_bot_run_finished", ET_IGNORE, FP_CELL, FP_DONE);
}
void kz_api_add_natives(void)
{
    MF_AddNatives(kz_api_natives);
}
