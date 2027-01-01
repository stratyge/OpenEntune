# Tools

Curated host- and target-side utilities for OpenEntune.  The one-off
reverse-engineering probes used during bring-up are intentionally not carried
here; only the transfer tools and maintained diagnostics/test tools are kept.

| File | Runs on | Purpose |
| :--- | :--- | :--- |
| `uart_exec.py` | Host | Run commands or push files over the UART console. |
| `b64recv.c` | Target | Receive a compressed Base64 file from `uart_exec.py`. |
| `b64send.c` | Target | Emit a compressed Base64 file to the UART console. |
| `b64pull.py` | Host | Pull a file from the target using `b64send`. |
| `entune_encode.py` | Host | Encode/decode Entune `.ti` files (bitwise NOT). |
| `touch_diag.c` | Target | Panel touch/button diagnostic with touch takeover/restore. |
| `screen_watch.c` | Target | Sample the panel display and print CRC/timestamp changes for focus-latency tests. |
| `stock_log.c` | Target | Record the stock system's own log from memory to USB. Read only, unless told to switch on level 4000000 for a while. |
| `stock_log_read.py` | Host | List the text entries of a `stock_log` recording. |
| `entune-menu.c` | Target | Stock-unit fullscreen USB menu for backup, run-from-USB, live System Info, boot-slot manager, and USB-only uninstall. |
| `../targets/entune-2.0/payload/backup.sh` | Target | Backup script used by `entune-menu` (adapted from `tools/start.sh`). |
| `../targets/entune-2.0/payload/HfofshbSnnk.ti.sh` | Target | Launcher script encoded into the USB `HfofshbSnnk.ti`. |
| `entune-bootslot.c` | Target | Inspect or change the persistent `/prog1`/`/prog2` boot slot. |

Prebuilt target binaries are written to `$OPENENTUNE_BUILD/tools/` by
`scripts/build-tools.sh`.

---

## 1. UART command execution and file transfer

`uart_exec.py` talks to the head unit through the `uart-pi` host's tmux
serial pane on `/dev/ser3` at `115200 8N1`.  Edit the `PI`, `LOG`, and serial
device details at the top of the script if your serial bridge differs.

### Run a shell command

```bash
tools/uart_exec.py "pidin ar | grep aa-app" --timeout 5
tools/uart_exec.py --tail 80
```

* A unique `echo` sentinel detects command completion even when console logs
  are interleaved.
* Pass `--no-sentinel` for commands that stop the shell or reboot the unit.
* Keep output small and avoid blocking commands (`top`, `sloginfo -w`,
  `pidin fds`, `cat /dev/...`).

### Push a file to the target

```bash
tools/uart_exec.py --timeout 60 \
    "/map/b64recv /map/aa-app.new 755" < build/aa-app/aa-app.stripped
```

`uart_exec.py` compresses piped stdin with zlib when that is smaller, wraps
it in an `B64Z` header, Base64-encodes it in 76-column lines, and sends it
after the target-side `b64recv` prints `READY:`.  Effective throughput is
about 8 KB/s; size `--timeout` as `compressed_kb / 6 + 10`.

On the target, replace a running binary with a temporary name followed by
`mv`; FAT32 and busy executables will not tolerate an in-place overwrite.
`b64recv` validates Base64, Adler-32, and uncompressed length, removes the
destination on error, and prints the uncompressed CRC-32 on success.

### Pull a file from the target

```bash
tools/uart_exec.py --timeout 30 \
    "/map/b64recv /map/b64send 755" < build/tools/b64send
tools/b64pull.py /map/aa.log ./aa.log --timeout 60
```

`b64send` compresses with zlib and prints `B64Z` framed Base64 followed by
`B64END`; `b64pull.py` runs it through `uart_exec.py` and reverses the
framing locally.

---

## 2. Entune `.ti` encoding

