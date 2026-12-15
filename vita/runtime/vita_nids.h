/* PS Vita library function names by NID (nids.c, generated from vita-headers). */
#pragma once
typedef struct { const char *lib; unsigned nid; const char *name; } VitaNid;
extern const VitaNid vita_nids[];      /* sorted by library, then NID */
extern const unsigned vita_nid_count;
