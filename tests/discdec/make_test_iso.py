#!/usr/bin/env python3
"""Builds a synthetic PS3-style encrypted disc image for testing rfom-discdec.

Uses a random throwaway key (NOT a real disc key). Layout: sector 0 region
table, ISO 9660 primary + Joliet descriptors, a multi-extent file, and data in
both encrypted and unencrypted regions.
Usage: make_test_iso.py <out.iso> <out.dkey> <out_dir_with_expected_files>
"""
import os, struct, sys
from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes

S = 2048
out_iso, out_key, out_dir = sys.argv[1:4]
key = os.urandom(16)

def both16(v): return struct.pack('<H', v) + struct.pack('>H', v)
def both32(v): return struct.pack('<I', v) + struct.pack('>I', v)

def dirrec(name_bytes, lba, size, flags):
    nl = len(name_bytes)
    ln = 33 + nl + (1 if nl % 2 == 0 else 0)
    r = bytes([ln, 0]) + both32(lba) + both32(size) + bytes(7) + bytes([flags, 0, 0]) + both16(1) + bytes([nl]) + name_bytes
    return r + bytes(ln - len(r))

files = {
    'PS3_GAME/PARAM.SFO': b'\0PSF' + struct.pack('<IIII', 0x101, 0x14 + 16, 0x14 + 16 + 12, 1)
        + struct.pack('<HHIII', 0, 0x204, 10, 16, 0) + b'TITLE_ID\0\0\0\0' + b'BCTEST001\0' + bytes(6),
    'PS3_GAME/USRDIR/EBOOT.BIN': b'SCE\0' + os.urandom(3 * S + 123),
    'PS3_GAME/USRDIR/game.self': b'SCE\0' + os.urandom(S - 4),
    'PS3_GAME/USRDIR/big.psarc': os.urandom(5 * S + 77),   # stored as 3 extents
    'PS3_GAME/USRDIR/tail.dat': os.urandom(S + 5),          # lives in the plain tail region
}

total = 200
img = bytearray(total * S)
plain1_end = 31          # sectors 0..31 unencrypted
enc_end = 160            # 32..160 encrypted, 161..199 unencrypted
struct.pack_into('>II', img, 0, 2, 0)
struct.pack_into('>II', img, 8, 0, plain1_end)
struct.pack_into('>II', img, 16, enc_end + 1, total - 1)

alloc = {'next': 40}
def place(data, lba=None):
    if lba is None:
        lba = alloc['next']; alloc['next'] += (len(data) + S - 1) // S
    img[lba * S: lba * S + len(data)] = data
    return lba

loc = {}
loc['PS3_GAME/PARAM.SFO'] = [(place(files['PS3_GAME/PARAM.SFO'], 26), len(files['PS3_GAME/PARAM.SFO']))]
for f in ['PS3_GAME/USRDIR/EBOOT.BIN', 'PS3_GAME/USRDIR/game.self']:
    loc[f] = [(place(files[f]), len(files[f]))]
big = files['PS3_GAME/USRDIR/big.psarc']
parts = [big[:2 * S], big[2 * S:4 * S], big[4 * S:]]
loc['PS3_GAME/USRDIR/big.psarc'] = [(place(p), len(p)) for p in parts]
loc['PS3_GAME/USRDIR/tail.dat'] = [(place(files['PS3_GAME/USRDIR/tail.dat'], 170), len(files['PS3_GAME/USRDIR/tail.dat']))]

def build_dirs(joliet):
    enc = (lambda s: s.encode('utf-16-be')) if joliet else (lambda s: s.upper().encode() + b';1')
    encd = (lambda s: s.encode('utf-16-be')) if joliet else (lambda s: s.upper().encode())
    base = 20 if not joliet else 23
    root_lba, game_lba, usr_lba = base, base + 1, base + 2
    def dot(self_lba, parent_lba):
        return dirrec(b'\0', self_lba, S, 2) + dirrec(b'\1', parent_lba, S, 2)
    root = dot(root_lba, root_lba) + dirrec(encd('PS3_GAME'), game_lba, S, 2)
    game = dot(game_lba, root_lba) + dirrec(encd('USRDIR'), usr_lba, S, 2)
    lba, sz = loc['PS3_GAME/PARAM.SFO'][0]; game += dirrec(enc('PARAM.SFO'), lba, sz, 0)
    usr = dot(usr_lba, game_lba)
    for name in ['EBOOT.BIN', 'game.self', 'big.psarc', 'tail.dat']:
        exts = loc['PS3_GAME/USRDIR/' + name]
        for k, (lba, sz) in enumerate(exts):
            usr += dirrec(enc(name), lba, sz, 0x80 if k + 1 < len(exts) else 0)
    for lba, data in [(root_lba, root), (game_lba, game), (usr_lba, usr)]:
        img[lba * S: lba * S + len(data)] = data
    return dirrec(b'\0', root_lba, S, 2)

def vd(t, root_rec, joliet):
    v = bytearray(S)
    v[0] = t; v[1:6] = b'CD001'; v[6] = 1
    v[80:88] = both32(total)
    if joliet: v[88:91] = b'%/E'
    v[128:132] = both16(S)
    v[156:156 + 34] = root_rec
    return v

img[16 * S:17 * S] = vd(1, build_dirs(False), False)
img[17 * S:18 * S] = vd(2, build_dirs(True), True)
t = bytearray(S); t[0] = 255; t[1:6] = b'CD001'; t[6] = 1
img[18 * S:19 * S] = t

for s in range(plain1_end + 1, enc_end + 1):
    iv = bytes(12) + struct.pack('>I', s)
    e = Cipher(algorithms.AES(key), modes.CBC(iv)).encryptor()
    img[s * S:(s + 1) * S] = e.update(bytes(img[s * S:(s + 1) * S])) + e.finalize()

open(out_iso, 'wb').write(img)
open(out_key, 'w').write(key.hex().upper() + '\n')
for f, d in files.items():
    p = os.path.join(out_dir, f); os.makedirs(os.path.dirname(p), exist_ok=True)
    open(p, 'wb').write(d)
print('ok', out_iso)
