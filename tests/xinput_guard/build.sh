#!/bin/sh
# Builds the XInput guard's test for 32-bit and 64-bit Windows with MinGW-w64. Run the programs on Windows or in Wine
# (WINEDLLOVERRIDES="xinput1_3,xinput1_4=n", so that Wine takes the fake libraries).
# usage: tests/xinput_guard/build.sh <output folder>
set -eu
root=$(cd "$(dirname "$0")/../.." && pwd)
for target in i686:x86 x86_64:x64; do
    cc=${target%%:*}-w64-mingw32
    out=$1/${target##*:}
    mkdir -p "$out"
    for name in xinput1_3 xinput1_4; do
        "$cc-gcc" -O1 -shared -static -Wl,--enable-stdcall-fixup -o "$out/$name.dll" \
            "$root/tests/xinput_guard/fake_xinput.c" "$root/tests/xinput_guard/fake_xinput.def"
    done
    "$cc-g++" -std=c++17 -O1 -w -static -DCONTROLLER_SUPPORT -include intsafe.h -I"$root/dll" -I"$root/libs" \
        -o "$out/test_xinput_guard.exe" "$root/tests/xinput_guard/test_xinput_guard.cpp" "$root/dll/xinput_guard.cpp" \
        "$root"/libs/detours/*.cpp
done
