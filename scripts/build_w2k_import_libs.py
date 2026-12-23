#!/usr/bin/env python3
"""Build Windows 2000 baseline import libraries from compat/w2k/*.def.

The generated libraries deliberately export only the Windows 2000-safe API
subset.  Linking with -Lbuild/w2k-libs makes the compat libraries shadow the
MinGW-w64 import libraries, so an XP+/Vista+ API not listed in the .def files
fails at link time with an undefined reference.

libmsvcrt.a needs special handling: MinGW-w64's system libmsvcrt.a is a
combined import library and CRT helper archive.  Replace only its import
stubs with the restricted compat stubs and keep the compiler's own helper
objects (for example __acrt_iob_func/__lock_file required by libmingwex),
except helpers implementing post-Windows-2000 CRT APIs.
"""

import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile

DLLS = [
    ("kernel32", "kernel32.def"),
    ("msvcrt", "msvcrt.def"),
    ("ws2_32", "ws2_32.def"),
    ("advapi32", "advapi32.def"),
]

# CRT helper objects implementing APIs not present on Windows 2000.
EXCLUDED_CRT_HELPERS = {
    "_fseeki64", "_ftelli64",
    "_stat64", "_fstat64", "_wstat64",
    "_stat64i32", "_fstat64i32", "_wstat64i32",
    "_findfirst64", "_findnext64", "_findfirst64i32", "_findnext64i32",
    "_wfindfirst64", "_wfindnext64", "_wfindfirst64i32", "_wfindnext64i32",
    "_time64", "_wtime64",
}


def run(cmd, **kwargs):
    print("+", " ".join(cmd))
    return subprocess.run(cmd, check=True, **kwargs)


def coff_has_text(path):
    """Return True if a COFF .o member has a .text section."""
    with open(path, "rb") as f:
        hdr = f.read(20)
        if len(hdr) < 20:
            return False
        nsects = int.from_bytes(hdr[2:4], "little")
        opt_size = int.from_bytes(hdr[16:18], "little")
        f.seek(20 + opt_size)
        for _ in range(nsects):
            sec = f.read(40)
            if len(sec) < 40:
                break
            name = sec[:8].split(b"\0", 1)[0]
            if name == b".text" or name.startswith(b".text$"):
                return True
    return False


def coff_idata_name(path):
    """Return the DLL export name stored in a COFF object's .idata$6 section."""
    with open(path, "rb") as f:
        data = f.read()
    if len(data) < 20 or data[:2] != b"\x4c\x01":
        return None
    nsects = int.from_bytes(data[2:4], "little")
    opt_size = int.from_bytes(data[16:18], "little")
    off = 20 + opt_size
    for _ in range(nsects):
        sec = data[off:off + 40]
        off += 40
        if len(sec) < 40:
            break
        name = sec[:8].split(b"\0", 1)[0]
        if name == b".idata$6":
            raw_size = int.from_bytes(sec[16:20], "little")
            raw_ptr = int.from_bytes(sec[20:24], "little")
            blob = data[raw_ptr:raw_ptr + raw_size]
            if len(blob) > 2:
                return blob[2:].split(b"\0", 1)[0].decode("ascii", "replace")
    return None


def parse_def_names(path):
    """Return the set of DLL export names listed in a .def file."""
    names = set()
    in_exports = False
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        for line in f:
            line = line.split(";", 1)[0].strip()
            if not line:
                continue
            if line.upper().startswith("EXPORTS"):
                in_exports = True
                continue
            if not in_exports or line.upper().startswith(("LIBRARY", "NAME")):
                continue
            name = line.split()[0]
            if "@" in name:
                name = name.split("@", 1)[0]
            names.add(name)
    return names


def member_base(name):
    stem = os.path.basename(name)
    if stem.endswith(".o"):
        stem = stem[:-2]
    pos = stem.rfind("-")
    if pos != -1:
        stem = stem[pos + 1:]
    return stem


def excluded_crt_helper(name):
    base = member_base(name)
    if base in EXCLUDED_CRT_HELPERS:
        return True
    # MSVC 2005+ secure CRT (_s, _s_l) functions are not available on W2K.
    if re.search(r"_s(_l)?$", base):
        return True
    return False


