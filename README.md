# pcsx2-debug-server

A debug server compiled into PCSX2, for scripts: breakpoints, watchpoints, stepping, registers, disassembly, assembly, symbols,
memory search, controller input, screenshots, save states, cheats and performance, as JSON over a TCP socket.

It exposes PCSX2's own debugger (`DebugInterface`, `CBreakPoints`, the symbol database, the stack walker) and its GS, pads and VM
manager. The clients are in `/home/guido/.local/src/reverse-engineering/pcsx2-tools/`: `ps2.py` for the command line, `pcsx2dbg.py`
for scripts.

When the VM stops, commands report why (which breakpoints or watchpoints fired) and where each CPU is, with function names. The first
connection has the same effect as opening PCSX2's debugger: PCSX2 imports the ELF's symbols and scans for functions, according to
*Settings > Debug > Analysis*, and does it again for ELFs booted later.

## Building

From PCSX2's source, with this repository next to it:

```sh
git apply ../pcsx2-debug-server/pcsx2.patch
```

then build as usual. The patch:

- links `src/` as `pcsx2/DebugTools/DebugServer`, adds it to CMake, and starts and stops the server with the CPU thread;
- passes the hits of breakpoints that log to the server;
- silences the game and doesn't pause it on focus loss while there are clients;
- adds the formats `{f12:f}` (float), `{v0:d}` and `{v0:u}` (decimal) to the logs of breakpoints, and accepts expressions like
  `{[a0+4]}` when `a0` isn't a valid pointer yet;
- makes breakpoints and watchpoints work with the EE interpreter.

To update it after changing PCSX2: `git diff BASE HEAD > ../pcsx2-debug-server/pcsx2.patch`, where BASE is the commit before the ones
of the debug server.

## Source

| File | Has |
|---|---|
| `DebugServer.h` | What the rest of PCSX2 calls |
| `DebugServer.cpp` | The TCP server, finding and running the commands, whether there are clients |
| `Commands.h`, `Commands.cpp` | What the commands share: the JSON writer, reading parameters, helpers |
| `ExecutionCommands.cpp` | Pausing, stepping, frame advance, why the VM stopped, threads, backtraces |
| `BreakpointCommands.cpp` | Breakpoints, watchpoints, the log of their hits |
| `MemoryCommands.cpp` | Registers, memory, assembly, expressions, symbols |
| `MachineCommands.cpp` | Status, input, screenshots, save states, cheats, settings, performance |

To add a command, write its handler and add it to the table at the end of its file, with what it needs (a VM, a pause) and whether it
must not run at the same time as others.

## Environment variables

- `PCSX2_DEBUG_SERVER_PORT`: another port than 21512, for the server and the clients. It only listens on localhost.
- `PCSX2_DEBUG_SERVER_LINGER`: for how many seconds after the last request the game stays muted and unpaused on focus loss (default
  600), since `ps2.py` connects once per command. Requests with `"linger": false` don't count, for scripts that only read something and
  shouldn't leave the game muted.

## Protocol

One JSON object per line. A request has `cmd`, optionally `id` (echoed back), `cpu` (`"ee"`, the default, or `"iop"`) and `linger` (see
above), and the command's parameters. The reply has `ok`, and the command's fields or `error`. The requests of a connection are answered
in order. Addresses are numbers, or expressions of PCSX2's debugger in strings, where bare numbers are hex: `"1000e0"`, `"a0+10"`,
`"main"`, `"[gp-7ff0]"`.

