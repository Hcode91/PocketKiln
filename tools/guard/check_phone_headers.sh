#!/bin/bash
# The headers a game's recompiled C includes, compiled the way the phone compiles it (GameBuilder.kt): the phone has a
# clang but no C headers, so anything they #include from the system fails there and only there.
cd "$(dirname "$0")/../.." || exit 1
CC=${CC:-clang}
command -v "$CC" > /dev/null || { echo "Phone headers: clang isn't here"; exit 1; }
bad=0
try() {   # <define> <header>...
    d=$1; shift
    for h in "$@"; do
        [ -f "$h" ] || { echo "Phone headers: $h is missing"; bad=1; continue; }
        echo "#include \"$(basename "$h")\"" | "$CC" --target=aarch64-linux-android26 -O2 -fPIC -mno-outline-atomics -nostdinc "-D$d" -w \
            -I"$(dirname "$h")" -Ikiln/include -fsyntax-only -x c - || { echo "FAILS ON THE PHONE: $h"; bad=1; }
    done
}
try KILN_FREESTANDING kiln/runtime/kiln_rt.h kiln/runtimeppc/ppu_rt.h kiln/runtimeppc/ppu_vmx.h kiln/runtimeppc/spu_rec.h kiln/runtimeps2/ee_rt.h
[ $bad = 0 ] && echo "Phone headers: OK"
exit $bad
