# KRP replay format

This document describes the **KRP** replay format used by the KZ Global API module to capture, store, upload, and play back Kreedz runs. It is the prose companion to `src/include/krp_format.h`, the single canonical definition of the on-disk layout. The reference codec is `src/krp_format.cpp` (zstd compress/decompress) and `src/krp_sections.cpp` (section mapping and the row/column transforms), with the API in `src/include/krp_codec.h`; `src/kz_replay.cpp` writes raw captures and `src/kz_replay_pb.cpp` handles playback on top of it.

The format has two physical representations:

| Extension | Stage | Layout | Compression |
|-----------|-------|--------|-------------|
| `.krpr` | Raw capture written live during a run | **Row-major** — a sequential stream of frame records | None |
| `.krpz` | Final artifact for storage/upload/playback | **Column-major** — streams regrouped by field | zstd |

A `.tmp` file is used while a run is in progress; on finish it is renamed to `.krpr`. The `.krpr` is later reorganized and zstd-compressed into `.krpz`, which is the only form the playback parser reads.

All multi-byte fields are little-endian (native x86). Every on-disk struct is `#pragma pack(push, 1)` — **no padding**.

---

## 1. File header (`krp_header`)

Both `.krpr` and `.krpz` begin with a fixed **256-byte** header (217 bytes of fields + a 39-byte reserved pad). It is written at run start and patched in place at finish with the nickname, checkpoint and teleport counts, and reported run time.

| Offset | Field | Type | Size | Notes |
|-------:|-------|------|-----:|-------|
| 0 | `magic` | `uint64` | 8 | `0x4B52502146494C45` = ASCII `"KRP!FILE"` |
| 8 | `version` | `uint64` | 8 | `KRP_CURRENT_VERSION`, currently `2` |
| 16 | `player.name` | `char[32]` | 32 | Nickname (patched on finish) |
| 48 | `player.steamid` | `char[35]` | 35 | `STEAM_X:Y:Z` |
| 83 | `map.name` | `char[64]` | 64 | Map name |
| 147 | `map.checksum` | `uint32` | 4 | CRC32 of the map (BSP) |
| 151 | `run.checkpoints` | `uint32` | 4 | Checkpoint count (patched into the header on pause and finish) |
| 155 | `run.teleports` | `uint32` | 4 | Gocheck/teleport count |
| 159 | `timestamp` | `uint64` | 8 | Run start, ms since Unix epoch |
| 167 | `server_ip` | `uint32` | 4 | `inet_addr` form |
| 171 | `server_port` | `uint16` | 2 | |
| 173 | `size_types` | `uint32` | 4 | **`.krpz` only** — length of the frame-types stream |
| 177 | `size_flags` | `uint32` | 4 | **`.krpz` only** — total length of the mask/flags streams |
| 181 | `size_data` | `uint32` | 4 | **`.krpz` only** — total length of the column data streams |
| 185 | `size_events` | `uint32` | 4 | **`.krpz` only** — length of the events stream |
| 189 | `community_name` | `char[24]` | 24 | **v2+** — server's `kz_api_community_name` at map load (23 chars + NUL). Zero in v1 files |
| 213 | `run_time_ms` | `uint32` | 4 | **v2+** — time reported to `kz_api_run_finished`, converted to whole milliseconds by truncation. Zero means unavailable, including v1 and earlier v2 files |
| 217 | `reserved` | `uint8[39]` | 39 | Zero-filled; pads the header to 256 bytes (body begins at `0x100`) |

The four `size_*` fields are `0` in a raw `.krpr`; they are filled in during reorganization and describe the section lengths of the columnar `.krpz` body.

**Versioning.** `magic` and `version` sit at fixed offsets 0 and 8 in every version. On read, the parser validates `magic` and dispatches on `version`; unknown versions are rejected. The `reserved` block exists so future additive fields can be carved out of it without shifting existing offsets or changing the header size.