def extract_archive(ar, archive, dest):
    os.makedirs(dest, exist_ok=True)
    run([ar, "x", os.path.abspath(archive)], cwd=dest)
    return [os.path.join(dest, n) for n in sorted(os.listdir(dest))
            if n.endswith(".o")]


def build_one(dlltool, defdir, outdir, name, defname, tmp):
    raw = os.path.join(tmp, name)
    os.makedirs(raw, exist_ok=True)
    # Run dlltool with cwd=raw and a relative output name: GNU dlltool derives
    # archive member names from the -l argument, and long absolute paths
    # produce member names too long for later ar command lines.
    rawlib = os.path.join(raw, "lib%s.a" % name)
    run([dlltool, "-d", os.path.abspath(os.path.join(defdir, defname)),
         "-l", "lib%s.a" % name, "-k"], cwd=raw)
    return rawlib


def find_syslibdir(dlltool):
    """Locate the MinGW-w64 library directory containing libmsvcrt.a."""
    path = shutil.which(dlltool)
    if not path:
        return None
    bindir = os.path.dirname(os.path.abspath(path))
    candidates = [
        os.path.join(bindir, "..", "i686-w64-mingw32", "lib"),
        os.path.join(bindir, "..", "lib"),
    ]
    for candidate in candidates:
        candidate = os.path.normpath(candidate)
        if os.path.isfile(os.path.join(candidate, "libmsvcrt.a")):
            return candidate
    return None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dlltool", required=True)
    ap.add_argument("--ar", required=True)
    ap.add_argument("--defdir", default=os.path.join("compat", "w2k"))
    ap.add_argument("--syslibdir", default=None,
                    help="MinGW-w64 library directory containing system libmsvcrt.a "
                         "(auto-detected next to dlltool when omitted)")
    ap.add_argument("--outdir", required=True)
    args = ap.parse_args()

    syslibdir = args.syslibdir or find_syslibdir(args.dlltool)
    if not syslibdir:
        raise SystemExit("cannot locate MinGW-w64 libmsvcrt.a; pass --syslibdir")

    outdir = os.path.abspath(args.outdir)
    if os.path.isdir(outdir):
        shutil.rmtree(outdir)
    os.makedirs(outdir)

    tmp = tempfile.mkdtemp(prefix="w2k-libs-")
    try:
        for name, defname in DLLS:
            if name != "msvcrt":
                rawlib = build_one(args.dlltool, args.defdir, outdir, name, defname, tmp)
                shutil.copyfile(rawlib, os.path.join(outdir, "lib%s.a" % name))
                continue

            # Extract compiler CRT helpers and import definitions from the
            # system libmsvcrt.a.  The system archive has one short import
            # object per DLL export plus compatibility wrapper objects.  Keep
            # only imports whose DLL export name is on the W2K allow-list so
            # XP+/Vista+ CRT imports fail at link time.
            syslib = os.path.join(syslibdir, "libmsvcrt.a")
            if not os.path.isfile(syslib):
                raise SystemExit("system libmsvcrt.a not found: %s" % syslib)
            sys_dir = os.path.join(tmp, "msvcrt_sys")
            sys_objs = extract_archive(args.ar, syslib, sys_dir)

            allowed = parse_def_names(os.path.join(args.defdir, defname))
            import_objs = []
            helper_objs = []
            for obj in sys_objs:
                bname = os.path.basename(obj)
                if bname.startswith("libmsvcrt_defs"):
                    expname = coff_idata_name(obj)
                    if expname in allowed:
                        import_objs.append(obj)
                    continue
                # Keep only real code helpers, never raw import stubs.
                if not coff_has_text(obj):
                    continue
                if excluded_crt_helper(bname):
                    print("  excluding CRT helper:", bname)
                    continue
                helper_objs.append(obj)

            combined = os.path.join(outdir, "libmsvcrt.a")
            if os.path.exists(combined):
                os.remove(combined)
            run([args.ar, "rcs", combined] + import_objs[:50])
            all_objs = import_objs[50:] + helper_objs
            for i in range(0, len(all_objs), 50):
                run([args.ar, "q", combined] + all_objs[i:i + 50])
            run([args.ar, "s", combined])
            print("  libmsvcrt.a: %d compat import stubs + %d CRT helper objects" %
                  (len(import_objs), len(helper_objs)))
        print("W2K import libraries written to", outdir)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    main()
