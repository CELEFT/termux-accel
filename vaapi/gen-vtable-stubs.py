#!/usr/bin/env python3
"""Generate tva_va_stubs.c from the installed <va/va_backend.h>.

SPDX-License-Identifier: MIT

WHY THIS EXISTS

libva refuses to initialise a driver whose vtable has ANY NULL entry.  It does
not skip the missing hooks: it prints one "No valid vtable entry for X" per
hole and fails vaInitialize() with error 20 (VA_STATUS_ERROR_UNIMPLEMENTED).
Measured with libva 1.23.0 against this driver: 12 holes were enough to make
`vainfo` fail outright even though every hook it actually called was fine.

So all ~57 hooks must point somewhere.  Hand-copying 57 signatures out of a
header is how you end up with a vtable that compiles and then corrupts the
stack the first time an unexpected hook is called.  Generating them from the
header the driver is compiled against cannot drift.

Regenerate after a libva upgrade:
    python3 gen-vtable-stubs.py > tva_va_stubs.c
"""
import re
import sys

HEADER = "/usr/include/va/va_backend.h"

def load_members():
    src = open(HEADER, encoding="utf-8", errors="replace").read()
    start = src.index("struct VADriverVTable {")
    depth, i = 0, start
    while True:
        if src[i] == '{':
            depth += 1
        elif src[i] == '}':
            depth -= 1
            if depth == 0:
                break
        i += 1
    body = re.sub(r'/\*.*?\*/', '', src[start:i + 1], flags=re.S)
    # Whitespace inside the return type matters: several members are written
    # as "VAStatus\n    (*name)(" and a class without \s silently skips them.
    pat = re.compile(r'([A-Za-z_][A-Za-z0-9_\s\*]*?)\(\*(\w+)\)\s*\((.*?)\)\s*;',
                     re.S)
    out = []
    for ret, name, args in pat.findall(body):
        ret = " ".join(ret.split())
        args = " ".join(args.split())
        out.append((ret, name, args))
    return out

def default_return(ret):
    if ret.endswith("*"):
        return "    return NULL;"
    if ret == "void":
        return ""
    return "    return VA_STATUS_ERROR_UNIMPLEMENTED;"

def main():
    members = load_members()
    if len(members) < 50:
        sys.exit(f"only parsed {len(members)} members - header format changed")
    w = sys.stdout.write
    w("/*\n * tva_va_stubs.c - GENERATED.  Do not edit by hand.\n *\n"
      " * SPDX-License-Identifier: MIT\n *\n"
      " * Regenerate with:  python3 gen-vtable-stubs.py > tva_va_stubs.c\n"
      " *\n"
      " * libva rejects a driver whose vtable has ANY NULL entry:\n"
      " *     libva error: No valid vtable entry for vaSetImagePalette\n"
      " *     libva error: <driver>.so init failed\n"
      " *     vaInitialize failed with error code 20\n"
      " * It does not skip the hole, so every hook needs a body even though\n"
      " * libva will never call most of them on a decode/encode-only driver.\n"
      " * The signatures come from <va/va_backend.h> so they cannot drift\n"
      " * from the libva this driver is built against.\n */\n")
    w('#include "tva_va.h"\n\n')
    w("/* Definitions may leave parameters unnamed; silence the rest. */\n")
    w("#pragma GCC diagnostic push\n")
    w('#pragma GCC diagnostic ignored "-Wunused-parameter"\n\n')
    for ret, name, args in members:
        w(f"static {ret} tva_unimpl_{name}({args})\n{{\n")
        w(default_return(ret) + "\n}\n\n")
    w("#pragma GCC diagnostic pop\n\n")
    w("/* Point every hook at a stub.  tva_va.c then overwrites the ones it\n"
      " * really implements, so adding an implementation can never leave a\n"
      " * NULL behind. */\n")
    w("void tva_va_fill_vtable(struct VADriverVTable *vt)\n{\n")
    for ret, name, args in members:
        w(f"    vt->{name} = tva_unimpl_{name};\n")
    w("}\n")

main()