| Version | Status | Header | Frame |
|--------:|--------|--------|-------|
| `2` | Written and read | `community_name` at offset 189, `run_time_ms` at 213, 39 bytes reserved | 124 bytes (`glbvars` = `frametime`, `gametime`, `realtime`) |
| `1` | Read only | Offsets 189–255 reserved (zero) | 112 bytes (`glbvars` = `frametime` only) |
| `0` | Rejected | 189 bytes, no `reserved` block | — |

A v1 frame is a byte-for-byte prefix of a v2 frame: v2 only appends `gametime` and `realtime` at the end. Readers take the frame size from the version (`krp_frame_size()` in `krp_format.h`) and decode v1 files with 112-byte frames, so `gametime` and `realtime` read as `0`. This matters for keyframes, whose mask is all-ones: a reader must ignore mask bits at or past the frame size. Older replays are not migrated; v1 files are played and uploaded as they are.

Before deploying a module that writes v2, deploy a backend that accepts both versions and update game-server and web playback readers that receive shared replays. A v1-only backend rejects v2 uploads, and v1-only readers cannot play v2 replays.

---

## 2. Frame payload (`krp_frame`)

Each captured tick is a **124-byte** `krp_frame` (112 bytes in v1 files, see §1), composed of three sub-structs. This is the unit that delta-encoding operates on, byte by byte.

### 2.1 `krp_usercmd` (48 bytes) — player input

| Field | Type | Size |
|-------|------|-----:|
| `lerp_msec` | `int16` | 2 |
| `msec` | `uint8` | 1 |
| `viewangles` | `v3f` (3×`float`) | 12 |
| `forwardmove` | `float` | 4 |
| `sidemove` | `float` | 4 |
| `upmove` | `float` | 4 |
| `lightlevel` | `uint8` | 1 |
| `buttons` | `uint16` | 2 |
| `impulse` | `uint8` | 1 |
| `weaponselect` | `uint8` | 1 |
| `impact_index` | `int32` | 4 |
| `impact_position` | `v3f` | 12 |

### 2.2 `krp_entvars` (60 bytes) — entity state

| Field | Type | Size |
|-------|------|-----:|
| `origin` | `v3f` | 12 |
| `velocity` | `v3f` | 12 |
| `v_angle` | `v3f` | 12 |
| `fixangle` | `int32` | 4 |
| `movetype` | `int32` | 4 |
| `flags` | `int32` | 4 |
| `button` | `int32` | 4 |
| `oldbuttons` | `int32` | 4 |
| `fuser2` | `float` | 4 |

### 2.3 `krp_glbvars` (16 bytes) — globals

| Field | Type | Size | Notes |
|-------|------|-----:|-------|
| `frametime` | `float` | 4 | `gpGlobals->frametime` |
| `gametime` | `float` | 4 | **v2+** — `gpGlobals->time` in seconds |
| `realtime` | `uint64` | 8 | **v2+** — monotonic clock (`steady_clock`) in microseconds, sampled for each frame as the player command is processed |

