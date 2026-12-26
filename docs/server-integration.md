# Server integration guide

This guide is for **game server admins** who want to connect a Counter-Strike 1.6 Kreedz server to the **Kreedz global API** using the KZ Global API AMXX module.

The module handles the heavy lifting (WebSocket connection, replay capture, uploads, global best time updates, cross-community bans, SR bot playback). **Your KZ gameplay plugin** must tell it when runs start, pause, checkpoint, finish, and so on. Without that integration, the module loads but **no runs are submitted**.

---

## What you get

Once set up correctly, your server can:

- Submit **validated runs** (time + replay + checkpoint/gocheck counts) to the global leaderboard
- Receive **global best times for each map** and spawn an **SR replay bot** on the current map
- Enforce **cross-community bans** when players join
- Queue and retry uploads if the API is temporarily unavailable

---

## Before you start

### Server stack

| Component | Required? | Notes |
|-----------|-----------|-------|
| CS 1.6 dedicated server (`cstrike`) | Yes | Module only loads on Counter-Strike |
| **AMX Mod X** 1.8.2+ | Yes | Needs `common.games` gamedata |
| **Metamod** | Yes | Module attaches through Metamod |
| **ReHLDS** | Recommended | Best compatibility; module falls back to engine detours if ReHLDS is missing |
| **32-bit (x86)** Linux or Windows | Yes | Match your game server architecture |

### Network and disk

- **Outbound HTTPS/WSS** to the API endpoint (default: `wss://api.kreedz.com/ws/game`)
- **Disk space** under `addons/amxmodx/data/kz_global/` for replays and a small SQLite queue (grows with traffic; plan for several GB on busy servers)

### API access

You need a **server API token** from the Kreedz global programme. Set it in `kz_global.cfg` (see below). Without a valid token the module will not connect.

### Fair-play settings

The module enforces **community-approved demo settings** — the same server and client cvars used for global demo submission. On join it pushes expected client values; server cvars are locked via ReHLDS hooks and reverted if changed. Plugins that override these values will conflict with enforcement.

#### Server cvars (enforced)

| Cvar | Value |
|------|-------|
| `edgefriction` | `2` |
| `sv_gravity` | `800` |
| `sv_stopspeed` | `75` |
| `sv_maxspeed` | `320` |
| `sv_accelerate` | `5` |
| `sv_airaccelerate` | `10` |
| `sv_wateraccelerate` | `10` |
| `sv_friction` | `4` |
| `sv_waterfriction` | `1` |
| `sv_stepsize` | `18` |
| `sv_maxvelocity` | `2000` |
| `sv_cheats` | `0` |
| `mp_footsteps` | `1` |

#### Client cvars (pushed on join, checked periodically)

| Cvar | Value |
|------|-------|
| `cl_lw` | `1` |
| `cl_sidespeed` | `400` |
| `cl_backspeed` | `400` |
| `cl_forwardspeed` | `400` |
| `cl_movespeedkey` | `0.52` |
| `fps_max` | `99.5` |
| `fps_override` | `0` |
| `gl_vsync` | `0` |
| `developer` | `0` |

`developer` is not part of the demo submission rules but is enforced to prevent debug tooling on global servers.

#### cs16kz-only server cvars (not in demo rules)

These are additional hosting standards enforced by the module. They do not appear in demo submission configs but are required on Kreedz global API servers:

| Cvar | Value | Purpose |
|------|-------|---------|
| `sys_ticrate` | `128` | Stable server tick rate for replay capture and physics |
| `sv_maxrate` | `100000` | Upper bandwidth cap per client |
| `sv_minrate` | `0` | Allow low-rate clients without forced minimum |
| `sv_maxupdaterate` | `102` | Upper update rate cap |
| `sv_minupdaterate` | `10` | Lower update rate floor |

Do not change these in `server.cfg` expecting them to stick — the module resets them to the values above.

---

## Two common situations

### A) Brand-new server