`entune_encode.py` implements the transformation performed by the target's
`decode` utility: every byte is inverted (`~byte`).  Encoding and decoding
are the same operation.

```bash
python3 tools/entune_encode.py GenericTool.sh HfofshbSnnk.ti
```

The stock `start.sh` runs `decode /fs/U0/HfofshbSnnk.ti /tmp/GenericTool.sh`
when a `.ti` file is present on a USB stick.  This is independent of the
persistent `/fs/sd0/p6/openentune/` boot hook.

---

## 3. Touch diagnostic (`touch_diag`)

`touch_diag` is a fullscreen overlay diagnostic for the 13.5CY 800x480
panel.  It subscribes to the ACUA Switch Manager touch broadcast (`0x210` on
group `0x80000040`) and key broadcast (`0x211` on group `0x80000041`)
through `libacua.so`.  It draws a crosshair, a fading trail, and a status
overlay above the stock UI, and can temporarily take touch away from the
stock UI and restore it on exit.

### Build

```bash
source scripts/env.sh
scripts/gen-screen-stub.sh "$OPENENTUNE_LIBSCREEN"   # once
scripts/build-tools.sh
```

Output: `$OPENENTUNE_BUILD/tools/touch_diag`.

### Run

```bash
./touch_diag 120 0x7f02        # 2 minutes, takeover enabled (default)
./touch_diag 120 -N            # overlay only; stock UI keeps touch
./touch_diag 120 -n            # headless text dump, no Screen window
./touch_diag --restore         # restore listeners from /tmp/touch_regs.bak
./touch_diag --regtest         # verify snapshot/unregister/restore path
```

Exit is automatic after the timeout, after `Ctrl-C`/`SIGTERM`, or (with
`--keys`) after a double-press of `HOME` or `APPS` within 500 ms.
`openentuned` launches `touch_diag` with `-k`: the daemon owns the persistent
key listener and stops `touch_diag` on double `HOME`/`APPS`, while the overlay
shows touch events only.

### Options

| Option | Effect |
| :--- | :--- |
| `-t`, `--takeover` | Snapshot `vehicle.exe`'s touch listener table to `/tmp/touch_regs.bak`, unregister other `0x80000040` subscribers, then register this one. Restores on exit. Default. |
| `-N`, `--no-takeover` | Leave native listeners alone; overlay only. |
| `-r`, `--restore` | Put back missing touch listeners from the snapshot and exit. Safe after a crash or `SIGKILL`. |
| `-T`, `--regtest` | Snapshot, unregister, restore, and diff against the snapshot. |
| `--only <pno>` | With `--regtest`, restrict unregister to one node. |
| `-v`, `--verbose` | Print every PRESS/MOVE/RELEASE and KEY line. |
| `-q`, `--quiet` | Suppress per-message lines. |
| `-k`, `--no-keys` | Do not listen for physical buttons. Default. |
| `-K`, `--keys` | Listen for physical buttons on group `0x80000041`. Bench only: the entry cannot be removed, and its undrained queue after exit can overflow on later key presses. Reboot before further key use. |
| `-n`, `--no-screen` | Headless; no window, buffers, or rendering. |
| `-b`, `--block` | Blocking receive plus a 250 ms tick instead of polling. Lowest idle CPU. |
| `--poll <us>` | Poll interval in microseconds, default 5000. |
| `-h`, `--help` | Full help text. |

### NCUA rules and cautions

* Do **not** open `/dev/i2c4`; `vehicle.exe` exclusively owns the mXT540E
  digitizer.  ACUA broadcast is the supported path.
* Do **not** retry `Sw_Manager_registerListener_Touch()` in a loop: `-5`
  means the 30-entry listener table is full.  Report it and stop; never
  restart `vehicle.exe`.
