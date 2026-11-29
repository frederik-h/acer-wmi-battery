# Acer Aspire A315-58: Battery Health Driver — Analysis and Design

Status: **Verified. Health mode works on the A315-58 (charging stops at 80%).**
Date: 2026-11-29

---

## 1. System information (read-only, collected without root)

| Item | Value |
|---|---|
| DMI | Acer / Aspire A315-58 / board `Camellia_TL` (Intel Tiger Lake) |
| BIOS / EC | V1.35 (07/10/2023), EC firmware 1.35 |
| Kernels | 7.2.11-arch1-1, 7.3.0-4-cachyos (clang), 6.18.55-2-cachyos-lts |
| WMI device | `79772EC5-04B1-4BFD-843C-61E7F77B6CC9-4`, `object_id=BE` → ACPI method **`WMBE`**, `instance_count=1`, `expensive=0` |
| Bound driver | None before this work. No in-tree driver matches this GUID (`modules.alias`) |
| BAT1 | COSMX AP20CBL, Li-ion. No `charge_control_end_threshold`, `charge_types` or `charge_behaviour` |
| Loaded modules | `acer_wmi`, `wmi_bmof`, `wmi`. `acer_wmi` does not use this GUID, so there is no conflict |
| Firmware warning | `WMBF method block execution control method not found`: unrelated GUID, harmless |

## 2. Analysis of the original driver (`acer-wmi-battery.c`)

### 2.1 Protocol (reverse-engineered from Acer Care Center)

| Method ID | Function | Input | Expected output |
|---|---|---|---|
| 19 | GetBatteryInformation | `u32 index, u32 battery` (8 B). Index 0x8 = temperature (SBS) | 4 B, `le32` |
| 20 | GetBatteryHealthControlStatus | `{BatteryNo=1, FunctionQuery=1, rsv[2]}` (4 B) | 8 B: `FunctionList`, `Return[2]`, `FunctionStatus[5]` |
| 21 | SetBatteryHealthControl | `{BatteryNo=1, FunctionMask, FunctionStatus, rsv[5]}` (8 B) | 4 B |

`FunctionList`: bit0 = health mode, bit1 = calibration mode. `FunctionStatus[0]` holds the health mode state and `FunctionStatus[1]` the calibration state.

The original driver decides whether a feature is supported from the `FunctionList` bits reported by the firmware itself. That is the right approach: there is no DMI allowlist and no `force` parameter.

### 2.2 Bugs and risks found

| # | Location | Problem | Impact |
|---|---|---|---|
| 1 | `get_battery_health_control_status` | `ret = *(struct ...*)obj->buffer.pointer` runs **before** the length check | Out-of-bounds read if the firmware returns fewer than 8 bytes. A real risk on unverified models |
| 2 | `set_battery_health_control` | The output struct is 2 B but the check is `length != 4`, and `uReturn` is never checked | A firmware failure is reported as success. Out-of-bounds read if 2 B are returned |
| 3 | `get_..._status` | `uReturn[2]` (firmware error code) is ignored | The result of an unsupported call can be read as valid data |
| 4 | `health_mode_store` / `calibration_mode_store` | Return `0` when the feature is missing, and ignore set errors | `echo` can loop forever, and failed writes look successful |
| 5 | `acer_battery_init` | `enable_health_mode` writes **before** support is checked | Writes to unknown firmware without verification |
| 6 | `module_param(..., S_IWUSR...)` | The parameter is writable at runtime but writing it has no effect | Misleading interface |
| 7 | `wmi_driver` | No `id_table` or `probe` (the table is defined but unused). Uses the deprecated GUID-based `wmi_evaluate_method()` / `wmi_has_guid()` | The device never binds. sysfs is global under `/sys/bus/wmi/drivers/...` |
| 8 | Global `battery_status`, no lock | Concurrent writes can race | Small but real |
| 9 | `update_state` | Ignores errors and keeps the old value | sysfs can show a stale value |
| 10 | `calibration_mode` is writable | Starts a calibration | Should be read-only by default |
| 11 | `*_show` | Uses `sprintf` | Should use `sysfs_emit` (cosmetic) |
| 12 | Makefile | No DKMS support, and `dkms.conf` is in `.gitignore` | No easy install |

## 3. A315-58 compatibility

Before testing, the evidence was neutral:

