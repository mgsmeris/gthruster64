"""Compiles every shader combo with DXC and writes the pack that g64shaders.dll embeds.

Usage: buildshaders.py <dxc.exe> <combos.txt> <shader dir> <out pack> [jobs]
combos.txt is the output of listcombos.exe. Identical bytecode is stored once.
"""
import hashlib
import os
import struct
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

MAGIC = b"G64PACK1"
ENTRY = {"v": ("VSMain", "vs_6_0"), "p": ("PSMain", "ps_6_0")}
STAGE_ID = {"v": 0, "p": 1}


def parse(line):
    fields = line.split()
    program, hlsl, stage, key = int(fields[0]), fields[1], fields[2], int(fields[3])
    return program, hlsl, stage, key, fields[4:]


def compile_one(dxc, shader_dir, job):
    program, hlsl, stage, key, defines = job
    entry, target = ENTRY[stage]
    with tempfile.TemporaryDirectory() as tmp:
        out = os.path.join(tmp, "out.dxil")
        cmd = [dxc, "-nologo", "-O3", "-T", target, "-E", entry, "-I", os.path.join(shader_dir, "hlsl"),
               "-I", shader_dir, "-Fo", out]
        cmd += ["-D" + d for d in defines]
        cmd.append(os.path.join(shader_dir, hlsl))
        result = subprocess.run(cmd, capture_output=True, text=True)
        if result.returncode != 0:
            raise RuntimeError("%s %s %s\n%s%s" % (hlsl, stage, defines, result.stdout, result.stderr))
        with open(out, "rb") as f:
            return f.read()


def root_signature(dxc, shader_dir):
    with tempfile.TemporaryDirectory() as tmp:
        out = os.path.join(tmp, "rs.bin")
        source = os.path.join(shader_dir, "hlsl", "g64_sprite.hlsl")
        cmd = [dxc, "-nologo", "-T", "rootsig_1_1", "-E", "G64_ROOT_SIGNATURE", "-I", os.path.join(shader_dir, "hlsl"),
               "-I", shader_dir, "-Fo", out, source]
        result = subprocess.run(cmd, capture_output=True, text=True)
        if result.returncode != 0:
            raise RuntimeError("root signature\n%s%s" % (result.stdout, result.stderr))
        with open(out, "rb") as f:
            return f.read()


def main():
    dxc, combos, shader_dir, out_path = sys.argv[1:5]
    jobs = int(sys.argv[5]) if len(sys.argv) > 5 else os.cpu_count()
    with open(combos) as f:
        work = [parse(line) for line in f if line.strip()]

    with ThreadPoolExecutor(max_workers=jobs) as pool:
        blobs = list(pool.map(lambda j: compile_one(dxc, shader_dir, j), work))
    rootsig = root_signature(dxc, shader_dir)

    records = sorted((w[0], STAGE_ID[w[2]], w[3], i) for i, w in enumerate(work))
    header_size = 8 + 16
    table_size = len(records) * 24
    data = bytearray()
    offsets = {}
    base = header_size + table_size

    def place(blob):
        digest = hashlib.sha1(blob).digest()
        if digest not in offsets:
            offsets[digest] = base + len(data)
            data.extend(blob)
            data.extend(b"\0" * (-len(data) % 4))
        return offsets[digest]

    table = bytearray()
    for program, stage, key, index in records:
        blob = blobs[index]
        table += struct.pack("<IIQII", program, stage, key, place(blob), len(blob))
    rootsig_offset = place(rootsig)
    pack = MAGIC + struct.pack("<IIII", len(records), rootsig_offset, len(rootsig), 0) + table + data
    with open(out_path, "wb") as f:
        f.write(pack)
    print("%d shaders, %d unique, %d bytes" % (len(records), len(offsets) - 1, len(pack)))


if __name__ == "__main__":
    main()
