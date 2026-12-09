#!/bin/bash
# regenerate SWAT 4's C, compile only the files that changed, relink the desktop runner (/tmp/buildsw4/kiln-run)
set -e
GEN=/tmp/sw4c; OBJ=/tmp/sw4obj; NEW=/tmp/sw4new
rm -rf $NEW && mkdir -p $NEW $GEN $OBJ
/tmp/ib32/kiln-recomp /tmp/swat/game/Content/System/Swat4.exe $NEW /home/claude/PocketKiln/games/swat4-gog.json 2>&1 | grep -E "modules:"
cp /home/claude/PocketKiln/kiln/runtime/kiln_rt.h $NEW/
changed=()
# a header change (k_decls / the runtime header) means its module's files all change too: compare every .c with its header
for f in $NEW/*.c; do
  b=$(basename $f)
  if ! cmp -s $f $GEN/$b; then changed+=($b); fi
done
for h in $NEW/*.h; do
  b=$(basename $h)
  if ! cmp -s $h $GEN/$b; then
    pre=${b%k_decls.h}
    [ "$b" = "kiln_rt.h" ] && pre=ALL
    for f in $NEW/*.c; do fb=$(basename $f); if [ "$pre" = ALL ] || [[ $fb == ${pre}k_* ]]; then changed+=($fb); fi; done
  fi
done
# files no longer generated
for f in $GEN/*.c; do b=$(basename $f); [ -f $NEW/$b ] || rm -f $GEN/$b $OBJ/$b.o; done
cp $NEW/* $GEN/
mapfile -t changed < <(printf "%s\n" "${changed[@]}" | sort -u)
echo "recompiling ${#changed[@]} files"
cd $GEN && printf "%s\n" "${changed[@]}" | grep . | xargs -r -P 3 -I{} sh -c 'clang -O1 -g0 -w -DKILN_TRACE_FUNCS -c {} -o '$OBJ'/{}.o || echo FAIL {}'
rm -f /tmp/libswat4.a && ar rcs /tmp/libswat4.a $OBJ/*.o
cd /tmp/buildsw4 && cmake --build . --target kiln-run -j3 2>&1 | grep -E " error|undefined" || true
