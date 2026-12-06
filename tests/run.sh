#!/bin/sh
# Host tests (no console, no devkitPro): malformed ISO/PBP/M3U/CUE input and safe file replacement,
# built with AddressSanitizer + UndefinedBehaviorSanitizer. Needs gcc.
set -e
D=$(cd "$(dirname "$0")" && pwd)
R=$D/..
T=$(mktemp -d)
CHD=$R/vendor/pcsx_rearmed/deps/libchdr/include
CF="-g -O1 -fsanitize=address,undefined -fno-sanitize-recover=undefined -Wall -I$R/source -I$CHD"
gcc $CF -DWIIU_SD_ROOT=\"/tmp/wsu_test\" -o $T/covers_id_test "$D/covers_id_test.c" "$R/source/covers_id.c" "$D/stubs.c"
gcc $CF -o $T/fsutil_test "$D/fsutil_test.c"
gcc $CF -o $T/excskip_test "$D/excskip_test.c"
$T/covers_id_test
$T/fsutil_test
$T/excskip_test
rm -rf $T
