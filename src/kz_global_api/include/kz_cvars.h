#ifndef KZ_CVARS_H
#define KZ_CVARS_H

typedef struct pr_cvar_s // Protected cvar
{
    const char* const name;
    const char* const expected_value;
    mutable cvar_t* ptr;
} pr_cvar_t;

extern cvar_t* kz_api_url;
extern cvar_t* kz_api_token;
extern cvar_t* kz_api_log_send;
extern cvar_t* kz_api_log_recv;
extern cvar_t* kz_api_log_upload;
extern cvar_t* kz_api_log_parse;
extern cvar_t* kz_api_log_mode;

extern cvar_t* kz_api_retries_max;
extern cvar_t* kz_api_retries_delay;
extern cvar_t* kz_api_replays_clevel;
extern cvar_t* kz_api_replays_max;
extern cvar_t* kz_api_replays_parse;
extern cvar_t* kz_api_replays_download;
extern cvar_t* kz_api_replays_prune_trigger;

extern cvar_t* kz_api_bot_prefix;
extern cvar_t* kz_api_bot_team;
extern cvar_t* kz_api_bot_use_cmd;
extern cvar_t* kz_api_allow_pause;
extern cvar_t* kz_api_ban_action;
extern cvar_t* kz_api_cvar_checks;
extern cvar_t* kz_api_fps_check;
extern cvar_t* kz_api_community_name;

extern const pr_cvar_t g_server_cvars[];
extern const size_t g_server_cvars_size;

extern const pr_cvar_t g_player_cvars[];
extern const size_t g_player_cvars_size;

inline bool kz_cvar_checks_enabled()
{
    return !kz_api_cvar_checks || kz_api_cvar_checks->value != 0.0f;
}

inline bool kz_fps_check_enabled()
{
    return !kz_api_fps_check || kz_api_fps_check->value != 0.0f;
}
#endif
