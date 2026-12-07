#!/usr/bin/env python3
"""
flexicharge - toggle COLORFUL N14 "FlexiCharge" (smart charging) from Linux.

It sends exactly what iGameCenter (iGameAPI.N14 + Central.Wmi) sends on
Windows: the WMI method ACPIMethod.MemIO (GUID 3161C7C3-489F-4074-82AE-
538101CCE1C2, method id 2), which the BIOS implements as \\_SB.AMW0.WMBA.
The call is made through the acpi_call kernel module (/proc/acpi/call).

EC registers used by iGameCenter:
  0x5E  bit7 = FlexiCharge enable, bits0-6 = stop (max) percent
  0x5F  start (min) percent

Two EC access paths exist, chosen at runtime just like iGameCenter does
(Central.Wmi.Wmi.CheckEcBrand(0x20, 0x10)):
  * "XinHai" EC (Super I/O 0x2E idx 0x20/0x21 == 0x20/0x10):
        memory window 0xFE0B0400 + reg
  * otherwise: index/data I/O pair 0x302/0x303, index = reg
"""

import argparse
import os
import struct
import sys

ACPI_CALL = "/proc/acpi/call"
WMBA = r"\_SB.AMW0.WMBA"
METHOD_MEMIO = 2
SIG = b"BYDL"

SIO_PORT = 0x2E
XINHAI_ID = (0x20, 0x10)
XINHAI_BASE = 0xFE0B0400
LEGACY_PORT = 0x302  # 770 in Central.Wmi

REG_MAX = 0x5E
REG_MIN = 0x5F
ENABLE = 0x80

# Values offered by iGameCenter for the N14 (GetSupportedBatteryChargeLevels)
VENDOR_START = (40, 50, 60, 70, 80, 90)
VENDOR_STOP = (50, 60, 70, 80, 90, 100)
DEFAULT_START, DEFAULT_STOP = 70, 80  # EnumBatteryChargeMode.Normal

DRY_RUN = False


class Error(Exception):
    pass


# ---------------------------------------------------------------- packets --

def pkt_mem(addr, write, value=0, width=8):
    """Central.Wmi MemIO, memory space (BU12 = 0)."""
    return struct.pack("<4sQBBBBQ", SIG, addr, 0, 1 if write else 0, width, 0, value)


def pkt_io(port, write, index, value=0):
    """Central.Wmi MemIO, index/data I/O space (BU12 = 1)."""
    return struct.pack("<4sQBBBBQ", SIG, port, 1, 1 if write else 0, 8, index, value)


def wmba(packet):
    assert len(packet) == 24
    cmd = f"{WMBA} 0x0 {METHOD_MEMIO:#x} b{packet.hex()}"
    if DRY_RUN:
        print(f"[dry-run] echo -n '{cmd}' > {ACPI_CALL}")
        return 0
    if not os.path.exists(ACPI_CALL):
        raise Error(f"{ACPI_CALL} not found. Install and load acpi_call "
                    "(CachyOS: linux-cachyos-acpi_call or acpi_call-dkms; then 'modprobe acpi_call').")
    try:
        # No trailing newline: acpi_call would treat it as part of the buffer.
        with open(ACPI_CALL, "w") as f:
            f.write(cmd)
        with open(ACPI_CALL) as f:
            res = f.read().strip("\x00\n ")
    except PermissionError:
        raise Error("permission denied, run as root (sudo)")
    if res.startswith("Error"):
        raise Error(f"ACPI call failed: {res}")
    try:
        val = int(res, 16)
    except ValueError:
        raise Error(f"unexpected acpi_call result: {res!r}")
    if val == 0x80000001:
        raise Error("BIOS rejected the request (0x80000001)")
    return val


# ---------------------------------------------------------------- EC access --

class EC:
    def __init__(self, mode=None):
        self.mode = mode or self.detect()

    @staticmethod
    def detect():
        if DRY_RUN:
            print("[dry-run] EC detection skipped, assuming 'xinhai' (use --ec to choose)")
            return "xinhai"
        hi = wmba(pkt_io(SIO_PORT, False, 0x20)) & 0xFF
        lo = wmba(pkt_io(SIO_PORT, False, 0x21)) & 0xFF
        EC.chip_id = (hi, lo)
        return "xinhai" if (hi, lo) == XINHAI_ID else "legacy"

    def read(self, reg):
        if self.mode == "xinhai":
            return wmba(pkt_mem(XINHAI_BASE + reg, False)) & 0xFF
        return wmba(pkt_io(LEGACY_PORT, False, reg)) & 0xFF

    def write(self, reg, value):
        value &= 0xFF
        if self.mode == "xinhai":
            wmba(pkt_mem(XINHAI_BASE + reg, True, value))
        else:
            wmba(pkt_io(LEGACY_PORT, True, reg, value))


# ------------------------------------------- iGameCenter's N14 operations --

