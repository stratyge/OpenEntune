# Entune 2.0 target details

This page collects the behaviors that OpenEntune's platform layer and Android
Auto app depend on, verified on the Entune 2.0 / Panasonic 13.5CY DRA74x unit
`13TDANNA-DA11`.  See [entune-2.0-models.md](entune-2.0-models.md) for the
complete confirmed US/Mexico DRA74x model ID list: the other model IDs belong
to the same Entune 2.0 family but are untested with OpenEntune.  Other Entune
generations are unsupported.

## Display and Screen overlay

* Single panel, 800×480, QNX Screen 1.1, server display `OTHER2`.
* Stock Entune HMI windows sit at Z-orders in the range 100000–1000000.
  OpenEntune's Android Auto video window uses Z-order `1000000` so it can
  appear above the stock UI.
* The panel scans pixels in **B, G, R, A** order even when the buffer format
  is configured as `RGBA8888`; software conversion emits packed B,G,R,A.
* The QNX 6.5 SDP has no Screen headers or linkable library.  OpenEntune uses
  the shim header `targets/entune-2.0/include/screen/screen.h` and a generated
  import stub (`libscreen.so`, SONAME `libscreen.so.1`) that resolves to the
  target's real library at runtime.
* `screen_fill()` does not clear the surface; frame-buffer reads are uncached.
* Screen exposes no touch input device on this target (`device_count=0`).
  Touch comes from ACUA, not Screen.
* Video is decoded in software; there is no usable hardware H.264 decoder on
  the unit.  `targets/entune-2.0/platform/screen_video.cpp` uses AOSP libavc
  (two Cortex-A15 cores by default; `AA_VIDEO_CORES=1` is an opt-in tradeoff
  that lowers CPU but can stutter on complex frames), NEON fixed-point
  YUV→BGRA conversion, two Screen buffers, lazy initialization on the first
  video packet, `SCREEN_APPLICATION_CONTEXT`, and `screen_post_window`.  It
  requests `max_unacked=2` and sends `ack: 1` per frame/message.
* QNX Screen may defer compositing a window `VISIBLE` change until the next
  window post.  If the phone screen is static, no video frame may arrive for
  more than a second, so `ScreenVideo::setVisible()` flushes the Screen context
  after changing `VISIBLE`.  Without the flush, single HOME could leave the
  last CarPlay/AA frame on the panel for ~1–1.5 s before the stock UI appeared.

## ACUA touch and physical buttons

`vehicle.exe` owns the mXT540E digitizer on `/dev/i2c4` and republishes input
over the ACUA Switch Manager bus.  Never touch `/dev/i2c4` directly.

`libacua.so` is loaded from `/fs/sd0/libacua.so`; because it is stripped, has
no section headers, and its PLT is left unresolved after `dlopen()` on QNX 6.5,
OpenEntune repairs its GOT with `targets/entune-2.0/acua/acua_gotfix.c` and the
generated 1485-entry slot table (`acua_gotfix_table.c`) before calling into it.
`/fs/sd0/libcpp.so.4` must be loaded `RTLD_GLOBAL` first.  The fixer reports two
unresolved slots (`__register_frame_info`/`__deregister_frame_info`), which are
GCC frame-registration hooks not exported by the static-libgcc runtime and are
not used by the touch path; they are left unpatched by design.  The 0167
firmware `libacua.so` keeps the same 1485 JUMP_SLOT names and order, but both
the GOT slots and the `_sys_GetPno` symbol offset shift by `-0x10`; the legacy
lookup plus generated table therefore still maps to the correct 0167 slots.
Re-check that pairing whenever the table is regenerated from another firmware.

### Bootstrap sequence

The ACUA node setup is thread-bound and must run on the receiving thread:

1. `_sys_SetupMM21API`
2. `_sys_SetThreadInfo(pno, getpid(), pthread_self(), 0)`
3. `_sys_GetPno`
4. `ArtMsg_RegisterNode_mm21`
5. Receive with `_sys_RcvMsg` on the same thread.

### Touch messages