* Key listeners (group `0x80000041`) cannot be unregistered because
  `vehicle.exe`'s unregister path only handles group `0x80000040`.  If a
  transient tool exits with a key entry still registered, ACUA continues
  queuing key messages to that dead pno; after ~35 messages the MM21 queue
  overflows and hard-resets the head unit.  That is why key listening is
  disabled by default and `openentuned` launches `touch_diag` with `-k`.
* Touch interception is fan-out, not consumption: registering a listener
  does not stop the stock UI.  `--takeover` works by temporarily
  unregistering the other subscribers and restoring them afterwards.
* Standalone `touch_diag` defaults to node `0x7f02`; `openentuned` owns
  `0x7f03` for projection touch and `0x7f02` for physical keys and launches
  the selector `touch_diag` on `0x7f04` with `-k`.  `entune-menu` uses
  `0x7f05`, and Sound.exe microphone capture uses `0x7f10`.  A node used for
  keys must not be reused for touch (`0x7f03` has been observed to fault
  inside `_sys_RcvMsg` when poisoned by stale entries).
* Do **not** attempt to read knob rotation or steering-wheel buttons; those
  are not published on ACUA.

### Physical button map

`touch_diag` decodes the nine physical controls on group `0x80000041`:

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

Knob rotation is not observable on the ACUA broadcast.

---

## 4. Focus latency test tools (`screen_watch` + HOME injection)

These are diagnostic-only test helpers.  Production boot/start scripts must
never set the HOME injection environment variable.

### Build `screen_watch`

```bash
source scripts/env.sh
scripts/build-tools.sh
```

Output: `$OPENENTUNE_BUILD/tools/screen_watch`.

Run on the target to log display changes at a fixed interval:

```bash
/map/screen_watch 120 50 > /tmp/watch.out &
# each line: monotonic_sec.ms rc errno sparse_crc center_rgba
```

The timestamp uses the same `CLOCK_MONOTONIC` clock as daemon logs when
verbose logging is enabled, so write the first line, trigger HOME, and
compare the display CRC change time against daemon hide/show completion.

### Build and run the test daemon with synthetic HOME injection

`openentuned` includes the synthetic HOME hook only when built with
`OPENENTUNE_TEST_HOOKS=1`.  Use a separate output directory so the normal
release daemon is not overwritten:

```bash
source scripts/env.sh
OPENENTUNE_TEST_HOOKS=1 OUT="$OPENENTUNE_BUILD/platform-test" \
    scripts/build-platform.sh
# deploy $OPENENTUNE_BUILD/platform-test/openentuned.stripped to /map
```

Launch the test daemon with a command file path:

```bash
OPENENTUNE_TEST_HOME_FILE=/map/oe_home.cmd \
OPENENTUNE_LOG_LEVEL=verbose OPENENTUNE_LOG_FILE=/tmp/oe-lat.log \
    /map/openentuned-test
```

Each distinct non-empty line written to `/map/oe_home.cmd` triggers once:

```bash
echo single_1 > /map/oe_home.cmd   # single HOME (request native focus)
echo double_2 > /map/oe_home.cmd   # double HOME (request projected focus)
```

Use a unique suffix each time because the hook compares against the previous
line.  A line starting with `double` calls the HOME handler twice (100 ms
apart).  The hook drives the same `onKeyBit(35)` path as the physical ACUA
key listener, so it measures focus/touch/video/display transitions but not
physical ACUA key delivery.

---

## 5. Boot slot selector (`entune-bootslot`)

`entune-bootslot` changes the Entune 2.0 boot slot through the stock
backup-data interface instead of poking OCM/loadjudge or flashing QSPI
directly.  It uses libacua's `Backup_DataRd`/`Backup_DataWt` with logical ID
100 (`SHRN`), updates `FROM_SYS_UPTBL_MNG` (offset `4`), clears
`FROM_SYS_ERR_RESET_CNT` (offset `0x31c`), sets `FROM_SYS_ROLLBACK_FLAG`
(offset `0x31d`), then calls `_sys_AsyncFWt()` and waits until the stock
flash manager has committed the QSPI record.

