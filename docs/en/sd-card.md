# SD card

The Rev 8 board has a microSD slot. With a card set up for it, the probe keeps
its job, images, traps, incidents and production log on the card instead of
the internal flash. Without one it works as before, on the internal flash.

## Which storage the probe uses

The slot has no card-detect line, so the probe looks for a card once, at boot
(three tries: 40 MHz, then 20 MHz twice; with no card in they take about
370 ms). It uses the card when:

- the card answers,
- it has this probe's layout and marker (it was set up by this probe with
  `sidp-agent storage format`), and
- the internal flash log holds no run the host hasn't collected. Those runs
  would otherwise stay on the flash, never collected. Collect the log with
  `sidp-agent log pull`, then restart the probe.

Otherwise the probe uses the internal flash and leaves the card alone. Either
way the job volume is at `/data` and the log at `/log`, so nothing else in the
firmware changes with the storage.

The choice is made at boot only: a card put in later is used from the next
restart, and the probe never moves between the card and the internal flash
while running.

The READY screen says which storage is in use, on its second line:

| READY says | Meaning |
| ---------- | ------- |
| Using the SD card | jobs and log on the card |
| Using the internal flash | no card found at boot |
| SD card not set up: using internal flash | a card without this probe's layout: `storage format` sets it up |
| Another probe's SD card: using internal flash | set up by another probe: `storage format` erases it for this one |
| SD card can't be used: using internal flash | the card answered badly, or is under 1 GiB |
| Collect the log to use the SD card | the card is ready, but the flash log holds runs not collected |
| Restart to use the SD card | the card is ready and the flash log was collected since boot |

## A card pulled out while in use

While the probe uses its card, it checks every second that the card still
answers (one status command, a few milliseconds), and once more just before
each run. When the card doesn't answer:

- the screen shows **SD card removed** (amber) in place of *Ready* and
  *Pass*; a failed run or a notice keeps its own screen;
- runs are refused before anything is done to the board, so no board is
  programmed without its log record. `job run` fails with
  `STATUS_STORAGE_LOST`, and an automatic run doesn't start;
- `sidp-agent storage show` says the card is removed;
- nothing is read from or written to the card: `incident list`, `log pull`,
  `job push` and the like fail. A card put in meanwhile is never written to,
  whichever card it is;
- an armed trap keeps running; one that has to start again (the target
  coming back, for example) waits for the card, which holds its module;
- the probe tries to start the card again every second.

When the same card (same CID) answers again, the probe goes on with it and
the screen returns to *Ready*. Two cases need more:

