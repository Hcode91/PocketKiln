/* What a recompiled PS Vita game hands the Vita runtime besides its GameTables (vita.c, written by the
   recompiler: kiln/src/vita_elf.inc). */
#pragma once
#define VITA_ABI 1
typedef struct { const char *name; unsigned addr; } VitaVarSlot;            /* an imported variable's fixed address */
typedef struct { unsigned nid, value; int func; } VitaExportSlot;
typedef struct {
    unsigned abi;
    const char *module_name;
    const VitaVarSlot *vars; unsigned var_count;
    const VitaExportSlot *exports; unsigned export_count;
    unsigned tls_start, tls_filesz, tls_memsz;
} VitaModule;
