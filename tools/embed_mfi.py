#!/usr/bin/env python3
"""Regenerate main/mfi_bundle.c from secrets/mfi/{identity.pk8,certificate.p7b,certificate.der}."""
import os

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ITEMS = [
    ("identity.pk8", "mfi_identity_pk8"),
    ("certificate.p7b", "mfi_certificate_p7b"),
    ("certificate.der", "mfi_certificate_der"),
]

lines = [
    "/* Auto-generated from secrets/mfi/ by tools/embed_mfi.py (public experimental identity, personal use only). */",
    "#include <stdint.h>",
    "",
]
for fn, sym in ITEMS:
    data = open(os.path.join(ROOT, "secrets", "mfi", fn), "rb").read()
    lines.append(f"const uint8_t {sym}[] = {{")
    for i in range(0, len(data), 12):
        lines.append("    " + ", ".join(f"0x{b:02x}" for b in data[i:i+12]) + ",")
    lines.append("};")
    lines.append(f"const unsigned int {sym}_len = {len(data)};")
    lines.append("")

with open(os.path.join(ROOT, "main", "mfi_bundle.c"), "w") as f:
    f.write("\n".join(lines))
print("generated main/mfi_bundle.c")
