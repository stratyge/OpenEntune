# DA01 / DM814X target notes (unverified, in progress)

This branch tracks an attempt to run OpenEntune on a **different, unverified**
Entune 2.0 unit: Model ID `13TDANNA-DA01`, Hard No. `86100-08051` (2015 Sienna
Limited Premium w/ JBL), CPU **single Cortex-A8 @720MHz (TI DM814X)** —
different from the project's verified reference target (`13TDANNA-DA11`,
dual Cortex-A15 DRA74x/Jacinto 6). This model ID does not appear in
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
instantiations). Its `_sys_GetPno` offset is `0x68608`, not the DA11
reference's hardcoded `0x6a584` -- an ~0x1F7C shift, much larger than the
`-0x10` shift OpenEntune's own code documents between pre-0167/0167 firmware
of the *same* DA11 hardware.

## Status

- Stock `entune-menu` v0.1.2 (built for DA11) launches on this unit but
  `acua_init()` fails immediately: `return 1`, no crash dialog, caught by the
  existing `ACUA_GUARD_BEGIN/END` signal guard around GOT-patching/ACUA
  calls. Root cause: the baked-in `acua_gotfix_table.c` and `OFF_GETPNO` are
  specific to the DA11 reference library's binary layout and don't map
  correctly onto this unit's library.
- This branch swaps in a GOT table regenerated from this unit's own
  `libacua.so` via `scripts/gen-acua-gotfix.py` (unchanged script, no new
  capability) and the corrected `OFF_GETPNO`. Also retargets
  `scripts/build-tools.sh`'s `ARCHFLAGS` to Cortex-A8 (no VFPv4/FMA) since
  `entune-menu` has no NEON intrinsics itself, so this is a formality for
  this one binary, not yet a fix for anything performance-sensitive.
- **Not yet built or tested on hardware** -- toolchain is being set up.
- **Untouched and untested**: `openentuned`, `aa-app`, `cp-app`. These would
  need the same ACUA fix, and separately carry the real open question this
  effort hasn't answered yet: whether a single 720MHz Cortex-A8 core can
  decode real-time video, since OpenEntune's software H.264 path is tuned for
  dual Cortex-A15/NEON-VFPv4.

## Why a fork, not a PR (yet)

This is exploratory, unit-specific, and unverified. If it ends up working,
the natural upstream shape is probably a per-model config (something like the
existing pre-0167/0167 `IpodStockLayout`-style runtime table, generalized to
GOT offset + table selection) rather than a hardcoded second target -- that's
a design decision for the upstream maintainer, not something to presume here.
