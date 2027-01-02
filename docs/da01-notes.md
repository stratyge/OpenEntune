# DA01 / DM814X target notes

This branch (`target/entune-2.0-da01`) tracks running OpenEntune on a
**different, previously-unverified** Entune 2.0 unit: Model ID
`13TDANNA-DA01`, Hard No. `86100-08051` (2015 Toyota Sienna Limited Premium
w/ JBL), CPU **single Cortex-A8 @720MHz (TI DM814X)** — different from the
project's verified reference target (`13TDANNA-DA11`, dual Cortex-A15
DRA74x/Jacinto 6). This model ID does not appear in
[entune-2.0-models.md](entune-2.0-models.md)'s confirmed DRA74x family list.

Shared with the reference unit, confirmed via direct hardware probing:
QNX 6.5.0/ARMv7 EABI5, the same `start.sh`/`HfofshbSnnk.ti` USB-launch
mechanism, the same `/fs/sd0` p3-p7 QNX6 layout, the same stock process list
(`kingdom.exe`, `vehicle.exe`, `naviproxy.exe`, `peripheral.exe`), and a
`libacua.so`/`libscreen.so.1` API surface with the same symbol names OpenEntune
depends on (touch/switch-manager calls, 117 `screen_*` functions).

Different: this unit's `libacua.so` is a **different compiled library**, not
just a firmware revision — it resolved to only 1465 GOT slots (vs. the DA11
reference's 1485+8 extra) and is missing ~12 symbols the reference build
expects (PMU enable/disable, `init_affinity`, `SdsDrv_GetEMMCCSDInfo`, and
five `CPfDRecShareMem<...>::StorageDataMain` telemetry template
instantiations). Its `_sys_GetPno`/`OFF_GETPNO` offset is `0x68608`, not the
DA11 reference's hardcoded `0x6a584`. `vehicle.exe`'s internal listener
table also lives at a different address: `REG_COUNT=0x14560c`,
`REG_BASE=0x145610` (9 entries), not the DA11 reference's `0x14a7a4`/
`0x14a7a8` — found by scanning the process's live `/proc/<pid>/as` for the
table's shape (a standalone diagnostic tool, `regscan.c`, no van trip
needed for later changes once this was known).

## Status: working on hardware

- **`entune-menu` runs correctly** — the stock-replacement USB menu renders,
  SYSTEM INFO and IDENTITY pages work, confirmed via photos on the real
  unit. Both ACUA fixes above (GOT table + vehicle.exe listener table) are
  verified correct for this unit.
