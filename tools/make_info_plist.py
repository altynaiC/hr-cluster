#!/usr/bin/env python3
"""Rewrite main/airplay/info_plist_data.h from its own binary plist.

The AirPlay /info body is a pre-generated binary plist served verbatim
(airplay_server.c copies INFO_PLIST_DATA). Editing it by hand means editing
hex, so this decodes the blob that is already in the header, patches the
display geometry / frame rate, and writes the header back in the same format.

    python tools/make_info_plist.py                # 480x272 @ 15 fps
    python tools/make_info_plist.py --w 640 --h 360 --fps 10
    python tools/make_info_plist.py --show         # only print the current values

Keep main/carplay_video.c in sync: TOUCH_HID_W / TOUCH_HID_H must equal the
display size written here, because that is the coordinate space the iPhone
renders the CarPlay UI in.

The touchscreen HID report descriptor's logical maxima are rebuilt to match the
display as well. They have to: the iPhone validates the HID range against the
declared display, and a stale 480x480 range against a 480x272 display makes it
answer GET /info and then TEARDOWN the session (this is the mismatch the
carplay_esp32_p4x bringup notes hit on its wide panel too).
"""
import argparse
import plistlib
import re
import sys
from pathlib import Path

HEADER = Path(__file__).resolve().parent.parent / "main" / "airplay" / "info_plist_data.h"
ARRAY_RE = re.compile(r"INFO_PLIST_DATA\[\]\s*=\s*\{(.*?)\};", re.S)
BYTE_RE = re.compile(r"0x([0-9a-fA-F]{2})")
LEN_RE = re.compile(r"INFO_PLIST_LEN\s*=\s*(\d+);")


def read_blob(header_path):
    text = header_path.read_text(encoding="utf-8")
    body = ARRAY_RE.search(text)
    if not body:
        sys.exit("INFO_PLIST_DATA[] not found in %s" % header_path)
    return bytes(int(b, 16) for b in BYTE_RE.findall(body.group(1))), text


def emit_blob(blob, note):
    lines = [
        "/* %s */" % note,
        "#pragma once",
        "#include <stdint.h>",
        "#include <stddef.h>",
        "static const uint8_t INFO_PLIST_DATA[] = {",
    ]
    for i in range(0, len(blob), 16):
        row = ", ".join("0x%02x" % b for b in blob[i:i + 16])
        lines.append("    " + row + ",")
    lines.append("};")
    lines.append("static const size_t INFO_PLIST_LEN = %d;" % len(blob))
    return "\n".join(lines) + "\n"


