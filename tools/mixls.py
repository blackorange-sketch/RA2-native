# Usage: python3 tools/mixls.py file.mix NAME [NAME...]  -- finds files (by name) in a MIX and the MIX archives nested in it.
# Needs pycryptodome. The RSA public key is the one in the game executable.
# List / extract Westwood TS/RA2 MIX files (nested), with the RSA + Blowfish header decryption.
import sys, struct, zlib, base64
from Crypto.Cipher import Blowfish
KEY = "AihRvNoIbTn85FZRYNZRcT+i6KpU+maCsEqr3Q5q+LDB5tH7Tz2qQ38V"
def pubkey():
    b = base64.b64decode(KEY)
    assert b[0] == 2
    n = int.from_bytes(b[2:2 + b[1]], 'big')
    return n
N = pubkey()
def rsakey(src):
    a = (N.bit_length() - 1) // 8
    out = b''
    for i in range(0, 80, a + 1):
        x = int.from_bytes(src[i:i + a + 1], 'little')
        out += pow(x, 65537, N).to_bytes(a + 1, 'little')[:a]
    return out[:56]
def tsid(n):
    n = n.upper(); l = len(n); a = l >> 2 << 2
    if l & 3: n += chr(l - a); n += n[a] * (3 - (l & 3))
    return zlib.crc32(n.encode())
def index(d):
    flags = struct.unpack_from('<I', d, 0)[0]
    if struct.unpack_from('<H', d, 0)[0] != 0:   # old format
        cnt, size = struct.unpack_from('<HI', d, 0); hdr = d[6:6 + 12 * cnt]; body = 6 + 12 * cnt
    elif flags & 0x20000:
        k = rsakey(d[4:84]); c = Blowfish.new(k, Blowfish.MODE_ECB)
        cnt, size = struct.unpack_from('<HI', c.decrypt(d[84:92]))
        n = (6 + 12 * cnt + 7) // 8 * 8
        dec = c.decrypt(d[84:84 + n]); hdr = dec[6:6 + 12 * cnt]; body = 84 + n
    else:
        cnt, size = struct.unpack_from('<HI', d, 4); hdr = d[10:10 + 12 * cnt]; body = 10 + 12 * cnt
    return {struct.unpack_from('<I', hdr, 12 * i)[0]: (body + struct.unpack_from('<I', hdr, 12 * i + 4)[0], struct.unpack_from('<I', hdr, 12 * i + 8)[0]) for i in range(cnt)}
if __name__ == '__main__':
    d = open(sys.argv[1], 'rb').read()
    for path in sys.argv[2:-1] if len(sys.argv) > 3 else []:
        pass
    want = [tsid(n) for n in sys.argv[2:]]
    def walk(d, depth, name):
        idx = index(d)
        for w, nm in zip(want, sys.argv[2:]):
            if w in idx: print('  ' * depth + f'{nm} found in {name}: offset {idx[w][0]} size {idx[w][1]}')
        for k, (o, s) in idx.items():
            if s > 16 and d[o:o + 2] == b'\0\0':
                try: walk(d[o:o + s], depth + 1, name + '/' + hex(k))
                except Exception: pass
    walk(d, 0, sys.argv[1])