* Group: `0x80000040`
* Message/command: `0x210`
* Application node pno: **`0x7f03`**
* Payload layout:
  * byte `[0]` = `0x10`
  * bytes `[4]` = state: `1` move, `2` press, `4` release
  * bytes `[8..9]` = X (little-endian)
  * bytes `[10..11]` = Y (little-endian)

### Key messages

* Group: `0x80000041`
* Message/command: `0x211`
* Key node pno: **`0x7f02`**
* Payload layout:
  * bytes `[0..3]` = `0x0C`
  * bytes `[4..11]` = little-endian 64-bit bitmask

Decoded physical buttons:

| Bit | Control |
| ---: | :--- |
| 8 | SEEK up |
| 9 | PHONE |
| 10 | AUDIO |
| 11 | EJECT |
| 22 | POWER/VOL knob press |
| 23 | TRACK down |
| 31 | TUNE knob press |
| 35 | HOME |
| 36 | APPS |

Limitations and cautions:

* Knob rotation is not observable on the ACUA broadcast.
* Steering-wheel buttons are out of scope and are not investigated.
* Touch node `0x7f03` is poisoned for keys; always use `0x7f02` for key
  listening and `0x7f03` for touch.  Reusing a key pno for touch has been
  observed to fault inside `_sys_RcvMsg`.
* Key listeners cannot be unregistered through `vehicle.exe`'s API (its
  unregister path only matches group `0x80000040`).  Registration is
  idempotent and reuses an existing entry.
* Never retry listener registration in a loop: `-5` means the 30-entry
  listener table is full.

### Touch takeover and restore

Native listeners (`kingdom.exe`, `naviproxy.exe`, etc.) are stored in
`vehicle.exe`'s 30-entry table at base `0x14a7a8`, count `u16` at `0x14a7a4`,
stride `0x18`.  With takeover enabled:

1. `openentuned` snapshots the table to `/tmp/touch_regs.bak`.
2. It unregisters other group-`0x80000040` listeners via
   `_Z24Sw_Manager_DeliveryEntrytjhhttt`.
3. It registers its own touch listener on pno `0x7f03` while the active
   projection app requests touch (and temporarily for the APPS selector).
4. On native-focus suspension, app disconnect, or clean exit it restores the
   snapshot using the local restore helper `Sw_Manager_DeliveryEntry_Local`.

Groups `0x41` and `0x42` are unaffected.  Setting
**`AA_TOUCH_NO_TAKEOVER=1`** leaves native listeners alone (passive listen
only).  `touch_diag --restore` restores missing entries from
`/tmp/touch_regs.bak` after an unclean exit.  See
[tools/README.md](../tools/README.md) for the diagnostic.

### HOME key behavior

`openentuned` listens for physical HOME (bit 35) and APPS (bit 36)
additively; the stock UI still receives the same key events.

* HOME uses a 500 ms double-press window.
* **Single HOME with an active projection app**: tells the active app to
  request native focus unconditionally (not gated on its last cached
  projection-state message) — hides the projection video window, restores
  native touch immediately, and leaves the USB/control session alive so
  projection can resume without reconnecting.
* **Double HOME**: tells the active app to request projected focus.
* **Single HOME with no active app**: ignored.
* **Double APPS**: opens/closes the daemon selector (Android Auto, CarPlay,
  Touch Diagnostic, Parked Mode, System Info, Reboot Unit, Boot Slot); double APPS while
  `touch_diag` is running
  stops it.  `touch_diag` is launched with `-k` so it does not register a
  second, unremovable key listener on pno `0x7f04`; `openentuned` keeps
  draining keys on `0x7f02` (an abandoned key pno queue overflows after
  enough key events and hard-resets the unit).  CarPlay launches the wired
  `cp-app` projection client.  Parked Mode toggles a persisted platform
  setting (`/fs/sd0/p6/openentune/openentune.conf`, default off) delivered to
  apps via IPC; for Android Auto it enables synthetic parked sensors on the
  next phone connection (GAL 6.0 is always requested, with automatic 1.6
  fallback for phones that reject or do not answer it).  System Info shows
  the same SPID/firmware/uname fields as the backup `ident.txt`; Reboot Unit
  confirms with Cancel/Reboot, then shuts down `openentuned` cleanly and runs
  `/proc/boot/shutdown`.
* **Single APPS** is currently ignored.

