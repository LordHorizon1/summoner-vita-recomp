"""Find every function in a 32-bit PE by recursive descent.

Seeds: entry point, direct call targets, and code addresses stored in data or
used as immediates. A seed from data is only kept if it decodes cleanly.
"""
import struct
import sys
from collections import Counter

import capstone
from capstone import x86_const as X


class Image:
    def __init__(self, path):
        d = open(path, "rb").read()
        pe = struct.unpack_from("<I", d, 0x3C)[0]
        nsec = struct.unpack_from("<H", d, pe + 6)[0]
        optsize = struct.unpack_from("<H", d, pe + 20)[0]
        opt = pe + 24
        self.entry_rva = struct.unpack_from("<I", d, opt + 16)[0]
        self.base = struct.unpack_from("<I", d, opt + 28)[0]
        self.size = struct.unpack_from("<I", d, opt + 56)[0]
        self.entry = self.base + self.entry_rva
        self.mem = bytearray(self.size)
        self.sections = {}
        for i in range(nsec):
            o = opt + optsize + i * 40
            name = d[o:o + 8].rstrip(b"\0").decode()
            vsize, va, rsize, roff = struct.unpack_from("<IIII", d, o + 8)
            n = min(rsize, vsize)
            self.mem[va:va + n] = d[roff:roff + n]
            self.sections[name] = (self.base + va, vsize, min(rsize, vsize))
        self.tstart, tsize, _ = self.sections[".text"]
        self.tend = self.tstart + tsize
        self.imports = self._imports(struct.unpack_from("<I", d, opt + 104)[0])

    def u32(self, va):
        return struct.unpack_from("<I", self.mem, va - self.base)[0]

    def in_text(self, va):
        return self.tstart <= va < self.tend

    def _cstr(self, rva):
        return self.mem[rva:self.mem.index(0, rva)].decode("latin1")

    def _imports(self, rva):
        """Map IAT slot address -> (dll, name)."""
        out = {}
        while True:
            oft, _, _, name, ft = struct.unpack_from("<IIIII", self.mem, rva)
            if not name:
                return out
            dll = self._cstr(name).lower()
            src, i = oft or ft, 0
            while True:
                v = struct.unpack_from("<I", self.mem, src + i * 4)[0]
                if not v:
                    break
                nm = "ord%d" % (v & 0xFFFF) if v >> 31 else self._cstr(v + 2)
                out[self.base + ft + i * 4] = (dll, nm)
                i += 1
            rva += 20


class Func:
    def __init__(self, entry):
        self.entry = entry
        self.insns = {}          # address -> CsInsn
        self.tables = {}         # address of indirect jmp -> list of targets
        self.bad = []            # (address, reason)


# jumps in memcpy (0x56d210) and memmove (0x5775b0) whose table is read backwards
BACKWARD_TABLES = (0x56D264, 0x56D3D2, 0x577604, 0x577772)