| Command | Parameters |
|---|---|
| `ping`, `status` | |
| `read_registers` | `category` (index or name; omit for all) |
| `write_register` | `name`, or `category` + `index`; `value` (a hex string of up to 128 bits, or a number, which sets the low 64 bits) |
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
| `set_watchpoint` | `address`, `size` or `end`, `type` (`read`/`write`/`readwrite`/`onchange`), plus the options of breakpoints but `temporary` |
| `remove_watchpoint`, `enable_watchpoint` | `address` (and optionally `size`/`end`), `enabled` |
| `list_breakpoints`, `clear_breakpoints` | `cpu` (list: default both), `include_temporary` |
| `get_log` | `summarize`, `clear`, `max` → `total`, `dropped`, `entries` (with the EE `cycle` count at each hit) or `groups` (with `count`), `distinct`; the buffer keeps the last 100000 hits. Log-only breakpoints keep recording while the VM runs between commands, and the buffer survives savestate loads, so empty it (or clear the breakpoints, which `ps2.py clear` follows with an empty `get_log`) before the run you want to read |
| `pause`, `resume` | |
| `wait` | `timeout_ms` → `timed_out`, `stop` |
| `step`, `step_over`, `step_out`, `run_to` | `address` (run_to), `timeout_ms` → `stop` |
| `frame_advance` | `frames`, `timeout_ms` → `stop` |
| `get_threads`, `get_modules`, `get_backtrace` | `thread`, `max_frames` |
| `pad_press` | `inputs` (e.g. `"cross,l_left=0.5"`), `frames`, `port` (1–2) → `stop` when it frame-advanced from a pause |
| `pad_set`, `pad_release` | `inputs` (release: empty = everything), `port` |
| `screenshot` | `width`, `height` (0 = internal resolution), `quality` (PNG compression level x 10, default 20; 85 is 20 times slower) → `png_base64` |
| `save_state`, `load_state` | `slot` (1–10) or `path` |
| `reload_cheats` | → `cheats_enabled`, `cheats`, `patches`, `gamedb_patches` |
| `perf` | → host performance as in the OSD: `speed` (%), `fps`, `internal_fps`, `vps`, `frame_time_ms`, `frame_time_max_ms`, `ee_thread_usage`, `gs_thread_usage`, `vu_thread_usage`, `gpu_usage`, and `gs` (per-frame renderer counters averaged over 32 frames: `draws`, `draw_calls`, `prims`, `readbacks`, `swizzle`, `texture_uploads`, `texture_copies`, `barriers`, `render_passes`…) |
| `set_setting` | `section`, `key`, `value` (omit to read), `commit` → `old` (null if unset), `value`. Sets a PCSX2.ini (base layer) value in memory and applies it, e.g. `EmuCore/Speedhacks` `EECycleRate`, or `EmuCore/GS` `DumpGSData` for draw dumps; only saved to disk with `commit`, and the game's settings ini still overrides it |

`stop` describes why and where execution stopped: `reason`, the breakpoints/watchpoints that fired (`hits`), and the
`ee`/`iop` locations.

## Troubleshooting

| Issue | Fix |
|---|---|
| `DebugServer is not listening` | Use the patched PCSX2 and check its log for `[DebugServer] Listening on 127.0.0.1:21512`. |
| `no VM running` | Boot a game (or the BIOS) first. |
| `the VM must be paused` | Stepping, `run_to`, register writes and frame advance need the VM paused first (`ps2.py pause`). |
| No function names | Symbols come from the ELF and PCSX2's function scan; run `ps2.py analyze`, and check *Settings → Debug → Analysis*. |
| Input has no effect | Port must have a DualShock 2 configured; holding the same input on a real controller overrides it. |
| Game hangs after `load_state` | The savestate restored RAM from before code written with `assemble`/`write_memory`, so a hook can jump into a code cave that is now empty. Rewrite the cave after loading, or put the code in a pnach and `ps2.py cheats` (continuous lines are reapplied every frame). |
| A `write_memory`/`assemble` edit has no effect | An enabled pnach (cheat, or a patch such as the widescreen one) writes the same address with a continuous `patch=1` line, which is reapplied every vsync and overwrites the edit at the next frame. Edit the pnach and `ps2.py cheats` instead, or read the address back after a frame advance to check. |
| Original code still runs patched after disabling a cheat | Savestates keep patched RAM, so unloading a pnach doesn't restore the original instructions; write them back by hand. |

## License

GPL-3.0+, like [PCSX2](https://github.com/PCSX2/pcsx2). It started as the plugin of
[PCSX2-MCP](https://github.com/hkmodd/PCSX2-MCP).