`frametime` and `gametime` are recorded together at the same point as before. The engine updates `gpGlobals->time` once per server frame, not per player command, so consecutive frames processed in one server frame share the same `gametime`. `realtime` has an arbitrary epoch (typically the host's boot time): only differences between frames of the same replay are meaningful. It is not wall-clock time; the header `timestamp` gives the calendar start of the run. Because `realtime` is taken per command while `gametime` changes only per server frame, commands that arrive in one packet (client FPS above the tick rate, or a burst after lag) show near-zero `realtime` gaps followed by one larger gap. Comparing elapsed `realtime` against elapsed `gametime`, or against the sum of `cmd.msec`, over a window shows whether game time ran faster or slower than real time.

`v3f` is three consecutive `float`s (`x`, `y`, `z`), 12 bytes.

---

## 3. Raw stream (`.krpr`)

After the header, a `.krpr` is a flat sequence of records. Each record starts with a **1-byte frame type**:

| Value | Name | Meaning |
|------:|------|---------|
| 0 | `KRP_FRAMETYPE_EVENT` | A run event (checkpoint / gocheck) |
| 1 | `KRP_FRAMETYPE_DELTA` | Frame stored as a diff against the previous frame |
| 2 | `KRP_FRAMETYPE_KEYFRAME` | Full, self-contained frame |

Record bodies by type:

- **EVENT** — 1 byte: the event id (`0` = checkpoint, `1` = gocheck).
- **KEYFRAME** — a 16-byte all-`0xFF` mask, followed by the complete `krp_frame` (`cmd`, then `vars`, then `glb`; 124 bytes, or 112 in v1). The first frame of every run is always a keyframe.
- **DELTA** — a 16-byte `krp_mask` bitmask followed by only the changed bytes (see §4).

A fresh run starts with zero checkpoints and zero gochecks. If an event occurs after run start but before the first movement tick, the writer emits it after the first keyframe in arrival order. The first frame after an unpause is also a keyframe. Other movement ticks are deltas.

### Run lifecycle signals

Live capture is driven by signals pushed onto the writer queue (`KRP_SIGNAL_*`): `START`, `FRAME`, `EVENT`, `PAUSE`, `UNPAUSE`, `REJECT`, `FINISH`. These control the writer thread but are **not** all serialized verbatim — only frame-type records (event/delta/keyframe) end up in the byte stream. Start opens the file and writes the header; pause flushes checkpoint/teleport counts into the header and closes the file; unpause reopens and appends (next frame is a keyframe); reject closes and optionally deletes; finish patches the nickname and the checkpoint/teleport counts into the header, closes, and renames the file to its final name.

### Final filename

On finish the file is renamed to:

```
<class:1>_<time_ms:08>_<steamid_short>_<timestamp_base36>.krpr
```

where `class` is a single **run-class flag** — `0` for a PRO run (0 gochecks), `1` for a NUB run (≥1 gocheck) — `time_ms` is the run time in milliseconds (zero-padded to 8 digits), `steamid_short` is the compact SteamID, and `timestamp_base36` is the start timestamp in base-36. The exact gocheck count is **not** in the filename; it lives in the header (`run.teleports`).

`kz_api_run_finished` may replace that first byte with one ASCII letter or digit (`char_prefix`). `0` leaves the class flag unchanged. A player who must not submit records (`no_submit`) is stored locally with `x` in that position, which overrides `char_prefix`. Those files are not sent to the API. `kz_replay_parse_uid` rejects an `x` prefix, so `kz_pb_find_fastest` will not pick one as the map's SR replay. Prune still sorts filenames lexicographically, so `x` files are deleted before `0`–`9`.

Putting the class flag first and the zero-padded time second makes a plain lexicographic sort equal to **PRO-before-NUB, then fastest time** — which is how playback picks the map's SR replay (a pro run always outranks any nub run, and within a class the faster time wins; gocheck count is never a tiebreaker). Selection (`kz_pb_find_fastest`) and pruning (`kz_rp_prune_replays`) both rely on this ordering, so the field order and widths must stay stable. The parser accepts class digits `0`–`9`; the writer itself only emits `0` or `1` unless a prefix replaces that byte.

---

## 4. Delta encoding

Deltas operate on the raw bytes of `krp_frame`, not on fields. The mask is a `krp_mask` (two `uint64`, **16 bytes = 128 bits**); `krp_frame` is 124 bytes (112 in v1), so one mask bit maps to each byte with room to spare:

```
static_assert(sizeof(krp_mask) * 8 >= sizeof(krp_frame));
```

For each byte `i` of the frame, the writer XORs current vs previous (`diff = cur[i] ^ prev[i]`). If non-zero, it sets mask bit `i` (block `i/8`, bit `i%8`) and appends the **XOR diff byte**. Bytes that did not change contribute neither a set bit nor a data byte.

Decoding reverses this: keyframe bytes are copied directly (`dst[i] = data`), delta bytes are re-applied by XOR (`dst[i] ^= data`) against the reconstructed previous frame. A keyframe's mask is all-ones, so every byte is present. Mask bits at or past the version's frame size carry no data byte and are ignored.

---

## 5. Columnar reorganization + compression (`.krpz`)

Before upload, `krp::compress` (krp_format.cpp, using `krp::build_columnar` from krp_sections.cpp) transposes the row-major `.krpr` body into field-parallel streams, then zstd-compresses the whole thing (level from `kz_api_replays_clevel`). The decompressed `.krpz` body layout is:

```
[ header ][ frame-types ][ mask/flags ][ column data ][ events ]
```

Section lengths come from the header's `size_types`, `size_flags`, `size_data`, and `size_events`.

- **frame-types** — one byte per record, in order (`size_types` bytes total; also equals the frame count including events).
- **mask/flags** — the per-frame masks, split into `num_blocks = sizeof(krp_mask)/8 = 2` blocks. For each block, all frames' 8 mask-bytes for that block are stored contiguously (block 0 stream, then block 1 stream). Only DELTA/KEYFRAME rows contribute mask bytes.
- **column data** — the diff/keyframe bytes grouped **by byte position** within `krp_frame` (column 0 for all frames, then column 1, …). Empty columns (a byte that never changed across the whole run) occupy zero space.
- **events** — the event ids, concatenated. Present in the layout but **ignored by playback**.

This column-major grouping clusters similar values (e.g. a given byte of an angle across thousands of ticks), which zstd compresses far better than the interleaved row form. The transform is lossless — decoding rebuilds the identical frame sequence.

Compression runs on the upload thread; if a queued file is already `.krpz` it is uploaded as-is, otherwise the `.krpr` is reorganized and compressed first. Upload is chunked (64 KiB chunks, each with a CRC32 and index) and rate-limited. Local-only replays are compressed on the compress thread, and the map directory comes from a validated header map name.

---

## 6. Playback decoding

`parse_playback` (in `kz_replay_pb.cpp`, via `krp::map_sections` + `krp::for_each_record`) reconstructs frames from a `.krpz`:

1. `ZSTD_getFrameContentSize` + `ZSTD_decompress` to recover the columnar body.
2. Read the header, validate `magic`, and dispatch on `version` (`1` and `2` are accepted; anything else is rejected). The version sets the frame size: 112 bytes for v1, 124 for v2. Slice the four sections using `size_types` / `size_flags` / `size_data`, with the body starting right after the 256-byte header.
3. Walk the frame-types stream. The first type **must** be `KEYFRAME` or parsing aborts. For each DELTA/KEYFRAME row, read that row's two mask blocks, and for every set bit consume one byte from the matching column stream — copying it for keyframes, XOR-applying it for deltas — to rebuild the full `krp_frame`.
4. EVENT rows are skipped (events are not needed for playback).

The parser keeps only a reduced per-frame struct for the SR bot, `krp_playback_frame`: `origin` (`v3f`), `v_angle` (`v3f`), `flags`, `button`, `oldbuttons`. Everything else in `krp_frame` is decoded but discarded. The bot interpolates position between consecutive frames, derives velocity, and picks animation gaitsequences from the flags/buttons.

The run time and the `MM:SS.cc` timer string are parsed from the **filename** — the 8-digit millisecond field, i.e. the second `_`-delimited token at bytes 2–9 (right after the 1-char class flag and its underscore) — not from the frame data.

---

## 7. Quick reference

- Magic: `0x4B52502146494C45` (`"KRP!FILE"`), current version `2`; version `1` is still read.
- Header: 256 bytes (217 bytes of fields + 39 reserved), packed, little-endian. The body begins at `0x100`.
- Frame: 124 bytes = `usercmd` (48) + `entvars` (60) + `glbvars` (16). v1 frames are 112 bytes (`glbvars` = 4).
- Delta mask: `krp_mask` = 2×`uint64` (16 bytes / 128 bits), one bit per frame byte, XOR diffs.
- Frame types: `0` EVENT, `1` DELTA, `2` KEYFRAME. First frame is always a keyframe.
- Events: `0` checkpoint, `1` gocheck.
- `.krpr` = raw row-major, uncompressed. `.krpz` = columnar `[header][types][flags][data][events]`, zstd-compressed.
- Playback reads `.krpz` only and uses `origin`, `v_angle`, `flags`, `button`, `oldbuttons`.