- **`openentuned` (the platform daemon) runs successfully** — ACUA takeover,
  Screen registration, and the "Run OpenEntune from USB" launch flow
  (`entune-menu`'s built-in `BTN_MAIN_RUN` → `launch_from_usb()`) all work;
  confirmed stable and still running ~90s after launch via `pidin ar`, no
  crash. SSH (`dropbear`) also starts successfully. Tested with no phone
  connected.
- **`aa-app` (Android Auto) and `cp-app` (CarPlay) build clean** for this
  CPU/ABI and are bundled in the smoke-test package, but **not yet tested
  with a real phone** — see "Open question" below.
- **Backup Unit (`backup.sh` + `entune-bootslot`) fully works** — full eMMC
  dump, boot-slot backup, and logs all complete successfully on this unit.
  One pre-existing, non-DA01-specific build-script bug was found and fixed
  along the way (see "Build fixes" below); backup.sh's QSPI NOR dump also
  fails on this unit (`/dev/mem` "Server fault on msg pass" at that
  address), but that's non-fatal and doesn't block a successful backup.
  **Retained Accessory Power timeout is a real risk**: a backup run during
  engine-off idle got cut mid-dump twice; running with the engine on let it
  complete. Run Backup Unit with the engine running.
- **Known limitation**: this unit exposes only **one physical USB port**,
  so testing a real phone (which needs both the OpenEntune boot stick and
  the phone connected at once) requires a basic USB-A hub plugged into
  that port — `aa-app` already filters its USB hub view to AOAP-only
  devices for exactly this case (see `docs/entune-2.0.md`'s "USB and
  Android Auto transport" section). A laptop USB-C dock/Thunderbolt dock
  is the wrong tool here — those need real USB-C/PD or Thunderbolt host
  negotiation a plain embedded USB-A host can't provide. A cheap generic
  USB-A hub (no display/dock logic) is the right one.

## Open question (unresolved)

The real question this whole effort set out to answer is still untested:
**can a single 720MHz Cortex-A8 core decode real-time H.264 fast enough for
live Android Auto/CarPlay video?** OpenEntune's software decode path
(`libavc`, AOSP's H.264 decoder) is tuned for dual Cortex-A15/NEON-VFPv4.
Encouraging sign so far: `libavc`'s hand-written NEON assembly kernels are
named `_a9`/`_a9q` (Cortex-A9-class NEON, not VFPv4/FMA-specific) and
assemble cleanly under plain `-mfpu=neon` — so there's no hard
instruction-compatibility wall, but that says nothing about real-time
throughput. `screen_video.cpp`'s `numCores()` already has an
`AA_VIDEO_CORES=1` env override ready for single-core testing. This needs
an actual phone connected (via a USB hub, see above) to answer. **Update:** it decodes, but
slowly; see the seventh phone test.

## First phone test (2026-12-31)

The first run with a hub rebooted the unit and never started CarPlay. The
log was lost with the reboot, so the cause is not proven, but two DA11
constants had been missed in `openentuned`:

- `platform/main.cpp` `kIpodStockLayouts` had no DA01 row, so the stock iPod
  insert callback was not disabled, yet `peripheral.exe` was still frozen.
  DA01 (firmware 01014E): connection pointer `0x1173bc`, insert `0x10d298`,
  remove `0x10d210`, read from `peripheral.exe` in the unit's own eMMC dump.
  The callback table at `conn + 0x58` was confirmed in `usbd_connect`.
  `openentuned` now refuses to launch CarPlay if the callback cannot be
  disabled, instead of freezing `peripheral.exe` anyway.
- `platform/mic_capture.cpp` still had the DA11 `_sys_GetPno` offset.

All of these addresses are specific to stock firmware 01014E and must be
re-derived after any Toyota firmware update.

## Second phone test (2026-12-31)

The handoff now works: callback disabled, iPhone re-enumerated, configuration 6
selected, NCM data interface at alternate 1. `cp-app` then died with status
`0xa` (signal 10, `SIGBUS`) on both attempts, within about 2 s, and the unit
rebooted. The faulting instruction is unknown: `cp-app`'s own output was still
in its stdio buffer. The reboot is probably the `io-usb` crash described at
`usb_xfer` in `CpUsb.c` (a client dying with transfers queued), not proven.

The kernel runs with `procnto -ae`. QNX documents that as emulating only the
basic ARMv5 loads and stores, not VFP/SIMD, and not guaranteed. Changes:

- `cp-app`, lwIP, Monocypher and mbedTLS build with `-mno-unaligned-access`,
  and `ETH_PAD_SIZE` is 2 so IP headers are word-aligned. Precautions: the
  alignment fault has not been located.
- `core/Crash.c` prints signal, address, registers and return addresses, then
  ends USB transfers before dying. Resolve the addresses with `addr2line -e`
  on the matching unstripped `build/cp-app/cp-app`. stdout is line-buffered
  in verbose runs.
- `openentuned` no longer relaunches `cp-app` after a crash until the phone is
  unplugged.

## Third phone test (2026-12-31)

Pairing, TLS, carkit, iAP2 link and identification all succeed. `cp-app` then
died with `SIGBUS` on the first `aa00` (certificate request), in
`power_on_locked()`: it wrote to 0x48055000, the DA11 (OMAP5) GPIO2 block,
which does not exist on DM814x. This, not alignment, was the crash. After the
first crash the unit stayed up. It rebooted after CarPlay was started again
from the selector with the phone still connected; that cause is not recorded.

### MFi chip wiring

Read from the stock `CPdrv_*` driver in `libacua.so` and its caller
`btipod.exe` (01014E). DA01 uses SPI, not I2C:

| Item | DA01 |
|---|---|
| Bus | `/dev/spi0` (`spi-master -d dm816x`), mode 0xb08, 75 kHz |
| Power | GPIO3 (0x481AE000) bit 19 |
| Reset / mode lines | GPIO3 bit 18, GPIO0 (0x48032000) bit 7 |
| Ready (input, high) | GPIO2 (0x481AC000) bit 21 |
| Off | 3.18 low, 0.7 low, 1 ms, 3.19 low |
| On | 3.19 high, 50 ms, 3.18 high, 30 ms, 0.7 high then low |
| Frame | `[reg, 0x80 set for write][length]`, then the body; wait for ready before each part; read filler 0xAA |

Register numbers match the I2C version (0x10 control, 0x11/0x12 signature,
0x20/0x21 challenge, 0x30/0x31+ certificate). `/dev/i2c2`, which DA11 uses for
the chip, is the touch controller's bus on DA01 and must not be used.

Changes, not yet run on the unit:

- `MfiChip.c` drives the chip as above. It checks the pin directions first and
  touches nothing if they differ, and restores the power state it found.
- `cp-app --probe mfi` uses the same driver, so it is a phone-free test.
- A chip failure ends `cp-app` with status 3. After that, or a crash,
  `openentuned` starts CarPlay again only after an unplug, selector included.
- Keys and pairing records go to `/fs/U0/openentune-carplay` when OpenEntune is
  not installed on p6. They are private: keep that folder off shared copies.

## Fourth phone test (2026-12-31)

First run with the SPI driver. No crash and no reboot: `cp-app` ended with
status 3 and the unit stayed up. The pin directions matched and `/dev/spi0`
accepted the setup, but all three tries failed. Tries 2 and 3 took 137 and
138 ms, less than the 141 ms minimum for the reset plus a full read, so a
transfer was refused early; the reported "version 00" was only the initial
value. The error code was not logged, so the cause is unknown. Known from
disassembling `spi-master` and `spi-dm816x.so`: the request format is right;
flag 0x40000000 locks the device to one client, others get `EPERM`; the bus was
still at its 125 kHz default, so stock had not configured it since boot.

`--probe mfi` had tested nothing: it stopped because `/dev/random` is not up
that early. It no longer needs it.

Now `cp-app` logs result, errno and bytes of the first transfers, and tries
four settings (locked/unlocked, 75/125 kHz). It accepts one only if the
certificate length makes sense. Not yet run on the unit.

## Fifth phone test (2026-12-31)

No phone attached. The authentication chip works: `cp-app --probe mfi` passed
on the first try with the stock settings (locked, 75 kHz). Version 0x03,
firmware 0x01, protocol 2.0, certificate 908 bytes, and a 128-byte signature
over 20 bytes that verified against the certificate. Why the fourth test
failed is not proven; since then a 50 ms wait after reset was added and the
answer check changed.

The menu did not open (black screen): `takeover: cannot locate vehicle.exe`.
The test launcher ran `pidin fds`, which `docs/hardware.md` forbids.
`vehicle.exe`, `kingdom.exe`, `navicore.exe` and others were already zombies in
its first output, before the chip test began. On this unit it kills stock
processes; it did not reset the unit in this run. The launcher no longer runs
it, nor the standalone chip test.

## Sixth phone test (2026-12-31)

Authentication succeeded with a real iPhone, which showed "Allow CarPlay with
OpenEntune while phone is locked?". `cp-app` sent CarPlayStartSession and then
waited; the iPhone never connected to port 7000. No crash or reboot.

Both frames the unit sent on the NCM link timed out (`rc=260`, `ETIMEDOUT`):
the iPhone was not taking them. The NCM notification endpoint was opened but
never read. The DiPlay project describes the same symptom: the iPhone keeps
bulk OUT closed until its notifications are read, tries the AirPlay port only
for some seconds after CarPlayStartSession, and not again by itself. That this
is the cause here is likely, not proven.

`cp-app` now keeps a read on the notification endpoint, offers the iPhone a
frame every second until it takes one, and repeats CarPlayStartSession (three
times at most) if the link is open and the iPhone stays silent. It logs the
notifications and the first 40 frames each way. Not yet run on the unit.

## Seventh phone test (2026-12-31): CarPlay works on screen

With the notification reads in place the iPhone took our first frame after
139 ms and connected to port 7000. On the second plug-in CarPlay appeared and
touch worked for about 100 s. Open points from that run:

- **First plug-in failed**: the Apple chip signed once for iAP2, then its ready
  line stayed low for 10 s when AirPlay asked for a second signature. Cause
  unknown. `cp-app` now resets the chip and signs again (three tries).
- **No sound**, although io-audio consumed the samples. Card 1 is the right
  output: stock `mme` uses `pcmC1D1p`, and `Sound.exe` maps its BASIC sounds to
  `mcasp_card PCM 3` (card 1) and INTRPT to PCM 5 (card 3). Suspected: the
  amplifier only plays card 1 while a matching stock source is selected.
  `tone_test` (built with `openentuned`) plays on both cards to find out.
- **Reboot** a few seconds after Spotify started. Likely the single core was
  saturated (not proven): decoding took 34-61 ms per frame, `slogger` shows a
  serial overrun on `/dev/ser3` 5 s after the music began, and `pidin ar` took
  about 10 s. libavc ran two threads that busy-wait on each other.
  `openentuned` now uses one decode thread per core, decodes below the stock
  priority on a single core, does not show every frame while behind, and logs
  the CPU load. 44.1 kHz audio is passed through, not resampled twice.

None of these changes has run on the unit yet.

## Eighth phone test (2026-12-31): first plug-in works, still reboots

CarPlay came up on the first plug-in in about 6 s; the Apple chip signed both
times without needing the new retry. The unit reset again after Spotify play.

- **Our processes run at priority 150.** The stock USB hook starts the launcher
  there and everything inherits it, so the "two below" of the previous build
  meant decoding at 148. The stock `io-media-generic.cfg` decodes video at 11
  to 21, and its network service starts helpers at 60. The CPU was at 100 %
  while decoding (54, then 83 ms per frame), so stock threads below 148 hardly
  ran. `ResourceManager.exe` contains threads that clear and monitor the
  watchdog; that they were the ones starved is likely, not proven.
  Decoding now runs at priority 9, below the QNX default of 10.
- **Frames piled up**: up to 149 were waiting (5 s). `cp-app` now stops reading
  the screen stream while more than 3 packets are waiting, so that TCP slows
  the iPhone down. That the iPhone then sends fewer frames is an assumption.
- **Tones**: `tone_test` could not open card 1 for the first rounds (`-22`),
  and once it had, stock `io-media` failed the same way on `pcmC1D0p`. The
  stock player and we exclude each other on card 1.
  A recording made in the van has the 330 Hz tone (card 1) on the speakers
  with the stock source on Bluetooth Audio (paused) and on USB, not on FM. The
  880 Hz tone (card 3) is not in it at all. So card 1 is the right output, and
  projection audio needs one of those two sources selected. Whether CarPlay
  music itself is audible that way has not been tested.
- Decoding is still far too slow for 30 fps. The profile line now also shows
  the thread's own CPU time, to tell slow code from preemption. The kernel runs
  with `-ae` (slow emulation of misaligned access), but our compiler does not
  emit such accesses.

## Ninth phone test (2026-12-31): sound works, no reboots, video lags

Two runs of phonetest9. Neither rebooted, which supports the theory that
decoding at priority 150 starved the stock processes, but does not prove it.

- **Sound works with the stock source on USB**: Spotify and Waze were both
  audible. The first run, with Bluetooth Audio selected and paused, had no
  Spotify sound. Why the two differ is not known; the log of the first run was
  not kept.
- **The picture lagged badly.** A frame needed about 32 ms of CPU time to decode
  but took 63 to 496 ms, with the CPU at 100 %. Several times (around 246, 383
  and 507 s) the decoder got almost no CPU for 20 to 60 s and up to 32 packets
  waited.
- **Likely cause: our own test logger.** It ran at priority 10, just above the
  decoder at 9, and repeated `pidin ar` and `sloginfo`, which take many seconds
  on this unit. It finished 115 rounds in about 510 s; the pauses alone should
  have taken about half of that. Not measured directly.
- **64 KB of video could be on the way** in the TCP window: some 20 frames, over
  2 s at 8 frames/s, in addition to the three packets allowed to wait.
- The menu came late because `tone_test` was still on the stick (94 s).

Changed for the next run: the launcher runs `pidin ar` and `sloginfo` once at
the start, then copies one log every 10 s; the tone test is gone. `cp-app` limits
the video connection to 16 KB (`net_limit_window`). Every 100 frames
`openentuned` logs which processes and own threads used the CPU ("cpu use:"),
from the kernel's CPU-time clocks, without opening any stock process.

- **Music skipped around Waze prompts.** Each of the seven prompts in the log is
  followed by one "playback buffer full" on the music stream. When a prompt
  ended, `openentuned` closed its output on the thread that also delivers the
  music, and closing waits for the device to play out; the music buffer lasts
  about 0.1 s. Finished streams are now closed on a thread of their own, and
  "closed in N ms" is logged. The length of the wait was not measured before.

phonetest10 had these changes except the last one (music around prompts).

## Tenth phone test (2026-12-31): faster, still behind; where the CPU goes

Two short runs of phonetest10, without USB selected as the stock source, so
without sound (the output opened normally both times).

- **About 10 frames/s once settled** (run 1), against 5 to 8 for most of the
  ninth test. A frame costs about 31 ms to decode and 9 ms to convert.
- **CPU use in one 10 s window, at 100 % load:** `openentuned` 39 % (37 % of it
  the video thread), `cp-app` 11 %, `devb-umass` for the USB stick 6 %,
  `navicore`, `kingdom`, `communication`, `io-usb` and `screen` 3 to 4 % each.
  Decoding is the largest single user. libavc runs its NEON code.
- **The logger was only part of the problem.** In run 2 it was done at about
  126 s, and video still ran at about 6 frames/s in the 20 s after that.
- **`pidin ar` took over a minute** (it listed a process started 60 s after it),
  so even one at the start delayed the first picture.
- **First plug-in of run 2 failed:** the Apple chip fell silent at the second
  signature. The reset worked, but only after 12 s, when the iPhone had closed
  the connection.

Changed in phonetest12: signing gives up after 1.5 s instead of 10 and resets the
chip; `openentuned` logs CPU use by process name and thread every 10 s; the
launcher no longer runs `pidin` or `sloginfo`.

## Twelfth phone test (2026-12-31): no sound or microphone in phone calls

Three runs of phonetest12 (up to 25 min). CarPlay came up on the first plug-in
each time, without a stall of the Apple chip. Four calls in run 3 had no sound
in either direction.

- **Our side of the calls ran.** The iPhone opened a telephony stream (16 kHz
  mono) each time, all of it was played without underruns, and in calls 2 to 4
  the microphone delivered 50 frames/s that were sent on. Whether either held
  sound or silence was not logged.
- **Call sound used a format never heard on this unit:** 48 kHz mono. Music and
  prompts, which are audible, are 44.1 kHz stereo on the same device. Not proven
  to be the cause.
- **The first microphone capture delivered nothing** (0 frames in 7 s). It was
  the first one after enabling ECNR; that call was also already running when
  CarPlay connected.
- **Not ruled out:** the stock Bluetooth hands-free link to the same iPhone. If
  stock sees the call there, it may mute its USB source. The source was on USB
  throughout (driver's report), so a wrong source is not the explanation.
- **Music did not come back in run 3:** the iPhone opened a media stream at 80 s,
  after the first call, closed it within a second and opened no other in the
  remaining 24 min.
- **Music around prompts:** no "playback buffer full" in run 2, after four
  finished prompts (one for each prompt before phonetest11).
- **Almost half of the decoded frames were not shown**, even with 30 to 40 % of
  the CPU idle: any waiting frame made `openentuned` skip. Showing one costs 5 ms,
  decoding it 30 (CPU time).

Changed in phonetest13: every stream is played as 44.1 kHz stereo; a capture
without data after 1.5 s is started again; the log has the level of each call's
sound and microphone (no audio is kept) and AirPlay commands we ignore; frames
are skipped only with more than 3 waiting. Not run on the unit yet.

**Run 2 ended in a reset** (driver: when trying to make a call, not a power
cycle). Its last saved line is at 355.7 s of uptime, with music and a Waze
prompt playing and the CPU at 96 %; the unit's next start was about 47 s later.
No telephony stream is in the log, but up to 16 s before the reset can be
missing. The cause is not known. The four calls in run 3, without music, did not
reset it.

Changed in phonetest14 (otherwise as 13): `openentuned` saves its log to the
stick every 2 s (`log_mirror.h`), only the new bytes, in parts of 32 KB. The
launcher used to copy the whole file each time. That may also lower the 15 % of
the CPU used by the stick's driver; whether our copying caused it is not known.

## Fourteenth phone test (2026-12-31): calls audible, microphone silent

Two calls of 28 and 34 s on phonetest14, both with Spotify playing beforehand,
iPhone Bluetooth on. No reset in the 4 minutes logged.

- **Call sound works** (driver's report) now that it is played as 44.1 kHz stereo.
- **Music came back** after each call.
- **The microphone is digital silence:** 1369 and 851 frames at 50/s, first frame
  at once, level peak 1, mean 0 (of 32768).
- The recording path matches stock: `libVBTAudioStream.so` also uses
  `VoiceIn_GetDevID(1)` and 20 buffers. `ECNR_Enable` mode 1 (voice recognition)
  goes to VoiceIn (pno 0x7ea); modes 0 and 2 (hands-free) go to the
  VoiceTransfer service (0x7a1), which is the Bluetooth call path.
- `ECNR_SetMicOutMute` is not the cause: Sound.exe starts hands-free mode muted
  and the stock phone app unmutes it, but the call is refused in mode 1 and
  enabling mode 1 does not mute.
- Open: whether the echo canceller's output is silent or the microphone never
  reaches the SoC (the amplifier or DSP may pass it only in a stock talk or voice
  recognition mode).
- **Frame rate** still 8 to 12 fps at most. While the projected picture is mostly
  still, one thread of `navicore.exe` takes up to 60 % of the CPU.

Changed in phonetest15: when the microphone delivers 4 s of silence (peak 32 or
less), `openentuned` tries Sound without echo cancelling, then ALSA card 0 dev 0
and dev 1, 3 s each, logs the level of each, and stays with the first that has
sound (also for the next call). If all are silent it goes back to the first.
Any `AA_MIC_*` setting turns this off. `cp-app` waits for a running NCM send
before it clears the USB state at unplug (from upstream pull request 6). Tested
on the host with pretend devices only, not on the unit yet.

## Fifteenth phone test (2026-12-31): no microphone signal at the SoC

One 78 s call on phonetest15 (run 6), call sound fine, music back afterwards, no
reset in the 200 s logged. The driver reports the same with iPhone Bluetooth off.

- Sound with echo cancelling: silent (peak 1). **Sound without: peak 0**, so the
  input itself is all zeros and the echo canceller is not the cause.
- ALSA card 0 dev 0 refused our parameters (why_failed 10), dev 1 does not exist:
  neither was a real test of the input.
- Going back to the first source gave no frames for 1.5 s; the restart fixed it.
- The input is the right one: `Sound.exe` maps VoiceIn device 2 to
  `mcasp_card PCM 2` (mcasp2, 48 kHz, externally clocked).

From the stock binaries (read only, nothing tried on the unit):

- Vehicle data item `0x80000007` (1 byte) is "microphone connected".
  `bluetooth.exe` (`btpm_mpc_checkMicConnection`) and `diag.exe`
  (`CDiagBehaviorDetectMicCnct`) read it with
  `Vehicle_GetVehicleData(pno, 0x80000007, &b, 1)`; 1 = connected. At 0 `diag.exe`
  stores fault `0x85012042`. `vehicle.exe` starts it at 3 (not known yet).
  An existing `/fs/sd0/HF_MICON` makes `bluetooth.exe` assume it is connected.
- The stock phone app starts the microphone only in its talk mode
  (`proc_micstart`: "mic is not available"), entered through `PUG_invokeFeature`.
  Whether that also switches hardware is not known. No GPIO for a microphone found.
- The service menu has a "Microphone Check" (Function Check/Setting).

**The microphone works with the stock system** (stock Bluetooth call, 2026-12-31),
so microphone and wiring are fine. Toyota's tech tips on the circuit do not apply.

## How a stock call takes the audio (from the binaries, not seen on the unit yet)

- `kingdom.exe` registers the phone as an audio unit. A call invokes its "talk"
  feature (`PUG_invokeFeature`), and the audio manager then sends AVC-LAN messages
  (sender 0x12, commands 0x42/0x43 and others; the phone app itself sends from
  0x6d to 0x74). CarPlay does none of this.
- Likely, not proven: the radio side passes the microphone to the SoC only while
  the phone (or Siri or voice recognition) is the active unit.
- **Never subscribe to AVC-LAN messages** (`AvcLan_DeliveryEntry` and the like).
  The LAN server sends to every subscriber, and if one send fails it stores a
  fault code and calls `_sys_Exit`. No way to unsubscribe was found, so a
  subscriber that ends can take the server down. Its `/fs/U0/avclan_buffer_log.txt`
  lists subscribers, not traffic.
- The audio manager logs each message it sends as `PUG:<from><to><command>...`, level
  0x4000000 or 0x8000, in log ring 15 (64 KB). All rings are in physical memory at
  0x9fe20020, size 0x10a000. Recorded levels are at +0x58 and +0x5c; whether ring 15
  is on in this unit is not known. The flash backup holds no such entries.
- `tools/stock_log.c` maps that memory without write permission and saves the
  changes to USB; `tools/stock_log_read.py` lists them. Ran on the unit on 2027-01-01, see the next section.

Sending on the vehicle bus needs Ty's agreement first.

## Stock log 1 (2027-01-01): two stock calls, CarPlay not running

595 s, 759 passes, no reset. Times are seconds since `stock_log` started.

- **The audio messages were not recorded.** The recorded levels are `0xffe7`,
  constant throughout. `kingdom.exe` takes the level of each `PUG:` entry from a
  table at `0xcf64bc` (12 bytes each: level, type, ...). Sent messages are type
  0x10, level `0x4000000`, which that mask leaves out. Of the `PUG:` types only a
  few use `0x8000`; the one seen near a call (`0000 0021`, 148.3 s) is not a sent
  message. The phone app's own entries (`[HFAPL]`, level `0x20000`) are left out
  too. So which message turns the microphone on is **still unknown**.
- **Toyota voice recognition hears the microphone** (88 to 148 s): `Sound.exe`
  captures through VoiceIn (16 kHz) and the words were understood. So sound
  reaches the SoC outside calls as well, which fits the idea that the radio side
  passes the microphone on only while a stock unit that needs it is active.
- Call 1, 152 to 200 s, by voice: "call <contact>", two questions back, then
  "Calling the Mobile number for ...". **Choosing a contact works this way.**
  Call 2, 265 to 289 s, from a list on the phone screen (`HF_HST001_FRM`,
  by its name the call history).
- Right after each call screen appears, kingdom starts echo cancelling
  (`ECNR`, messages 53249 and 53253; 53250 at the end). That is software inside
  `Sound.exe`, not a switch for the input.

### Stock log 2: with the audio messages (2027-01-01)

`stock_log <folder> 480 4000000` sets that bit in the word at +0x58 of the log
header from second 30 to 460. From `libacua.so`:

- `ANA_RetailMsg` reads the words at +0x58 and +0x5c on every call and records a
  message if either has its level. Level `0x4000000` goes to ring 15 (64 KB, at
  0xba108 to 0xca108 from `LOG_PHYS`), as `0x8000` does.
- Do not use `ANA_SetDriverecoderOnOff` for this: it also stores the value in
  flash. At start `ANA_InitializeErrLogFlag` writes +0x58 again on every path,
  but leaves +0x5c alone on one of them, so +0x58 is the one to change.
- The byte at +0x37 must be 0 (it is here), or full rings are saved and messages
  printed. `stock_log` changes nothing unless all three have the values seen in
  stock log 1, and puts the word back at the end, on a signal, on a crash, when
  the stick fails or when it is too slow.
- Level `0x20000` (`[HFAPL]`) stays off: it has the phone book in it.

Ring 15 is now read every 0.1 s at priority 22, with writing in a thread of its
own; stock log 1 had gaps of up to 18 s. Host test with a stand-in for the stock
programs: nothing lost at 1,000 messages/s, word restored in every case. A few
entries that wrap around the end of the ring are not listed by the reader.

Result (480 s, no reset, level on at 30 s and off at 460 s, CarPlay not running).
Messages are `<from><to><command><data>`; what the unit numbers and commands mean
is inferred from when they appear, not documented. Kinds seen from 30 to 120 s are
left out. Replies to us are marked <.

| When | Messages |
|---|---|
| Voice button, 129.3 s | `50 12 53 0200`, `50 12 52 0A00`, `12 01 45 DB00`, `12 01 60 50050000`, **`85 A4 C6 037F40030100`** |
| then, by 130.9 s | < `A4 01 DB 8540037F0301000000`, < `A4 85 D8`, `85 A4 C8`; `Sound.exe` starts capturing by 132.9 s |
| Voice ends, 146.6 s | **`85 A4 C7`**, < `A4 01 DB 00...`, < `A4 85 D9`, `85 A4 C9` |
| Both calls start | `C7 12 53 0100`, `6D 12 52 0900`, **`12 01 45 6D00`**, `12 01 60 50050000`, **`12 74 8E 6D00nn`**, < `74 12 8F 6D00nn` |
| Both calls end | `6D 12 53 0900`, `C7 12 52 0100`, `12 01 45 DB00`, `12 01 60 50050000`, `12 74 8E DB00nn`, < `74 12 8F DB00nn` |

- A call makes the phone (`6D`) the active source in place of the music (`DB`),
  at the amplifier (`74`) too. `nn` counts up.
- **`85 A4 C6`: see mictest2 below, which points to it after all.** In `kingdom.exe`
  it is sent only by `PUG::PXY::SSVolUnitProxy` (`pug_pxy_ssvolunit.cpp`, system
  sound volume) with a `CmdStartVoice`: room for the spoken prompt over the music,
  with its volume in the data. `C7` ends it, `C8`/`C9` go with the answers
  `D8`/`D9`. Because of that name it was ruled out as the microphone switch, too
  early. Nothing has been sent on the bus.
- The `50 12` messages go with the screen; they also come with the call screen.
- `MicStart(true)` in the log (both calls and voice) only tells the part of
  kingdom that asked that it may use the microphone.
- No message named after the microphone was found in what kingdom logs. Voice
  recognition records through the same `VoiceIn` device as we do.
- How sending works, for the record: `AvcLan_Transmission(mode, msg, cycle)` posts
  message 0xab00 to the LAN server (pno 0x3ab) and returns 5 (over 0xfc bytes) or 1
  (not posted). The server does not check who sends, and a failed transmission is
  only logged.

## Microphone test without CarPlay (mictest1, run 2027-01-01)

Every silent recording so far was made during a CarPlay call. `mic_test`
(`targets/entune-2.0/platform/mic_test.cpp`) records through the same path with
nothing else of OpenEntune running and writes the loudness of each second, not
the sound: plain 5 to 120 s, echo cancelling 120 to 180 s, closed 180 to 300 s
(voice command by hand), plain 300 to 390 s.

- Sound at once: something in our CarPlay setup silences the microphone.
- Silent first, sound after the voice command: the stock system opens it and
  leaves it open.
- Silent throughout: it is open only while the stock system uses it.

Result: **silent throughout**, without CarPlay or anything else of ours running.

- Echo cancelling, 121 to 172 s: 50 frames/s, peak 1, as in the CarPlay calls. So
  CarPlay is not what silences it.
- Plain, before and after the voice command: peak 0, every sample zero, but only
  1.2 and 1.7 s of sound were measured. A live microphone gives noise even if
  nobody speaks, so the stock system had very likely not left it open.
- **`Sound.exe` has one recording at a time.** `VoiceIn_AddBuffer` with type 0 makes
  a new list and deletes the current one (`CCaptureManager::addbuffer`), and all
  programs share 20 buffers. Each recording gets the next number.
- So Toyota's voice command took the microphone from us at about 172 s, during the
  echo cancelling step: our last buffers came back at 175 s, adding one failed with
  -6 (no free buffer), and our next recording was number 5 after 2. Numbers 3 and 4
  were not ours. That step therefore ended too early to hear the voice command.
- The two plain steps broke off with -7 (no such list) and without a skipped
  number before the next: our process was held up for over 0.4 s and all buffers
  were full. Likely because mic_test ran at priority 21, next to the navigation
  thread.

`mic_capture.cpp` now notices both cases, adds no buffer to another program's
recording and never stops one. openentuned still does not start again by itself.

## Microphone during the voice command (mictest2, run 2027-01-01)

Under 3 minutes, no fixed times. `mic_test` records from 5 s on. When the voice command
takes the microphone, it takes it back 0.5 s later, while the command is still on,
up to 9 recordings until 170 s. Toyota's voice command hears nothing from then on.

- Sound in a recording marked "ANOTHER PROGRAM RECORDED BEFORE": the microphone is live
  during the voice command and we can record it then. Look how long it stays so.
- Only zeros there: the microphone does not reach us even then.
- No recording so marked: the voice command was not used, or did not get that far.

Result: **the microphone is live during the voice command, for whoever records**,
with peaks up to 10,522 (plain, without echo cancelling). Outside it every sample is
zero. Two voice commands; seven recordings, five of them taken back from Toyota.

- Live from about 31.6 to 61.3 s and 76.1 to 125.5 s, across several recordings.
- **It came on in our own first recording, about 2 s before Toyota opened one** (our
  recording was ended about 33.5 s; second time about 2.3 s). So opening a
  recording is not what switches it, and the input format is the same.
- Stock log 2 has the same gap: `85 A4 C6` at 129.3 s, the answer `A4 85 D8` with a
  changed status from `A4` (`A4 01 DB 8540037F0301000000`) at 130.9 s, and
  Toyota's recording starts at 132.9 s, 2.0 s after the answer. The voice command
  ends with `85 A4 C7` and `A4 85 D9`. So unit `A4` very likely passes the
  microphone to the SoC from its answer to `C6` until `C7`. This is from timing
  in two separate runs, not proven: that takes sending the message.
- Tried next: mictest3, below.
- Buffers can come back out of order when another program takes over, and one of ours
  still went into Toyota's recording each time. Treat the first mismatch as the end
  of ours (to fix in the next build).

## Video lag: where it comes from, and phonetest16

Not run on the unit yet; the numbers are from earlier logs and a host test.

- Decoding takes about 30 to 37 ms of CPU per frame, so the core could do
  roughly 25 frames/s if it were free. Stock programs use over half of it, and
  8 to 11 frames/s are what is left. At that rate **every frame waiting
  anywhere is about 0.1 s of lag**, so phonetest16 shortens the queues first.
- **libavc held frames back.** In display order (`IVD_DISPLAY_FRAME_OUT`) it
  keeps at least one frame, and up to the level's limit when the stream header
  does not give a number. In the host test it kept 2 of 240 frames to the end; in
  decode order none, with the same picture. Correct only without reordered (B)
  frames, as expected for live projection. What the iPhone's header says was
  never logged; "stream header" in the log now has it.
- `cp-app` lets 1 packet be unfinished instead of 3, and the iPhone have 8 KB on
  the way instead of 16.
- YUV to BGRA computes each colour term once per chroma sample rather than once
  per pixel. Same output as before on 85,536 rows (intrinsics modelled on the host);
  speed on the unit not measured.
- `CP_MAX_FPS` (5 to 60) sets the rate asked of the iPhone (`maxFPS`). The
  phonetest16 launcher uses 30 on odd runs and 15 on even ones. Whether the
  iPhone respects 15 is not known.

Looked at and not done:

- **Skipping the deblocking filter** saves about 18 % of decoding on the host
  (x86), but later frames build on the unfiltered ones: luma PSNR fell from 40 to
  30 dB within 120 frames and to 27 dB after 180.
- **Hardware decoding**: looks out of reach, not proven impossible. On this chip
  family TI runs the H.264 engine from the Video-M3 core. Here the stock LAN
  server exchanges vehicle-network messages with that core (`CommCM3`, queues
  `A8->VIDEOM3_MQ` and `VIDEOM3->A8_MQ`, an M3 watchdog), and its semaphores
  (`commcm3_send_sem`, `commcm3_recv_sem`) exist on the running unit. Loading
  decoder firmware there would probably stop the vehicle network, so do not try.
  No codec names and no M3 firmware were found in the eMMC dump or the boot
  filesystem. The M3 firmware must come from a place the backup lacks (the QSPI
  dump is empty), so what it contains is unknown.
- **Avoiding libavc's copy of each finished frame** (`u4_share_disp_buf`): the
  first try on the host failed with decoder errors; not pursued yet.

## Sixteenth phone test (2026-12-31): a call over stock Bluetooth has a microphone

Two runs of phonetest16, 30 frames/s asked in the first and 15 in the second. No
reboots. The driver found the second "maybe" a little quicker.

- **A call started with the steering wheel's phone button has a working
  microphone.** It did not go through CarPlay: the iPhone closed its media
  stream and opened no call stream, and the stock `Sound.exe` rose to 20 % of the
  CPU. So it was a stock hands-free call while CarPlay stayed on screen. Calls
  that CarPlay carries itself still have a silent microphone.
- This works because the iPhone keeps the car's Bluetooth connected. It sends
  `disableBluetooth`, which we ignore, and we report a made-up Bluetooth address.
  Reporting the real one might end this, so leave it.
- **Music did not come back after that call.** The iPhone opened no new media
  stream in the 54 s until the log ended. `BluetoothStack.exe` used 6 to 7 % all that
  time, so the music probably went to the stock Bluetooth audio, which is not
  heard with the stock source on USB. Not proven; phonetest17 logs who holds the
  sound ("airplay: modes:").
- **Both rates ran at 6 to 9.5 frames/s** in normal use, at most 3 frames waiting. The
  iPhone's stream header allows no reordering, so libavc held back one frame.
- **No picture for about 50 s after the start** and again for some 20 s later.
  A `navicore.exe` thread used 45 to 54 % meanwhile. The stock processes work at
  priority 21 and up (earlier `pidin` listing); we decoded at 9.
- `devb-umass` used 10 to 17 % of the CPU in most busy stretches. We blamed our
  log, written every 2 s. The seventeenth test did not confirm that.

Changed in phonetest17, not run on the unit yet: decoding at priority 21, where it
takes turns with that thread and stays below nearly everything else; the log is
written every 20 s instead of 2; 15 frames/s; "airplay: modes:".

## Seventeenth phone test (2026-12-31): the authentication chip needs recovery

One run of phonetest17. No reboots, and the picture came up at once. CarPlay started
only at the third plug-in, then in about 5 s. The driver found the video "a little
better, still a bit of a lag".

- **First plug-in**: the chip went silent in the middle of the certificate (page
  0x33). cp-app gave up, and openentuned left the iPhone alone until the unplug.
- **Second plug-in**: two signatures did not fit the certificate, then the chip was
  silent. The iPhone closed the connection, and cp-app sat idle for 20 s until
  the unplug.
- **Video**: 5.6 to 12.5 frames/s in normal use (6 to 9.5 before), 4.2 during the
  call; decoding takes 30 to 48 ms of CPU per frame, 67 to 108 ms of time.
- **`devb-umass` still used 3 to 18 %** with a log write every 20 s. So how
  often we write is not the main cause; what is, is not known.
- **Call from the steering wheel**: stock Bluetooth again. For about 17 s the
  iPhone moved the call to CarPlay, and the microphone was silent there too.
- **Music after that call plays over Bluetooth** until the driver picks CarPlay in
  the iPhone's Control Center (seen by the driver). The iPhone reports itself
  as owner of the sound all the time.

Changed in phonetest18, tested against a simulated chip (`test_mfi_chip.c`) but
not on the unit:

- The chip is reset after a silent certificate page (reading goes on there) and
  after a signature that does not fit, for up to 6 tries or about 5 s.
- A signature that never fits is no longer sent.
- Without a signature for AirPlay, cp-app ends at once. openentuned starts it again
  after 2, 4 and 8 s and gives up after the fourth failure.
- "log to stick:" shows the CPU time of the stick's driver during our writes
  and between them.

To try without new code: connect the iPhone in the stock Bluetooth setup as phone
only, not as audio player (the two have separate icons, 2016 Sienna manual
OM08009U page 54). Then the music should have no Bluetooth output to go to.

## Phonetest19: a smaller picture

Results are in the next section. In phonetest17 a frame cost about 35 ms of CPU to decode
and 8 ms to convert, with the core fully used. `CP_PICTURE=640x384` asks the
iPhone for 36 % fewer pixels:

- cp-app reports that display size, a physical size reduced in step (135x81 mm,
  so buttons keep their size) and a touch range to match.
- openentuned centres a picture smaller than the panel in black. Scaling it up in
  software would cost much of the gain. Scaling in the display hardware is
  not tried: how that is driven on this unit is not known.
- `PictureLayout.h` holds the placement for both drawing and touch. cp-app reads
  the size the iPhone really sends from its SPS ("video: iPhone sends"), so touch
  stays right if the iPhone ignores the request.
- On a PC libavc needs 1.0 instead of 1.6 ms per frame at the same quality, 36 %
  less.

The launcher alternates: small on the first start, 800x480 on the next
(`logs/was_small` on the stick; "picture:" in entry.txt).

## Nineteenth phone test (2027-01-01): the smaller picture is faster

Two runs of phonetest19, about 3.5 minutes each. CarPlay started at the first
plug-in both times. The driver found the smaller picture snappier.

- **The iPhone accepts 640x384** ("iPhone sends 640x384").
- Averages of the "profile:" lines, without the first of each run:

  | | 640x384 (run 1) | 800x480 (run 2) |
  |---|---|---|
  | frames/s | 8.1 (6.3 to 10.0) | 5.0 (4.4 to 5.4) |
  | CPU to decode a frame | 25 ms | 40 ms |
  | time to decode a frame | 99 ms | 162 ms |
  | time to show it | 21 ms | 26 ms |

  Music played in all of run 2 but only the later part of run 1. With music, run
  1 had 6.3 to 8.1 frames/s. What was on screen was not the same either.
- **Navigation thread t127 took 11 to 31 % of the CPU in nearly all of both
  runs**, after the first 30 s or so. In phonetest17 it was mostly idle, and 800x480
  ran at 8.6 frames/s on average. So these runs had worse conditions, and the two
  versions' frame rates cannot be compared directly.
- That thread used about 24 s of CPU in phonetest17 and 29 s in the second run of
  phonetest16, in bursts, then went quiet. Here it had used 21 and 30 s when the logs
  ended. It may be a fixed piece of work that our equal priority (21) stretches
  out; not proven. At 15 frames/s the small picture needs roughly half the CPU
  (decoding plus converting), so decoding just above 21 might still leave that
  thread some time. At 800x480 it would leave little.
- **The chip recovery from phonetest18 worked** in run 2: the second signature timed
  out after 2.4 s, the next did not fit, the third was good. 3.5 s in all, same
  plug-in.
- Run 1 had no pairing keys on the stick: cp-app made them in 9.3 s, the
  iPhone asked for Trust, and CarPlay followed. Run 2 reused them.
- The driver switched the unit off at the end of the runs; no reboots.

Changed in phonetest20, not run on the unit yet: always 640x384, and decoding at
priority 22, one step above that thread and the other stock threads at 21
(radio, xm, the stick's driver). `decode_budget.h` limits this: once the video
thread has used more than half of the time, it goes back to 21 and takes turns as
before. Simulated on the host with that thread always busy and the other stock
threads at 35 to 45 %: 13 to 15 frames/s instead of 8 to 10, with at least 5 % of the
CPU and waits of up to about 0.3 s for the threads at 21. Real numbers may differ.
"frames decoded at priority 22" in the log says how often it was ahead. If the
unit resets or stock sound stutters, go back to phonetest19.

## Build fixes made along the way (not DA01-specific)

Found and fixed two real, pre-existing bugs in the upstream build scripts,
both environment-contamination issues that would likely affect anyone
building fresh (not specific to this target):

- `scripts/build-protobuf.sh`'s host `protoc` build inherited the ARM
  cross-compiler and cross-binutils `PATH` from `scripts/env.sh`, producing
  a broken host `protoc`. Fixed with an explicit native-compiler override
  and a `PATH` with the QNX host bin dir stripped for the host-build steps.
- `scripts/build-aasdk.sh`'s protobuf-generation step piped `protoc`'s
  output through `grep ... || true`, masking real failures from `set -e`
  and silently stamping a broken/empty generation as done. Fixed by
  redirecting stderr to a file and grepping that separately.

## Build setup

Cross-compiling happens on a Proxmox LXC (`openentune-build`, 102) using
`luka-dev/qnx65-armv7-toolchain` (no proprietary QNX SDP needed). Every
`build-*.sh` script's `ARCHFLAGS` was retargeted from the reference's
`-mcpu=cortex-a15 -mtune=cortex-a15 -mfpu=neon-vfpv4` to
`-mcpu=cortex-a8 -mtune=cortex-a8 -mfpu=neon` for this CPU.

## Why a fork, not a PR (yet)

This is unit-specific. If it ends up working end-to-end (including the
real-time video question above), the natural upstream shape is probably a
per-model config (something like the existing pre-0167/0167
`IpodStockLayout`-style runtime table, generalized to GOT offset + table
selection + CPU flags) rather than a hardcoded second target — that's a
design decision for the upstream maintainer, not something to presume here.
The two build-script bug fixes above are generic and could be upstreamed
independently of anything DA01-specific.

## Sending "start voice" ourselves (mictest3, run 2027-01-01)

Ty agreed on 2027-01-01 to send `85 A4 C6`/`C7`, parked. First, what `kingdom.exe`
does with the answers (read from its code, not seen on the unit):

- The answers from unit `A4` go to `PUG::VoC::VoiceRequestController`, which has the
  states Idle, Standby, WaitForStart and WaitForStop. `D8` calls slot 6 of the
  current state, `D9` slot 8.
- **Idle does not ignore a `D8` it did not ask for**: it sends `C8` and, as no voice
  unit is active (`0x118c204` is -1), at once `C7` (`0x8853ac`). On `D9` it sends
  `C9` (`0x884fdc`). So kingdom should close our session by itself, also if our
  program dies. We do not send `C8`/`C9`: kingdom does.
- So the message alone probably opens the microphone only for a moment, until
  kingdom's `C7`. That is enough to prove the switch. To keep it open, kingdom has
  to believe in a voice session, or the music/phone source has to do it.
- The data of `C6` are made from volumes (`0x8a4010`), so the test sends the bytes
  seen in stock log 2.
- `AvcLan_Transmission(0, msg, 0)` is exported by `libacua.so` (0x50844, the same code
  as in kingdom). `msg` is 0x104 bytes: from, to, operation, 0, u16 length at 4, data
  at 8. Result 0: handed to the LAN server.

The test (`mic_test.cpp`): record from 5 s; `C6` at 15 s, `C7` at 30 s; if that brought
sound, again at 38 and 50 s; ends at 58 s. Nothing is sent if the microphone was on
before. A change between zero and sound is logged to 20 ms.

- Sound shortly after `C6`: the message is the switch. How long it lasts says
  whether kingdom closes it.
- No sound: the switch is another message or needs voice to be the active source;
  `50 12 53`, `50 12 52`, `12 01 45` and `12 01 60` come just before `C6`.

Result: **`85 A4 C6` switches the microphone on**, both times.

| Sent | Sound in our recording | For about |
|---|---|---|
| `C6` at 15.66 s | 16.94 s, peak 2750 | 0.2 s |
| `C6` at 38.66 s | 39.76 s, peak 146 | 0.15 s |

- Zero in every other frame from 5 to 58 s. It went off long before our `C7` (30.3
  and 50.1 s), as expected from kingdom's own `C7`; that message was not seen.
- Sending works from our process: result 0, no crash, no subscription needed. No
  preparation (`50 12`, `12 01`) is needed for the microphone.
- Not usable as it is: sending `C6` again and again would give 0.2 s in every 1.3 s.
- To keep it on, kingdom must not send `C7`. Idle skips it if a voice unit is active
  (`0x118c204` is not -1). That is set inside kingdom when it starts a voice session
  of its own; how to ask for one from outside is not worked out.

## Holding the microphone on (read from kingdom.exe, nothing sent, 2027-01-01)

**There is a way on paper: ask kingdom to start the sound part of its own voice
command.** Then its voice unit is active (`0x118c204`), `D8` is answered with `C8`
only, and no `C7` follows until the feature is ended.

- Screens and sounds are "features" with an ID. In stock log 2 the voice button is
  `PUG:0000 0009 .. 80330000 82330000 01 01`: start view `0x80330000` and sound
  `0x82330000`. `C6` goes out at once, and `0008 82330000 00` (granted) is logged with
  the `D8`. The end is `000B .. 00000000 82330000 00000001`: end sound only, then `C7`.
- `PUG_invokeFeature(view, sound, flag)` (0x8800e0) posts event `0xfb360`,
  `PUG_terminateFeature` (0x87fe34) event `0xfb32e`, both to block 0x34 with 12 bytes:
  u32 view, u32 sound, u8 flag. View 0 (no screen) is a normal case, e.g. in calls.
- `FRM_apl_sndmsg` (0x10b870) sends blocks of kingdom to pno `0x1f0` with the ordinary
  `_sys_SndMsg`: 0x210 bytes; at 8 u16 `0xff00`, at 0xa u16 0x200, at 0x10 the frame:
  u16 from, u16 to (0x34), u32 event, u32 0, zeros, data at 0x18 of the frame. The
  receive loop (0x10bb10) has no check of the sender. Not tried from outside.
- The voice recogniser gets the "granted" too. Its handler (0x2535d4) only notes the
  first one; to go on it needs a second one and a session of its own (state 2).
  `GetVRPug` (0x252e70) clears the note before each real voice command.
- Siri (Eyes Free) is not a way: its sound has address `61`, a source of its own.

Open points and risks:

- **The music is silenced.** The second data byte of `C6` is `7F`; the same value in the
  status of `A4` makes kingdom pause the player (`notifyVRUnitNotice: pause`, 130.9 s,
  `cancelPause` at the end). CarPlay plays on the music source, so the other
  person would probably not be heard. An own `C6` with a smaller value while
  kingdom holds the session might cure that; not known if `A4` accepts it.
  Toyota's own table (0x100491c: type, volume, silencing) has `01 03 00` besides the
  voice command's `03 03 7F`: same volume, silencing 0.
- A wrong message to kingdom could crash it, which restarts the unit.
- If our program dies, kingdom keeps the session: the music stays silent until the
  feature is ended or the unit restarts. A test needs an end message on every way
  out and a second program that sends it after a crash.
- The IDs were logged in one start only. They are given out at start, probably
  always in the same order.
- What a real voice button, a call or a navigation prompt does meanwhile: not known.

### mictest4 (run 2027-01-02)

Ty agreed to this one test: parked, FM on. `mic_test.cpp`:

| At | What |
|---|---|
| 5 s | recording starts |
| 12 s | event `0xfb360` to kingdom: view 0, sound `0x82330000` |
| 27 s | `85 A4 C6 030040030100`: as kingdom's, silencing 00 instead of 7F; left out if the microphone is not on |
| 42 s | event `0xfb32e` to kingdom, again if the microphone stays on |
| 50 s | end |

- Before sending it reads kingdom's memory (`/proc/<pid>/as`, read only): code at
  `PUG_invokeFeature`, `PUG_terminateFeature` and the receive loop, the two event
  handlers, the number of the voice sound (`0x1366a08`, set when the voice recogniser
  registers it) and the active voice unit (`0x118c204`). If anything differs, or
  the microphone is already on, nothing is sent.
- `_sys_SndMsg` in `libacua.so` is at 0x66178. Kingdom itself sends the same 0x210
  bytes between its tasks.
- `levels.txt` has the active voice unit ("unit") next to each level. Hoped for: unit
  not -1 and sound from about 14 s to 42 s; FM silent from 14 s, back from 28 s.
- Kingdom has a message of its own for a change of volume during a session, `AC` to
  `A4` (0x8a378c). Not used here; the next thing to read if `C6` is not accepted.

Result: **kingdom holds the microphone on, and ends it when told.** No reset, exit 0.

| At | Seen |
|---|---|
| 12.61 s | hold event sent, result 0 |
| 13.70 s | microphone on, voice unit -1 -> 57 (1.1 s later) |
| 27.77 s | `C6` with silencing 00 sent, result 0; microphone and unit unchanged |
| 42.43 s | end event sent once; unit back to -1, zeros from 42.89 s |

- 29 s without a gap. So a message from outside is accepted, and the end works.
- Second run the same day, same times (hold 12.01 s, sound 13.12 s, end 42.64 s).
  Ty said a loud word when FM stopped (peak 9992 at 13 to 14.5 s): **speech comes
  through during a held session.** In quiet the rms is about 33.
- **`C6` with silencing 00 during the session does not bring FM back.** FM was silent
  for 30 s (Ty's count), until the end; no loud word recorded after 28.00 s.

### Music during the session (read from kingdom.exe, nothing sent, 2027-01-02)

- **`AC` is not the way.** It is `CmdChangeVoiceVolume` (0x8a378c) and has two data
  bytes, the same flags and voice volume as bytes 4 and 5 of `C6`. No silencing.
- Data of `C6` (0x8a4010): volume, silencing, `40`, flags, voice volume, 0. Volume and
  silencing come from 0x100491c by the kind of the source (fifth byte of its
  settings, 0x1004bfc, 0x3c bytes each): kind 1 `03 00`, kind 3 `03 7F`.
- All sources with address `85` (0x22, 0x39, 0x3f) are kind 3. Kingdom never starts an
  `85` session with silencing 00. Other addresses (`50`, `58`) do have kind 1; not
  known if the microphone would open for those.
- Ending and starting again during the hold fails: on `D9` Idle sends `C9`, sets the
  voice unit to -1 and reports the sound as ended (0x884fdc). The next `D8` then gets
  `C8` and `C7`.
- **Candidate: our `C6` with silencing 00 first, the hold event shortly after.** `A4`
  needs 1.1 to 1.3 s to answer. If kingdom is in WaitForStart by then, it takes the
  `D8` as its own (0x8857d0 only compares the unit), sends `C8` and no `C7`. Its own
  `C6` with 7F then reaches `A4` second, and a second `C6` had no effect in mictest4.
- Not known: whether `A4` accepts 00 from `85`, and whether the first or the last `C6`
  counts while it is still starting. If the `D8` comes too early, the microphone
  goes off after about 0.2 s, as in mictest3.
- Same two messages as mictest4, other order. Built as mictest5, below.

### mictest5 (run 2027-01-02)

Ty agreed to this one test: parked, FM on. `mic_test.cpp`:

| At | What |
|---|---|
| 5 s | recording starts |
| 12 s | `85 A4 C6 030040030100`: start voice, silencing 00 |
| 12.5 s | event `0xfb360` to kingdom: view 0, sound `0x82330000` |
| 32 s | event `0xfb32e` to kingdom, again if the microphone stays on |
| 40 s | end |

- Same checks before sending as mictest4; also nothing may be pending (`0x118c200`).
- `levels.txt` notes each change of kingdom's session: "asked for" (`0x118c200`) and
  "active" (`0x118c204`).
- Hoped for: sound from about 13.3 to 32 s, active 57, FM playing throughout.
- Sound for 0.2 s only, or "TOO LATE": the `D8` came before kingdom was waiting; the gap
  must be shorter. Sound throughout but FM silent: `A4` goes by kingdom's `C6`, or does
  not take silencing 00 from `85`.

Result: **the hold was not taken; microphone on for 0.3 s only.** No reset, exit 0.

| At | Seen |
|---|---|
| 12.23 s | `C6` with silencing 00 sent, result 0 |
| 12.74 s | hold event sent, result 0 |
| 13.17 to 13.49 s | sound (peak 920), then zeros to the end; voice unit -1 throughout |

- Ty heard a short dropout at about 13 s; FM played on otherwise. That says nothing
  about silencing 00: there was no session after 13.5 s.
- No change of kingdom's session was seen, but **nothing was read between 12.74 and
  about 13.0 s**, so a request that was taken and dropped at once would not show.
- Two explanations fit, this run cannot tell which:
  1. Kingdom refused. While a command of its own is unanswered, Idle turns a request
     down (0x884858, 0x88553c). A `C7` for our session would do that; Idle also sends
     one on the status `A4 01 DB 85..` if no voice unit is active (0x8850c4).
  2. Kingdom asked, and `A4` turned down its `C6` because ours was still starting.
     WaitForStart then drops the request (0x885950, 0x885a00).
- To tell them apart: the same two messages with kingdom's audio messages recorded as
  in stock log 2, and the session read without a gap. Built as mictest6, below.

### mictest6 (run 2027-01-02; the first run sent nothing)

Ty agreed to this one test: parked, FM on, 2.5 minutes. `stock_log <folder> 140 4000000`
(the same program as in stock log 2) runs beside `mic_test`; the extra level is on from
30 to 120 s. Four attempts with the two messages of mictest5, each ended after 8 s:

| Start at | `C6` to hold |
|---|---|
| 52 s | 500 ms, as in mictest5 |
| 67 s | 250 ms |
| 82 s | 0 |
| 97 s | 750 ms |

- Before every attempt the same checks; if Toyota has a session or the microphone is
  on, the test stops. It also stops if an end is not confirmed.
- kingdom's session ("asked for", "active") is read every 5 to 10 ms into memory and
  written later, so nothing is hidden by a slow stick.
- To read in `changes.bin`, around each start: a `85 A4 C6 037F..` of kingdom's own
  means it took the request; then the answer from `A4` (`D8`, `D9` or another). A
  `85 A4 C7` before any such `C6` means it closed our session and refused.
- `changes.bin` can hold private data: do not put it in the repository.

First run (attempts at 36 s and later): **nothing was sent.** The recording opened at
28.6 s and ended after one frame, and the test took that for the end.

- No other program opened it. `Sound.exe`'s log shows all 20 buffers (0.4 s) handed
  over in one go and then `No InputList`: the next buffer came back too late.
- The unit was busy: `stock_log` was held up by up to 5.9 s before 14 s, 2.9 s before
  24 s and 1.2 s until 44 s after the start, then never more than 0.3 s.
- So now: recording from 44 s, attempts from 52 s, a lost recording is opened again
  (up to 12 in all, after ending a session if one is on), and `levels.txt` is written
  from memory every 2 s, not in the first 3 s of an attempt.

Second run, all four attempts made, no reset, exit 0. **No hold, and now it is clear why:**

| Gap | What kingdom recorded |
|---|---|
| 500, 250, 0 ms | kingdom takes the request and sends its own `85 A4 C6 037F..`; **`A4` refuses it with `A4 85 BF`** (kingdom has dropped the request 20 to 30 ms after asking), kingdom answers `AF`. About 0.5 to 1 s later the `D8` for our `C6`, then `C8` and `C7` |
| 750 ms | the status `A4 01 DB 85..` came first, so kingdom sent `C7`; its later `C6` was refused (`3902`) |

- So it was the second explanation: `A4` takes no second `C6` while one is starting. The
  other order fails the same way (mictest4). No gap can work.
- **`A4` does accept silencing 00 from `85`:** its status is `A401DB85 4003 00 0301..`, with
  the voice command it is `4003 7F 0301..`. The microphone was on with it (0.2 to 0.3 s,
  peak about 540) until kingdom's `C7`.
- So what is needed is **kingdom's own `C6` with 00 in place of 7F**: one message, no race.
- Kingdom has a place for that (read from its code, not tried). `0x8a2644` takes the four
  bytes of `C6` from the proxy object (0x1492568) if the unit at +0x70 is the one that
  starts: +0x74 volume, +0x75 silencing, +0x76 `40`, +0x77 last byte. This is at
  0x14925d8 in writable memory, set once at start (0x886344) for unit 0x1e; only
  0x8a2644 reads it. Expected there: `1e000000 037f1000`. With `39000000 03004000`
  kingdom would send `85 A4 C6 030040030100` itself.
- That means **writing 8 bytes into the memory of the running kingdom.exe**, for the
  moment of the start, then back. RAM only, gone after a restart. A new kind of step:
  needs Ty's yes. Unknown: whether the system lets us write there.

### mictest7 (built 2027-01-02, not run yet; Ty said yes to the 8 bytes)

FM on, parked, 2 minutes. `stock_log <folder> 110 4000000` records 30 to 90 s. One
attempt at 52 s, and nothing is sent on AVC-LAN by us:

1. Checks: kingdom's code (also 0x8a2644 and its object), the voice sound, no session of
   Toyota's, and that the 8 bytes are `1e000000 037f1000`. Otherwise it stops, unchanged.
2. Writes `39000000 03004000` through `/proc/<pid>/as`, unit last (`-1` in between), and
   reads it back.
3. Posts the hold event. Kingdom should send `85 A4 C6 030040030100`.
4. Puts the 8 bytes back once the unit is active, after 2 s at the latest, and reads them
   back. Ends the session after 20 s.

- Every way out restores and ends. After a crash the launcher runs `mic_test .. close`,
  which restores first. It overwrites only values mic_test can have left there.
- If they stayed: Toyota's voice command would not silence the music until a restart.
- The object is the only one of its class, and serves all units that go to `A4`.
- `levels.txt`: `no write access` means the system refuses the write.
