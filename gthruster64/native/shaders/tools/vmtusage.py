"""Counts the shader names used by the .vmt files of Garry's Mod's VPKs and loose materials.

Read-only. Usage: python -I vmtusage.py <GarrysMod folder>
Prints "count shader" lines, most used first, then the totals.
"""
import collections
import os
import re
import struct
import sys

SHADER_RE = re.compile(rb'^\s*"?([^"\s{}]+)"?\s*(?:\{|$)', re.M)
VPK_SIGNATURE = 0x55AA1234


def read_cstr(buf, pos):
    end = buf.index(b'\0', pos)
    return buf[pos:end].decode('latin-1'), end + 1


def vpk_entries(dir_path):
    """Yields (path, preload bytes, archive index, offset, length) of every file in a _dir.vpk."""
    with open(dir_path, 'rb') as f:
        head = f.read(28)
        sig, ver, tree_size = struct.unpack_from('<III', head)
        if sig != VPK_SIGNATURE or ver not in (1, 2):
            return
        header_size = 28 if ver == 2 else 12
        f.seek(header_size)
        tree = f.read(tree_size)
        data_start = header_size + tree_size
    pos = 0
    while True:
        ext, pos = read_cstr(tree, pos)
        if not ext:
            break
        while True:
            folder, pos = read_cstr(tree, pos)
            if not folder:
                break
            while True:
                name, pos = read_cstr(tree, pos)
                if not name:
                    break
                _crc, preload, archive, offset, length, _term = struct.unpack_from('<IHHIIH', tree, pos)
                pos += 18
                preload_bytes = tree[pos:pos + preload]
                pos += preload
                yield (f'{folder}/{name}.{ext}', preload_bytes, archive, offset, length, data_start)


def vmt_texts(game_dir):
    for root, _dirs, files in os.walk(game_dir):
        for name in files:
            if not name.endswith('_dir.vpk'):
                continue
            dir_path = os.path.join(root, name)
            base = dir_path[:-len('_dir.vpk')]
            for path, preload, archive, offset, length, data_start in vpk_entries(dir_path):
                if not path.endswith('.vmt'):
                    continue
                body = b''
                if length:
                    if archive == 0x7FFF:
                        with open(dir_path, 'rb') as f:
                            f.seek(data_start + offset)
                            body = f.read(length)
                    else:
                        with open(f'{base}_{archive:03d}.vpk', 'rb') as f:
                            f.seek(offset)
                            body = f.read(length)
                yield dir_path, path, preload + body
    loose = os.path.join(game_dir, 'garrysmod', 'materials')
    for root, _dirs, files in os.walk(loose):
        for name in files:
            if name.endswith('.vmt'):
                with open(os.path.join(root, name), 'rb') as f:
                    yield 'loose', os.path.join(root, name), f.read()


def shader_name(text):
    stripped = re.sub(rb'//[^\r\n]*', b'', text)
    m = SHADER_RE.search(stripped)
    return m.group(1).decode('latin-1').lower() if m else None


def main():
    game_dir = sys.argv[1]
    counts = collections.Counter()
    sources = collections.Counter()
    for source, _path, text in vmt_texts(game_dir):
        name = shader_name(text)
        counts[name or '<unparsed>'] += 1
        sources[os.path.basename(source)] += 1
    for name, n in counts.most_common():
        print(n, name)
    print('total', sum(counts.values()))
    for source, n in sources.most_common():
        print('source', n, source)


main()
