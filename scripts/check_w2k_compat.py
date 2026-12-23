#!/usr/bin/env python3
"""Validate Windows 2000 compatibility of built PE files.

Checks performed for every executable:
  * PE32 / i386 format;
  * PE subsystem version exactly 5.00 (Windows 2000);
  * prints every imported function for every imported DLL;
  * fails with a non-zero exit code if an XP/Vista+ or post-W2K CRT import is
    present.

The compatibility import libraries in compat/w2k/*.def are the first line of
defence (unsupported calls fail at link time).  This script is the second line
of defence: it verifies the final PE import tables.
"""

from __future__ import annotations

import argparse
import os
import re
import struct
import sys

IMAGE_FILE_MACHINE_I386 = 0x014C
PE32_MAGIC = 0x10B
SUBSYSTEM_NAMES = {
    1: "Native",
    2: "Windows GUI",
    3: "Windows CUI",
    5: "OS/2 CUI",
    7: "POSIX CUI",
    9: "Windows CE GUI",
    10: "EFI application",
    11: "EFI boot service driver",
    12: "EFI runtime driver",
    13: "EFI ROM",
    14: "Xbox",
    16: "Windows boot application",
}

# APIs introduced after Windows 2000.  Names are compared case-insensitively.
BLACKLISTED_APIS = {
    # KERNEL32 / ntdll-adjacent
    "addvectoredexceptionhandler",
    "removevectoredexceptionhandler",
    "getthreadid",
    "getprocessid",
    "getprocessidofthread",
    "getthreadid",
    "encodepointer",
    "decodepointer",
    "createeventexa",
    "createeventexw",
    "createmutexexa",
    "createmutexexw",
    "createsemaphoreexa",
    "createsemaphoreexw",
    "createwaitabletimerex",
    "initializecriticalsectionex",
    "setthreadstackguarantee",
    "getsystemtimepreciseasfiletime",
    "gettickcount64",
    "getfilesizeex",
    "setfilepointerex",
    "getfinalpathnamebyhandlea",
    "getfinalpathnamebyhandlew",
    "getlogicalprocessorinformation",
    "getnativesysteminfo",
    "getsystemtimes",
    "getmodulehandleexa",
    "getmodulehandleexw",
    "getcurrentprocessornumber",
    "getactiveprocessorcount",
    "initonceexecuteonce",
    "flsalloc",
    "flsfree",
    "flsgetvalue",
    "flssetvalue",
    "getthreadgroupaffinity",
    "setthreadgroupaffinity",
    "getnumahighestnodenumber",
    "getlogicalprocessorinformationex",
    # ADVAPI32
    "reggetvaluea",
    "reggetvaluew",
    "regdeletekeyvaluea",
    "regdeletekeyvaluew",
    "regsetkeyvaluea",
    "regsetkeyvaluew",
    "eventregister",
    "eventunregister",
    "eventwrite",
    # WS2_32 / IP Helper
    "getaddrinfo",
    "freeaddrinfo",
    "getnameinfo",
    "inet_pton",
    "inet_ntop",
    "wsapoll",
    "getadaptersaddresses",
    # MSVCRT functions/symbols that are not present on Windows 2000
    "_crt_atexit",
    "_initterm_e",
    "_configthreadlocale",
    "_set_invalid_parameter_handler",
    "_get_invalid_parameter_handler",
    "__acrt_iob_func",
    "_acrt_iob_func",
    "_lock_file",
    "_unlock_file",
    "_fseeki64",
    "_ftelli64",
    "_stat64",
    "_fstat64",
    "_wstat64",
    "_stat64i32",
    "_fstat64i32",
    "_wstat64i32",
    "_findfirst64",
    "_findnext64",
    "_findfirst64i32",
    "_findnext64i32",
    "_wfindfirst64",
    "_wfindnext64",
    "_wfindfirst64i32",
    "_wfindnext64i32",
    "_time64",
    "_wtime64",
    "_utime64",
    "_wutime64",
    "_strtoi64",
    "_strtoui64",
    "_wcstoi64",
    "_wcstoui64",
    "_itoa_s",
    "_ltoa_s",
    "_ultoa_s",
    "_i64toa_s",
    "_ui64toa_s",
    "_ecvt_s",
    "_fcvt_s",
    "_gcvt_s",
    "_dupenv_s",
    "_wdupenv_s",
    "_searchenv_s",
    "_splitpath_s",
    "_makepath_s",
    "rand_s",
    "strnlen",
    "wcsnlen",
    "mbrtowc",
    "wcrtomb",
    "mbsrtowcs",
    "wcsrtombs",
    "read",
    "write",
    "open",
    "close",
    "lseek",
}