`kill -USR2 <aa-app-pid>` (or equivalent) also requests projected focus when a
session is active.

## Audio stack

QNX `io-audio -d mcasp-dm814x` provides the ALSA plugin API through
`libasound.so.2` (present at `/proc/boot/libasound.so.2` on the target).

### Playback: card 1, device 1

Default Android Auto playback (media 48 kHz stereo and guidance 16/48 kHz
mono) uses **card 1, device 1** ("SW MIX" / `mcasp_card` PCM 3), the stock
output path used by VGuide guidance.  This path is backed by the same hardware
PCM as the VoiceTransfer HFP downlink so media/guidance is included in the
stock microphone/ECNR reference.  The software mixer allows media and guidance
to play concurrently.

* Uses a dedicated writer thread and bounded ring buffer so blocking ALSA
  writes never stall the asio protocol/ack path.
* `AA_AUDIO_DEVICE=card,dev` overrides the device pair.
* `AA_AUDIO_DEVICE=preferred` is accepted for compatibility, logs a warning,
  and falls back to card 1/dev 1.
* **Do not use card 0/dev 1 or `pcmPreferredp` for playback**: card 0 dev 1
  is an RX-only microphone/reference port and cannot clock playback.
* **Never route 48 kHz stereo media through 8 kHz HFP / VoiceTransfer.**

### Microphone capture

Android Auto's microphone source is 16 kHz mono S16LE, sent upstream in 20 ms
frames with the `AV_MEDIA_WITH_TIMESTAMP` header and bounded by the phone's
credit window.

Default capture path: **Sound.exe VoiceIn with ECNR** via `/fs/sd0/libacua.so`
on the application pno, using the stock 20-buffer container/voice path.  ECNR
is enabled unless explicitly disabled.  If VoiceIn is unavailable, the app
falls back to ALSA capture.

Without any of the overrides below, a source that delivers only silence is
replaced during the call: Sound with ECNR, Sound without, card 0/dev 0, card
0/dev 1.  The log names each with its peak level.

Runtime overrides:

| Variable | Effect |
| :--- | :--- |
| `AA_MIC_RAW=1` | Bypass Sound and read ALSA `pcmC0D0c` (card 0/dev 0) directly. |
| `AA_MIC_ECNR=0` | Keep Sound VoiceIn but do not enable ECNR. |
| `AA_MIC_FILE=<path>` | Stream raw 16 kHz mono S16LE PCM from a file (synthetic bench source; silence after EOF). |
| `AA_MIC_FILE_LOOP=1` | Loop the `AA_MIC_FILE` source instead of going silent at EOF. |
| `AA_MIC_DEVICE=preferred` or `card,dev` | ALSA fallback capture device; default is `card 0, dev 0` (`pcmC0D0c` / preferred). |

The capture ring is bounded (~640 ms) and drops stale audio rather than
letting latency grow if the phone stops acknowledging.  Bench testing cannot
validate real ECNR/AEC quality or the microphone reference path without the
real microphone/DCM hardware; see the limitations below.

## USB and Android Auto transport

* No `libusb-1.0` exists on the target.  `libs/libusb-shim/` implements the
  libusb API used by aasdk over QNX `io-usb`/`libusbdi.so.2`.
* Android Auto AOAP flow: phone enumerates as `18d1:4ee1`, switches to
  accessory mode `18d1:2d00`/`18d1:2d01` after the accessory start request.
  `openentuned` owns AOAP handshaking and preemption (new phone resets the old
  accessory device, handshakes the new phone, then restarts the app); `aa-app`
  runs aasdk's USB hub filtered to AOAP-only when launched by the daemon.
* aasdk includes patches for USB unplug/replug recovery, unaligned timestamp
  loads, the microphone open response message ID, and the AOAP-only hub filter.
* mbedTLS 2.28.8 provides TLS 1.2 through `libs/aasdk-port/`; the stock QNX
  OpenSSL is too old.
