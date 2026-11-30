# Hardware test: job scripts, agent sessions and traps

Everything on `feature/js` (soul-injector) and `origin/feature/js`
(sidp_agent) has only run in esp-emu against a mock target and against a
simulated device. This plan takes it onto a Rev 8 board with a real
Cortex-M target. Results go in the tables as each part runs.

## Bench

| Item | Use |
| ---- | --- |
| Soul Injector Rev 8 + adaptor board | `/dev/ttyACM0` (SIDP over USB), `/dev/ttyUSB0` (CH340 debug UART) |
| RAK3172 (STM32WLE5CC, Cortex-M4, no FPU) | Cortex-M target, firmware variants below |
| ESP32 target (optional) | Job script calls over UART, if one is on the bench |
| hu-net, `sidp-agent serve` on 8080 | WiFi runs; device `1C2904D03896`, password `si-test-8080` |

The debug UART runs at 921600 baud (the ROM banner at 115200). Opening
`/dev/ttyUSB0` resets the ESP32 (DTR/RTS), so the UART log is opened once and
left open. That reset pulse is ragged: the first boot after it locks up in
early ESP-IDF startup and the chip restarts itself about 0.5 s later (see
[findings](#findings)). Test runs and their records are kept in
`si-wle5-debug/results/` (`uart.log`, `runs.jsonl`).

## Preparation

1. sidp_agent: check out `feature/js` (the local checkout is `master`,
   without the JS commits), `cargo build --release`, `cargo test`.
2. Firmware: `idf.py --preview -B build-rev8 -D SI_HW_REV=rev8 build`
   (ESP-IDF v6.1.1; run `tools/patch-idf-fatfs.sh` after a fresh IDF clone).
   The generated sdkconfig has `CONFIG_SI_JS_ENABLE=y`. Flashed over
   `/dev/ttyUSB0`; `data` and `log` stay.
3. Target firmware in `~/Projects/si-wle5-debug`, one image per watch kind
   (`make MODE=...`), all keeping `counter` and the `fault` record:

   | MODE | Does | For |
   | ---- | ---- | --- |
   | `crash` | The existing firmware: divide by zero after ~5 s, HardFault handler waits | `fault` |
   | `bkpt` | `bkpt #1` every 2 s, then carries on | `halt` |
   | `lockup` | Divide by zero, then a fault inside HardFault | `lockup` |
   | `resetloop` | `SYSRESETREQ` every 2 s (`resetfast`: every 50 ms) | `reset`, throttling, rate limit |
   | `rare` | Faults at a pseudo-random time, 2 to 20 min apart (`rarequick`: 5 to 30 s); the HardFault handler resets the chip, as production firmware would | trap soak |
   | `sleep` | Counts for 5 s, then Stop 2 for good (only a reset wakes it) | target lost, `--connect-under-reset` |

   Every image keeps a status block at `0x20000000` that survives resets:
   magic `0x53495445`, boots, faults, a state word that changes every tick,
   and the next fault tick (`rare`).

4. Test scripts in `~/Projects/si-wle5-debug/js/`: a job script that uses
   every `si:target`, `si:flash`, `si:crypto`, `si:log` and `si:job` call, a
   failing variant per stage, and the trap modules below.

## Part 1: device and regressions

| # | Test | Pass when | Result |
|---|------|-----------|--------|
| 1.1 | `sidp-agent device info` | Shows Rev 8, `js_version` 0.18.0, a 2048 KB arena, network off | Pass. QuickJS-NG 0.18.0, 2048 KiB, network off. `device info` doesn't show the hardware revision (Q12; since 2026-11-26 it does: `Firmware: 2026.11.0 (da2f5bd, modified)`, `Hardware: Rev 8`) |
| 1.2 | First boot after flashing | No panic; `data` and `log` mount; free internal and PSRAM heap at idle noted from the UART log | Pass, after the lockup-and-restart above. Idle: 139 KB internal RAM free (min 102 KB), 10.7 MB PSRAM |
| 1.3 | Plain job without a script (crash.bin, `pre_prog.yaml`/`post_prog.yaml`) | Programs and verifies as before | Pass, without procedures (the root YAML sets RDP 1): 648 bytes, 3.4 s |
| 1.4 | GDB over USB with `crash.gdb` | Same as Phase 3: lands in `hard_fault_report`, `fault.cfsr` bit 25; `stepi` about 7.5 ms | Pass. Same backtrace (`divide` ← `average` ← `crash` ← `main`, `by=0`); `stepi` 12.1 ms with the flash cache off (17 ms off, 7.5 ms on, on 2026-11-13) |
| 1.5 | GDB over WiFi through `serve` | Same; `stepi` about 12.5 ms | Not run: the device's WiFi settings were wiped since 2026-11-13; needs the WiFi password |

## Part 2: job scripts on the RAK3172

The job programs `crash.bin` (or `bkpt.bin`) with a script.

| # | Test | Pass when | Result |
|---|------|-----------|--------|
| 2.1 | `job push --script hw-test.js` (pinned), manual run | All hooks run in order; console lines on the UART log; the run record has `script_sha256`, `script_pinned`, `results_json` | Pass. 8.5 s; record has `script_sha256`, `script_pinned`, `results` |
| 2.2 | `read32` CPUID `0xE000ED00`, DBGMCU IDCODE | `0x410FC241`, the WL device id | Pass. `0x410fc241`, `0x10016497` |
| 2.3 | `rmw32`, `poll32` on a harmless register (e.g. a GPIO ODR with the clock on) | Values read back; `poll32` resolves; one with a wrong `expect` rejects with `TIMEOUT` near its `timeoutMs` | Pass, on an SRAM word. Mismatch: `TIMEOUT` after 103 ms; `delay(100)` 110 ms |
| 2.4 | `halt`, `readReg('pc')`, `writeReg('r0')`, `resume`, `waitHalt` with `bkpt.bin` | PC inside flash; R0 reads back; `waitHalt` resolves at the next `bkpt` | Pass for `halt`/`readReg`/`writeReg`/`resume`/`NOT_HALTED`; `waitHalt` not tried yet. `readReg('s0')` on this FPU-less core returns a value instead of failing |
| 2.5 | `readMem`/`writeMem` 4096 bytes in SRAM2 | Same bytes back; time per 4 KB noted; 4097 throws | Pass. 4 KB: write 15.9 ms, read 14.9 ms (275 KB/s); 4097 refused. A plain `number[]` is refused (TypeError), see findings |
| 2.6 | `call()`: write `adds r0, r0, r1; bx lr` to SRAM, call with `[2, 3]`, `stackTop` at the end of SRAM2 | Resolves with 5; a function that spins hits its timeout and leaves the core halted | Pass. 5 in 2 ms; four arguments; spin: `TIMEOUT` at 203 ms, core halted in it; another BKPT: `FAULT`; bad `stackTop` refused |
| 2.7 | `flash.erase/write/read` a serial number in the last page (`0x0803F800`), random bytes from `randomBytes`, `sha256` of them | Read back equal; the firmware still runs after the run (the flash algorithm reload resets the target); `write` of 6 bytes is refused (multiple of 8) | Pass. Erase 597 ms, write of 16 bytes 568 ms; 6 bytes, over written words, outside the flash, and a 4-byte erase are all `FAULT` and change nothing |
| 2.8 | `log.record`, `log.check` in limits, then out of limits | Results in the run record; out of limits fails the hook with the message on the LCD/run record | Pass. `vdd = 2.5V is out of limits`; the check is in the record with `pass: false` |
| 2.9 | `onProgress` | `erase`, `program`, `verify` stages with rising `pct`, at most ~10 a second | Pass. 240 KB image: 36 updates in about 6 s (6.1 a second), every stage to 100 |
| 2.10 | `test()` reads `counter` twice 500 ms apart | Counter rises; CPU reset after the hook; job `self_tests` skipped | Pass. `test()` starts with the core halted after verify (see findings); after `reset()` the state word changes |
| 2.11 | A throw in each hook in turn, and `onFail` | Run fails at that stage; `onFail` gets the right `stage` and message; a throw in `onFail` keeps the first failure | Pass. Right stage each time; a throw in `onFail` keeps the first failure. `err.message` repeats the name ("Error: …") |
| 2.12 | `preProgram` that waits past `--hook-timeout-ms 2000` | Fails at about 2 s; next run works | Pass. Stopped 2.01 s after the hook started; next run passes |
| 2.13 | Spin loop in a hook | Stopped after about 200 ms; the device stays responsive over USB | Pass. Stopped after 210 ms ("without yielding"); USB fine |
| 2.14 | Allocating until out of memory | Throws in the script; next run works; heap after the run as before | Failed, fixed (6fe9f35): the hook waited for its 30 s timeout. Now fails in 0.6 s with "InternalError: out of memory", before and after an await; heap unchanged. It can't be caught (QuickJS-NG) |
| 2.15 | Pinned script replaced with `asset push` | Job refuses to run (hash); unpinned job runs the new one | Pass. Pinned: refused at load in 42 ms ("not the image this job pins"); unpinned: runs the new script, record shows its hash |
| 2.16 | 50 runs in a row (auto on detect, or a loop of manual runs) | All pass; heap at the end equal to the start | Pass. 50 of 50 in 7 min 50 s; every run: arena peak 200 KB, free internal 139055 (min 99844), PSRAM 10965508 (min 10950740) |
| 2.17 | `stm32wl-rdp.js` (RDP 0 → program → RDP 1 → next run RDP 0 with mass erase) | Same outcome as the YAML procedures. Run last in this part: the target ends in RDP 1 and the next run erases it | |
| 2.18 | ESP32 target, if present: `read32` of an eFuse/MAC register after detect, `flash.write` per-board data at a free offset, `halt` | Values correct, MD5 checked; `halt` gives `UNSUPPORTED` | Skipped: no ESP32 target on the bench |

## Part 3: agent sessions (CLI, then MCP)

With `agent eval` / `agent run` first, then the MCP server from Claude Code
(`claude mcp add soul-injector -- sidp-agent mcp --port /dev/ttyACM0 --elf
crash.elf ...`, then a restart of Claude Code so it loads).

| # | Test | Pass when | Result |
|---|------|-----------|--------|
| 3.1 | `agent eval "target.read32(0xE000ED00).toString(16)"` | `410fc241` | Pass. `"410fc241"`, 0.4 s for the whole session |
| 3.2 | `halt`, `registers`, `resume` | Registers sane, names from the ELF | |
| 3.3 | `write32` without `--allow-write` | `NOT_ALLOWED`; works with it. Same for flash and reset | Pass. Without flags `write32`, `writeReg`, `call`, `flash.erase`, `reset` give `NOT_ALLOWED`; reads, halt and resume work; with the flags all are allowed |
| 3.4 | `fault` watch, reflex `halt`, on `crash.bin` | Fires once; capture: `stacked.pc` in `divide`, CFSR DIVBYZERO, HFSR FORCED, core held at `HardFault_Handler`; matches what GDB showed in 1.4 | Failed, fixed (7bbe2a9, swd_esp 9c4282c): the stack capture ran past the end of RAM and broke the session. Now: stacked PC `0x080000ce` (`divide`), LR `0x080000ef` (`average`), CFSR `0x02000000`, HFSR `0x40000000`, held at `HardFault_Handler` |
| 3.5 | Same, reflex `none` / handler returns `'resume'` | Firmware's handler runs; `fault` record in RAM filled | Pass, both. The firmware's handler then fills `fault` (same PC and LR); with `none` the core still halts briefly for the capture |
| 3.6 | `halt` watch with `bkpt.bin`; FPB breakpoint on `crash` (guide recipe) | Fires on each stop; `target.halt()` from the script doesn't fire it | Failed, fixed (99461fe): the handler's `readMem` threw `BUSY` while the module awaited `delay()`, and the core stayed at the BKPT. Now ten BKPTs stepped over in a row; the script's own `halt()` doesn't fire the watch. FPB recipe not tried yet |
| 3.7 | `lockup` watch with `lockup.bin` | Fires; capture taken | Pass. At `hard_fault_report+0x70` (the `udf`), CFSR `0x02010000`, HFSR `0x40000000` |
| 3.8 | `reset` watch with `resetloop.bin`, and the RAK3172 reset button | Fires on both; reflex `reset` works | Pass for `resetloop.bin`: one firing per reset (every 1.63 s), the handler reads the boot count. Reset button: needs a hand |
| 3.9 | `resetloop FAST=1` | Throttled past 10 a second: core held, handler not called | Pass. 10 handled, the 11th in the same second held without the handler |
| 3.10 | Target power off and on during a session | `target` events: stopped answering, answering again | |
| 3.11 | `sleep.bin` with and without `--connect-under-reset` | Session opens under reset; without it, a clear error | Pass: "not responding" when it sleeps; under reset the session opens halted at `Reset_Handler`. But a plain attach also works, by resetting the target: see findings |
| 3.12 | Sampling recipe, 100 ms, 10 min; `console`/`emit` flood | Samples steady; events capped at 20 a second with `missed` counted | Pass. 10 min on `rare.bin`: 4961 samples (8.4 a second: `delay(100)` takes 110 ms at the 100 Hz tick), no errors, longest gap 130 ms. Flood: about 20 events a second, `emit` false when limited; `agent run` lost the first events, fixed (sidp_agent bce50df) |
| 3.13 | GDB attach during a session, session open during GDB, job run during a session | Each refused with "busy" | Blocked: over USB the second host process can't open the port (EBUSY), so the device's refusal isn't reached. Needs a session over WiFi, or a device-side trigger (auto run on detect) |
| 3.14 | `--session-end asis`, `resume`, `reset` | Target left as chosen | Pass. `asis` leaves it halted, `resume` running, `reset` resets it (boot count +1) |
| 3.15 | Session over WiFi through `serve` (`SIDP_PASSWORD`) | Same as 3.4; USB request mid-session takes over, the MCP server reopens and says the old session is gone | |
| 3.16 | MCP end to end: I'm asked "why does this target crash?" with `crash.elf` | I find `divide` by zero through `average` and `crash`, from the capture | Pass without the ELF part (2026-11-26): the server was started without `--elf`, so I resolved the capture's addresses on the host. Guide read; `run_script` with the guide's fault recipe, `eval` reset, `wait_event` got the watch, `get_capture`: DIVBYZERO/FORCED, stacked PC `0x080000ce` = `divide` (main.c:97), LR and the stack's return addresses = `average` ← `crash` ← `main`, r0 50 / r1 0. With `--elf crash.elf` in the server's args the names come from the server itself (not seen yet) |

## Part 4: traps

| # | Test | Pass when | Result |
|---|------|-----------|--------|
| 4.1 | Arm a `fault` trap (reflex `none`, handler `{ action: 'resume', data }`) on `crash.bin`, then close the agent and unplug USB data (power only) | Status `armed`; incident written; `incident show --elf` has the capture, the events before it and `data` | Pass without the USB-unplug part: incident with the decoded capture (`divide+0xe`, DIVBYZERO, FORCED), UTC, and the handler's `data`. `events_before` also held another session's events (see below) |
| 4.2 | Restart the device (CH340 open, then a power cycle) | Trap starts again from the top; boot count in the next incidents goes up | Pass for an ESP restart (CH340 open): trap starts again by itself, incidents kept, the target not reset by it. Power cycle (2026-11-26, all cables off for about 10 s, `rarequick.bin`, target powered from the adaptor so it went down too): pass. Boot 160 to 161, trap back by itself (`starts_this_boot` 1, `running`, 0 suppressed), the 32 incidents kept and readable, new ones every 10-17 s with boot 161 (no UTC until a computer sets the clock). The target's first fault after power-up has no incident: the watch was in place at 3.5 s (the `trap-soak armed` event, the only one before the next fault) and no target reset was seen after it, so that fault and its reset came before (Q14) |
| 4.3 | `yield` mode: GDB attaches, then detaches | GDB works; trap starts again about 3 s after the detach | Pass. Paused "a debugger attached"; GDB works (`stepi` 12.3 ms); trap back after the detach |
| 4.4 | `yield` mode: manual run and auto run on detect | Runs work; trap back after them | Pass for manual runs: paused "a programming run", back 3.2 s after the run, the next crash is an incident. Auto run on detect: needs a hand. Found: every trap start stalled SIDP for 5 s, fixed (37ba76d) |
| 4.5 | `exclusive` mode | GDB and runs refused while armed | Pass: job runs refused (status 43); GDB refused, first as "SWD error", fixed to "busy" (e000c2c, sidp_client 82f0e26) |
| 4.6 | Session while armed | Refused; `trap status`, events and captures still readable | Pass. Session refused (status 43); status readable |
| 4.7 | Rate limit with `resetloop.bin` and a `reset` watch | 12 an hour, then `suppressed` counts | Pass. 12 incidents, then 15 counted as suppressed in 40 s |
| 4.8 | `--incidents-per-hour 3600`, more than 32 incidents | Oldest dropped; count stays at 32 and under 512 KB | Pass. 32 kept (ids 37–68), 106 KB |
| 4.9 | Target unplugged for a minute, plugged back | Backoff while gone; trap back within a few seconds of the target answering | Pass after a fix. First try: backoff 1, 2, 4, 8, 16, 32 s (to 60 s), and the trap came back only on its next attempt, 35 s after the replug; the first incident had the target's fault counter at 5, so faults 1-4 went unrecorded. Now a waiting trap probes the absent target every second (no reset, no halt): replugged after 1.5 min, running again within the second, first incident at fault counter 1 (soul-injector e0cedfd) |
| 4.10 | Module that throws after starting | Restarted with backoff, gives up after 5 with a note; arming a module whose top level throws is refused with the error | Pass after a fix: a top level that throws is refused at arm; one that throws later was never restarted (trap stayed "running"), fixed (c42ff27): 5 starts, then `failed` |
| 4.11 | UTC times | With the clock set (`log pull` sets it), incidents have UTC; after a restart with no computer, boot count and uptime | Pass. With the clock set, UTC; after a restart with no `log pull` since, incidents show "boot 111 +97.2 s" |
| 4.12 | Disarm | Target left as it is; sessions work again; the device goes back to light sleep (PM lock released) | Pass for GDB and sessions after disarm. Light sleep: can't be seen while USB powers the device (light sleep is off then) |
| 4.13 | Soak, 48 to 72 h: `rare.bin`, a trap keeping the last 64 state values, USB power only | One incident per fault (count against the target's own fault counter), no device restarts, `starts` stays 1, heap steady on the UART log | First 7 h pass (2026-11-25 23:45 to 06:40, build 41b1c31): 50 faults, 50 incidents (309-358; the target's fault counter in each capture equals its capture id, so none missed), 0 suppressed, `starts_this_boot` 1, no ESP restart (uptime 6.9 h), UART log has no errors or panics. The 32 newest kept (about 3.9 KB each). Heap isn't logged while a trap runs, so "heap steady" is only "no restart". Stopped there to try the review fixes. In the 50 minutes after that (ESP reflashed and restarted, trap back each time) one fault was **missed**: the target sat halted at the HardFault entry with DFSR VCATCH, counter 51, no incident. Fixed (a371cf9, c7f195c, below). **Started again 2026-11-26 08:24:01** on build bbdfb54+c7f195c, trap `soak` on `rare.bin`, target fault counter 78 at the start: incidents from then on should equal the counter's growth. Second run passes (08:24 to 10:41, 2 h 17 m): counter 78 to 98, 20 faults, 20 incidents (441-460), 0 suppressed, `starts_this_boot` 1. Stopped to flash the Q2/Q8 fixes. Third run passes (10:56 to 11:32): counter 103 to 107, 4 faults, 4 incidents (485-488). Fourth run passes (12:01:24 to 21:24, 9 h 23 m, build 387df2b): counter 120 to 184, 64 faults, 64 incidents (489-552, capture ids 1-64), 0 suppressed, `starts_this_boot` 1, no ESP restart, no error or warning in the UART log, incident writes 624-714 ms. Ended by the version flash; the trap re-armed itself at boot (21:27, counter 184, next incident 553) and keeps running. Fifth run passes (2026-11-26 23:26:51 to about 2026-11-29 07:23, 56 h, build 8e33c2f): counter 43 to 429, 386 faults, 386 incidents (662-1047), 0 suppressed, `starts_this_boot` 1, no ESP restart, no error or warning in the UART log, incident writes 330-410 ms. Ended by a power loss at about 07:23 (target counter back to 1): the trap came back by itself and the target's first fault after it became incident 1048. Sixth run passes (2026-11-29 08:30:56 to 12:42, 4 h 11 m, build b4c4fda): counter 177 to 200, 23 faults, 23 incidents (1199-1221), 0 suppressed, `starts_this_boot` 1; ended to flash si:ui. Seventh run passes (2026-11-29 12:49:31 to 17:29, build 8beba7c): counter 200 to 231, 31 faults, 31 incidents (1222-1252), 0 suppressed, `starts_this_boot` 1, no ESP restart, no error or warning in the UART log, incident writes 370-420 ms; ended to test the SD card. Eighth run, on the SD card (docs/en/sd-card.md): trap re-armed 2026-11-29 17:52, build 394d95b from 17:55, counter 232, newest incident 1253 (the card's first, written in 17 ms). Ended when the card was pulled out (between 20:19:35 and 20:24) to test a card removed in use: 19 incidents on the card (1253-1271), written in 17-27 ms, `starts_this_boot` 1, no ESP restart, no error or warning in the UART log until the pull. The pull found a bug: nothing noticed the card was gone (fixed below). With the card back (2026-11-30 18:18, build with the fix below), the counter check passes: counter 232 to 250, 19 faults, 19 incidents, none missed, 0 suppressed. The faults while the card was out made no incident (two traps fired, at 20:31 and 20:33). Ninth run, on the SD card: armed again at the restart 2026-11-30 18:31, on build 91c5371 from 19:06, counter 254, newest incident 1272; counter 254 to 259 by 19:03, 5 faults, 5 incidents (1273-1277). The card was pulled out and put back three times at 19:05 with the trap running; no fault fell while it was out (counter 251-252 fired while the card was out, 253 while the trap had stopped after a refused run, fixed below). |

Not covered on hardware: the crash quarantine across an ESP32 panic (no way
to cause one on demand; covered in esp-emu), and `esp:ws` (Rev 8 doesn't
build `CONFIG_SI_JS_NETWORK`).

## Findings

### Fixed (committed and pushed)

| What | Commits |
| ---- | ------- |
| A script that ran out of memory hung: a job hook until its 30 s timeout, an agent eval until the agent gave up. QuickJS-NG makes "out of memory" uncatchable, and an async function that dies of it never settles its promise. The loop now stops with `QJS_ESP_STOP_ERROR`; the hook or eval fails at once with "InternalError: out of memory". | esp-quickjs-ng 1eea730, soul-injector 6fe9f35, sidp_agent 87da0e6 |
| One read past the end of RAM (a watch's default stack capture near the top of RAM does it) left STICKYERR set: every later access in the session failed, the capture had no stack. swd_esp clears the sticky flags after every FAULT ACK; captures keep what's readable. | swd_esp 9c4282c, soul-injector 7bbe2a9 |
| In a session, sync calls were `BUSY` while a `delay`, `poll32` or `waitHalt` was pending, so a watch handler couldn't read memory while the module's loop waited, and the core stayed held. | soul-injector 99461fe, sidp_agent 9f76961 |
| Every trap start (boot, after GDB, after every run, every retry) stalled USB and network SIDP for 5 s while it waited for the module's top level. Now started and checked between requests. | soul-injector 37ba76d |
| A trap module whose top level threw after the start window was never restarted: the trap said "running" with nothing running. Now restarted with backoff, `failed` after five. | soul-injector c42ff27, sidp_agent 6a39452 |
| Debug attach (GDB, sessions, trap restarts) reset a target that didn't answer at once, against the backend contract ("must not reset unless connect_under_reset"); a sleeping target lost its state. Now it fails with a hint; programming still retries with reset. | swd_esp e7c9bd3, soul-injector 37ea74b, sidp_agent f518307 |
| GDB attach said "SWD error: the target didn't answer" when a trap or run had the target, and "busy" when there was no job. Now `BUSY` (4) and `NEEDS_CORTEX_M` (42). | sidp_client 82f0e26 and c5d9188, soul-injector e000c2c and 37ea74b, sidp_agent 036a1e1 (its message names soul-injector "165d31e": that's e000c2c before an amend) |
| `agent eval` had two `--timeout-ms`; clap panics in debug builds and one value was lost in release. The eval's is now `--wait-ms`; a test checks the CLI definition. | sidp_agent f90ff50 |
| `agent run` didn't read events for 5 s and lost the first ~130 of a busy module silently. Now 1 s, and `{"kind":"missed"}` lines. | sidp_agent bce50df |
| `qjs_esp_bc.py` raced itself in parallel builds (3 of 4 failed). | esp-quickjs-ng 0babcbf |
| About one USB request in 300 got no answer (host timeout 5 s): it arrived after DTR but before the busy service task accepted the connection, and was flushed. Now kept for the session. 30 runs + status, 200 incident lists during incident writes: none lost. | sidp_client 7009216, soul-injector 909fd6a |
| Added: one log line per script runtime with the arena peak and free heap. | soul-injector adc3bdd |
| **A fault while the probe restarted was lost for good.** The target's vector catch survives an ESP restart, so a fault in that window halts the core with nobody polling; the restarted trap's first look only noted "halted" and never fired. The soak's fault 51 sat halted for 50 minutes. Now a core found halted with a stop cause in DFSR (VCATCH, BKPT, DWT, EDBGRQ) fires the watch (or a `stop` event) once the module's watches are in; a core halted by a debugger's halt request is left alone. Then the cause stayed in DFSR only until a stop was *seen*, so a restart while a held watch's handler worked (an incident takes 0.7 s to write) left it halted again; now DFSR is cleared only when the stop is dealt with (resume or reset), and a still-held stop fires again at the next start. Bench: 18 ESP resets at random times on `rarequick.bin`, 14 faults = 14 incidents, target running; a halt trap on `bkpt.bin` armed 5 times right as the core stopped: found every time; a handler holding 1.5 s of every 2 s, the trap disarmed and armed 10 times at random: each start found the held stop again. | soul-injector a371cf9 and c7f195c, sidp_agent a4a286d |
| The first USB request after the device had been busy (a trap writing an incident) as the host reconnected was lost: the DTR edges closed the old session and kept the new request, then the busy owner tore the old connection down and `close_session()` drained the queue again. Seen as `trap status` timing out right after arming a trap that fired at once (every time). Closing a session that's already closed now does nothing; host test added. Bench: the same sequence 5 times, answered in 0.65 s. | sidp_client 9016a19, soul-injector bbdfb54 |
| Added: a log line per incident with how long it took to write (0.63 to 0.70 s on Rev 8). | soul-injector bbdfb54 |
| **A passed run could leave the target halted (Q2).** The job now says how a run ends (`--on-pass`, `--on-fail`: `reset`, `resume`, `as-is`); default reset after a pass, as it is after a failure or cancel. `reset` catches the reset at its vector, then clears the vector catch and C_DEBUGEN, so no firmware runs with debug on; `reset` and `resume` also drop the DP power-up requests. ESP32 jobs are always reset, as before. Board (`bkpt.bin`: a BKPT every 2 s faults, and is counted, when debug is off, and halts the core when it's on), `hw-halted-end` and `hw-fail-post`: pass default and `resume`, fail `reset` and `resume` give faults +1 and a running core; pass `as-is` stays halted where `postProgram` left it; fail default halts at the BKPT. | sidp_client dd02741, soul-injector f0b2037, sidp_agent 9a57306 |
| `--session-end reset` left C_DEBUGEN set: a BKPT or semihosting call in the firmware halted it for good with nobody attached. Now caught at the reset vector and let go with debug off; `resume` also drops the DP power-up requests. Board: after `--session-end reset` on `bkpt.bin` the next BKPT faults (counted). | soul-injector 9abd34f |
| **Throttling held an unattended trap's target for good (Q8).** A throttled hold now ends after `--throttle-hold` (default 10 s, `forever` keeps the old behaviour); the same applies to a core a trap finds halted by a halt request when it starts (a throttled hold from before the device restarted would otherwise stay). Board (`resetfast.bin`, reset watch): `--throttle-hold 3` releases every 3.5 s, default every 10.5 s, `forever` never; a trap armed on the core a `forever` trap left halted let it run after 10 s. | sidp_client 25daebb, soul-injector 941a50c, sidp_agent 906b4fa |
| `job push` under an armed trap said `BUSY` (Q10). Now "a trap is armed" (43), in either mode: disarm, push, arm again. `job run` still pauses a `yield` trap. Board: push refused with the message, run passed and paused the trap. | soul-injector c9fca6b, sidp_agent da99274 |
| Plain arrays for bytes (Q3) stay refused, with a TypeError that says to use a `Uint8Array`; `api.d.ts` no longer declares `number[]`. Board: `crypto.sha256([1,2,3])` gives the new message. | soul-injector 76bbde2, sidp_agent 65eff79 |
| `--session-end reset` now implies `--allow-reset` (Q6). Board: `target.reset()` in such a session works. | sidp_agent 160d0c2 |
| With `--elf`, a capture named only the stacked PC and LR; the rest of the call chain was in the stack hex. `stack_code` now names the code addresses on the stack past the frame. Board (incident 485, through a new MCP server): `divide+0xe` ← `average+0x12` ← `crash+0x16` ← `main+0x88` ← `Reset_Handler+0x44`, as addr2line has it. | sidp_agent e7b0327 |
| Trap status showed `0` for the default incident limit and throttle hold, which reads as "none"; now `"default"`. | sidp_agent ae71f6a |
| `test()` starts with the core halted where the flash algorithm left it (DHCSR `0x00030003`); the docs now say to `reset()` first (reads work straight after it, no `reinit()` needed on the RAK3172). | soul-injector 6012bad |
| `onFail`'s `err` was a new Error whose message was the thrown error as a string ("Error: boom"); now it has the hook's own `name`, `message` and a TargetError's `code`. Board: `hw-fail-target` record `failName` TargetError, `failCode` FAULT, `failMsg` "read32: FAULT (ESP_FAIL)"; `hw-fail-pre` gets `Error`, the plain message, code null. | soul-injector fe94651 |
| `readReg`/`writeReg` of `s0`-`s31` or `fpscr` on a core without an FPU returned junk; now `UNSUPPORTED`. The FPU is known once per attach (sessions: the attach's CAP_FPU; job runs: MVFR0 on the first FP access, kept for the run), not read per access. Board: `hw-ops` test() and an agent eval both refuse s0, s31, fpscr, writeReg('s3'); r0 reads. | soul-injector aecd581, 22b3b88; sidp_agent 4d2ccb4 |
| `flash.*` argument errors came back as `FAULT`, and in an agent session the flash algorithm was loaded (resetting the target) before the call failed. Now checked from the job's config first: `RangeError` with the reason, target untouched; `flash.read` limited to the flash range. Board (`hw-ops`): six refusals, each with its reason ("0x0803f804+4 isn't whole 2048-byte sectors", "length 0", "outside the flash, 0x08000000-0x08040000"), DHCSR.S_RESET_ST clear after them; a write over programmed words still `FAULT`. | soul-injector d30211d; sidp_agent 3e29790 |
| A pinned asset that didn't match said "not the image this job pins" even for a script. Board: "the firmware /data/firmware.bin isn't the one the job pins (SHA-256 8e931b72..., the job wants 686a57b5...)". | soul-injector 037457e |
| `gpio: conflict found for GPIO[9]` on every SWD init (BOOT pin configured twice on the AXC2T245 front end). Board: none since the flash. | swd_esp 97d4685, soul-injector 2a2e585 |
| Q11: erase sectors were taken to be `page_size` long everywhere (`flash.erase`, the erase before programming): on STM32F4-like parts a 1 KB erase wiped a 16 KB sector. The job now carries the yaml's `sectors` map and `flash.erase(addr, count)` takes a count of sectors (your answer). Board, with a fake 4 KB map over the WLE5's 2 KB pages (the second half of a fake sector survives an erase, which shows where EraseSector ran): an erase at a 4 KB start leaves its second half's pattern; one inside a sector is refused ("isn't the start of a sector (that one is 0x0803f000, 4096 bytes)"); the programming erase without EraseAll walks the map and leaves it too; `hw-ops` passes on the real map. | sidp_client 3575417, sidp_agent e6cdd87, soul-injector eb6a703 |
| Q13: automatic runs started when the detect input was low (a level, also at boot) and only with `--auto`. Now `job push --trigger falling` (default: the button pulls it to GND), `rising`, `swd` (a probe every 0.5 s: line reset and DP IDCODE, no reset or halt; a target that starts answering runs once, again only after it stopped answering for 1 s; paused while GDB, a session or a trap has the target) or `manual`. Edges, not levels; an edge during a run is dropped. Board (`swd`): a push ran once 0.5 s later and not again; no rerun after a manual run or an agent session; records show `TRIGGER_DETECT_SWD`; `sleep.bin` turning SWD off read as "the target went away"; the polls log nothing. Button (2026-11-26, a 7.5 s job): `falling` started a run on the press, not the 2.1 s later release; `rising` on the release after a 3.3 s hold, not the press; a press during a run (falling) and two releases during a run (rising) started nothing, then or after the run, and a press 2 s after a run ended started the next one. One fall and one rise per press, no bounce. Such edges now log "ignored, a run is in progress" (1f897e4). | swd_esp 6b030a2, sidp_client 01bcd05, sidp_agent faffc8d, soul-injector 387df2b |
| An SD card pulled out while in use went unnoticed: no warning, runs would have gone on without their log record, and `incident list` answered "No incidents". Now checked every second and before each run: the screen says **SD card removed**, runs are refused (`STATUS_STORAGE_LOST`, 32), nothing is read from or written to the card, and the card is tried again every second. The same card is used again; another card is not; a write lost while it was out asks for a restart. | soul-injector 91c5371, sidp_client cb84cc9, sidp_agent ee98ab4 (not pushed yet) |
| A `job run` refused for any reason first made a yielding trap pause. With the card out, the trap's restart couldn't read its module and the trap stopped for good ("failed"). The run now checks the card before the trap; a trap whose module is on a lost card waits for it. | soul-injector 91c5371 (not pushed yet) |
| A card put back in while in use never started again, and the SD driver logged errors every second: the retry reused the host at 4 bits and 40 MHz (IDF 6.1.1 can't set a slot back to 1 bit), and the card's first data read in 1-bit mode left the controller stuck. The host is now restarted after the loss and after an attempt a card answered; at boot each try starts from a new host. | soul-injector 91c5371 (not pushed yet) |

Found in the code review afterwards; test_app cases added; tried on the
board 2026-11-26:

| What | Commit |
| ---- | ------ |
| A reset in the middle of an incident append made the whole incident unreadable ("length mismatch"): `init()` now trusts the header's total and truncates a partial last section. Board: boot with 32 incidents reads them all; the cut-append case itself wasn't reached, because the first reset during an incident write erased the whole incident directory instead (Q1). | soul-injector 937fc46 |
| An incident's `events_before` included events of earlier sessions; now only the trap's own (events after arming). Board: pass, incident 440 holds only seq 24 (its own `console`), not the 23 events of the sessions before. | soul-injector 5983410 |
| A job script runtime that died between hooks (a spin or out of memory in `onProgress`) made the remaining hooks, `postProgram` included, silently skipped: the run passed without them. Now the next hook fails the run with "script ended between hooks: …". Board: `hw-progdie` fails at the next exported hook (`test`): "Self test: script: script ended between hooks: script ran too long without yielding". | soul-injector bfe2fcd |
| `log.record()` with a value JSON can't hold (a BigInt) left it in the results, so every later `record()`/`check()` of the run threw; now every failure rolls back. Board: `hw-log` passes, the run record has `before`, `after` and the check, nothing of the refused records. | soul-injector 04b071b |
| Every `flash.erase`/`flash.write` restarted SWD, reset the target and wrote the algorithm again (0.55 s for 16 bytes; twice in agent sessions). Now it stays loaded for the rest of a run or session; a reuse checks the core is halted and not reset and the halt word and stack canary are unchanged, then writes the image in again (an algorithm may keep variables in its own image: the STM32WL one does, so read-back can't be used). A reset, resume, call, reinit, a write over its RAM or a failed call makes the next one reload. Board (`hw-algo`, new): 16-byte write 590 to 33 ms, 2 KB erase 597 to 60 ms, a plain run 3.42 to 2.36 s; after each of write over code, write over canary area, reset, resume: reload then reuse. Agent session the same (first op loads, a new session loads again). Test build with dropping off: zeroed halt word, flipped canary and a running target caught, a flipped code word repaired by the rewrite. `hw-ops`, `hw-plain`, `hw-halted-end`, `hw-sectors` pass. | soul-injector cd8d7d4 |
| A trap incident was written on the SIDP service task (create, NVS commit, four appends: about 0.7 s), and every USB request and GDB packet waited behind it. Now queued and written by an `incidents` task, a new incident in one file open. Board (`rarequick.bin`, trap `--incidents-per-hour 3600`): 340-380 ms an incident instead of 650-700; `power info` (no file system) 358 ms worst case with the trap firing, as without it; `device info` (reads FAT free space) 998 to 487 ms worst case; incidents complete with `data` and `outcome`; writer stack peak 1.8 of 6 KB. | soul-injector 1091deb |
| Q14: a trap starts about 3.5 s after power-up, so a target powered with the probe ran unwatched until then. A trap armed with `--connect-under-reset` now holds the target in reset from `app_main` until it attaches. Board (`crash.bin`, which faults 5 s after it starts): hold logged at 1.22 s, attach at 3.5-4.7 s with the PC at `Reset_Handler` (0x08000224); over 7 ESP restarts (esptool, debug UART) the target's boot count at attach equals the one at its previous fault (it ran only once released), and its fault 4 s later is an incident each time. First build: +4 to +6 target boots a restart, from light sleep isolating nRST and the switch before USB power was seen; fixed with a no-light-sleep lock while holding. A plain trap leaves the target alone across restarts; after `trap disarm`, no hold. | soul-injector 8dccb76, swd_esp cae5601, sidp_agent df2bef5 |

Also 2026-11-26 on the new build: `hw-ops` passes, and 50 `hw-ops` runs in a
row with `device info` after each: 50 pass, no request lost.

None of the test_app additions has run in esp-emu (it isn't on this
machine); they compile for the S31, and each fix was tried on the board.

### Questions for you

**Q1. Power loss during an upload damages `/data` (important).** An ESP
reset in the middle of `job push` (my mistake: I pushed while the device was
rebooting) left the FAT reading as erased: `job.pb` and the script cut at
4 KB, "4 KiB free of 5740". The device then had no job and nothing over SIDP
could repair it; I erased the partition over UART (image kept in
`si-wle5-debug/results/data-partition-corrupt.bin`, files in
`data-partition-extracted/`). Rev 8 uses `CONFIG_WL_SECTOR_SIZE_4096` for
speed (your 2026-11-13 decision), and ESP-IDF's "Safety" sector mode exists
only for 512-byte sectors, so a sector being rewritten is lost on a reset;
FatFs isn't transactional either. In the field this is a power cut during a
job push.

It happened a second time the same evening, from ESP resets (a reflash and a
logger restart) while a trap wrote an incident every 1.6 s: the store held
33 files (about 110 KB) but both FAT copies marked 1435 of 1437 clusters
used, "4 KiB free", and job pushes and trap arming failed ("needs 6988
bytes, 4096 free"). Image: `results/data-partition-corrupt-2.bin`. Then 15
clean EN resets during incident writes didn't collapse it, but each leaked
about 14 KiB (5676 → 5472 KiB free while the incidents stayed capped at 32):
clusters a cut write left allocated, which FatFs never reclaims. A trap
that runs for days on a bench that loses power will fill `/data` this way,
and then the device can't take a new job. Options: back to 512 + Safety (slower than the old 15 KiB/s, see below); LittleFS
for `/data` (power-fail safe, a bigger change); and in any case a way to
recover: detect a damaged store at boot and reformat, or a SIDP
"format data" request. Which do you want?

*Worse than that (2026-11-26):* the **first** ESP reset during an incident
write erased the whole incident directory. 32 incidents (398-429) gone at
once; the boot after said "0 incidents, next 430". The partition dump
(`results/data-partition-dirloss.bin`) shows why: the `INC` directory's
cluster reads all `0xFF`, i.e. the WL layer had erased the 4 KB sector and
the reset came before it was written back. The 72 incident bodies are still
in their clusters, ~70 of them still marked used in the FAT (leaked). Every
incident append updates that directory sector (FatFs rewrites the file's
entry on close), so with traps writing incidents any power cut at the
wrong ~0.1 s loses every incident, and a reset during a job upload can do
the same to the job. Neither 512-byte Safety mode nor LittleFS has this
failure. A smaller step that only covers incidents: keep them in their own
raw partition as a ring (no directory to lose). I haven't changed anything
here; it's your call.

*Decision (2026-11-26): leave `data` as it is on Rev 8.* Later hardware
gets a battery and an ext4 partition on an SD card. Conditions for that to
hold:

- **ESP resets.** Every loss seen here came from ESP resets with the power
  on, and a battery doesn't stop those (watchdog, panic, OTA, the reset
  button, the debug UART). ext4's journal covers them, as long as the card
  stays powered through the reset. If an ESP GPIO switches the card's power,
  that switch must default to on when the pin floats.
- **What goes on the card.** The job store and incidents move to ext4; on
  internal FAT they keep this problem.
- **Mount and recovery.** At mount, the ext4 port must replay the journal
  and check the file system (lwext4: check that it recovers the journal).
  The device must also work with no card fitted, or a dead one.
- **Atomic file replace.** File contents still need "temp file, fsync,
  rename" to be replaced all or nothing.
- **Low battery.** Stop writing and unmount before the brown-out.
- **The card.** An industrial card is still the safer choice, in case the
  battery runs flat.

The LittleFS recommendation below is kept for the record.

*Recommendation (2026-11-26): LittleFS for `data`, plus a SIDP "format
data" request.*

- **Back to 512-byte sectors doesn't help by itself.** Before Rev 8 the
  setting was 512 with `CONFIG_WL_SECTOR_MODE_PERF`, not Safety. The old
  15 KiB/s was measured in that mode. It has the same window: to change one
  512-byte sector it erases the whole 4 KB block (8 sectors) and writes it
  back from RAM. Safety mode (`WL_Ext_Safe.cpp`) closes the window. It first
  copies the block to a spare sector and records a state sector, and puts the
  block back at mount. That costs about three erases per 512 bytes written,
  so it would be slower than 15 KiB/s (not measured) with about three times
  the wear. It also leaves the leak. FatFs writes the FAT, the directory
  entry and the data as separate sectors with no transaction, so a cut write
  still leaves clusters allocated that nothing points to. FatFs has no check
  that would get them back, so `/data` would still fill up slowly on a bench
  that loses power.
- **A journal of our own: no.** FatFs doesn't tell the disk layer where an
  update starts and ends (only `f_sync`/`f_close`). A journal under it would
  be a copy-on-write sector map written and tested by us, which is what
  LittleFS already is.
- **LittleFS** (`joltwallet/littlefs`, in the IDF component registry):
  - Metadata is copy-on-write with commits. After a cut, a file is as it was
    at its last sync or close. `rename` is atomic, so "upload to `.part`, then
    rename" replaces a job all or nothing.
  - Blocks are allocated by scanning what is reachable, so nothing leaks.
  - It does its own wear levelling on the raw partition in 4 KB blocks.
    There's no WL layer and no erase-then-rewrite of a live block, so uploads
    should be at least as fast as now (to be measured).
  - USB mass storage is off (`CONFIG_TINYUSB_MSC_ENABLED=n`), so nothing
    needs the PC to read a FAT image.
  - Code to change:
    - the mount in `bootstrap_fsm.cpp`;
    - `esp_vfs_fat_info` in `asset_store.cpp` and `sidp_service.cpp`;
    - `esp_vfs_fat_create_contiguous_file` for the upload's `.part` file in
      `asset_store.cpp` (LittleFS can't preallocate, so the free-space check
      becomes explicit);
    - the partition subtype. `data` gets formatted once, as with the 4 KB
      change.
  - Costs:
    - a few KB of RAM per open file;
    - an occasional metadata compaction stall of tens of ms;
    - slow listings with many files in one directory (incidents are capped
      at 32).
- **Either way, a way out:** mount failure already reformats. Add a SIDP
  request that formats `data` for a store that mounts but is wrong, so a
  device in the field never needs a UART.
- **`log` (on9rstore) can stay FAT for now.** Its files are created once at
  full size and then only overwritten in place, so the FAT and directories
  don't change after creation. A cut loses the 4 KB block being written.
  Still to check: whether on9rstore recovers when that block is part of
  `manifest.db`. It gets the same reset test.
- **Test before calling it done:** `esp_reset_faults.py`-style random EN
  resets, 100+ each, during job pushes and during incident writes. The
  result should be no loss beyond the file being written, and free space
  that stays the same.

Answered 2026-11-26:

- **Q2** (a passed run can leave the target halted): configurable, reset
  after a pass and as it is after a failure by default. Done, see Fixed.
- **Q3** (`number[]` for bytes): keep plain arrays out (RAM on an embedded
  device). Declaration narrowed, clearer error. Done.
- **Q4** (first boot after a ragged EN pulse locks up): not an issue; the
  product has no CH340 or UART adaptor on the probe.
- **Q6** (`--session-end reset` and `--allow-reset`): reset at the end
  implies `--allow-reset`. Done.
- **Q7** (tests that need WiFi, hands or an MCP restart): postponed.
- **Q8** (throttling holds a trap's target): a time limit. Done
  (`--throttle-hold`), see Fixed.
- **Q9** (target reset between 07:38 and 07:42, nobody at the bench): keep
  an eye on it. Since then, the soak's second run (08:24 to 10:41) had one
  incident per counted fault and nothing else unexplained.
- **Q10** (`job push` refused under a yield trap, `job run` allowed): a
  push now needs a deliberate disarm, with a message that says so.
  `job run` still pauses a `yield` trap: that's what `yield` means (a
  production fixture keeps working while a trap watches between runs);
  `--mode exclusive` refuses runs too.

New 2026-11-26 (afternoon):

**Q11. Erase sectors are taken to be `page_size` long (important for
other targets).** The job compiler drops the target yaml's `sectors` list,
and the device erases in `page_size` steps everywhere: `flash.erase`, and
the erase before programming. That's right on the STM32WL (2 KB pages and
sectors) and every part with uniform sectors equal to the page, but not
on parts whose sectors are bigger than their program page or not uniform
(STM32F2/F4/F7: 16, 64 and 128 KB sectors behind 1 KB pages in their
probe-rs algorithms). There, `flash.erase(addr, 1024)` wipes the whole
16 KB sector around `addr`, the serial page next to the firmware with it;
programming still ends right but calls EraseSector 16 to 128 times per
sector. Fix: carry `sectors` in the job (proto field, sidp_agent compiles
it), and erase by the real sector map (refusing a `flash.erase` that
isn't whole sectors of that map). It changes the main programming path,
and nothing on the bench has non-uniform sectors. Do it now and test it
on an F4 board when you have one, or wait until then?

Answered 2026-11-26 (afternoon): Q11 `flash.erase(addr, count)` over the
real sector map, done. Q13 four triggers, `falling` by default, done (the
button tests wait for you). Q12 asked to be explained; see below.

**Q12. Firmware version and hardware revision in `device info`.** The
version is ESP-IDF's `git describe`, cut to the app descriptor's 31
characters: `legacy-s3-yaml-115-g037457e-dirty` shows as `...-dir`, and the
`legacy-s3-yaml` tag is old. The hardware revision isn't reported at all.
My suggestion: a `version.txt` (or `project(VERSION ...)`) with the
product version you release, the commit hash in its own `DeviceInfo`
field (`firmware_commit`, "037457e" or "037457e-dirty"), and
`hardware` ("8") from `CONFIG_SI_DEVICE_BUILD`. The version scheme is
yours to choose.

In more words: `device info` shows `Firmware: legacy-s3-yaml-117-g58b55e2`.
That's `git describe`: the newest tag (`legacy-s3-yaml`, an old one), 117
commits since it, and the commit (`58b55e2`), plus `-dirty` when the tree
had uncommitted changes at build time. ESP-IDF keeps it in a 32-byte field,
so on a long string `-dirty` is cut to `-dir` or lost, and a build that
isn't any commit looks like one. It isn't a product version either: an
operator can't tell from it whether a device has this month's release. And
nothing says which board the firmware was built for, so a Rev 7.1 and a
Rev 8 look the same. What I'd do: you set a release version (`0.4.0`) in
`version.txt`; `device info` shows `Firmware: 0.4.0 (58b55e2)`, or `(58b55e2,
modified)`, and `Hardware: Rev 8`, each from its own field so nothing gets
cut. Say if you want it, and which version to start from.

Answered 2026-11-26 (evening): `2026.11.0`; later releases are year, month
and the release count within the month. Done: `version.txt` holds it;
`DeviceInfo` gets `firmware_commit`, `firmware_modified` (read on every
build) and `hardware` (`CONFIG_SI_DEVICE_BUILD`); `device info` and the MCP
`device_info` show them, and the firmware logs the same line at boot. Board:
`Firmware: 2026.11.0 (da2f5bd, modified)`, `Hardware: Rev 8`.

**Q13. Target detect on the adaptor.** The input (GPIO3 on Rev 8) is
active low with the internal pull-up: a target counts as connected when
its harness grounds the detect pin. It reads "no target" with the
RAK3172, so the bench harness doesn't ground it; it's not a firmware
fault. Which pin of the programming connector is it, and should the docs
say so (`rev8-hardware.md` has no word on it)? Auto run on detect (4.4)
needs it grounded.

**Q14. Faults in the first seconds after power-up.** After a power cycle
the probe boots in about 2.5 s and starts the armed trap 2 s later
(`BOOT_DELAY_MS`); its watches are in place about 3.5-4.5 s after power-up.
A target powered with the probe runs its firmware from the start, so a
fault in those first seconds isn't recorded (seen in 4.2: fault 1 of
`rarequick.bin` came before the watch). For crashes at power-up this is
the window that matters. Options: (a) document it; (b) for a trap armed
with `--connect-under-reset`, hold the target's nRST low from early boot
until the trap has attached, so the target starts under watch (it then
starts about 4 s late after every power-up, even with nothing wrong);
(c) drop the 2 s start delay (saves 2 s, not the boot time). Which?

Answered 2026-11-26 (night): (b), with the caveat documented. Done
(soul-injector 8dccb76, swd_esp cae5601, sidp_agent df2bef5): a trap armed
with `--connect-under-reset` makes the next boots hold the target in reset
from `app_main` (1.2 s) until the trap attaches under reset (3.5-4.7 s), the
core then at its reset vector with the watches in place. Caveats in
agent-sessions.md ("Faults right after power-up"). Found on the way: light
sleep before USB power is seen isolates the GPIOs, nRST and the switch
floated and the target got out for each sleep (+4 target boots a restart);
no light sleep while holding now. Board: see the Fixed row. Not yet tried:
a real power cycle with it (needs you; Next).

### Morning checklist (2026-11-25, done 2026-11-26)

1. Soak (4.13), armed 2026-11-25 23:45:08 as trap `soak` on `rare.bin`
   (target fault counter was 1 at the start):
   `sidp-agent trap status --port /dev/ttyACM0` (`starts_this_boot` should
   still be 1, `state` running) and `sidp-agent incident list`. The last
   incident's `data.status` bytes 8-11 are the target's own fault counter:
   incidents should equal that counter minus 1, unless more than 12 came in
   one hour (`incidents_suppressed`). The UART log is in
   `si-wle5-debug/results/uart.log` (look for panics and "runtime ended").
2. Then flash the current build (it has 937fc46, 5983410, bfe2fcd,
   04b071b, not yet on the board): boot log "N incidents" should match
   `incident list`; run `js/run-case.sh hw-progdie crash.bin` (expect
   "failed at post-program … script ended between hooks"), `hw-ops` and
   the 50-run loop again.
3. Hands needed: 3.8 reset button, 3.10 target power, 4.1 USB data cut,
   4.2 power cycle, 4.4 auto run on detect; WiFi password for 1.5, 3.13,
   3.15; Claude Code restart for the MCP tests 3.15 and 3.16.

### Next (2026-11-26)

1. Soak (4.13) third run since 2026-11-26 10:56:27 (fault counter 103,
   newest incident 484): `sidp-agent trap status` (`starts_this_boot` 1,
   `running`), `sidp-agent incident list`; incidents after 484 should equal
   the counter's growth past 103 (the newest incident's `data.status` bytes
   8-11, or `tools/end_state.sh` after `trap disarm`). UART log:
   `results/uart.log`. At 11:21: incidents 485-486, counter 105 (2 faults,
   2 incidents), `starts_this_boot` 1, no restart or error in the UART log.
2. Soak third run passed (10:56:27 to 11:32:54): counter 103 to 107, 4
   faults, 4 incidents (485-488), 0 suppressed, `starts_this_boot` 1, no
   ESP restart. **Fourth run armed 2026-11-26 12:01:24** on build 387df2b,
   `rare.bin`, fault counter 120 (the crash.bin test runs in between
   counted too), newest incident 488: incidents after 488 should equal the
   counter's growth past 120. Passed (9 h 23 m, 64 faults, 64 incidents,
   see 4.13). The trap re-armed itself after the 21:27 flash (build with
   version 2026.11.0): counter 184, next incident 553.
3. Button with `--trigger falling` and `rising`, and during a run: done
   2026-11-26, passes (see the Q13 row). 4.2 power cycle and 4.9 target
   unplugged: pass (rows above).
4. **Soak (4.13) fifth run armed 2026-11-26 23:26:51** on build 8e33c2f
   (all of today's fixes), trap `soak` (`js/trap-soak.mjs`, default 12
   incidents an hour) on `rare.bin`, target fault counter 43, newest
   incident 661: incidents after 661 should equal the counter's growth past
   43 (`data.status` bytes 8-11 of the newest incident), `starts_this_boot`
   1, no ESP restart in `results/uart.log`. Let it run to 48 h if you can
   leave the board.
5. Needs you, when the soak is done or stopped: Q14 with a real power cycle.
   `sidp-agent trap disarm`, program `crash.bin` (`js/run-case.sh hw-plain
   crash.bin --trigger manual`), `sidp-agent trap arm --name cur
   --connect-under-reset js/trap-cur.mjs`, then all cables off for 10 s and
   back. Expected: `trap-cur: attached at pc 8000224` in the UART log about
   4 s after power-up, and an incident about 4 s after that whose
   `data.status` boots (bytes 4-7) is 2 (1 from the first 1.2 s before the
   hold, 1 from the release) and faults (bytes 8-11) 1.
6. Postponed (Q7): 3.8 reset button, 3.10 target power, 4.1 USB data cut,
   4.4 auto run (needs the detect pin grounded, Q13); WiFi for 1.5, 3.13, 3.15.
7. MCP: the named-frame part of 3.16 passed with today's sidp-agent run by
   hand over stdio (`mcp --elf rare.elf`, incident 485). This background
   session's own MCP server still runs the 07:36 binary: restarting the
   CLI you type in doesn't restart it. To use the new one from Claude
   Code, add `--elf` to the server's args
   (`claude mcp add sidp -- sidp-agent mcp --port /dev/ttyACM0 --elf
   ~/Projects/si-wle5-debug/rare.elf ...`) and start a new session.

### Next (2026-11-29)

Both review rounds' fixes (soul-injector `e21dfad` to `b4c4fda`) on the
board, build b4c4fda (mbedTLS threading on):

1. Boot: no panic, 32 incidents found, the soak trap back by itself. Free
   internal heap at idle about 5 KB lower than build 8e33c2f (127163 vs
   132055 after a run; mbedTLS threading's mutexes and the new code),
   steady across every run below.
2. Jobs: `hw-ops`, `hw-plain`, `hw-algo`, `hw-log`, `hw-halted-end` pass;
   `hw-check`, each `hw-fail-*`, `hw-oom`/`hw-oom-late` (out of memory in
   0.6 s), `hw-spin` (0.2 s), `hw-progdie` (fails at `test`: "script ended
   between hooks"), `hw-timeout` with 2 s fail as before. `job push` with a
   trap armed: refused (status 43). Cancel in a hook: "cancelled during
   pre-program steps", not a script error. `flash.write` at an unaligned
   address throws RangeError; aligned writes read back. `readReg()`,
   `readReg(null)`, `writeReg()` throw TypeError.
3. `target.delay()` in a job (10 ms tick): never short; `delay(1)` 1.15 ms,
   `delay(9)` 9.2, `delay(13)` 20.1, `delay(100)` 110 (worst case one tick
   over). In agent sessions delays step with the owner (one tick, ~10 ms
   for any delay under 10 ms), as before.
4. GDB (`crash.gdb`): same backtrace as 1.4.
5. Traps: an exclusive trap refuses runs, pushes and agent sessions (43)
   and GDB (4). A yield trap steps aside for a run and for GDB and starts
   again (`starts_this_boot` 2, 3).
6. Boot hold (`trap-cur.mjs --connect-under-reset`): disarmed as soon as
   USB answers (3.9 s): the hold ends at the disarm, the target runs, 3 of
   3. A run started during the hold, with GDB and the trap's own start
   right behind it: the run passes, GDB is refused as busy, 10 of 10.
7. **Found and fixed (b4c4fda):** re-arming a yield trap just as it starts
   again after a run (3.0 s after USB closes) turned scripts off until a
   reboot ("JS task didn't stop the session runtime"), 3 in 30. A stop
   before the new runtime's loop was up was lost. 0 in 60 with the fix.
8. Noise, not fixed: "sidp_tq: TX failed; session closed" when a trap
   notice goes out as the CLI closes USB right after `trap arm`.
9. Not run: the screen checks (Finishing, Pass while watching, Debugging
   during a session, no snow at power-up) need eyes on the LCD; battery
   with `--trigger swd`; an ESP32 target.

10. si:ui (8beba7c), from an agent session and a job script: valid screens
    are taken; text that doesn't fit is refused with the panel's own
    measure (a caption 864 px wide for 404 px, 399 px beside the percentage
    for 294 px, a detail line of 519 px), as are three detail lines, an
    unknown key, a bad level or progress, non-ASCII, an empty caption and
    one of 40 bytes. A job script used it in preProgram and test during a
    run that passed. What the panel shows wasn't seen: the LCD board has no
    USB data link for SIDP; tools/ui_preview draws the screens (26-30).

### Smaller (not fixed yet)

- swd_esp `tests/test_init.py` didn't build since connect-under-reset; fixed
  with e7c9bd3.
- Once, `sidp-agent trap status` failed with `SIDP I/O: Broken pipe` 1.1 s
  after a boot, right after two good requests, while the `soak` trap was
  starting (2026-11-26 21:30:21; the device logged an ordinary 250 ms
  connection). Not reproduced: 6 resets with `trap status` and `device
  info` back to back from the moment USB came up, 198 requests, none broke.
  The one failure there was `Permission denied` 10 ms after the port
  appeared, before udev had set its mode: the agent now retries that for
  up to 1 s (sidp_agent fb8a626; 8 more resets, 266 requests, none failed).