- The same family has working models (A315-59, A315-510P, A315-24PT, A315-44P).
- The A315-56 (Ice Lake, the generation before the A315-58) is reported as not working (issue #94: the setting is accepted but has no effect).

### 3.1 T0: static ACPI analysis (SSDT10)

`WMBE` (SSDT10.dsl:3216) in short:

```
CTID = 0x4542            // "BE"
WSMI(Arg1, Arg2)         // MTID = method ID, WMIB = input buffer, 0xD0 -> SMI port
Case 0x13: BEBI = WMIB -> Return (4 B)
Case 0x14: BEGB = WMIB -> Return (8 B)
Case 0x15: BESB = WMIB -> Return (4 B)
```

- **Methods 19, 20 and 21 are handled.** The returned buffer sizes (4/8/4 B) match the driver **exactly**.
- The real work is done by **BIOS SMM** (SMI `0xD0`), not by ACPI. The EC fields are not visible in ACPI, so it cannot be proven statically that method 20 only reads or what method 21 writes. Other Acer models supported by this driver use the same layout (WMID SMI mailbox).
- The second `Switch` block is dead code: the first one always returns.
- Method 21 returns 4 B. The driver's `set_battery_health_control_output` struct (2 B) was wrong; the `length != 4` check was right.

### 3.2 T1: read-only WMI calls (`probe/acer-wmi-battery-probe.ko`)

```
method 20: returned 8 bytes: 03 00 00 00 00 00 00 00
  function_list=0x03  return=0x0000  -> health: supported, disabled
                                       calibration: supported, inactive
method 19: returned 4 bytes: cc 0b 00 00 -> 3020 dK = 28.9 C
```

- The buffer sizes are as expected and the firmware return code is 0.
- **The firmware supports health and calibration mode** (`function_list` = 0x03).
- A plausible temperature (28.9 °C at 39%, charging) shows the input/output format is interpreted correctly.
- No side effects were observed.

### 3.3 T2: health mode write test

- 14:18:58: `health_mode` set to 1. Firmware return code 0, read-back value 1.
- On AC, charging continued from 46% and at 15:44:35 **switched to `Not charging` at 80%**.
- While held at 80% on AC, the battery current was ~0 and the stored charge did not change over 90 s, so the system runs from AC and the battery is idle. The level drifted from 80% to 78% over two hours (normal Li-ion relaxation); the firmware then tops it up again.
- Result: **health mode is really applied on the A315-58.** The A315-56 problem ("accepted but no effect") does not occur on this model.

### 3.4 T3: persistence and boot

- Health mode **stays on after a reboot.** The firmware remembers it, so it does not need to be restored at boot.
- In one of two boots, the driver was probed ~3.7 s after boot and method 20 returned `function_list=0` (no features). Loading it again a few minutes later worked. The driver now probes asynchronously and retries for up to 10 s. After this change the driver came up correctly at boot.

## 4. Safe verification test plan

Each stage only starts if the previous one succeeded.

**T0: passive analysis (no firmware calls)**

```
sudo pacman -S acpica
sudo ./tools/a315-58-probe.sh
```

The script copies the ACPI tables, disassembles them with `iasl`, extracts the `WMBE` body and decodes the MOF (if `bmf2mof` is installed).

**T1: read-only WMI calls.** Only once T0 shows that methods 19/20 are handled.
- Use the probe module: it calls only methods 20 and 19, never writes, logs the raw buffers and is never auto-loaded.
- Expected: 8 B buffer, `Return` = 0, `FunctionList` bit0 = 1, and a plausible temperature.

**T2: health mode write.** Only with the owner's explicit consent.
- Requires `FunctionList` bit0 = 1 from T1. Record the current value so it can be restored.
- Enable health mode below 80%. The driver reads the state back after the write.
- Expect charging to stop at ~80% (`status` → `Not charging`). Known behaviour: if enabled above 80%, the battery is not discharged.
- **Calibration (bit1) is never written in any stage.**

**T3: persistence.** Check the setting after a reboot, a cold boot and AC unplug/replug.

## 5. Design: changes to the existing driver

The existing driver was fixed and modernised instead of writing a new module: the protocol and GUID are the same, and the A315-58 needs no model-specific code.

### 5.1 Changes

| Area | Change |
|---|---|
| Driver model | `wmi_driver` with `id_table`, `probe` and `MODULE_DEVICE_TABLE`. Uses `wmidev_evaluate_method()`. State lives in a per-device `struct acer_battery` with a `mutex` |
| Buffer parsing | Type and `length` are checked before anything is copied (bugs #1, #2) |
| Firmware return code | `Return` / `uReturn` ≠ 0 → `-EIO`, and the raw value is logged (bugs #2, #3) |
| Read-back | After a write, method 20 is read again. If the requested state is not reported, `-EIO` is returned (catches the A315-56 "silently ignored" case) |
| `store` results | `-EOPNOTSUPP` or `-EIO` on failure. Attributes are hidden with `is_visible` when the firmware does not report the feature (bug #4) |
| `enable_health_mode` | Kept for compatibility, but applied only after support is confirmed. Mode `0444` (bugs #5, #6). Default: nothing is changed |
| `calibration_mode` | **Read-only** by default. Writable only with `allow_calibration=1` (bug #10) |
| Boot | Async probe, with up to 10 s of retries while the firmware reports no functions |
| Debug | Raw input/output dumps with `dev_dbg` (enable with `dyndbg`) |
| Temperature | Unchanged maths, plus error checks and `sysfs_emit` |

### 5.2 User interface (sysfs)

- `/sys/bus/wmi/drivers/acer-wmi-battery/*/health_mode` (0/1), `calibration_mode` (read-only by default) and `temperature`. These are device attributes now. Previously they were driver attributes directly under `/sys/bus/wmi/drivers/acer-wmi-battery/`.
- Planned: the `power_supply` extension API (kernel 6.15+) to expose `charge_types` (`Standard` / `Long_Life`) on `BAT1`, so upower and KDE Plasma can show it.
- `charge_control_end_threshold` is **not** exposed: the firmware only offers a fixed ~80% on/off switch, and showing an adjustable threshold would be misleading.

### 5.3 DKMS and loading at boot

- `dkms.conf` (`AUTOINSTALL=yes`) and `tools/dkms-install.sh`, which removes older versions, installs the module for every kernel with headers, and reloads it.
- The Makefile detects clang-built kernels (`CONFIG_CC_IS_CLANG=y`, e.g. CachyOS) and builds with `LLVM=1`.
- **Auto-loading:** `MODULE_DEVICE_TABLE(wmi, ...)` lets udev load the module from the GUID modalias, so no `/etc/modules-load.d` entry is needed.
- If Secure Boot is enabled, the DKMS module must be signed (MOK). DKMS signs it with `/var/lib/dkms/mok.key`.

### 5.4 Out of scope (on purpose)

- `force` or skipping compatibility checks.
- Direct EC register access (`ec_write`).
- Calling any WMI method ID other than 19/20/21.
- Starting calibration automatically.
