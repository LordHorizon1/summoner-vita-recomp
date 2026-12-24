"""Read a Vita psp2core dump: show the crashed thread and name its addresses.

    python crashdump.py device/core.psp2dmp
"""
import gzip
import os
import struct
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ELF = os.path.join(HERE, "build", "vita", "summoner.elf")
BIN = os.path.join(os.environ.get("VITASDK", r"C:\vitasdk"), "bin")


def u32(d, o):
    return struct.unpack_from("<I", d, o)[0]


def cstr(d, o):
    return d[o:d.index(b"\0", o)].decode("latin1")


def read(path):
    raw = open(path, "rb").read()
    if raw[:2] == b"\x1f\x8b":
        raw = gzip.decompress(raw)
    phoff, phsize, phnum = u32(raw, 28), struct.unpack_from("<H", raw, 42)[0], struct.unpack_from("<H", raw, 44)[0]
    notes, loads = {}, []
    for i in range(phnum):
        kind, off, va, _, size = struct.unpack_from("<IIIII", raw, phoff + i * phsize)
        if kind == 1:
            loads.append((va, raw[off:off + size]))
        elif kind == 4:
            p = off
            while p < off + size:
                nsz, dsz, _ = struct.unpack_from("<III", raw, p)
                name = raw[p + 12:p + 12 + nsz].rstrip(b"\0").decode("latin1")
                p += 12 + ((nsz + 3) & ~3)
                notes[name] = raw[p:p + dsz]
                p += (dsz + 3) & ~3
    return notes, loads


def modules(d):
    out, o = [], 8
    for _ in range(u32(d, 4)):
        name, n = cstr(d, o + 0x24), u32(d, o + 0x4C)
        segs = [(u32(d, o + 0x50 + i * 0x14 + 8), u32(d, o + 0x50 + i * 0x14 + 12)) for i in range(n)]
        out.append((name, segs))
        o += 0x50 + n * 0x14 + 0x10
    return out


def main():
    notes, loads = read(sys.argv[1])
    mods = modules(notes["MODULE_INFO"])
    d = notes["THREAD_INFO"]
    threads, o = {}, 8
    for _ in range(u32(d, 4)):
        threads[u32(d, o + 4)] = (cstr(d, o + 8), u32(d, o + 0x74), u32(d, o + 0x9C))
        o += u32(d, o)
    d = notes["THREAD_REG_INFO"]
    regs, o = {}, 8
    for _ in range(u32(d, 4)):
        regs[u32(d, o + 4)] = struct.unpack_from("<16I", d, o + 8)
        o += u32(d, o)

    elf = open(ELF, "rb").read()
    link_base = min(struct.unpack_from("<I", elf, u32(elf, 28) + i * 32 + 8)[0]
                    for i in range(struct.unpack_from("<H", elf, 44)[0])
                    if u32(elf, u32(elf, 28) + i * 32) == 1)
    ours = next((s for n, s in mods if "summoner" in n.lower()), None)
    text_start, text_size = ours[0] if ours else (0, 0)

    def name(a):
        for n, segs in mods:
            for i, (start, size) in enumerate(segs):
                if start <= a < start + size:
                    if ours and segs is ours and i == 0:
                        va = a - start + link_base
                        r = subprocess.run([os.path.join(BIN, "arm-vita-eabi-addr2line.exe"), "-f", "-C", "-e",
                                            ELF, hex(va & ~1)], capture_output=True, text=True).stdout.split()
                        return "%s [%s+0x%x]" % (r[0] if r else "?", n, a - start)
                    return "%s seg%d+0x%x" % (n, i, a - start)
        return ""

    print("modules:", ", ".join(n for n, _ in mods))
    crashed = [t for t, (_, reason, _) in threads.items() if reason]
    for t, (tname, reason, pc) in threads.items():
        print("thread %-24s stop %08x pc %08x %s" % (tname, reason, pc, name(pc) if reason else ""))
    for t in crashed:
        r = regs.get(t)
        if not r:
            continue
        print("\ncrashed thread:", threads[t][0])
        print("  " + " ".join("r%d=%08x" % (i, v) for i, v in enumerate(r)))
        print("  pc:", name(r[15]), "\n  lr:", name(r[14]))
        sp = r[13]
        for va, data in loads:
            if va <= sp < va + len(data):
                print("  return addresses on the stack:")
                shown = 0
                for p in range(sp - va, min(len(data) - 3, sp - va + 0x2000), 4):
                    v = u32(data, p)
                    if v & 1 and text_start <= v < text_start + text_size:
                        print("    %08x %s" % (v, name(v)))
                        shown += 1
                        if shown == 20:
                            break


if __name__ == "__main__":
    main()
