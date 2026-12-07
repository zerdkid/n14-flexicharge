#!/bin/sh
# Emulate the FlexiCharge write against your own DSDT with ACPICA's acpiexec
# (no hardware access). Shows which address the BIOS AML would touch.
#   usage: tools/acpiexec-test.sh path/to/dsdt.dat
set -e
DSDT=${1:?usage: $0 dsdt.dat}
# BYDL packet: MemIO write, memory space, 8-bit, 0xFE0B045E <- 0xD0 (enable + 80%)
PKT=$(python3 -c "import struct;print(' '.join('%02X'%b for b in struct.pack('<4sQBBBBQ',b'BYDL',0xFE0B045E,0,1,8,0,0xD0)))")
acpiexec -di -vr -b "execute \\_SB.AMW0.WMBA 0 2 ($PKT)" "$DSDT" 2>&1 \
  | awk '/Evaluating \\_SB.AMW0.WMBA/{f=1} f' | grep -E "SystemMemory|Integer"
