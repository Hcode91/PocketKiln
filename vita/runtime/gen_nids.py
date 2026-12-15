# Writes nids.c (library, NID -> function name for user-mode libraries) from vita-headers' db.
# usage: python3 gen_nids.py <path to a vita-headers checkout>
# vita-headers: https://github.com/vitasdk/vita-headers (MIT)
import glob, sys, yaml
rows = set()
for f in glob.glob(sys.argv[1] + '/db/**/*.yml', recursive=True):
    try:
        y = yaml.safe_load(open(f))
    except Exception:
        continue
    for mod, mv in (y.get('modules') or {}).items():
        for lib, lv in (mv.get('libraries') or {}).items():
            if lv.get('kernel'):
                continue
            for kind in ('functions', 'variables'):
                for name, nid in (lv.get(kind) or {}).items():
                    rows.add((lib, nid, name))
with open('nids.c', 'w') as o:
    o.write('/* Generated from vita-headers db (https://github.com/vitasdk/vita-headers, MIT): library, NID -> name.\n'
            '   Regenerate with vita/runtime/gen_nids.py. */\n#include "vita_nids.h"\nconst VitaNid vita_nids[] = {\n')
    for lib, nid, name in sorted(rows):
        o.write('  {"%s", 0x%08Xu, "%s"},\n' % (lib, nid, name))
    o.write('};\nconst unsigned vita_nid_count = sizeof vita_nids / sizeof *vita_nids;\n')