| Screen | What happened | What to do |
| ------ | ------------- | ---------- |
| **Wrong SD card** | another card answers in its place; it is not used | put the first card back, or restart to use this one |
| **Restart needed** | the card is back, but something had to be written while it was out (a trap's incident, for example) and wasn't | restart: the card's volumes may not hold what the probe thinks they do, and a restart checks them |

Anything the probe had to write while the card was out is lost: an incident
fired meanwhile isn't recorded. Don't change the card in a computer between
pulling it out and putting it back: the probe can't tell, and keeps using
what it read before.

## The job follows the probe, not the card

The probe keeps the SHA-256 of the last job sent to it in NVS. At boot, a job
file that isn't that job is not loaded: the screen shows **Wrong job** ("The SD
card holds another job"), or **No job** when the storage has no job at all
("The job isn't on the SD card"). Push the job again to fix either. A card
moved from another probe, an old card, or switching between card and flash
can therefore never run a job the host didn't send to this probe.

A probe updated from a firmware without this record takes the job it has as
its job.

## Setting up a card

A card is only ever erased when the host asks, over USB:

```sh
sidp-agent storage show --port /dev/ttyACM0
sidp-agent storage format --port /dev/ttyACM0     # asks for the card serial
sidp-agent storage format --port /dev/ttyACM0 --yes-format 56744EA6
```

`storage format` shows the card (name, size, serial from its CID) and asks for
its serial before anything happens. The probe then restarts and formats the
card while it starts, before anything has the card open; the screen shows
**Formatting** with a bar. A 32 GB card takes about 4 s. The command waits for
the probe to come back and prints the result. The internal flash is never
touched.

The format is refused:

- over the network (`STATUS_UNSUPPORTED`): erasing a card takes someone at the
  probe's USB port;
- while a trap is armed (`STATUS_TRAP_ARMED`): the trap is kept on the storage
  being replaced. `sidp-agent trap disarm` first;
- during a run or a debug session (`STATUS_BUSY`);
- with a stale token (`STATUS_INVALID_ARGUMENT`): the token in
  `STORAGE_INFO` changes at every boot, so a request from before a restart
  can't format whatever card is in now.

The request is kept in NVS with the card's identity (CID and size). At the
restart, a different card, or none, is not formatted (`storage show` reports
"the card was changed"). The request is used up at that boot whatever
happens, so a card that crashes the probe during a format is not formatted
again at every boot; a format cut short by a restart is reported as
interrupted, and leaves a card that isn't set up.

After a format the card holds no job: push it again.

## Card layout

MBR, partitions 4 MiB aligned (the SD allocation unit of SDHC cards):

| Partition | Content | Size | FAT |
| --------- | ------- | ---- | --- |
| 1 `SI JOBS` | `/data`: job, images, traps, incidents | 4 MiB to the log partition; the last 4 MiB are left out of the volume for a journal later | FAT32 (FAT16 on small cards), 16 KiB clusters |
| 2 `SI LOG` | `/log`: production log, `soulinj.id` marker | 256 MiB at the end of the card | FAT16, 32 KiB clusters |

Cards over 2 TiB are used up to 2 TiB (the MBR limit). Cards under 1 GiB are
refused.

The format writes, in order: a zeroed MBR sector, the two FAT volumes, the
partition table, and last the marker (probe serial and layout version) in the
log volume. Until the marker is written the card is "not set up".

The production log on the card is an on9ringstore of 16 files of 8 MiB
(128 MiB), against 7 of 256 KiB on the internal flash.

## Power loss

Every file the firmware writes is created at its full size in one contiguous
run (`esp_vfs_fat_create_contiguous_file`) and then written in place, so the
FAT and the directory entry don't change while data goes in:

- uploads (`asset push`, `job push`): `<name>.part` at the announced size;
  an upload that can't get a free run of that size is refused;
- trap files: written whole to `<file>.new`, then renamed over the old one;
- incidents: a new incident at its final size; a section added later writes
  the whole incident again into `<id>.new`, which then replaces it. A restart
  between the two is finished at the next boot;
- the production log: preallocated by on9ringstore, never grown;
- the card marker.

FAT has no journal: a power cut while a directory entry or a FAT sector is
being written can still damage the volume, and a consumer card's controller
can lose data on a power cut by itself. An industrial (pSLC) card is the
better choice for production. The jobs partition leaves 4 MiB at its end for
an esp_jrnl journal, should one be added.

## Protocol

`STORAGE_INFO` (0x0160) and `STORAGE_FORMAT` (0x0161) in
`components/sidp_client/proto/manage.proto`. `StorageInfo.card_loss` says
whether the card in use was lost since boot; a run asked for meanwhile gets
`STATUS_STORAGE_LOST` (32).

## Not tested yet

- A card swapped while the probe is off.
- Another card put in place of the one in use, and a write lost while the
  card was out (*Wrong SD card*, *Restart needed*). Pulling the card out and
  putting it back while in use was tested on 2026-11-30: the screen, a
  refused run, a failed `incident list`, no flood in the log, and the same
  card taken back within 1 to 6 s, three times in a row, with a trap running.
- Reading the formatted card on a computer.
- Power cuts during a format and during writes on the card.
