#!/bin/sh
# Host tests of components/espm_usb. Usage: ./run.sh [dir holding espm_usb.c
# and espm_usb_bounds.h to test instead of ..]
set -u
here=$(cd "$(dirname "$0")" && pwd)
src=$(cd "${1:-$here/..}" && pwd)
espm="$here/../../espm/include"
out="$here/.out.$$"
mkdir -p "$out"
rc=0
cc -std=gnu11 -Wall -Wno-unused-function -I"$src" -o "$out/bounds" "$here/test_bounds.c" && "$out/bounds" || rc=1
cc -std=gnu11 -Wall -Wno-unused-function -Wno-unused-variable -I"$here/stubs" -I"$src" -I"$here/../include" -I"$espm" \
   -DUSB_C="\"$src/espm_usb.c\"" -o "$out/usb" "$here/test_usb.c" && "$out/usb" || rc=1
rm -rf "$out"
exit $rc
