#!/usr/bin/env python3
"""Turn a Godot game download into the .pck the Switch runs.

Accepts what the picker's itch.io downloader accepts (see itch_browse.h):
  - a .pck (copied as is),
  - an Android export (.apk): its assets/ tree repacked (godot-switch/scripts/apk_to_pck.py),
  - a .zip holding a .pck (the largest), or an executable with the pack embedded,
  - an executable with the pack embedded ([exe][pck][u64 pck size]["GDPC"]).

Usage: game_to_pck.py <game> <out.pck>
Prints the pack format version (1 = Godot 3, 2+ = Godot 4) on stdout.
Exit status: 0 written, 2 not a Godot game this can read.
"""
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import zipfile

GDPC = b"GDPC"
CHUNK = 1 << 20
EXE_SUFFIXES = (".exe", ".x86_64", ".x86_32", ".arm64", ".arm32")


def die(msg):
    print(f"game_to_pck: {msg}", file=sys.stderr)
    sys.exit(2)


def magic(path):
    with open(path, "rb") as f:
        return f.read(4)


def pack_version(path):
    with open(path, "rb") as f:
        head = f.read(8)
    if head[:4] != GDPC:
        return 0
    return struct.unpack("<I", head[4:8])[0]


def copy_range(src, off, length, dst):
    src.seek(off)
    while length > 0:
        b = src.read(min(CHUNK, length))
        if not b:
            raise IOError("short read")
        dst.write(b)
        length -= len(b)


def rebase(path, start, size):
    """A pack cut out of an executable may still count offsets from the start of
    the executable (Godot 3 packs; Godot 4 without the relative-file-base flag)."""
    if not start:
        return
    with open(path, "r+b") as f:
        if f.read(4) != GDPC:
            return
        version = struct.unpack("<I", f.read(4))[0]
        f.read(12)  # engine major/minor/patch
        if version == 1:
            f.read(64)
            count = struct.unpack("<I", f.read(4))[0]
            entries = []
            for _ in range(count):
                sl = struct.unpack("<I", f.read(4))[0]
                f.seek(sl, 1)
                at = f.tell()
                ofs, sz = struct.unpack("<QQ", f.read(16))
                f.read(16)
                entries.append((at, ofs, sz))
            if any(ofs >= start and ofs + sz > size for _, ofs, sz in entries):
                for at, ofs, _ in entries:
                    f.seek(at)
                    f.write(struct.pack("<Q", ofs - start))
        else:
            at = f.tell()
            flags, file_base = struct.unpack("<IQ", f.read(12))
            if not (flags & 2) and start <= file_base < start + size:
                f.seek(at + 4)
                f.write(struct.pack("<Q", file_base - start))
                if version >= 3:
                    dat = f.tell()
                    dir_off = struct.unpack("<Q", f.read(8))[0]
                    if dir_off >= start:
                        f.seek(dat)
                        f.write(struct.pack("<Q", dir_off - start))


def pck_from_exe(exe, out):
    with open(exe, "rb") as f:
        f.seek(0, 2)
        fsz = f.tell()
        if fsz <= 12:
            return False
        f.seek(fsz - 12)
        psz, m = struct.unpack("<Q4s", f.read(12))
        if m != GDPC or not 16 < psz <= fsz - 12:
            return False
        start = fsz - 12 - psz
        f.seek(start)
        if f.read(4) != GDPC:
            return False
        with open(out, "wb") as o:
            copy_range(f, start, psz, o)
    rebase(out, start, psz)
    return True


def from_zip(path, out):
    with zipfile.ZipFile(path) as z:
        infos = [i for i in z.infolist() if not i.is_dir() and "__MACOSX" not in i.filename]
        pcks = [i for i in infos if i.filename.lower().endswith(".pck")]
        if pcks:
            best = max(pcks, key=lambda i: i.file_size)
            with z.open(best) as src, open(out, "wb") as dst:
                shutil.copyfileobj(src, dst, CHUNK)
            print(f"game_to_pck: using {best.filename} from the zip", file=sys.stderr)
            return True
        if any(i.filename.startswith("assets/") for i in infos) and any(i.filename == "AndroidManifest.xml" for i in infos):
            return False  # An .apk renamed .zip: handled by the caller.
        exes = sorted((i for i in infos if i.filename.lower().endswith(EXE_SUFFIXES) or ".app/Contents/MacOS/" in i.filename),
                      key=lambda i: i.file_size, reverse=True)
        for e in exes[:4]:
            with tempfile.NamedTemporaryFile(delete=False, dir=os.path.dirname(out) or ".", suffix=".exe.tmp") as t:
                tmp = t.name
            try:
                with z.open(e) as src, open(tmp, "wb") as dst:
                    shutil.copyfileobj(src, dst, CHUNK)
                if pck_from_exe(tmp, out):
                    print(f"game_to_pck: extracted the pack embedded in {e.filename}", file=sys.stderr)
                    return True
            finally:
                os.unlink(tmp)
    return False


def from_apk(path, out):
    here = os.path.dirname(os.path.abspath(__file__))
    tool = os.path.join(here, "..", "godot-switch", "scripts", "apk_to_pck.py")
    if not os.path.isfile(tool):
        die(f"apk_to_pck.py not found at {tool}")
    subprocess.run([sys.executable, tool, path, out], check=True)
    return True


def main():
    if len(sys.argv) != 3:
        print(__doc__, file=sys.stderr)
        sys.exit(1)
    src, out = sys.argv[1], sys.argv[2]
    if not os.path.isfile(src):
        die(f"no such file: {src}")
    m = magic(src)
    low = src.lower()
    ok = False
    if m == GDPC:
        if os.path.abspath(src) != os.path.abspath(out):
            shutil.copyfile(src, out)
        ok = True
    elif m == b"PK\x03\x04":
        if low.endswith(".apk"):
            ok = from_apk(src, out)
        else:
            ok = from_zip(src, out)
            if not ok:
                with zipfile.ZipFile(src) as z:
                    if any(n.startswith("assets/") for n in z.namelist()):
                        ok = from_apk(src, out)
    else:
        ok = pck_from_exe(src, out)
    if not ok:
        die("no Godot pack found (expected a .pck, .apk, .zip with a .pck or a Godot executable, "
            "or an executable with the pack inside; .7z/.rar aren't supported)")
    v = pack_version(out)
    if not v:
        die(f"{out} is not a Godot pack")
    print(v)


if __name__ == "__main__":
    main()