### Build and deploy

```bash
source scripts/env.sh
scripts/build-tools.sh
# target binaries:
#   build/tools/entune-bootslot
#   build/tools/entune-bootslot.stripped
```

Deploy to the shared eMMC path so it is available on both slots (including
stock `/prog2`, which has no SSH):

```bash
cat build/tools/entune-bootslot.stripped | \
    ssh root@10.1.1.47 'cat > /fs/sd0/p6/openentune/entune-bootslot && chmod 755 /fs/sd0/p6/openentune/entune-bootslot'
```

### Usage

```bash
entune-bootslot status            # current slot + persistent record fields
entune-bootslot current           # prints prog1 or prog2
entune-bootslot next              # persistent next-boot slot
entune-bootslot prog1             # set next boot to /prog1 (0xaa)
entune-bootslot prog2             # set next boot to /prog2 (0x55)
entune-bootslot set <prog1|prog2> # explicit form
entune-bootslot toggle            # flip persistent next-boot slot
entune-bootslot op-toggle <usb-root> [status-file]
entune-bootslot backup <prog1|prog2> <usb-root> [status-file]
entune-bootslot restore <backup-slot> <target-slot> <usb-root> [status-file]
entune-bootslot wait-commit     # wait until QSPI backup blocks are valid/stable
entune-bootslot auto-maintain   # guarded counter reset near IPL cycle threshold
```

The `op-toggle`, `backup`, and `restore` commands are the menu/selector
background-worker interface.  They require a writable USB backup folder and
write BEGIN/RESULT lines to `<usb-root>/<Platform>_<serial>/logs/maintenance.log`
with active/next/counter, source/destination paths, size, CRC32 and error
details.  `backup` saves `slots/<slot>/secondary.ifs` plus an `info.txt`
manifest.  `restore` accepts either slot's backup, refuses to write the active
slot, checks free space, stages and verifies the image on the target
filesystem, then renames it over the passive slot.  Progress uses the same
`RUNNING|pct|message|detail` / `DONE` / `FAIL` status-file convention as
`backup.sh`.

`wait-commit` waits for the QSPI backup blocks to be valid and stable
(used after `set` to confirm the physical flash commit, including when the
record was already queued by an idempotent retry).  The Install/Update worker
captures helper output and exit status, accepts a committed record even when
the helper returned nonzero after the logical write, and confirms the QSPI
commit before offering Reboot Unit.

`auto-maintain` is the guarded boot-counter maintenance command used by
`openentuned`.  It resets the counter (to `0`, rollback flag `1`, same active
side) only when the record is valid, `current == next`, `install_status == 0`,
and the counter is at least the threshold (`7`, below the IPL toggle point
above `9`).  It confirms the QSPI commit and prints `result=ok`, `result=skip`
or `result=fail`; it does not modify a pending slot switch.

`status` prints `current`, `next`, boot `counter`, `rollback`,
`install_status`, and `pending_switch`.  The set commands are idempotent: if
the record is already queued for the requested slot with counter `0` and
rollback flag `1`, they return without another flash write.  On success the
command prints `next=<slot>` and exits `0`; runtime or flash-commit errors
exit `1`; usage errors exit `2`.

The write path uses the stock `peripheral.exe` flash manager.  Wired CarPlay
pauses `peripheral.exe` only briefly around the `0x52` switch and resumes it
immediately afterwards; it remains available while CarPlay is active, and the
write path was verified with CarPlay connected.

The utility returns only after the QSPI backup blocks are valid again and
their contents have changed, so it is safe to initiate a clean reboot after
the command returns.  On `/prog1` use `/proc/boot/shutdown` over SSH/UART;
on stock `/prog2` run the utility from the UART console:

```bash
/fs/sd0/p6/openentune/entune-bootslot prog1
```