# Secure CRT / MSVC 2005+ suffixes.  Only names ending in _s or _s_l are
# rejected so ordinary W2K functions such as _access or puts stay allowed.
BLACKLISTED_SUFFIX_RE = re.compile(r"_s(_l)?$", re.IGNORECASE)
BLACKLISTED_PREFIXES = (
    "__stdio_common_",
    "_isoc99_",
    "_sopen_s",
    "_wfopen_s",
    "_fopen_s",
    "_strdate_s",
    "_strtime_s",
    "_wstrdate_s",
    "_wstrtime_s",
)


def read_u16(data, offset):
    return struct.unpack_from("<H", data, offset)[0]


def read_u32(data, offset):
    return struct.unpack_from("<I", data, offset)[0]


def read_cstring(data, offset):
    end = data.find(b"\0", offset)
    if end < 0:
        end = len(data)
    return data[offset:end].decode("ascii", "replace")


class PEInfo:
    def __init__(self, path):
        self.path = path
        self.data = open(path, "rb").read()
        self.machine = 0
        self.subsystem = 0
        self.major_subsystem = 0
        self.minor_subsystem = 0
        self.magic = 0
        self.imports = {}
        self._parse()

    def _parse(self):
        data = self.data
        if len(data) < 0x40 or data[:2] != b"MZ":
            raise ValueError("not a DOS/PE file")
        pe_offset = read_u32(data, 0x3C)
        if data[pe_offset:pe_offset + 4] != b"PE\0\0":
            raise ValueError("missing PE signature")
        coff = pe_offset + 4
        self.machine = read_u16(data, coff)
        num_sections = read_u16(data, coff + 2)
        optional_size = read_u16(data, coff + 16)
        optional = coff + 20
        self.magic = read_u16(data, optional)
        if self.magic != PE32_MAGIC:
            raise ValueError("not a PE32 image (optional header magic 0x%x)" % self.magic)
        self.major_subsystem = read_u16(data, optional + 48)
        self.minor_subsystem = read_u16(data, optional + 50)
        self.subsystem = read_u16(data, optional + 68)
        num_dirs = read_u32(data, optional + 92)
        dirs = optional + 96
        if num_dirs < 2:
            return
        import_rva = read_u32(data, dirs + 8)
        if import_rva == 0:
            return
        sections = []
        sec_table = optional + optional_size
        for i in range(num_sections):
            off = sec_table + i * 40
            name = data[off:off + 8].split(b"\0", 1)[0].decode("ascii", "replace")
            vsize = read_u32(data, off + 8)
            vaddr = read_u32(data, off + 12)
            raw_size = read_u32(data, off + 16)
            raw_ptr = read_u32(data, off + 20)
            sections.append((name, vaddr, vsize, raw_size, raw_ptr))
        import_off = self._rva_to_offset(import_rva, sections)
        self._parse_imports(import_off, sections)

    @staticmethod
    def _rva_to_offset(rva, sections):
        for _name, vaddr, vsize, raw_size, raw_ptr in sections:
            span = max(vsize, raw_size)
            if vaddr <= rva < vaddr + span:
                return raw_ptr + (rva - vaddr)
        raise ValueError("RVA 0x%x is not mapped by any section" % rva)

    def _parse_imports(self, offset, sections):
        data = self.data
        while True:
            desc = data[offset:offset + 20]
            if len(desc) < 20:
                break
            original_first_thunk = read_u32(desc, 0)
            name_rva = read_u32(desc, 12)
            first_thunk = read_u32(desc, 16)
            if original_first_thunk == 0 and name_rva == 0 and first_thunk == 0:
                break
            dll = read_cstring(data, self._rva_to_offset(name_rva, sections))
            thunk_rva = original_first_thunk or first_thunk
            thunk_off = self._rva_to_offset(thunk_rva, sections)
            funcs = []
            while True:
                entry = read_u32(data, thunk_off)
                thunk_off += 4
                if entry == 0:
                    break
                if entry & 0x80000000:
                    funcs.append("Ordinal#%d" % (entry & 0xFFFF))
                else:
                    name_off = self._rva_to_offset(entry & 0x7FFFFFFF, sections)
                    funcs.append(read_cstring(data, name_off + 2))
            self.imports[dll] = funcs
            offset += 20