def build_touch_descriptor(w, h):
    """Two-contact touchscreen report descriptor, reference (P4X-TINY) layout.

    Same byte layout the firmware sends - [id, tip, X, Y] little-endian, 6
    bytes per contact, two contacts - but with the usages the P4X reference
    project ships, which are known to work tap after tap on a real iPhone:

        0x22 Finger collection, 0x38 8-bit id, 0x33 1-bit touch switch,
        0x05 0x01 X/Y with 16-bit logical maxima.

    The old descriptor declared that 1-bit field as 0x51 Contact Identifier.
    A contact identifier of 0 means "a contact with id 0", not "no contact",
    so after the first release the iPhone kept a phantom contact at the last
    position and treated every later touch as its second finger, which a
    single-touch CarPlay UI ignores: the first tap worked and the rest did not.
    """
    app = bytes([0x05, 0x0D, 0x09, 0x04, 0xA1, 0x01])
    finger = bytes([
        0x05, 0x0D, 0x09, 0x22, 0xA1, 0x02,
        0x09, 0x38, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02,
        0x15, 0x00, 0x25, 0x01, 0x09, 0x33, 0x75, 0x01, 0x95, 0x01, 0x81, 0x02,
        0x95, 0x07, 0x81, 0x03,
    ])
    if not (0 < w <= 0xFFFF and 0 < h <= 0xFFFF):
        sys.exit("display %dx%d does not fit the HID logical maximum" % (w, h))
    out = bytearray(app)
    for _ in range(2):
        out += finger
        out += bytes([0x05, 0x01, 0x26, w & 0xFF, (w >> 8) & 0xFF])
        out += bytes([0x09, 0x30, 0x75, 0x10, 0x95, 0x01, 0x81, 0x02])
        out += bytes([0x26, h & 0xFF, (h >> 8) & 0xFF, 0x09, 0x31, 0x81, 0x02, 0xC0])
    out += bytes([0xC0])
    return bytes(out)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--w", type=int, default=480, help="display widthPixels")
    ap.add_argument("--h", type=int, default=480, help="display heightPixels (iOS refuses 480x272)")
    ap.add_argument("--fps", type=int, default=15, help="display maxFPS")
    ap.add_argument("--phys-w", type=int, default=None, help="widthPhysical (mm)")
    ap.add_argument("--phys-h", type=int, default=None, help="heightPhysical (mm)")
    ap.add_argument("--show", action="store_true", help="print and exit, do not write")
    args = ap.parse_args()

    blob, _ = read_blob(HEADER)
    info = plistlib.loads(blob)
    disp = info["displays"][0]

    if args.show:
        print("bytes: %d" % len(blob))
        print("display: %dx%d @ %d fps (type %s, features 0x%x)" % (
            disp.get("widthPixels"), disp.get("heightPixels"), disp.get("maxFPS"),
            disp.get("type"), disp.get("features", 0)))
        print("physical: %sx%s mm" % (disp.get("widthPhysical"), disp.get("heightPhysical")))
        for a in disp.get("viewAreas", []):
            print("viewArea %s: %sx%s at (%s,%s)" % (a.get("viewAreaIndex"), a.get("widthPixels"),
                                                     a.get("heightPixels"), a.get("originXPixels"),
                                                     a.get("originYPixels")))
        for d in info.get("hidDevices", []):
            desc = d.get("hidDescriptor") or b""
            maxima = []
            for i in range(len(desc) - 4):
                if desc[i] == 0x26 and desc[i + 3] == 0x09 and desc[i + 4] in (0x30, 0x31):
                    maxima.append((chr(desc[i + 4]), desc[i + 1] | (desc[i + 2] << 8)))
            print("hid %s (%s): %d B, logical maxima %s" % (d.get("uuid"), d.get("name"), len(desc), maxima))
        return

    w, h, fps = args.w, args.h, args.fps
    disp["widthPixels"] = w
    disp["heightPixels"] = h
    disp["widthPixelsMax"] = w
    disp["heightPixelsMax"] = h
    disp["maxFPS"] = fps
    if args.phys_w is not None:
        disp["widthPhysical"] = args.phys_w
    if args.phys_h is not None:
        disp["heightPhysical"] = args.phys_h
    for area in disp.get("viewAreas", []):
        # The stream is the whole display: one view area, origin at 0,0.
        area["widthPixels"] = w
        area["heightPixels"] = h
        # The safe area has to follow the view area: a stale (larger) safe area
        # makes the iPhone answer GET /info and then TEARDOWN the session, which
        # is what 480x272 looked like before this was patched.
        for key in ("safeArea",):
            if isinstance(area.get(key), dict):
                area[key]["widthPixels"] = w
                area[key]["heightPixels"] = h

    for d in info.get("hidDevices", []):
        if d.get("hidDescriptor"):
            d["hidDescriptor"] = build_touch_descriptor(w, h)
            print("touch HID descriptor rebuilt for %s: %d B, 2 contacts, %dx%d" % (
                d.get("uuid"), len(d["hidDescriptor"]), w, h))

    out = plistlib.dumps(info, fmt=plistlib.FMT_BINARY, sort_keys=False)
    note = "Generated by tools/make_info_plist.py: %dx%d @ %d fps, do not edit by hand." % (w, h, fps)
    HEADER.write_text(emit_blob(out, note), encoding="utf-8")
    print("wrote %s: %dx%d @ %d fps, %d bytes" % (HEADER.name, w, h, fps, len(out)))
    print("remember: main/carplay_video.c TOUCH_HID_W/H must be %d/%d" % (w, h))


if __name__ == "__main__":
    main()