Wait at least ~45 seconds after a `/prog1` boot before shutting down so the
boot hook's stock startup delay and SSH/OpenEntuned launch are not
interrupted.  Do not edit QSPI NOR directly; let the stock flash manager
perform the update through the backup API.

---

## 6. Stock-unit USB menu (`entune-menu`)

`entune-menu` and `openentuned`'s double-APPS selector share the same system
identity reader (`targets/entune-2.0/system_info.c`), live status sampler
(`system_status.c`), boot-slot query helper (`boot_slot_info.c`), shared 5x7
font (`oe_font.c`), shared NEON-backed rectangle fill (`oe_draw.c`), and
backup manifest/log helpers for their **SYSTEM INFO** and **BOOT SLOT**
screens.  `entune-menu` is a standalone 800x480 Screen overlay for a stock Entune 2.0
unit.  It is meant to be launched from a FAT32 USB flash drive by the stock
boot `start.sh`: when `/fs/U0/HfofshbSnnk.ti` exists, stock `start.sh` runs
`decode /fs/U0/HfofshbSnnk.ti /tmp/GenericTool.sh` and executes the decoded
launcher, which stops the stock crash `dumper` and runs `/fs/U0/entune-menu`.
The menu takes over panel touch, draws above the stock HMI, and restores the
native touch listeners on exit or `SIGTERM`.

### Actions

* **BACKUP UNIT** — runs `backup.sh` from the USB root and shows staged
  progress, elapsed time, result, and output folder.  The script follows
  `Android-Auto-on-Entune-13.5CY/tools/start.sh`: it writes
  `<Platform>_<serial>/` with `ident.txt`, logs, `ramfs.cpio`,
  `qspi_nor.dump`, `sd0.dump`, `pidin_runtime.log`, and `done`, plus
  `slots/prog1/` and `slots/prog2/` (`secondary.ifs` + `info.txt`), and skips
  an existing completed folder.  Unlike the old boot script it never runs the
  unsafe `pidin fds` probe (hardware watchdog), and it leaves shutdown to the
  menu's **SHUTDOWN UNIT** button so the user can see the result first.
  It performs `sync` + `/proc/boot/shutdown` rather than unmounting `/fs/U0`
  while the menu binary itself is still running from that filesystem.
* **RUN OPENENTUNE FROM USB** — restores native touch, closes the menu, starts
  `ssh/start_ssh.sh` and `openentuned` from the USB root, and exits so the
  stock UI is usable until a phone connects.  `openentuned` receives
  `OPENENTUNE_AA_APP`, `OPENENTUNE_CP_APP`, `OPENENTUNE_TOUCH_DIAG`, and
  `OPENENTUNE_CONFIG` pointing at `/fs/U0/...` (configuration is
  `/fs/U0/openentune.conf`); logs go to `/tmp/openentuned.log` and
  `/tmp/start_ssh.log`.  It refuses to launch a second copy if an
  `openentuned` process is already present.
* **SYSTEM INFO** — two pages.  **STATUS** refreshes once per second while
  visible with per-core/overall CPU, memory used/free/total, active/next boot
  slot and counter, and all mounted persistent writable filesystems
  (used/free; volatile RAM/tmpfs and read-only mounts excluded).  **IDENTITY**
  reads the per-unit SPID fields, firmware versions (`13cymain_version.dat`,
  `j5_version.dat`, `USRCONF` `NAV_APL_VERSION`) and `uname()` values
  matching `ident.txt`.
* **MANAGE INSTALLATION** — page showing p6 payload, `prog1`/`prog2` hook
  state, boot slots and USB payload status.  **INSTALL / UPDATE** installs or
  atomically updates the p6 payload (preserving `carplay/` and existing config
  when USB lacks a replacement), builds hooked `prog1` from the
  unit's stock image when needed (generic uncompressed IFS walker, comment
  trimming, checksum recompute, passive-slot safe policy, root free space
  based on `prog1` size), and sets next boot appropriately.  **UNINSTALL**
  removes the payload and, when `prog1` is hooked, restores stock `prog1` from
  unhooked `prog2`.  Both require USB backup/log presence and append
  BEGIN/RESULT entries to `logs/maintenance.log`; successful install offers a
  confirmed Reboot Unit button.