def is_blacklisted(name):
    low = name.lower()
    if low in BLACKLISTED_APIS:
        return True
    if BLACKLISTED_SUFFIX_RE.search(low):
        return True
    return low.startswith(BLACKLISTED_PREFIXES)


def check_file(path):
    print("=" * 78)
    print(path)
    info = PEInfo(path)
    print("  Format      : PE32, machine 0x%04x (%s)" % (
        info.machine,
        "i386" if info.machine == IMAGE_FILE_MACHINE_I386 else "unknown"))
    print("  Subsystem   : %d.%02d (%s)" % (
        info.major_subsystem, info.minor_subsystem,
        SUBSYSTEM_NAMES.get(info.subsystem, "subsystem %d" % info.subsystem)))

    problems = []
    if info.machine != IMAGE_FILE_MACHINE_I386:
        problems.append("machine is 0x%04x, expected i386 (0x%04x)" % (
            info.machine, IMAGE_FILE_MACHINE_I386))
    if info.major_subsystem != 5 or info.minor_subsystem != 0:
        problems.append("PE subsystem version is %d.%02d, expected 5.00" % (
            info.major_subsystem, info.minor_subsystem))
    if info.subsystem not in (2, 3):
        problems.append("unexpected subsystem %d (expected GUI=2 or CUI=3)" % info.subsystem)

    print("  Imports:")
    for dll in sorted(info.imports, key=str.lower):
        funcs = info.imports[dll]
        print("    %s (%d):" % (dll, len(funcs)))
        print("      " + ", ".join(funcs))
        for func in funcs:
            if is_blacklisted(func):
                problems.append("%s!%s is not available on Windows 2000" % (dll, func))

    if problems:
        print("  RESULT: FAIL")
        for problem in problems:
            print("    - " + problem)
        return False
    print("  RESULT: OK (PE subsystem 5.00, no XP+/post-W2K imports)")
    return True


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("files", nargs="*", help="PE executables to check")
    args = ap.parse_args()

    files = args.files
    if not files:
        build = os.path.join(os.path.dirname(os.path.dirname(
            os.path.abspath(__file__))), "build")
        files = [os.path.join(build, name) for name in (
            "TunnelServer.exe", "TunnelClient.exe", "TunnelSetup.exe")]

    failed = False
    for path in files:
        if not os.path.isfile(path):
            print("%s: missing file" % path, file=sys.stderr)
            failed = True
            continue
        try:
            if not check_file(path):
                failed = True
        except Exception as exc:  # noqa: BLE001 - report malformed PE clearly
            print("%s: %s" % (path, exc), file=sys.stderr)
            failed = True

    if failed:
        print("\nWindows 2000 compatibility check FAILED", file=sys.stderr)
        return 1
    print("\nWindows 2000 compatibility check PASSED")
    return 0


if __name__ == "__main__":
    sys.exit(main())
