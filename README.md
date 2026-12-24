# PCSX2-MCP
<p align="center">
<img width="500" height="500" alt="PCSX2-MCP" src="https://github.com/user-attachments/assets/e35e394e-87f0-4ce5-ab14-e4fdcfa079ca" />
</p>

## A debug server compiled into PCSX2

> Breakpoints, watchpoints, stepping, registers, disassembly, symbols, memory search, controller input, screenshots and
> savestates over a JSON/TCP socket, for scripts.

```
┌────────────────────────┐   TCP 127.0.0.1:21512   ┌──────────────────┐
│ ps2.py / pcsx2dbg.py   │ ◄─────────────────────► │ PCSX2            │
│ (pcsx2-tools, Python)  │                         │  + DebugServer   │
└────────────────────────┘                         └──────────────────┘
```

**`pcsx2-plugin/`** holds `DebugServer.cpp/.h`, a small JSON-over-TCP server compiled into PCSX2. It exposes PCSX2's
own debugger internals (`DebugInterface`, `CBreakPoints`, the symbol database, the stack walker, the GS) and runs
state-changing operations on the CPU thread like PCSX2's Qt debugger does. The clients are in
`/home/guido/.local/src/reverse-engineering/pcsx2-tools/`: `ps2.py` on the command line and `pcsx2dbg.py` for scripts.
(This repository used to have an MCP server too, hence its name.)