* **BOOT SLOT** — displays ACTIVE/NEXT/COUNTER and offers TOGGLE NEXT, BACK UP
  PROG1, BACK UP PROG2, and RESTORE PASSIVE SLOT.  All actions require a
  writable USB backup folder, show confirmation/progress, run in the
  background, and log BEGIN/RESULT lines to `logs/maintenance.log`.  Restore
  lists either valid slot backup, verifies size/CRC32 and free space, stages
  on the target filesystem, and replaces only the passive slot.
* **REBOOT UNIT** — asks for confirmation, restores native touch/closes the
  menu, then runs `sync` + `/proc/boot/shutdown` to restart the head unit.
* **EXIT TO STOCK UI** — restores native touch and closes the overlay.

### Build and package

```bash
source scripts/env.sh
scripts/gen-screen-stub.sh "$OPENENTUNE_LIBSCREEN"   # once
scripts/build-tools.sh
DROPBEAR=$OPENENTUNE_BUILD/dropbear/dropbearmulti \
    scripts/package-usb.sh
```

`scripts/package-usb.sh` creates `$OPENENTUNE_BUILD/usb-stick/` (and
`openentune-entune-2.0-usb.tar.gz`).  Copy its contents to the root of a
FAT32 USB drive; the tree contains `HfofshbSnnk.ti`, `USB-README.txt`,
`entune-menu`, `backup.sh`, `openentuned`, `aa-app`, `cp-app`, `touch_diag`,
`entune-bootslot`, `ssh/start_ssh.sh`, `ssh/dropbearmulti`, `LICENSE`,
`NOTICE.md`, and `licenses/`.  No SSH key file is included.  Keep executable
bits (`755`) on the scripts/binaries where the FAT mount honours them.

### Runtime options

| Option | Effect |
| :--- | :--- |
| `--root <dir>` | USB payload root (default: directory containing `entune-menu`, else `/fs/U0`). |
| `--pno <hex>` | ACUA touch node (default `0x7f05`). |
| `--zorder <n>` | Screen overlay z-order (default `3000000`). |
| `--restore` | Restore missing native touch entries from `/tmp/entune_menu_touch.bak` and exit. |
| `-h`, `--help` | Usage text. |

### Safety and recovery

* The menu registers **touch only** on pno `0x7f05`; it never registers a
  key listener (group `0x80000041` cannot be unregistered and an abandoned
  queue can hard-reset the unit).  OpenEntune's own key/touch nodes remain
  `0x7f02`/`0x7f03`.
* Native touch entries are snapshotted to `/tmp/entune_menu_touch.bak` before
  takeover.  A subsequent menu startup restores missing entries from that
  snapshot before taking over again, and clean exit restores them in place.
  If the menu was killed hard, rerun it or run `entune-menu --restore`.
* Logs: `/tmp/entune-menu.log`, `/tmp/entune-backup.log`,
  `/tmp/entune-backup.status`, `/tmp/openentuned.log`, `/tmp/start_ssh.log`.
* Leave the USB drive connected during backup; `sd0.dump` is about 3.9 GB and
  the full dump takes roughly 15 minutes on this unit.  A failed dump leaves
  no `done` marker.
* **MANAGE INSTALLATION** can write `/fs/sd0/p6/openentune` and, when needed,
  build and write hooked `/prog1/secondary.ifs` (or restore stock `prog1` on
  uninstall).  Other menu actions remain USB-only and do not change internal
  storage; the `HfofshbSnnk.ti` launcher path itself is independent of the
  `/prog1` hook.