1. Install CS 1.6 + Metamod + AMX Mod X + ReHLDS (recommended).
2. Install the **KZ Global API module** and config files (see [Installation](#installation)).
3. Set your **API token** in `kz_global.cfg`.
4. Install or develop a **KZ plugin that calls the API natives** (see [KZ plugin integration](#kz-plugin-integration)). The bundled test plugin is for debugging only, not production gameplay.
5. Restart the server and verify the WebSocket connection in logs.

### B) Server that already runs KZ

You do **not** need to replace your existing KZ core (timer, checkpoints, ranks, etc.).

1. Install the module and config files alongside your current plugins.
2. **Add API calls** to your existing KZ plugin (or ship a small bridge plugin) at the same points where you already start/stop/pause runs.
3. Match the **include version** to the module you deploy (`addons/amxmodx/scripting/include/kz_global_api*.inc`).
4. Test on a staging server first — wrong lifecycle calls produce rejected records, not just missing leaderboard entries.

**Important:** Dropping in only the module `.so` / `.dll` is not enough. Records only flow when your gameplay plugin calls the natives at the right moments.

---

## Installation

Copy these from the release (or build output) into your game server:

| Source | Destination |
|--------|-------------|
| `kz_global_api_amxx_i386.so` (Linux) or `kz_global_api_amxx.dll` (Windows) | `cstrike/addons/amxmodx/modules/` |
| `kz_base_amxx_i386.so` (Linux) or `kz_base_amxx.dll` (Windows) | `cstrike/addons/amxmodx/modules/` |
| `addons/amxmodx/configs/kz_global.cfg` | same path under `cstrike/` |
| `addons/amxmodx/data/kz_global/cacert.pem` | same path under `cstrike/` |
| `addons/amxmodx/scripting/include/kz_global_api*.inc` | same path (needed to **compile** your integration plugin) |

The Linux modules link against the system 32-bit zlib. On Debian/Ubuntu install `zlib1g:i386`.

Register the modules in `cstrike/addons/amxmodx/configs/modules.ini`:

```ini
; Linux
kz_global_api_amxx_i386
kz_base_amxx_i386

; Windows
; kz_global_api_amxx
; kz_base_amxx
```

On map load, the module automatically runs `exec addons/amxmodx/configs/kz_global.cfg` (via the AMXX configs dir).

---

## Configuration

Edit `cstrike/addons/amxmodx/configs/kz_global.cfg`:

```cfg
// Required — get this from the Kreedz global programme
kz_api_token    "your-secret-token-here"

// Usually leave as default
kz_api_url      "wss://api.kreedz.com/ws/game"
```

Other useful settings (all documented in the cfg file):

| Cvar | Purpose |
|------|---------|
| `kz_api_log_send` / `recv` / `upload` / `parse` | Verbose logging for debugging |
| `kz_api_retries_max` / `kz_api_retries_delay` | Retry failed API messages |
| `kz_api_allow_pause` | Allow run pause on this server (`0` = forbidden on global servers, default) |
| `kz_api_cvar_checks` | Enforce protected server cvars (`sv_airaccelerate`, `sys_ticrate`, …) and check client cvars (`fps_max`, `cl_*speed`, …). `1` (default) enforces; `0` disables all cvar checks. Setting it back to `1` restores the protected server values. |
| `kz_api_fps_check` | Log players whose server-measured average FPS exceeds 100. Counts the movement frames the server receives, so it works even when a client reports a fake `fps_max`. `1` enabled; `0` (default) disabled. Independent of `kz_api_cvar_checks`. |
| `kz_api_community_name` | Community name written into each replay header (max 23 characters, longer names are cut). Read at map load, so a change takes effect on the next map. |
| `kz_api_replays_clevel` | Replay compression level (1–22) |
| `kz_api_replays_prune_trigger` | When replays are pruned to `kz_api_replays_max`. `0` (default) after each upload, `1` at map change. Map load always prunes. |
| `kz_api_bot_prefix` / `bot_team` / `bot_use_cmd` | SR replay bot appearance and behaviour |

Clearing `kz_api_url` or `kz_api_token` disconnects the server and suspends reconnects. Setting both values restores the connection and resumes pending submissions.

---

## KZ plugin integration

**Player presence.** After the API accepts a new WebSocket connection, the module announces the players currently in game. Repeated callbacks for the same player and nickname on that connection are ignored. A nickname change can refresh the existing entry. A disconnect clears the slot even during a map change, so only the first drop sends a leave for that player. Bots are excluded.

The module exposes **Pawn natives** (see `addons/amxmodx/scripting/include/kz_global_api.inc`). Your KZ plugin must `#include <kz_global_api>` and call them when gameplay events happen.

### Run lifecycle (all modes)

| Game event | Native |
|------------|--------|
| Player starts a timed run | `kz_api_run_started(id)` |
| Player pauses (menu / +pause) | `kz_api_run_paused(id)` — returns `0` when pause is disabled or the run is still waiting for its first frame |
| Player unpauses | `kz_api_run_unpaused(id)` |
| Run invalid (death, disconnect, restart, style violation) | `kz_api_run_rejected(id, true)` |
| Player finishes with a valid time | `kz_api_run_finished(id, Float:time, bool:submit_run = true, char_prefix = 0)` |

**Timer:** Start each fresh run with zero checkpoints and zero gochecks. The gameplay plugin computes finish time. Your plugin must track elapsed time and **exclude pause time** (see `addons/amxmodx/scripting/kz_global_api_tests.sma` for a minimal example).

**Pause:** On global API servers, pause is **forbidden by default** (`kz_api_allow_pause 0`). Your gameplay plugin must disable pause UI when the native returns `0`. If you enable pause for staging (`kz_api_allow_pause 1`), call `run_paused` / `run_unpaused` in sync with your in-game pause and exclude pause time from the finish timer. Coordinate the pause callbacks with the timer. The API validates replay structure and matches player, map, and checkpoint and gocheck counts. It does not derive elapsed time from the replay.

**Map load / global best time replay:** The module announces the current map (`MAP_CHANGE`) on map load and after reconnecting. Map announcements are connection state and use no durable queue entry. For a known map, the API returns `MAP_INFO` and the module requests a global best time replay via `GET_REPLAY` when the local cache lacks a suitable replay. If the map has a pro global best time, a cached nub replay is insufficient.

**Admin record deletion:** When the API broadcasts `DEL_RECORD_NOTIFY`, the module deletes the cached replay for that record UUID, discards responses and downloads for it that predate the notification, and clears a matching pending local upload. If the SR bot was playing the replay, it loads another eligible local replay or requests the global best time.

**Reconnect:** After a WebSocket reconnect, pending record submissions and replay uploads are retried immediately. Missed broadcasts while offline are resynced on the next map load or reconnect `HELLO`/`MAP_INFO`.

**Cleanup:** Call `kz_api_run_rejected(id, true)` when a player disconnects mid-run, dies (if the run ends), or resets — otherwise leftover replay files may accumulate.

**Alive players:** Natives require the player to be **in-game and alive**. Call `run_finished` / `run_rejected` **before** the player dies or goes to spec if your core finishes runs on death.

### TP runs (checkpoints / gochecks)

For checkpoint-style (TP) runs, also call:

| Game event | Native |
|------------|--------|
| Player sets a checkpoint | `kz_api_run_checkpoint(id)` |
| Player teleports to last checkpoint | `kz_api_run_gocheck(id)` |

These counts are sent with the record and checked against the replay. Missing or extra calls relative to actual gameplay will cause **API rejection**.

Always call `kz_api_run_started` **before** checkpoint/gocheck natives during a run.

### Optional: global best time lookup

```pawn
kz_api_get_map_details(mapname[], "your_callback");
```

Callback signature: `public your_callback(mapname[], global_best_pro[], global_best_nub[], map_props[3])`.

### Version check

Plugins that `#include <kz_global_api>` must match the loaded module version. A mismatch fails plugin load with a clear error in the AMXX log — update the include files when you upgrade the module.

### Reference test plugin

`addons/amxmodx/scripting/kz_global_api_tests.sma` registers console commands (`run_start`, `run_pause`, `run_pause_forbidden`, …) to exercise the API. Pause commands only succeed when `kz_api_allow_pause 1`. Compile and load it only for **testing**, not as a replacement for a real KZ plugin.

---

## Checklist before going live

- [ ] Module appears in AMXX log on startup (no hook / gamedata errors)
- [ ] `kz_api_token` is set and not empty
- [ ] Server log shows WebSocket activity (enable `kz_api_log_recv` temporarily)
- [ ] KZ plugin calls `run_started` → … → `run_finished` on a test finish
- [ ] TP server: checkpoint and gocheck natives fire when players CP / gocheck
- [ ] Pause disabled in gameplay plugin when `kz_api_allow_pause` is `0` (or natives return `0`)
- [ ] Disconnect / death / reset calls `run_rejected`
- [ ] Finish time on server matches what you expect on the global site
- [ ] SR bot spawns after a valid global best time replay is available (may take one accepted record on that map)

---

## Running the plugin-to-API test

From the module checkout on Linux x86-64 or Ubuntu under WSL2, run:

```bash
bash scripts/run-e2e.sh ../kz-global-api
```

Use the Linux x86 build prerequisites listed in the README, plus OpenSSL and a
running Linux Docker daemon with Docker Compose. Under WSL2, use Linux checkouts
for both repositories so the build scripts and Gradle wrapper have LF line endings.
The first run downloads the dedicated server from Steam and builds the game and
API images. Docker can reuse the game image layers on later runs.

The script provisions a fresh PostgreSQL database, generates a test CA, and runs
ReHLDS and AMX Mod X against the API over WSS. It checks two Pawn map-info
callbacks, with an API restart between them, and checks that intentionally wrong
expected metadata fails the assertion. It needs no production credentials or
object storage access. The script removes the containers and database volume on
exit and prints the location of the sanitized service logs on failure.

Pull requests run the same test with the companion revision pinned in CI. Pass
the path to your API checkout to test changes in both repositories together.

## Troubleshooting

| Symptom | Likely cause |
|---------|----------------|
| No WebSocket traffic | Empty or wrong `kz_api_token`; firewall blocking outbound WSS |
| `[WS] Connection closed (1008)` | Invalid token, unapproved module build, or policy rejection — check with Kreedz ops |
| HTTP 401 / 403 on connect | Bad or revoked token |
| `Failed to install one or more hooks` | Missing ReHLDS/detour support; PLAYER_LEAVE or cvar enforcement may be broken |
| `common.games gamedata could not be read` | AMX Mod X too old or misinstalled |
| Plugin `set_fail_state` on load | Update `kz_global_api*.inc` to match module version |
| Records never appear globally | Check run lifecycle callbacks, API time rules, and whether the uploaded replay validates and matches the submitted run |
| `[KRP] run_finish: no file descriptor` | `run_finished` without a prior `run_started`, or run already rejected |
| `[AC] Illegal …` in logs | Client or server cvars outside expected KZ values (informational; review cheats / configs) |
| Player kicked: cross-community banned | Working as intended — API flagged the Steam ID |

Replay and upload details are logged when `kz_api_log_upload` is enabled. Pending messages are stored in SQLite and retried automatically.

---

## What the module does *not* do

- Replace your KZ timer, checkpoint zones, rank system, or map logic
- Decide whether a run is “valid” by KZ rules — that stays in your plugin; the **global API** validates replay vs submitted metadata
- Submit records for **bots** (natives reject bot players)
- Work without a **KZ plugin integration** — the module alone is infrastructure, not a gamemode

---

## Need help?

- **Module / connection / uploads:** check server logs with logging cvars enabled; verify token and file paths above.
- **Plugin integration:** share your KZ core’s run start/finish/pause/checkpoint hooks with whoever maintains your plugins, and map them to the natives in this doc.
- **API access / token / approvals:** contact the Kreedz global programme operators.

For developers building the integration, the native definitions live in `addons/amxmodx/scripting/include/` and the test plugin shows minimal call patterns.
