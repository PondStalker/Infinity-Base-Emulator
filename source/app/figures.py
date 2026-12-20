"""Disney Infinity figures: 320 bytes (Mifare Mini, 20 blocks of 16). Block 0 = serial number (7 bytes). Every data block is locked with
AES-128; the key comes from SHA-1 of a fixed text + the serial. Block 1 = who it is: 0, number (3 bytes), year, month, day, 0, 0, series, D1 1F, CRC-32.
Blocks 4, 8, 12, 13 = saved progress (the game's own). Own code."""
import hashlib
import json
import os
import zlib

import aes

TEXT = bytes.fromhex("AF62D2EC0491968CC52A1A7165F865FE") + b"(c) Disney 2013"
SIZE = 320
def key(img):
    h = hashlib.sha1(TEXT + bytes(img[:7])).digest(); return b"".join(h[i:i + 4][::-1] for i in (0, 4, 8, 12))
def open_block(img, b): return aes.dec_block(aes.expand(key(img)), bytes(img[16 * b:16 * b + 16]))
def lock_block(img, b, plain): img[16 * b:16 * b + 16] = aes.enc_block(aes.expand(key(img)), bytes(plain))
def crc(d): return zlib.crc32(d, 0xFFFFFFFF) ^ 0xFFFFFFFF          # CRC-32 that starts from 0 and isn't flipped at the end
def info(img):
    """{number, series, date, kind} or None when the file isn't a right Infinity figure"""
    if len(img) != SIZE: return None
    p = open_block(img, 1); n = int.from_bytes(p[1:4], "big")
    return {"number": n, "series": p[9], "date": tuple(p[4:7]), "kind": n // 1000000, "good": crc(p[:12]) == int.from_bytes(p[12:], "big"), "plain": p}


# ---------------------------------------------------------------- the list for the app
HERE = os.path.dirname(os.path.abspath(__file__))
DATE = {1: (13, 8, 18), 2: (14, 9, 18), 3: (15, 8, 28)}


def make(number, series):
    """a fresh figure from its number; the serial always comes out the same for the same number"""
    img = bytearray(SIZE); img[:11] = b"\x04" + hashlib.sha256(b"infinity %d" % number).digest()[:6] + bytes.fromhex("894400C2")[:4]
    for b, t in ((3, "17878E"), (7, "778788"), (11, "778788"), (15, "778788"), (19, "778788")): img[16 * b + 6:16 * b + 9] = bytes.fromhex(t)
    p = b"\0" + number.to_bytes(3, "big") + bytes(DATE[series]) + bytes(2) + bytes([series, 0xD1, 0x1F]); lock_block(img, 1, p + crc(p).to_bytes(4, "big"))
    for b in (4, 8, 12, 13): lock_block(img, b, bytes(16))
    return bytes(img)


def catalog():
    """[{key, file, number, series, name, kind, group, game}], by kind and name"""
    with open(os.path.join(HERE, "figures.json"), encoding="utf-8") as f:
        out = json.load(f)
    for e in out:
        e["key"] = str(e["number"])
        e["file"] = "f%s.bin" % e["key"]
    return sorted(out, key=lambda e: (e["number"] // 1000000, e["name"].lower()))