When the VM stops, commands report **why**: which breakpoint or watchpoint fired (tracked via hit counters, so this works
whether or not PCSX2's own debugger window is open), and where each CPU is, with function names.

The first connection has the same effect as opening PCSX2's debugger: PCSX2 imports the ELF's symbols and scans
for functions according to *Settings → Debug → Analysis*, so disassembly and backtraces show function names. ELFs
booted later are analysed by themselves.

The full PCSX2 source is not included; see [Building](#building).

---

## Setup

### Building

Patch PCSX2 with the DebugServer:

1. Copy (or symlink) `pcsx2-plugin/DebugServer.cpp` and `DebugServer.h` into `pcsx2/DebugTools/`.
2. Add them to `pcsx2DebugToolsSources` / `pcsx2DebugToolsHeaders` in `pcsx2/CMakeLists.txt`.
3. In `pcsx2/VMManager.cpp`, `#include "DebugTools/DebugServer.h"`, call `DebugServer::Start();` in
   `VMManager::Internal::CPUThreadInitialize()` (after `ReloadPINE()`), and `DebugServer::Stop();` in
   `VMManager::Internal::CPUThreadShutdown()`.
4. In `pcsx2/DebugTools/Breakpoints.cpp`, `#include "DebugServer.h"` and make `LogInstrumentation()` pass the message
   to the DebugServer, so `get_log` sees logged hits. It also needs the address of the breakpoint (or the start of the
   watchpoint's range) to know which hits to record callers for, so add `u32 address, bool memcheck` parameters, passing
   `addr, false` from `HandleBreakpointHit()` and `start, true` from `HandleMemCheckHit()`:
   ```cpp
   const std::string message = EvaluateInstrumentationLogFormat(debug, logFormat);
   Console.WriteLn(color, "%s", message.c_str());
   DebugServer::OnInstrumentationLog(cpu == BREAKPOINT_IOP, message, address, memcheck);
   ```
   The `:f`/`:d`/`:u` suffixes for log format expressions (e.g. `{f12:f}`) are a further change to
   `EvaluateInstrumentationLogFormat()` and `ValidateInstrumentationLogFormat()` there; without it, every value prints in hex.
   Make `ValidateInstrumentationLogFormat()` only compile each expression (`initExpression()`), not evaluate it: otherwise
   a format like `{[a0+4]}` is rejected whenever `a0` doesn't hold a valid pointer at the moment the breakpoint is set.
5. Optionally, in `pcsx2-qt/QtHost.cpp`, `#include "pcsx2/DebugTools/DebugServer.h"` and add `&& !DebugServer::HasClients()`
   to the condition in `EmuThread::onApplicationStateChanged()` that pauses on focus loss, so "Pause On Focus Loss" doesn't
   pause the game while a client is connected or lingering (you're in another window driving it).
6. Optionally, in `pcsx2/SPU2/spu2.cpp`, `#include "DebugTools/DebugServer.h"` and replace the `s_output_muted` checks
   in `CreateOutputStream()`, `UpdateOutputVolume()`, `SaveOutputVolume()` and `OnTargetSpeedChanged()` with
   `(s_output_muted || DebugServer::HasClients())`, so the game is muted while a client is connected or lingering. The DebugServer
   calls `UpdateOutputVolume()` when that changes; the user's own mute setting is left alone.
7. Build PCSX2 as usual (see PCSX2's build documentation for your platform).

On startup PCSX2 logs `[DebugServer] Listening on 127.0.0.1:21512`. Set `PCSX2_DEBUG_SERVER_PORT` to use another port
(and `PCSX2_DEBUG_PORT` for the clients to match). The server only listens on localhost.

Clients count as present (muted audio, no pause on focus loss, see steps 5 and 6) while connected and for
`PCSX2_DEBUG_SERVER_LINGER` seconds (default 600) after their last request, so clients that connect once per command
keep that state between commands. Requests with `"linger": false` don't start the linger, for scripts run outside debugging
sessions (e.g. one that only reads some memory) that shouldn't leave the game muted.

---

## DebugServer protocol

Newline-delimited JSON over TCP. Each request is an object with `cmd`, optional `id` (echoed back), `cpu`
(`"ee"`/`"iop"`) and `linger` (default true; false: see above); each response is `{"ok":true,"id":…,…fields}` or `{"ok":false,"id":…,"error":"…"}`. Requests on a
connection are answered in order. Address-like fields take a number or an expression string.

| Command | Parameters |
|---|---|
| `ping`, `status` | |
| `read_registers` | `category` (index or name; omit for all) |
| `write_register` | `name`, or `category` + `index`; `value` (hex string up to 128 bits) |
| `set_pc` | `value` |
| `read_memory` | `address`, `length` (≤ 1 MiB) → `hex`, `invalid_bytes`. EE hardware registers (0x10000000-0x1000ffff) and GS privileged registers (0x12000000-0x12001fff) are read from PCSX2's copies, without side effects |
| `write_memory` | `address`, `data` (hex) |
| `read_string` | `address`, `max_length` → `hex`, `terminated` |
| `find_memory` | `pattern` (hex, `??` wildcards), `start`, `end`, `align`, `max_results` |
| `disassemble` | `address` (default PC), `count`, `before`, `simplify` |
| `assemble` | `address`, `code` (instructions separated by newlines or `;`; `li` is expanded), `write` → `instructions` (`opcode`, `source`, `disasm`) |
| `evaluate` | `expression` |
| `analyze`, `lookup_symbol`, `list_functions` | `name` / `address`; `filter`, `start`, `end`, `limit` |
| `set_breakpoint` | `address`, `condition`, `action` (`break`/`log`/`both`), `log_format`, `backtrace` (callers to log per hit), `max_hits`, `description`, `enabled`, `temporary` |
| `remove_breakpoint`, `enable_breakpoint` | `address`, `enabled` |
| `set_memcheck` | `address`, `size` or `end`, `type` (`read`/`write`/`readwrite`/`onchange`), plus the breakpoint options, including `backtrace` |
| `remove_memcheck`, `enable_memcheck` | `address` (and optionally `size`/`end`), `enabled` |
| `list_breakpoints`, `clear_breakpoints` | |
| `get_log` | `summarize`, `clear`, `max` → `total`, `dropped`, `entries` (with the EE `cycle` count at each hit) or `groups` (with `count`), `distinct`; the buffer keeps the last 100000 hits. Log-only breakpoints keep recording while the VM runs between commands, and the buffer survives savestate loads, so empty it (or clear the breakpoints, which `ps2.py clear` follows with an empty `get_log`) before the run you want to read |
| `pause`, `resume` | |
| `wait` | `timeout_ms` → `timed_out`, `stop` |
| `step`, `step_over`, `step_out`, `run_to` | `address` (run_to), `timeout_ms` → `stop` |
| `frame_advance` | `frames`, `timeout_ms` → `stop` |
| `get_threads`, `get_modules`, `get_backtrace` | `thread`, `max_frames` |
| `pad_press` | `inputs` (e.g. `"cross,l_left=0.5"`), `frames`, `port` (1–2) → `stop` when it frame-advanced from a pause |
| `pad_set`, `pad_release` | `inputs` (release: empty = everything), `port` |
| `screenshot` | `width`, `height` (0 = internal resolution), `quality` (PNG compression level x 10, default 85) → `png_base64` |
| `save_state`, `load_state` | `slot` (1–10) or `path` |
| `reload_cheats` | → `cheats_enabled`, `cheats`, `patches`, `gamedb_patches` |
| `perf` | → host performance as in the OSD: `speed`, `fps`, `internal_fps`, `vps`, `frame_time_ms`, `frame_time_max_ms`, `ee_thread_usage`, `gs_thread_usage`, `vu_thread_usage`, `gpu_usage`, and `gs` (per-frame renderer counters averaged over 32 frames: `draws`, `draw_calls`, `prims`, `readbacks`, `swizzle`, `texture_uploads`, `texture_copies`, `barriers`, `render_passes`…) |
| `set_setting` | `section`, `key`, `value` (omit to read), `commit` → `old` (null if unset), `value`. Sets a PCSX2.ini (base layer) value in memory and applies it, e.g. `EmuCore/Speedhacks` `EECycleRate`, or `EmuCore/GS` `DumpGSData` for draw dumps; only saved to disk with `commit`, and the game's settings ini still overrides it |

`stop` describes why and where execution stopped: `reason`, the breakpoints/watchpoints that fired (`hits`), and the
`ee`/`iop` locations.

---

## Troubleshooting

| Issue | Fix |
|---|---|
| `DebugServer is not listening` | Use the patched PCSX2 and check its log for `[DebugServer] Listening`. |
| `no VM running` | Boot a game (or the BIOS) first. |
| `the VM must be paused` | Stepping, `run_to`, register writes and frame advance need the VM paused first (`ps2.py pause`). |
| No function names | Symbols come from the ELF and PCSX2's function scan; run `ps2.py analyze`, and check *Settings → Debug → Analysis*. |
| Input has no effect | Port must have a DualShock 2 configured; holding the same input on a real controller overrides it. |
| Game hangs after `load_state` | The savestate restored RAM from before code written with `assemble`/`write_memory`, so a hook can jump into a code cave that is now empty. Rewrite the cave after loading, or put the code in a pnach and `ps2.py cheats` (continuous lines are reapplied every frame). |
| A `write_memory`/`assemble` edit has no effect | An enabled pnach (cheat, or a patch such as the widescreen one) writes the same address with a continuous `patch=1` line, which is reapplied every vsync and overwrites the edit at the next frame. Edit the pnach and `ps2.py cheats` instead, or read the address back after a frame advance to check. |
| Original code still runs patched after disabling a cheat | Savestates keep patched RAM, so unloading a pnach doesn't restore the original instructions; write them back by hand. |

---

## License

- **PCSX2**: GPL-3.0+ ([upstream](https://github.com/PCSX2/pcsx2))
- **DebugServer**: GPL-3.0+
