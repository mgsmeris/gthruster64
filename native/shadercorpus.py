"""Extracts every Direct3D 9 shader GMod ships, for the shader translator's tests.

Reads the game's VPK archives (and loose files) for shaders/*/*.vcs, unpacks each VCS
(versions 5 and 6: static combo records, then blocks that are raw, bzip2 or LZMA, each a
run of {combo id, size, bytecode}; version 4, the shader model 1 files in shaders/psh and
shaders/vsh: an {offset, size} entry per combo) and writes every distinct bytecode once:

    <out>/<sha1>.bin           the shader token stream as CreateVertexShader/PixelShader get it
    <out>/index.txt            sha1  kind  version  file  combos-using-it

    py shadercorpus.py "<GarrysMod folder>" <out folder>
"""
import bz2
import hashlib
import lzma
import os
import struct
import sys


def vpk_files(dir_path):
    """(path, reader) for each .vcs in one *_dir.vpk."""
    with open(dir_path, 'rb') as f:
        data = f.read()
    sig, ver, tree = struct.unpack_from('<III', data, 0)
    if sig != 0x55AA1234:
        return
    hdr = 12 if ver == 1 else 28
    pos = hdr
    end = hdr + tree

    def cstr():
        nonlocal pos
        e = data.index(b'\0', pos)
        s = data[pos:e].decode('latin-1')
        pos = e + 1
        return s
    base = dir_path[:-len('_dir.vpk')]
    while pos < end:
        ext = cstr()
        if not ext:
            break
        while True:
            path = cstr()
            if not path:
                break
            while True:
                name = cstr()
                if not name:
                    break
                crc, preload, arch, off, length, term = struct.unpack_from('<IHHIIH', data, pos)
                pos += 18
                pre = data[pos:pos + preload]
                pos += preload
                if ext != 'vcs':
                    continue
                full = '%s/%s.%s' % (path, name, ext)

                def reader(arch=arch, off=off, length=length, pre=pre):
                    if not length:
                        return pre
                    if arch == 0x7FFF:
                        return pre + data[end + off:end + off + length]
                    with open('%s_%03d.vpk' % (base, arch), 'rb') as a:
                        a.seek(off)
                        return pre + a.read(length)
                yield full, reader


def lzma_valve(buf):
    """Valve's LZMA block: 'LZMA', actual size, packed size, 5 property bytes, data."""
    if buf[:4] != b'LZMA':
        raise ValueError('no LZMA header')
    actual, packed = struct.unpack_from('<II', buf, 4)
    props = buf[12:17]
    alone = props + struct.pack('<Q', actual) + buf[17:17 + packed]
    return lzma.decompress(alone, format=lzma.FORMAT_ALONE)[:actual]


def vcs_shaders(blob):
    """Yields (combo id, bytecode) of every combo in a VCS file."""
    ver, total, dyn, flags, centroid, nstatic, crc = struct.unpack_from('<iiiIIII', blob, 0)
    if ver == 4:
        # shaders/psh and shaders/vsh (shader model 1): a {offset, size} entry per combo, offset -1
        # for a skipped one; the field at 24 is the size of a diff reference, which none ship
        if nstatic:
            raise ValueError('VCS version 4 with a diff reference')
        for cid in range(total):
            off, size = struct.unpack_from('<ii', blob, 28 + 8 * cid)
            if off >= 0 and size > 0:
                yield cid // dyn, cid, blob[off:off + size]
        return
    if ver not in (5, 6):
        raise ValueError('VCS version %d' % ver)
    recs = [struct.unpack_from('<II', blob, 28 + 8 * i) for i in range(nstatic)]
    for i in range(nstatic - 1):            # the last record is a sentinel
        sid, off = recs[i]
        p = off
        while True:
            size, = struct.unpack_from('<I', blob, p)
            p += 4
            if size == 0xFFFFFFFF:
                break
            kind = size & 0xC0000000
            n = size & 0x3FFFFFFF
            if kind == 0x80000000:
                block = blob[p:p + n]
            elif kind == 0x40000000:
                block = lzma_valve(blob[p:p + n])
            elif kind == 0:
                block = bz2.decompress(blob[p:p + size])
                n = size
            else:
                raise ValueError('block type %x' % kind)
            p += n
            q = 0
            while q < len(block):
                cid, sz = struct.unpack_from('<II', block, q)
                q += 8
                yield sid, cid, block[q:q + sz]
                q += sz


def main():
    game, out = sys.argv[1], sys.argv[2]
    os.makedirs(out, exist_ok=True)
    sources = []
    for root, _, files in os.walk(game):
        for f in files:
            p = os.path.join(root, f)
            if f.endswith('_dir.vpk'):
                sources += list(vpk_files(p))
            elif f.endswith('.vcs'):
                sources.append((os.path.relpath(p, game).replace('\\', '/'), lambda p=p: open(p, 'rb').read()))
    seen = {}
    files = errors = combos = 0
    for name, read in sources:
        try:
            blob = read()
            files += 1
            for sid, cid, code in vcs_shaders(blob):
                combos += 1
                if len(code) < 4:
                    continue
                h = hashlib.sha1(code).hexdigest()
                if h not in seen:
                    tok, = struct.unpack_from('<I', code, 0)
                    kind = 'vs' if tok >> 16 == 0xFFFE else 'ps' if tok >> 16 == 0xFFFF else '??'
                    seen[h] = [kind, '%d_%d' % ((tok >> 8) & 0xFF, tok & 0xFF), name, 0]
                    with open(os.path.join(out, h + '.bin'), 'wb') as f:
                        f.write(code)
                seen[h][3] += 1
        except Exception as e:
            errors += 1
            print('skipped %s: %s' % (name, e))
    with open(os.path.join(out, 'index.txt'), 'w') as f:
        for h, (kind, ver, name, n) in sorted(seen.items(), key=lambda x: x[1][2]):
            f.write('%s %s %s %s %d\n' % (h, kind, ver, name, n))
    by = {}
    for kind, ver, _, _ in seen.values():
        by[kind + ver] = by.get(kind + ver, 0) + 1
    print('%d VCS files, %d combos, %d distinct shaders, %d files skipped' % (files, combos, len(seen), errors))
    print(' '.join('%s:%d' % kv for kv in sorted(by.items())))


if __name__ == '__main__':
    main()