* `cp-app` (CarPlay, separate GPLv3 component) is launched by `openentuned`
  for an Apple USB device or the selector CarPlay entry.  Its wired transport
  uses raw `io-usb`/`libusbdi` in `apps/carplay/src/usb/` and
  `transport/UsbLink` rather than the Android Auto libusb shim.  It follows the
  nbt-aacp flow: attach an available Apple interface, send the Apple `0x52`
  request, wait for re-enumeration, then select the mux+NCM configuration.
  If the phone came up in PTP configuration 1, `cp-app` first reproduces
  stock Entune's iPod setup before sending `0x52`: it sends Apple's vendor
  `0x40` power request on the HID interface's control endpoint, selects the
  HID configuration (2), attaches/selects interface 1 alternate 1, then
  detaches and reattaches to the HID interface at alternate 0 while opening
  its control (`0x00`) and interrupt-IN (`0x83`) pipes.  It keeps that
  attachment open across the reset so `io-usb` defers old-device cleanup
  until the new device enumerates, releases any new stock per-device
  `io-audio -d usb ... cap_name=ipod-...` handler that holds an interface on
  `EBUSY`, and finally selects the mux+NCM CarPlay configuration.  If stock
  Entune already selected configuration 2, `cp-app` sends `0x52` directly.
  For a new Apple phone, `openentuned` lets stock `peripheral.exe` finish its
  native config-2/io-audio setup (`/dev/snd/ipod-BB-DD`), waits 75 ms, then
  disables stock's USB insertion callback and freezes `peripheral.exe` with
  `SIGSTOP` for the cp-app session.  The toggle is a writable runtime field in
  the live stock/libacua `usbd_connection` callback table (written through
  `/proc/<pid>/as`); stock files and text mappings are untouched.
  `openentuned` probes the known `peripheral.exe` layouts at runtime — pre-0167
  and `13TDANNA-DA11_0167` — because firmware 0167 rebuilt `peripheral.exe`
  with a shifted connection pointer and callback addresses.  It disables the
  callback before `SIGSTOP` and resumes with `SIGCONT` before re-enabling it,
  since procfs access to a stopped process can fail on this target.  `cp-app`
  resumes `peripheral.exe` with `SIGCONT` immediately after `0x52`, so stock
  processes removal of the old device and frees its original slot/HID handle,
  but ignores the post-`0x52` configuration-1 re-enumeration.  When stock was
  already frozen after config 2, `cp-app` waits 50 ms before sending `0x52`,
  then attaches to the config-1 device and selects configuration 6 itself.
  Without this toggle stock inserts a second iPod slot, ignores the eventual
  config-6 unplug because its removal callback only accepts config 1/HID
  events, and leaks the slot, HID handle, and `io-usb` endpoints after two
  cycles.  `openentuned` restores stock's insertion callback when `cp-app`
  exits, stops, or fails to launch.  Freezing instead of killing keeps stock
  BackupMng threads available, because stock callers that block in
  `Backup_DataWt` can stop `kingdom.exe` draining its ACUA queue until the
  shared message slots fill and TimerEntryDrv forces a hard reset.
  `openentuned` also defensively resumes `peripheral.exe` if `cp-app` exits
  abnormally; respawning a killed instance is avoided because its init path
  can trigger a stock system reset on stale IPC resources.
  `cp-app` keeps native touch active through USB handoff and pairing/Trust
  waits; it requests projection touch takeover only when the AirPlay screen
  stream actually opens (`hookStreamOpen` type 110), and restores native touch
  before hiding the video window on single HOME so the stock UI responds
  promptly.
* Note: `start_ssh.sh` searches `/fs/sd0/p6/openentune/ssh`, `/map`, and
  `/fs/U0` for its binaries and keys, so the persistent payload works without
  relying on `/map`.
* Optional `targets/entune-2.0/patches/usblauncher.lua-android-auto.patch`
  adds ignore rules for the accessory IDs to the stock `usblauncher.lua`, which
  otherwise resets recognized USB devices.  It is optional hardening; the
  normal IFS hook does not modify the read-only `/etc`.

### Service Discovery channels advertised

In ascending channel-ID order (phones validate the ordering):

