# n14-flexicharge
FlexiCharge (smart / limited charging) for the **COLORFUL EPOCH N14** (Manufactured by BYD, BIOS 2.07) on Linux via command line or kernel driver.
Two ways to use it:

| | What | Needs |
|---|---|---|
| **A. `cli/flexicharge`** | Python CLI that sends the same WMI call iGameCenter sends | `acpi_call` module |
| **B. `driver/`** | Kernel module that adds `charge_control_start_threshold` / `charge_control_end_threshold` to `/sys/class/power_supply/BAT0/`, so OS or DE (tested on KDE Plasma CACHYOS) "battery charge limit" works | Linux ≥ 6.14 (tested to compile on 7.3), DKMS |

Both write real EC registers, the same ones iGameCenter writes. The setting is stored in the EC, so it survives reboot and is shared with other OS like Windows 11.

---

## A. CLI
### 1. Install and Probe `acpi_call` to Your Kernel
```bash
# acpi_call: Arch/CachyOS package acpi_call-dkms (or your kernel's acpi_call package)
sudo pacman -S acpi_call-dkms
sudo modprobe acpi_call
```
### 2. Install and Execute the Python Script
Clone the repo
```bash
git clone https://github.com/zerdkid/n14-flexicharge
cd ~/n14-flexicharge
```
Install the Python script so it can run from your terminal.
```bash
sudo install -Dm755 cli/flexicharge.py /usr/local/bin/flexicharge
```
Commands example:
```
flexicharge --dry-run custom 60 80 # only print the acpi_call commands
sudo flexicharge status            # Read-only, displaying your current FlexiCharge status
sudo flexicharge custom 60 80      # FlexiCharge on, 60–80 %
sudo flexicharge on                # vendor default 70–80 %
sudo flexicharge off               # charge to 100 %
```

`status` prints which EC path was detected, the chip id, both registers and the raw bytes. Values other than the vendor steps of 10 need `--force`. `--ec xinhai|legacy` overrides detection. `raw REG [VALUE]` reads or writes one EC register for debugging.

## Uninstall the Script

```bash
sudo rm /usr/local/bin/flexicharge
```

---

## B. Kernel Driver (DKMS)
Clone the repo first, then
```bash
sudo cp -r driver /usr/src/colorful-n14-wmi-0.1.0
sudo dkms install colorful-n14-wmi/0.1.0
sudo modprobe colorful-n14-wmi          # it also auto-loads on boot via the WMI alias
```
Check if the driver works on CLI.
```bash
cat /sys/class/power_supply/BAT0/charge_control_{start,end}_threshold
```
If it return with number, the installation is complete. On KDE Plasma, set the Charge Limit on System Settings -> Power Management -> Advanced Power Settings. Other WM/DE may vary.

<img width="1025" height="748" alt="image" src="https://github.com/user-attachments/assets/eae7c9a2-e121-4051-aa04-2b7677eb3e05" />

Notes:
* `end_threshold` 1–99 turns FlexiCharge on at that stop value. 100 turns it off (iGameCenter's "charge to max"). When off, the driver reads it back as 100.
* `start_threshold` 0–99 is written as is. If you set end at or below the stored start, the driver lowers start to end − 10.

Module parameters: `force=1` skips the DMI check (sys_vendor `COLORFUL`, product `N14*`). `ec_mode=0|1` forces the memory or I/O path.

CachyOS kernels are usually built with clang. The Makefile adds `LLVM=1` by itself when the kernel config has `CONFIG_CC_IS_CLANG=y`.

## Uninstall the Driver

```bash
sudo modprobe -r colorful-n14-wmi
sudo dkms remove colorful-n14-wmi/0.1.0 --all
sudo rm -r /usr/src/colorful-n14-wmi-0.1.0
```
---

## How it works (reverse-engineering notes)

**Windows call chain** (from `iGameAPI.N14.dll` and `Central.Wmi.dll`; the obfuscated call targets were resolved through metadata tokens):

```
N14API.SetBatteryChargeMode(mode, start, stop)
  Normal (1)      -> ChargingOptimize(true); SetBatteryMin(70); SetBatteryMax(80)
  ChargeToMax (2) -> ChargingOptimize(false)
  Custom (4)      -> ChargingOptimize(true); SetBatteryMin(start); SetBatteryMax(stop)
     start ∈ {40,50,60,70,80,90}, stop ∈ {50,60,70,80,90,100}

Central.Wmi.Wmi
  ChargingOptimize(on) : reg 0x5E = on ? reg|0x80 : reg&0x7F   (read-modify-write)
  SetBatteryMax(max)   : reg 0x5E = 0x80 + max
  SetBatteryMin(min)   : reg 0x5F = min
```

Note: iGameCenter never reads the mode back from hardware. It shows what it saved in its own config.

**EC access.** It depends on `CheckEcBrand(0x20, 0x10)`, which reads Super I/O port 0x2E at index 0x20/0x21:

* id `20 10` ("XinHai" EC): memory window `0xFE0B0400 + reg` → `0xFE0B045E`, `0xFE0B045F`
* any other id: index/data I/O pair `0x302/0x303`, index = reg

**WMI transport.** `ACPIMethod.MemIO` uses GUID `3161C7C3-489F-4074-82AE-538101CCE1C2`, method id 2. The BIOS implements it as `\_SB.AMW0.WMBA`, with a 24-byte input:

| offset | size | field |
|---|---|---|
| 0x00 | 4 | signature `"BYDL"` (0x4C445942) |
| 0x04 | 8 | address (memory) or port (I/O) |
| 0x0C | 1 | space: 0 = memory, 1 = index/data I/O |
| 0x0D | 1 | 0 = read, 1 = write |
| 0x0E | 1 | width in bits (8/16/32), memory only |
| 0x0F | 1 | register index, I/O only |
| 0x10 | 8 | value to write |

It returns the value that was read, or `0x80000001` when the signature is wrong.

**Check without hardware.** `tools/acpiexec-test.sh dsdt.dat` runs your DSDT in ACPICA's emulator. It confirms that the packet makes the BIOS write `0xD0` (enable + 80 %) to `0xFE0B045E`, 8 bits wide.
