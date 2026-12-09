#!/usr/bin/env python3
"""Writes the test chips in pi/tests/chips: hex dumps that tiger-touch shows on its
spool card when TT_NFC_FAKE names one (see pi/nfc/nfc_usb.h). UID on the first
line, then the user memory from page 4, one page per line.

The ids are those of the TigerTag reference tables (pi/nfc/tigertag_ids.c)."""
import json
import os
import struct
import sys

OUT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "tests", "chips")

TIGERTAG = 0x5BF59264
TIGERTAG_PLUS = 0xBC0FCB97
FILAMENT, RESIN = 0x8E, 0xAD
G, KG, ML = 21, 35, 48
D175 = 56


def tigertag(tag_id=TIGERTAG, product=0xFFFFFFFF, material=38219, aspect1=104, aspect2=0, kind=FILAMENT,
             diameter=D175, brand=19961, rgba=0xFF0000FF, measure=1000, unit=G, nozzle=(195, 230), dry=(50, 5),
             bed=(50, 60), made=0x2F7A0A5C, color2=0, tags=(0, 0), color3=0, td=0, message=b"", left=1000,
             signature=None):
    u = bytearray(144)
    struct.pack_into(">II", u, 0, tag_id, product)
    struct.pack_into(">HBBBBH", u, 8, material, aspect1, aspect2, kind, diameter, brand)
    struct.pack_into(">I", u, 16, rgba)
    u[20:23] = measure.to_bytes(3, "big")
    u[23] = unit
    struct.pack_into(">HHBBBB", u, 24, nozzle[0], nozzle[1], dry[0], dry[1], bed[0], bed[1])
    struct.pack_into(">I", u, 32, made)
    u[36:39] = color2.to_bytes(3, "big")
    u[39] = (tags[0] << 4) | tags[1]
    u[40:43] = color3.to_bytes(3, "big")
    struct.pack_into(">H", u, 44, td)
    u[48:48 + len(message)] = message
    u[76:79] = left.to_bytes(3, "big")
    if signature:
        u[80:144] = signature
    return bytes(u)


def openspool(doc):
    payload = json.dumps(doc, separators=(",", ":")).encode()
    mime = b"application/json"
    rec = bytes([0xD2, len(mime), len(payload)]) + mime + payload
    return bytes([0x03, len(rec)]) + rec + b"\xFE"


def write(name, uid, user, note):
    user = user + bytes((-len(user)) % 4)
    with open(os.path.join(OUT, name + ".hex"), "w") as f:
        f.write("# %s\n" % note)
        f.write(uid + "\n")
        for i in range(0, len(user), 4):
            f.write(" ".join("%02X" % b for b in user[i:i + 4]) + "\n")


def main():
    os.makedirs(OUT, exist_ok=True)
    write("tigertag-rosa3d", "04 A1 B2 C3 D4 E5 F6",
          tigertag(left=650, tags=(1, 2), td=230, message=b"Starter Red"),
          "TigerTag: Rosa3D red PLA, 650 of 1000 g left (the guide's example, section 4)")
    write("tigertag-plus-badsig", "04 11 22 33 44 55 66",
          tigertag(tag_id=TIGERTAG_PLUS, product=10, aspect1=247, brand=50604, rgba=0x89D9D9FF, measure=1,
                   unit=KG, nozzle=(190, 240), dry=(55, 6), bed=(35, 65), td=250, message="Arctic Teal".encode(),
                   left=0, signature=bytes(range(64))),
          "TigerTag+ with a signature that does not match: shown as not certified")
    write("tigertag-tricolor", "04 22 33 44 55 66 77",
          tigertag(material=10602, aspect1=92, aspect2=24, brand=35123, rgba=0xE8B923FF, color2=0x7A3FB0,
                   color3=0x1E9C8C, nozzle=(210, 230), message=b"Sunset trio"),
          "TigerTag: Bambu Lab silk PLA in three colours")
    write("tigertag-resin", "04 33 44 55 66 77 88",
          tigertag(material=8394, aspect1=0, kind=RESIN, diameter=0, brand=65535, rgba=0x2E7D32FF, measure=500,
                   unit=ML, nozzle=(25, 35), dry=(0, 0), bed=(0, 0), left=500),
          "TigerTag: a resin bottle, 500 ml")
    write("openspool", "04 44 55 66 77 88 99",
          openspool({
              "protocol": "openspool", "version": "1.0", "type": "PETG", "subtype": "HF",
              "color_hex": "1E90FF", "brand": "Generic", "min_temp": "230", "max_temp": "250",
              "bed_min_temp": "70", "bed_max_temp": "80", "diameter": "1.75", "weight": "1000"}),
          "OpenSpool: PETG HF, blue")
    write("blank", "04 55 66 77 88 99 AA", bytes(144), "an empty chip")
    write("unknown", "04 66 77 88 99 AA BB", b"\x03\x0A\xD1\x01\x06\x55\x04ab.cd\xFE" + bytes(128),
          "an NDEF chip holding a web address: not a spool")
    return 0


if __name__ == "__main__":
    sys.exit(main())
