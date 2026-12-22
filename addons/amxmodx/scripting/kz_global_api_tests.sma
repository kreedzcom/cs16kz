#include <amxmodx>
#include <kz_global_api>

new Float:g_fTimer[33];
new Float:g_fPauseTime[33];

public plugin_init()
{
    register_concmd("get_map_details", "get_map_details");

    register_concmd("run_start",   "cmd_start");
    register_concmd("run_pause",   "cmd_pause");
    register_concmd("run_unpause", "cmd_unpause");
    register_concmd("run_pause_forbidden", "cmd_pause_forbidden");
    register_concmd("run_reject",  "cmd_reject");
    register_concmd("run_finish",  "cmd_finish");

    kz_api_get_map_details("de_dust2",     "map_details_handler");
    kz_api_get_map_details("kz_longjump2", "map_details_handler");
    kz_api_get_map_details("bkz_goldbhop", "map_details_handler");
}
public get_map_details(id, level, cid)
{
    new szArg[64];
    read_argv(1, szArg, charsmax(szArg));
    kz_api_get_map_details(szArg, "map_details_handler");

    return 1;
}
public map_details_handler(mapname[], global_best_pro[], global_best_nub[], map_props[3])
{
    new szType[32], szLength[32], szDifficulty[32];

    kz_api_get_map_type(map_props[0], szType, charsmax(szType));
    kz_api_get_map_length(map_props[1], szLength, charsmax(szLength));
    kz_api_get_map_difficulty(map_props[2], szDifficulty, charsmax(szDifficulty));

    console_print(0, "--------------------");
    console_print(0, "[*] Map name:       %s",        mapname);
    console_print(0, "[*] Map type:       %s (%d)",   szType, map_props[0]);
    console_print(0, "[*] Map length:     %s (%d)",   szLength, map_props[1]);
    console_print(0, "[*] Map difficulty: %s (%d)",   szDifficulty, map_props[2]);
    console_print(0, "--------------------");
    console_print(0, "[*] Global best time (Nub): %s",        global_best_nub);
    console_print(0, "[*] Global best time (Pro): %s",        global_best_pro);
    console_print(0, "--------------------");
}
public cmd_start(id)
{
    g_fTimer[id] = get_gametime();

    server_print("[TEST] Starting run for ID %d...", id);
    client_print_color(id, print_team_red, "[^3TEST^1] Your run has started.");
    kz_api_run_started(id);
}

public cmd_pause(id)
{
    g_fPauseTime[id] = get_gametime();

    server_print("[TEST] Pausing run for ID %d...", id);
    if (!kz_api_run_paused(id))
    {
        client_print_color(id, print_team_red, "[^3TEST^1] Pause rejected (forbidden on global servers).");
        return;
    }
    client_print_color(id, print_team_red, "[^3TEST^1] Run paused.");
}

public cmd_pause_forbidden(id)
{
    new result = kz_api_run_paused(id);
    client_print_color(id, print_team_red, "[^3TEST^1] kz_api_run_paused returned %d (0 = forbidden).", result);
}

public cmd_unpause(id)
{
    g_fTimer[id] += get_gametime() - g_fPauseTime[id];

    server_print("[TEST] Unpausing run for ID %d...", id);
    if (!kz_api_run_unpaused(id))
    {
        client_print_color(id, print_team_red, "[^3TEST^1] Unpause rejected (pause not active or forbidden).");
        return;
    }
    client_print_color(id, print_team_red, "[^3TEST^1] Run unpaused.");
}

public cmd_finish(id)
{
    new Float:finishTime = get_gametime() - g_fTimer[id];

    server_print("[TEST] Finishing run for ID %d with time %.3f", id, finishTime);
    client_print_color(id, print_team_red, "[^3TEST^1] Run finished! Time: %.3f", finishTime);
    kz_api_run_finished(id, finishTime);
}

public cmd_reject(id)
{
    server_print("[ TEST] Rejecting run for ID %d (deleting temp files)", id);
    client_print_color(id, print_team_red, "[^3TEST^1] Run rejected and files cleared.");
    kz_api_run_rejected(id, true);
}