| ID | Channel | Configuration |
| ---: | :--- | :--- |
| 1 | Sensor | Driving status + night mode; enabled Parked Mode adds speed, parking brake and gear. |
| 3 | Media audio | 48000 Hz, 16-bit, stereo. |
| 4 | Guidance audio | 16000/16/1 and 48000/16/1. |
| 5 | Video | H.264 Baseline Profile, 800×480@30, density 160, viewing distance 500, PAR 10000, display 0. |
| 8 | Input | Capacitive touchscreen 800×480; keycodes 3, 4, 19, 20, 21, 22, 23, 84, 85, 87, 88, 65536–65543. |
| 9 | Microphone | 16000 Hz, 16-bit, mono (mandatory channel). |
| 13 | Media playback status | Playback metadata/status. |

## Logging and random source

All OpenEntune apps and target utilities use the shared
`framework/include/openentune/Logging.h` convention:

* Logs go to the process's normal stdout/stderr by default (on the persistent
  boot path that is the QNX console; background launchers may still redirect
  explicitly, e.g. the USB menu to `/tmp/openentuned.log`).
* The default threshold is warning/error: informational and verbose lines are
  suppressed.  `OPENENTUNE_LOG_LEVEL=info` enables normal lifecycle messages;
  `OPENENTUNE_LOG_LEVEL=verbose` (or `OPENENTUNE_VERBOSE=1`) enables verbose
  diagnostics.  `AA_VERBOSE=1` remains an alias for `aa-app`/`openentuned`
  video and app diagnostics, and `ENTUNE_BOOTSLOT_DEBUG=1` enables extra
  boot-slot diagnostics.
* `OPENENTUNE_LOG_FILE=<path>` redirects logs to that file in append mode
  (`-` disables redirection).  It is opt-in; no log file is created by
  default.

QNX 6.5 has no stock `/dev/urandom`.  `boot.sh` and `start_ssh.sh` start
`/fs/sd0/random -p -t` when needed and wait until the device node exists and
is seeded/readable (`dd ... count=1`) before launching `openentuned`/Dropbear.
`/dev/urandom` appears before the random server has collected enough entropy
and returns `EAGAIN` during that window, which previously made the first
`cp-app` mbedTLS seed fail and triggered a 2 s launch retry.

When `openentuned` is launched from the persistent
`/fs/sd0/p6/openentune/openentuned` path and stays up for 3 minutes without
the selector being open/busy, it runs `/fs/sd0/p6/openentune/entune-bootslot
auto-maintain` once in the background.  The helper resets the persistent boot
counter only when `current == next`, the record is valid, no VUP install
status is set, and the counter is at least `7` (the IPL toggles above `9`).
The write uses the same side, `counter=0`, `rollback=1`, and a confirmed QSPI
commit.  A pending `NEXT != ACTIVE` switch is never changed.  Results are
logged at info level via `openentuned` (`OPENENTUNE_LOG_LEVEL=info`) and full
helper output is in `/tmp/openentuned-bootslot.log`; failures log at error
level once and are not retried in a loop.  Shutdown waits for an in-flight
maintenance helper before exiting.

## Known limitations and unresolved items

* Only the verified Entune 2.0 DRA74x target `13TDANNA-DA11` is validated;
  other Entune 2.0 model IDs in [entune-2.0-models.md](entune-2.0-models.md)
  are untested, and other Entune generations are unsupported.  `cp-app` is
  working and bench-verified on an iPhone XS (iOS 18): video,
  aligned touch, pairing/TLS, MFi iAP2 authentication, unplug/replug recovery,
  the APPS selector entry and HOME native/projected focus toggle all work.
  Real amplifier/speaker and microphone/ECNR hardware validation and iOS 19+
  testing remain.
* Android Auto boot-time auto-connect needs broader testing.  It works with
  Pixel 5, but some phones (Pixel 8 Pro on Android 17) do not auto-connect
  after a head-unit reboot and must be unplugged/replugged.
* Firmware update slot swapping is intentionally not reverse-engineered.
  Future stock updates may drop the `/prog1` boot hook until it is re-applied
  to the new stock image.
* Real microphone/ECNR/AEC quality cannot be validated on the bench without
  microphone/DCM hardware.
* Radio/reference hardware mapping is pending vehicle hardware access.
* Steering-wheel buttons are not investigated; knob rotation is not available
  through ACUA.
* The UART physical connector location/pinout is currently a placeholder in
  [hardware.md](hardware.md#uart-console).