class Analyzer:
    def __init__(self, img):
        self.img = img
        self.md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
        self.md.detail = True
        self.cache = {}
        self.funcs = {}

    def decode(self, va):
        i = self.cache.get(va)
        if i is None:
            off = va - self.img.base
            i = next(self.md.disasm(bytes(self.img.mem[off:off + 15]), va, 1), False)
            self.cache[va] = i
        return i

    def jump_table(self, ins):
        op = ins.operands[0]
        if op.type != X.X86_OP_MEM or op.mem.scale != 4 or op.mem.base:
            return None
        table = op.mem.disp & 0xFFFFFFFF
        if not self.img.base <= table < self.img.base + self.img.size - 4:
            return None
        out = []
        # Tables indexed from 1 point one slot early; skip a leading non-code slot.
        k = 0 if self.img.in_text(self.img.u32(table)) else 1
        while len(out) < 2048:
            t = self.img.u32(table + k * 4)
            if not self.img.in_text(t):
                break
            out.append(t)
            k += 1
        # The C library's memcpy/memmove index some tables from the end (negative
        # index): entries in front of the base that point close to the jump itself.
        k = -1 if ins.address in BACKWARD_TABLES else -9
        while k >= -8:
            t = self.img.u32(table + k * 4)
            if not self.img.in_text(t) or abs(t - ins.address) > 0x300 or t in out:
                break
            out.append(t)
            k -= 1
        return out or None

    def walk(self, entry):
        """Decode one function. Returns (Func, call targets, code immediates)."""
        f, calls, imms = Func(entry), set(), set()
        todo = [entry]
        while todo:
            va = todo.pop()
            while va not in f.insns:
                if not self.img.in_text(va):
                    f.bad.append((va, "left .text"))
                    break
                ins = self.decode(va)
                if not ins:
                    f.bad.append((va, "undecodable"))
                    break
                f.insns[va] = ins
                g = ins.groups
                nxt = va + ins.size
                for op in ins.operands:
                    v = None
                    if op.type == X.X86_OP_IMM:
                        v = op.imm & 0xFFFFFFFF
                    elif op.type == X.X86_OP_MEM and not op.mem.base and not op.mem.index:
                        v = None
                    if v is not None and self.img.in_text(v) and not (
                            X.X86_GRP_JUMP in g or X.X86_GRP_CALL in g):
                        imms.add(v)
                if X.X86_GRP_CALL in g:
                    op = ins.operands[0]
                    if op.type == X.X86_OP_IMM:
                        calls.add(op.imm & 0xFFFFFFFF)
                elif X.X86_GRP_JUMP in g:
                    op = ins.operands[0]
                    if op.type == X.X86_OP_IMM:
                        todo.append(op.imm & 0xFFFFFFFF)
                    else:
                        t = self.jump_table(ins)
                        if t:
                            f.tables[va] = t
                            todo.extend(t)
                    if ins.id == X.X86_INS_JMP:
                        break
                elif X.X86_GRP_RET in g or ins.id in (X.X86_INS_INT3, X.X86_INS_HLT):
                    break
                va = nxt
        return f, calls, imms

    def data_pointers(self):
        out = set()
        for name in (".rdata", ".data"):
            start, _, raw = self.img.sections[name]
            for a in range(start, start + raw - 3, 4):
                v = self.img.u32(a)
                if self.img.in_text(v):
                    out.add(v)
        return out

    def gaps(self):
        """Unreferenced functions: 16-byte aligned code right after padding or a ret."""
        covered = set()
        for f in self.funcs.values():
            for a, i in f.insns.items():
                covered.update(range(a, a + i.size))
        out = []
        for e in range((self.img.tstart + 15) & ~15, self.img.tend, 16):
            o = e - self.img.base
            if (e not in covered and self.img.mem[o - 1] in (0x90, 0xCC, 0xC3)
                    and self.img.mem[o] not in (0, 0x90, 0xCC)):
                out.append(e)
        return out

    def run(self):
        self._run({self.img.entry}, self.data_pointers())
        self._run(set(), set(self.gaps()))
        return self.funcs

    def _run(self, sure, maybe):
        while sure or maybe:
            while sure:
                e = sure.pop()
                if e in self.funcs or not self.img.in_text(e):
                    continue
                f, calls, imms = self.walk(e)
                self.funcs[e] = f
                sure |= calls - self.funcs.keys()
                maybe |= imms
            covered = set()
            for f in self.funcs.values():
                covered.update(f.insns)
            batch, maybe = maybe, set()
            for e in sorted(batch):
                # A pointer into the middle of known code is a label, not a new function,
                # unless it sits right after padding (a real function start).
                if e in self.funcs:
                    continue
                before = self.img.mem[e - self.img.base - 1]
                if e in covered and before not in (0x90, 0xCC, 0xC3):
                    continue
                f, calls, imms = self.walk(e)
                if f.bad or not f.insns or self.img.mem[e - self.img.base:e - self.img.base + 2] == b"\0\0":
                    continue
                self.funcs[e] = f
                sure |= calls - self.funcs.keys()
                maybe |= imms - self.funcs.keys()


def report(img, funcs):
    bytes_seen = set()
    mnem = Counter()
    done = set()
    for f in funcs.values():
        for a, i in f.insns.items():
            bytes_seen.update(range(a, a + i.size))
            if a not in done:
                done.add(a)
                mnem[i.mnemonic] += 1
    size = img.tend - img.tstart
    pad = sum(1 for a in range(img.tstart, img.tend)
              if a not in bytes_seen and img.mem[a - img.base] in (0x90, 0xCC))
    print("functions:", len(funcs))
    print("unique instructions:", len(done), " distinct mnemonics:", len(mnem))
    print("code bytes reached: %.1f%%  padding: %.1f%%  unexplained: %.1f%%" % (
        100 * len(bytes_seen) / size, 100 * pad / size,
        100 * (size - len(bytes_seen) - pad) / size))
    print("functions with decode problems:", sum(1 for f in funcs.values() if f.bad))
    print("jump tables:", sum(len(f.tables) for f in funcs.values()))
    print("imports:", len(img.imports))
    print(" ".join("%s:%d" % kv for kv in mnem.most_common()))


if __name__ == "__main__":
    img = Image(sys.argv[1])
    report(img, Analyzer(img).run())
