# SoulInjector Documentation

## Getting started

- [Getting started](getting-started.md) — project overview, hardware revision
  builds, flash layout, and terminology.

## Configuration

- [target.yaml reference](target-yaml.md) — target selection, flash algorithms,
  ESP32 image configuration, and self tests. Compiled into `job.pb` on a PC.
- [Pre/post programming procedure YAML](procedure-yaml.md) — `pre_prog.yaml`
  and `post_prog.yaml` step format and execution rules.
- [Job scripts](job-scripts.md) — JavaScript `preProgram`/`postProgram` hooks
  instead of the procedure YAML: compiling, `si:target`, limits.
- [Agent sessions](agent-sessions.md) — let an LLM agent watch and drive a
  Cortex-M target over MCP: permissions, watches, events, captures, and traps
  that keep watching for days and record incidents.

## Operations

- [Programming flow](programming-flow.md) — the state machine run for each
  target.
- [Jobs and files](storage-files.md) — pushing, running and checking the
  device's job with `sidp-agent`, the files kept on `/data`, and collecting
  the production log.
- [SD card](sd-card.md) — when the probe keeps jobs and the log on its SD
  card, setting a card up with `sidp-agent storage format`, and the layout.
- [The screen](screen.md) — what the 2.79" LCD shows during runs and
  debugging, and how to preview changes to it on a computer.
- [Debugging with GDB](debugging.md) — programming and debugging a Cortex-M
  target with `sidp-agent`, firmware that turns off SWD, and test status.
- [Debugging over the network: plan](network-debugging-plan.md) — proposal
  for WiFi and later cellular debugging through a relay, with open decisions.

## Hardware

- [Rev 8 hardware notes](rev8-hardware.md) — firmware status, programming
  connector wiring, power profiler, measured results and known limitations.
