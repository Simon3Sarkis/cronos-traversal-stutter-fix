"""Turn the addresses in glidepath_hitches.txt into function names.

    python tools\\symbolize.py <path to glidepath_hitches.txt> [more symbol folders]

Each module+offset in the file is looked up with Windows' DbgHelp: in the
module's PDB when one is found (beside the module, or in a folder given on the
command line - many Unreal games ship <Game>-Win64-Shipping.pdb beside the exe),
otherwise its exports (enough for Windows' own DLLs: ntdll!NtWaitForSingleObject).
Writes <file>.symbolized.txt next to it.
"""
import ctypes, os, re, sys
from ctypes import wintypes as W

dbghelp = ctypes.WinDLL("dbghelp")
SYMOPT_UNDNAME, SYMOPT_DEFERRED_LOADS, SYMOPT_FAIL_CRITICAL_ERRORS, SYMOPT_NO_PROMPTS = 0x2, 0x4, 0x200, 0x80000


class SYMBOL_INFOW(ctypes.Structure):
    _fields_ = [("SizeOfStruct", W.ULONG), ("TypeIndex", W.ULONG), ("Reserved", ctypes.c_uint64 * 2),
                ("Index", W.ULONG), ("Size", W.ULONG), ("ModBase", ctypes.c_uint64), ("Flags", W.ULONG),
                ("Value", ctypes.c_uint64), ("Address", ctypes.c_uint64), ("Register", W.ULONG),
                ("Scope", W.ULONG), ("Tag", W.ULONG), ("NameLen", W.ULONG), ("MaxNameLen", W.ULONG),
                ("Name", ctypes.c_wchar * 1024)]


dbghelp.SymSetOptions.argtypes = [W.DWORD]
dbghelp.SymInitializeW.argtypes = [W.HANDLE, W.LPCWSTR, W.BOOL]
dbghelp.SymLoadModuleExW.argtypes = [W.HANDLE, W.HANDLE, W.LPCWSTR, W.LPCWSTR, ctypes.c_uint64, W.DWORD, ctypes.c_void_p, W.DWORD]
dbghelp.SymLoadModuleExW.restype = ctypes.c_uint64
dbghelp.SymFromAddrW.argtypes = [W.HANDLE, ctypes.c_uint64, ctypes.POINTER(ctypes.c_uint64), ctypes.POINTER(SYMBOL_INFOW)]


def main():
    path = sys.argv[1]
    extra = sys.argv[2:]
    text = open(path, encoding="utf-8", errors="replace").read()
    mods = {}
    for m in re.finditer(r"^  (\S+) \| 0x([0-9A-Fa-f]+) \| (.+)$", text, re.M):
        mods.setdefault(m.group(1), (int(m.group(2), 16), m.group(3).strip()))

    proc = W.HANDLE(0x1234)   # a made-up handle: DbgHelp only uses it as a key
    dbghelp.SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_FAIL_CRITICAL_ERRORS | SYMOPT_NO_PROMPTS)
    folders = {os.path.dirname(p) for _, p in mods.values()} | set(extra)
    if not dbghelp.SymInitializeW(proc, ";".join(sorted(folders)), False):
        sys.exit("SymInitialize failed")

    bases, base = {}, 0x10000000
    for name, (size, fpath) in mods.items():
        b = dbghelp.SymLoadModuleExW(proc, None, fpath, None, base, size, None, 0)
        if b:
            bases[name] = b
            base += (size + 0xFFFFF) & ~0xFFFFF

    cache = {}

    def name_of(mod, off):
        key = (mod, off)
        if key in cache:
            return cache[key]
        out = f"{mod}+0x{off:X}"
        if mod in bases:
            si = SYMBOL_INFOW()
            # sizeof(SYMBOL_INFOW) with its one-character Name: 88 bytes on x64
            si.SizeOfStruct = ctypes.sizeof(SYMBOL_INFOW) - ctypes.sizeof(ctypes.c_wchar) * 1024
            si.MaxNameLen = 1024
            disp = ctypes.c_uint64()
            if dbghelp.SymFromAddrW(proc, bases[mod] + off, ctypes.byref(disp), ctypes.byref(si)):
                short = mod.rsplit(".", 1)[0]
                out = f"{short}!{si.Name}" + (f"+0x{disp.value:X}" if disp.value else "")
        cache[key] = out
        return out

    def repl(m):
        return name_of(m.group(1), int(m.group(2), 16))

    body = re.sub(r"([A-Za-z0-9_.\-]+\.(?:exe|dll|EXE|DLL))\+0x([0-9A-Fa-f]+)", repl, text)
    out = path + ".symbolized.txt"
    open(out, "w", encoding="utf-8").write(body)
    print(f"{len(cache)} addresses, {len(bases)} of {len(mods)} modules loaded -> {out}")


if __name__ == "__main__":
    main()