def charging_optimize(ec, on):
    """Central.Wmi.Wmi.ChargingOptimize(bool): read-modify-write bit 7 of 0x5E."""
    cur = ec.read(REG_MAX) if not DRY_RUN else 0
    ec.write(REG_MAX, (cur | ENABLE) if on else (cur & 0x7F))


def set_battery_max(ec, pct):
    """Central.Wmi.Wmi.SetBatteryMax(byte): writes 0x80 + max."""
    ec.write(REG_MAX, ENABLE + pct)


def set_battery_min(ec, pct):
    """Central.Wmi.Wmi.SetBatteryMin(byte)."""
    ec.write(REG_MIN, pct)


def set_mode(ec, mode, start=0, stop=0):
    """iGameAPI.N14.N14API.SetBatteryChargeMode, same call order."""
    if mode == "off":           # EnumBatteryChargeMode.ChargeToMax (2)
        charging_optimize(ec, False)
    elif mode == "on":          # EnumBatteryChargeMode.Normal (1)
        charging_optimize(ec, True)
        set_battery_min(ec, DEFAULT_START)
        set_battery_max(ec, DEFAULT_STOP)
    elif mode == "custom":      # EnumBatteryChargeMode.Custom (4)
        charging_optimize(ec, True)
        set_battery_min(ec, start)
        set_battery_max(ec, stop)


# ---------------------------------------------------------------- helpers --

def dmi(name):
    try:
        with open(f"/sys/class/dmi/id/{name}") as f:
            return f.read().strip()
    except OSError:
        return ""


def check_machine(force):
    vendor, product = dmi("sys_vendor"), dmi("product_name")
    if vendor.upper() == "COLORFUL" and product.upper().startswith("N14"):
        return
    msg = f"this tool is for COLORFUL N14, found '{vendor} {product}'"
    if not force:
        raise Error(msg + " (use --force to override)")
    print(f"warning: {msg}", file=sys.stderr)


def status(ec):
    r_max, r_min = ec.read(REG_MAX), ec.read(REG_MIN)
    enabled = bool(r_max & ENABLE)
    stop = r_max & 0x7F
    chip = getattr(EC, "chip_id", None)
    chip_s = f" (Super I/O id {chip[0]:02x}{chip[1]:02x})" if chip else ""
    print(f"EC access   : {ec.mode}{chip_s}")
    print(f"FlexiCharge : {'ON' if enabled else 'OFF (charges to 100%)'}")
    print(f"Start (min) : {r_min}%")
    print(f"Stop  (max) : {stop}%{'' if enabled else '  (stored, inactive)'}")
    print(f"Raw         : 0x5E=0x{r_max:02x} 0x5F=0x{r_min:02x}")


def main():
    global DRY_RUN
    p = argparse.ArgumentParser(
        description="COLORFUL N14 FlexiCharge control (mimics iGameCenter).",
        epilog="examples:  flexicharge status | flexicharge on | flexicharge off | flexicharge custom 60 80")
    p.add_argument("--dry-run", action="store_true", help="print acpi_call commands instead of running them")
    p.add_argument("--force", action="store_true", help="skip machine check and vendor value check")
    p.add_argument("--ec", choices=("xinhai", "legacy"), help="override EC access detection")
    sub = p.add_subparsers(dest="cmd", required=True)
    sub.add_parser("status", help="show current FlexiCharge state")
    sub.add_parser("on", help=f"FlexiCharge on, vendor default {DEFAULT_START}-{DEFAULT_STOP}%%")
    sub.add_parser("off", help="FlexiCharge off, charge to 100%%")
    c = sub.add_parser("custom", help="FlexiCharge on with custom start/stop")
    c.add_argument("start", type=int, help=f"start charging below this %% ({'/'.join(map(str, VENDOR_START))})")
    c.add_argument("stop", type=int, help=f"stop charging at this %% ({'/'.join(map(str, VENDOR_STOP))})")
    r = sub.add_parser("raw", help="debug: read or write one EC register")
    r.add_argument("reg", type=lambda s: int(s, 0))
    r.add_argument("value", nargs="?", type=lambda s: int(s, 0))
    a = p.parse_args()
    DRY_RUN = a.dry_run

    try:
        if not DRY_RUN:
            check_machine(a.force)
        if a.cmd == "custom":
            if not (0 < a.start < a.stop <= 100):
                raise Error("need 0 < start < stop <= 100")
            if not a.force and (a.start not in VENDOR_START or a.stop not in VENDOR_STOP):
                raise Error("iGameCenter only uses start 40..90 and stop 50..100 in steps of 10 "
                            "(use --force for other values)")
        ec = EC(a.ec)
        if a.cmd == "status":
            status(ec)
        elif a.cmd == "raw":
            if a.value is None:
                print(f"0x{ec.read(a.reg):02x}")
            else:
                ec.write(a.reg, a.value)
        else:
            set_mode(ec, a.cmd, getattr(a, "start", 0), getattr(a, "stop", 0))
            if not DRY_RUN:
                status(ec)
    except Error as e:
        print(f"flexicharge: {e}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
