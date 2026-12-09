#!/usr/bin/env bash
# Refuses commits/builds that contain game-derived or binary files.
# Usage: check_no_game_code.sh [--staged]   (default: all tracked files)
set -eu
cd "$(git rev-parse --show-toplevel)"
if [ "${1:-}" = "--staged" ]; then
  mapfile -t FILES < <(git diff --cached --name-only --diff-filter=ACMR)
  get() { git show ":$1"; }
else
  mapfile -t FILES < <(git ls-files)
  get() { cat "$1"; }
fi
bad=0
for f in "${FILES[@]}"; do
  case "$f" in third_party/*) continue;; esac
  case "$f" in
    *.so|*.a|*.o|*.obj|*.exe|*.dll|*.apk|*.aab|*.dex|*.zip|*.7z|*.rar|*.iso|*.bin|*.prs|*.pvm|*.sfd|*.adx|*.dat|*.wma|*.ipa|*.pvr|*.caf|*.win|*.unx|*.ios|*.droid|*.s4m|*.u|*.utx|*.uax|*.usx|*.ukx|*.ini)
      echo "BLOCKED (binary/game file type): $f"; bad=1; continue;;
    build*/*|*/build*/*|kout*|*/kout*|app/personal-libs/*|games/*/generated/*)
      echo "BLOCKED (build/personal output path): $f"; bad=1; continue;;
  esac
  size=$(get "$f" | wc -c)
  if [ "$size" -gt 1500000 ]; then echo "BLOCKED (over 1.5 MB): $f"; bad=1; continue; fi
  head=$(get "$f" | head -c 4 | od -An -tx1 | tr -d ' \n')
  case "$head" in 7f454c46*|4d5a*|cffaedfe*|cefaedfe*|cafebabe*|213c6172*)
    echo "BLOCKED (executable/library contents): $f"; bad=1; continue;; esac
  # Recompiled game code: many generated function bodies
  if [ "$size" -lt 1500000 ] && get "$f" | grep -qE 'void f_[0-9A-F]{8}\(KCpu'; then
    n=$(get "$f" | grep -cE 'void f_[0-9A-F]{8}\(KCpu' || true)
    if [ "$n" -gt 3 ]; then echo "BLOCKED (recompiled game code, $n functions): $f"; bad=1; fi
  fi
  # Recompiled 64-bit PC game code
  if get "$f" | grep -qE 'void f_[0-9A-Fa-f]+\(K64\* ?c\)'; then
    n=$(get "$f" | grep -cE 'void f_[0-9A-Fa-f]+\(K64\* ?c\)' || true)
    if [ "$n" -gt 3 ]; then echo "BLOCKED (recompiled 64-bit game code, $n functions): $f"; bad=1; fi
  fi
  # GameMaker scripts compiled to native code (a blob table, or many compiled script bodies)
  if [ "$(get "$f" | grep -cE '^\{0x[0-9A-F]+ull,gm_[0-9]+\},' || true)" -gt 3 ]; then
    echo "BLOCKED (compiled GameMaker scripts): $f"; bad=1
  elif get "$f" | grep -qE '^int [A-Za-z_0-9]+\(K64\* c,uint64_t vm,uint8_t\* code'; then
    n=$(get "$f" | grep -cE '^int [A-Za-z_0-9]+\(K64\* c,uint64_t vm,uint8_t\* code' || true)
    if [ "$n" -gt 3 ]; then echo "BLOCKED (compiled GameMaker scripts, $n functions): $f"; bad=1; fi
  fi
  # Recompiled iPhone game code
  if get "$f" | grep -qE 'void F_[0-9a-f]+\(CPU \*c\) \{'; then
    n=$(get "$f" | grep -cE 'void F_[0-9a-f]+\(CPU \*c\) \{' || true)
    if [ "$n" -gt 3 ]; then echo "BLOCKED (recompiled iPhone game code, $n functions): $f"; bad=1; fi
  fi
done
if [ $bad -ne 0 ]; then
  echo; echo "Game-derived or binary files must never be committed. Nothing was committed."; exit 1
fi
echo "Guard: OK (${#FILES[@]} files checked)"
