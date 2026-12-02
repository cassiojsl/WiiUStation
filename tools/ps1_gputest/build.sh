#!/bin/sh
# Builds gputest.exe, a PS1 program that draws a test scene straight through the GPU ports (no SDK).
# Needs: mipsel-linux-gnu-gcc (Debian/Ubuntu: gcc-mipsel-linux-gnu), python3.
set -e
D=$(cd "$(dirname "$0")" && pwd)
T=$(mktemp -d)
mipsel-linux-gnu-gcc -O2 -march=r3000 -mfp32 -msoft-float -mabi=32 -mno-abicalls -fno-pic -G0 -ffreestanding \
  -nostdlib -fno-builtin -T "$D/link.ld" -o $T/gputest.elf "$D/gputest.c"
mipsel-linux-gnu-objcopy -O binary $T/gputest.elf $T/gputest.bin
ENTRY=$(mipsel-linux-gnu-nm $T/gputest.elf | awk '$3=="_start"{print $1}')
python3 - "$ENTRY" "$T/gputest.bin" "${1:-$D/gputest.exe}" <<'P'
import struct, sys
b = open(sys.argv[2], 'rb').read(); b += b'\0' * ((-len(b)) % 2048)
h = bytearray(2048); h[0:8] = b'PS-X EXE'
struct.pack_into('<IIIIIIIIIIII', h, 0x10, int(sys.argv[1], 16), 0, 0x80010000, len(b), 0, 0, 0, 0, 0x801ffff0, 0, 0, 0)
m = b'Sony Computer Entertainment Inc. for North America area'; h[0x4c:0x4c + len(m)] = m
open(sys.argv[3], 'wb').write(bytes(h) + b)
P
echo "built ${1:-$D/gputest.exe}"
