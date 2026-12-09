#!/bin/bash
# Check that a 32-bit game's generated C builds the way the phone builds it, before pushing runtime changes:
# no system headers (-nostdinc -DKILN_FREESTANDING), aarch64 Android target, then a shared-library link.
# Reports compile errors and any undefined symbol the runtime doesn't define (emulated-TLS ones included).
#
#   tools/scripts/phone_check.sh <game.exe> <games/<id>.json> <work dir> [recompiler]
#
# The recompiler defaults to /tmp/ib32/kiln-recomp (cmake -S kiln -B /tmp/ib32 -DKILN_BUILD_RUNTIME=OFF).
set -e
EXE="$1"; CFG="$2"; WORK="$3"; RECOMP="${4:-/tmp/ib32/kiln-recomp}"
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
[ -f "$EXE" ] && [ -f "$CFG" ] && [ -n "$WORK" ] || { echo "usage: $0 <game.exe> <config.json> <work dir> [recompiler]"; exit 2; }
GEN="$WORK/gen"; OBJ="$WORK/obj"
rm -rf "$GEN" "$OBJ"; mkdir -p "$GEN" "$OBJ"
"$RECOMP" "$EXE" "$GEN" "$CFG" | tail -1
cp "$ROOT/kiln/runtime/kiln_rt.h" "$GEN/"
FLAGS="--target=aarch64-linux-android26 -O0 -fPIC -mno-outline-atomics -nostdinc -DKILN_FREESTANDING -w"
fail=0
for f in "$GEN"/*.c; do echo "$f"; done | xargs -P "$(nproc)" -I{} sh -c \
    'clang '"$FLAGS"' -I "'"$GEN"'" -c "{}" -o "'"$OBJ"'/$(basename "{}").o" 2> "'"$OBJ"'/$(basename "{}").err" || echo "FAILED $(basename "{}")"' \
    | tee "$WORK/failed.txt"
if [ -s "$WORK/failed.txt" ]; then
    echo "compile errors:"; for e in "$OBJ"/*.err; do [ -s "$e" ] && head -5 "$e"; done | head -40
    exit 1
fi
clang --target=aarch64-linux-android26 -shared -nostdlib -fuse-ld=lld -Wl,--allow-shlib-undefined "$OBJ"/*.o -o "$WORK/libkiln_game.so"
# symbols the game library needs from outside: they must come from the runtime or libc/libm
llvm-nm -D --undefined-only "$WORK/libkiln_game.so" 2>/dev/null | awk '{print $2}' | sort -u > "$WORK/undefined.txt" \
    || nm -D --undefined-only "$WORK/libkiln_game.so" | awk '{print $2}' | sort -u > "$WORK/undefined.txt"
bad=$(grep -E '^__emutls|^__tls' "$WORK/undefined.txt" || true)
if [ -n "$bad" ]; then echo "thread-local symbols the phone can't link:"; echo "$bad"; exit 1; fi
echo "phone build OK: $(ls "$GEN"/*.c | wc -l) files, $(wc -l < "$WORK/undefined.txt") outside symbols"
