"""Translate every function of a 32-bit PE into C, one C function per x86 function.

Flags are only computed where a later instruction can read them. Anything the
translator does not handle becomes an x86_trap() call and is counted.
"""
import os
import re
import sys
from collections import Counter

from capstone import x86_const as X

from analyze import Analyzer, Image

REG32 = ["eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"]
REG16 = ["ax", "cx", "dx", "bx", "sp", "bp", "si", "di"]
REG8L = ["al", "cl", "dl", "bl"]
REG8H = ["ah", "ch", "dh", "bh"]

ALL = frozenset("czsop")
NONE = frozenset()
CC_EXPR = {
    "o": ("c->of", "o"), "b": ("c->cf", "c"), "e": ("c->zf", "z"),
    "be": ("(c->cf | c->zf)", "cz"), "s": ("c->sf", "s"), "p": ("c->pf", "p"),
    "l": ("(c->sf != c->of)", "so"), "le": ("(c->zf | (c->sf != c->of))", "zso"),
}
CC_NAMES = {
    "o": "o", "b": "b", "c": "b", "nae": "b", "e": "e", "z": "e", "be": "be", "na": "be",
    "s": "s", "p": "p", "pe": "p", "l": "l", "nge": "l", "le": "le", "ng": "le",
}
CC_NEG = {
    "no": "o", "ae": "b", "nb": "b", "nc": "b", "ne": "e", "nz": "e", "a": "be", "nbe": "be",
    "ns": "s", "np": "p", "po": "p", "ge": "l", "nl": "l", "g": "le", "nle": "le",
}


def condition(suffix):
    """(C expression, flags read) for an x86 condition suffix, or None."""
    if suffix in CC_NAMES:
        e, f = CC_EXPR[CC_NAMES[suffix]]
        return e, frozenset(f)
    if suffix in CC_NEG:
        e, f = CC_EXPR[CC_NEG[suffix]]
        return "!" + e, frozenset(f)
    return None


def flag_effect(ins):
    """(flags read, flags always overwritten) for liveness."""
    m = ins.mnemonic.replace("lock ", "")
    base = m.split()[-1]
    if m.startswith("j") and m[1:] and condition(m[1:]):
        return condition(m[1:])[1], NONE
    if m.startswith("set") and condition(m[3:]):
        return condition(m[3:])[1], NONE
    if base in ("add", "sub", "cmp", "neg", "and", "or", "xor", "test"):
        return NONE, ALL
    if base in ("adc", "sbb"):
        return frozenset("c"), ALL
    if base in ("inc", "dec"):
        return NONE, frozenset("zsop")
    if base in ("shl", "sal", "shr", "sar", "shld", "shrd"):
        op = ins.operands[-1]
        const = op.type == X.X86_OP_IMM and op.imm & 31
        return NONE, ALL if const else NONE
    if base in ("imul", "mul"):
        return NONE, frozenset("co")
    if base in ("rcl", "rcr"):
        return frozenset("c"), NONE
    if base == "sahf":
        return NONE, frozenset("czsp")
    if base in ("bt", "bts", "btr", "btc"):
        return NONE, frozenset("c")
    if base == "pushfd":
        return ALL, NONE
    if base == "popfd":
        return NONE, ALL
    if base in ("loope", "loopne"):
        return frozenset("z"), NONE
    return NONE, NONE


# Deliberate departures from the original program, one instruction each.
PATCHES = {
    # renderer choice defaults to 0x67 (3dfx Glide); 0x68 selects the built-in OpenGL one
    0x43DA64: "c->r[7] = 0x68u;",
    # the OpenGL renderer refuses to start unless the window mode is 0xc8 (windowed)
    0x505E23: "wr32(0x25d8d40u, 0xc8u);",
    # string pools: an index for "find or add" (runtime/pool.c); the rest is the first
    # instruction of each function, unchanged
    0x544CD0: "extern int pool_find_or_add(CPU *c); if (pool_find_or_add(c)) return; "
              "c->r[0] = rd32(c->r[4] + 4u);",
}
# extra code before an instruction (loader/input.c), to play with buttons instead of a mouse
HOOKS = {
    0x4345C5: "extern void input_walk(CPU *c); input_walk(c);",
    0x43B260: "extern int input_steer(CPU *c); if (input_steer(c)) return;",
    0x43AB7B: "extern void input_target(CPU *c); input_target(c);",
    0x43AB9B: "extern void input_no_pick(CPU *c); input_no_pick(c);",
    0x43CB4D: "extern void input_chain(CPU *c); input_chain(c);",
    # calls a constructor for every element; mostly one that does nothing (runtime/dispatch.c)
    0x404880: "if (x86_empty_ctor(rd32(c->r[4] + 16u))) { c->r[4] += 20u; return; }",
    # the heavy loops of the ground drawing (loader/ground.c)
    0x49175C: "extern void ground_points(CPU *c); ground_points(c); if (c->r[2]) goto L_00491a08;",
    0x491A08: "extern void ground_points_done(CPU *c); ground_points_done(c);",
    0x491A7F: "extern void ground_triangles(CPU *c); ground_triangles(c); if (c->r[2]) goto L_00492086;",
    0x4920BC: "extern void ground_triangles_done(CPU *c); ground_triangles_done(c);",
    0x49224F: "extern void ground_points_b(CPU *c); ground_points_b(c); if (c->r[2]) goto L_00492765;",
    0x492765: "extern void ground_points_b_done(CPU *c); ground_points_b_done(c);",
    0x49279A: "extern void ground_triangles_b(CPU *c); ground_triangles_b(c); if (c->r[2]) goto L_00492a86;",
    0x492A86: "extern void ground_triangles_b_done(CPU *c); ground_triangles_b_done(c);",
    # and of the character models (loader/models.c)
    0x50CEB9: "extern void model_points(CPU *c); model_points(c); if (c->r[2]) goto L_0050d4ca;",
    0x50D4CA: "extern void model_points_done(CPU *c); model_points_done(c);",
    0x50D4DE: "extern void model_triangles(CPU *c); model_triangles(c); if (c->r[2]) goto L_0050d602;",
    0x50D602: "extern void model_triangles_done(CPU *c); model_triangles_done(c);",
    # sound (loader/sound.c): the wave file copy loop and the wrappers around the Windows ADPCM decoder
    0x567350: "extern void sound_read(CPU *c); sound_read(c); return;",
    0x566E20: "extern void sound_open(CPU *c); sound_open(c); return;",
    0x566EB0: "extern void sound_close(CPU *c); sound_close(c); return;",
    0x566ED0: "extern void sound_decode(CPU *c); sound_decode(c); return;",
    0x566F80: "extern void sound_encoded_size(CPU *c); sound_encoded_size(c); return;",
    0x566FB0: "extern void sound_decoded_size(CPU *c); sound_decoded_size(c); return;",
    # fire and other see-through things (loader/fire.c)
    0x50E890: "extern int fire_clip(CPU *c); if (fire_clip(c)) return;",
    0x50EA50: "extern int fire_project(CPU *c); if (fire_project(c)) return;",
    0x551F90: "extern int fire_outside(CPU *c); if (fire_outside(c)) return;",
    0x550080: "extern int fire_polygon(CPU *c); if (fire_polygon(c)) return;",
    0x507A80: "extern int fire_layers(CPU *c); if (fire_layers(c)) return;",
    0x4AEEF0: "extern int hit_walk(CPU *c); if (hit_walk(c)) return;",
    0x4AEA50: "extern int hit_triangle(CPU *c); if (hit_triangle(c)) return;",
    0x545DA7: "extern void fire_sort(CPU *c); fire_sort(c); if (c->r[2]) goto L_00545e16;",
    0x545E16: "extern void fire_sorted(CPU *c); fire_sorted(c);",
    # the menus' "is the pointer in this box?"
    0x413460: "extern int input_box(CPU *c); if (input_box(c)) return;",
    0x432E60: "extern int input_hide_pointer(CPU *c); if (input_hide_pointer(c)) return;",
}
# float to 64-bit integer, rounding toward zero (_ftol): the whole function at once
WHOLE = {
    0x56C7E4: ["uint64_t v = ftol64(ST(0)); c->r[0] = (uint32_t)v; c->r[2] = (uint32_t)(v >> 32);", "fpop(c);",
               "c->r[4] += 4u; return;"],
}
# stages of a frame whose time goes into the log (runtime/dispatch.c), inner ones included in outer ones
TIMED = {0x438F30: "world step", 0x46B220: "characters", 0x48A230: "effects", 0x4CCAB0: "0x4ccab0", 0x438DC0: "world drawing",
         0x491500: "ground", 0x48FDB0: "0x48fdb0", 0x50CD00: "character models", 0x4328B0: "panel"}
MARK_LIMIT = 40         # functions this long say when they run, for the sampler in loader/jobs.c; shorter ones count for their caller
INLINE_LIMIT = 20       # instructions of a helper that is copied into its callers
# the functions that create, clear or cut back a pool must drop its index first
POOL_RESETS = (0x544B80, 0x544BA0, 0x544BD0, 0x544BE0, 0x544DC0, 0x544E30)


class Unsupported(Exception):
    pass


CALL = re.compile(r"(?<![\w])((?:f_[0-9a-f]{8}|dispatch|x86_(?!empty)\w+|input_walk|input_target|input_no_pick|input_chain|pool_forget|ground_\w+|model_\w+|sound_\w+|fire_sort(?:ed)?)"
                  r"\((?:c|c, [^;]*|c->r\[1\])\));( return;)?")
CHECK = re.compile(r"if \((\w+)\(c\)\) return;")
FLAGS = ("cf", "zf", "sf", "of", "pf")


class FloatStack:
    """The x87 registers as C variables inside a straight run of code.

    Slot s is the register s places below the top as it was when the run began (T).
    Variables are written back to the CPU structure wherever the run can end."""
    def __init__(self):
        self.reset()

    def reset(self):
        self.delta, self.saved, self.known, self.have, self.dirty = 0, 0, False, set(), set()

    def flush(self):
        out = ["c->st[(T + %d) & 7] = x%d;" % (s & 7, s & 7) for s in sorted(self.dirty) if s >= self.delta]
        if self.delta != self.saved:
            out.append("c->top = (T + %d) & 7;" % (self.delta & 7))
        self.dirty.clear()
        self.saved = self.delta
        return out

    def statement(self, t):
        """One C statement using ST(i), fpush, fpop or fstatus."""
        out = []
        if not self.known:
            out.append("T = c->top;")
            self.known = True
        if t == "fpop(c);":
            self.have.discard(self.delta)
            self.dirty.discard(self.delta)
            self.delta += 1
            return out
        push = re.fullmatch(r"fpush\(c, (.*)\);", t)
        body = push.group(1) if push else t
        store = re.match(r"ST\((\d)\) ([-+*/]?=) ", body) if not push else None
        reads = [int(k) for k in re.findall(r"ST\((\d)\)", body[store.end():] if store and store.group(2) == "=" else body)]
        for k in reads:
            s = self.delta + k
            if s not in self.have:
                out.append("x%d = c->st[(T + %d) & 7];" % (s & 7, s & 7))
                self.have.add(s)
        written = [int(k) for k in re.findall(r"ST\((\d)\) [-+*/]?= ", body)]
        body = re.sub(r"ST\((\d)\)", lambda m: "x%d" % ((self.delta + int(m.group(1))) & 7), body)
        body = body.replace("fstatus(c)", "(c->fsw | (((T + %d) & 7) << 11))" % (self.delta & 7))
        for k in written:
            self.have.add(self.delta + k)
            self.dirty.add(self.delta + k)
        if push:
            self.delta -= 1
            self.have.discard(self.delta + 8)
            self.dirty.discard(self.delta + 8)
            self.have.add(self.delta)
            self.dirty.add(self.delta)
            body = "x%d = %s;" % (self.delta & 7, body)
        out.append(body)
        return out

    def run(self, lines):
        """Rewrite one instruction's lines."""
        text = " ".join(lines)
        if "ST(" not in text and "fpush" not in text and "fpop" not in text and "fstatus" not in text \
                and "c->top" not in text:
            return lines
        if "c->top" in text or ("{" in text and "fpush" in text):      # finit, fptan, fsincos: leave as they are
            out = self.flush() + lines
            self.reset()
            return out
        out = []
        for t in re.findall(r"[^;]+;", text):
            out += self.statement(t.strip())
        return out


INLINABLE = {}          # entry -> decided
copies = 0


class FuncEmitter:
    def __init__(self, ana, f, entries):
        self.ana, self.img, self.f, self.entries = ana, ana.img, f, entries
        self.traps = Counter()

    # ---- control flow -------------------------------------------------
    def successors(self, ins):
        """Addresses inside this function that can follow ins."""
        nxt = ins.address + ins.size
        g = ins.groups
        if X.X86_GRP_RET in g or ins.id in (X.X86_INS_INT3, X.X86_INS_HLT, X.X86_INS_IRETD):
            return []
        if X.X86_GRP_JUMP in g or ins.mnemonic.startswith("loop"):
            op = ins.operands[0]
            if op.type == X.X86_OP_IMM:
                t = [op.imm & 0xFFFFFFFF]
            else:
                t = self.f.tables.get(ins.address, [])
            if ins.id != X.X86_INS_JMP:
                t = t + [nxt]
        else:
            t = [nxt]
        return [a for a in t if self.local(a)]

    def local(self, a):
        return a in self.f.insns and (a == self.f.entry or a not in self.entries)

    def body(self):
        seen, todo = set(), [self.f.entry]
        while todo:
            a = todo.pop()
            if a in seen or a not in self.f.insns:
                continue
            seen.add(a)
            todo.extend(self.successors(self.f.insns[a]))
        return sorted(seen)

    def liveness(self, order):
        info = {a: (flag_effect(self.f.insns[a]), self.successors(self.f.insns[a])) for a in order}
        live_in = dict.fromkeys(order, NONE)
        live_out = dict.fromkeys(order, NONE)
        changed = True
        while changed:
            changed = False
            for a in reversed(order):
                (use, kill), succ = info[a]
                out = frozenset().union(*[live_in.get(s, NONE) for s in succ]) if succ else NONE
                inn = use | (out - kill)
                if inn != live_in[a] or out != live_out[a]:
                    live_in[a], live_out[a] = inn, out
                    changed = True
        return live_out

    # ---- operands -----------------------------------------------------
    def reg_name(self, r):
        return self.ana.md.reg_name(r)

    def reg_read(self, r):
        n = self.reg_name(r)
        if n in REG32:
            return "c->r[%d]" % REG32.index(n)
        if n in REG16:
            return "(c->r[%d] & 0xffffu)" % REG16.index(n)
        if n in REG8L:
            return "(c->r[%d] & 0xffu)" % REG8L.index(n)
        if n in REG8H:
            return "((c->r[%d] >> 8) & 0xffu)" % REG8H.index(n)
        raise Unsupported("register " + n)

    def reg_write(self, r, v):
        n = self.reg_name(r)
        if n in REG32:
            return "c->r[%d] = %s;" % (REG32.index(n), v)
        if n in REG16:
            i = REG16.index(n)
            return "c->r[%d] = (c->r[%d] & 0xffff0000u) | ((%s) & 0xffffu);" % (i, i, v)
        if n in REG8L:
            i = REG8L.index(n)
            return "c->r[%d] = (c->r[%d] & 0xffffff00u) | ((%s) & 0xffu);" % (i, i, v)
        if n in REG8H:
            i = REG8H.index(n)
            return "c->r[%d] = (c->r[%d] & 0xffff00ffu) | (((%s) & 0xffu) << 8);" % (i, i, v)
        raise Unsupported("register " + n)

    def ea(self, op):
        m = op.mem
        parts = []
        if m.base:
            parts.append(self.reg_read(m.base))
        if m.index:
            x = self.reg_read(m.index)
            parts.append("%s * %du" % (x, m.scale) if m.scale != 1 else x)
        d = m.disp & 0xFFFFFFFF
        if d or not parts:
            parts.append("0x%xu" % d)
        if m.segment == X.X86_REG_FS:
            parts.append("c->fs_base")
        elif m.segment == X.X86_REG_GS:
            raise Unsupported("gs segment")
        return " + ".join(parts)

    def read(self, op, size=None):
        size = size or op.size
        if op.type == X.X86_OP_IMM:
            return "0x%xu" % (op.imm & ((1 << (size * 8)) - 1))
        if op.type == X.X86_OP_REG:
            return self.reg_read(op.reg)
        if op.size not in (1, 2, 4):
            raise Unsupported("%d-byte integer operand" % op.size)
        return "rd%d(%s)" % (op.size * 8, self.ea(op))

    def write(self, op, v):
        if op.type == X.X86_OP_REG:
            return self.reg_write(op.reg, v)
        if op.size not in (1, 2, 4):
            raise Unsupported("%d-byte integer operand" % op.size)
        n = op.size * 8
        return "wr%d(%s, (uint%d_t)(%s));" % (n, self.ea(op), n, v)

    # ---- instructions -------------------------------------------------
    def goto(self, t):
        if self.local(t):
            return "goto L_%08x;" % t
        if t in self.entries:
            return "{ f_%08x(c); return; }" % t
        return "{ dispatch(c, 0x%xu); return; }" % t

    def alu(self, ins, m, live):
        dst, src = ins.operands[0], ins.operands[-1]
        n = dst.size * 8
        mask = "0x%xu" % ((1 << n) - 1)
        top = n - 1
        out = ["uint32_t a = %s;" % self.read(dst)]
        if m in ("inc", "dec"):
            out.append("uint32_t b = 1u;")
        elif m == "neg":
            out = ["uint32_t a = 0u;", "uint32_t b = %s;" % self.read(dst)]
        else:
            out.append("uint32_t b = %s;" % self.read(src, dst.size))
        carry = " + c->cf" if m in ("adc", "sbb") else ""
        if m in ("add", "adc", "inc"):
            out.append("uint32_t r = (a + b%s) & %s;" % (carry, mask))
            cf = "(uint8_t)(((uint64_t)a + b%s) >> %d)" % (carry, n)
            of = "(uint8_t)(((~(a ^ b) & (a ^ r)) >> %d) & 1)" % top
        elif m in ("sub", "sbb", "cmp", "dec", "neg"):
            out.append("uint32_t r = (a - b%s) & %s;" % (" - c->cf" if carry else "", mask))
            cf = "(uint64_t)a < (uint64_t)b%s" % carry
            of = "(uint8_t)((((a ^ b) & (a ^ r)) >> %d) & 1)" % top
        else:
            oper = {"and": "&", "test": "&", "or": "|", "xor": "^"}[m]
            out.append("uint32_t r = (a %s b) & %s;" % (oper, mask))
            cf = of = "0"
        if "c" in live and m not in ("inc", "dec"):
            out.append("c->cf = %s;" % cf)
        if "o" in live:
            out.append("c->of = %s;" % of)
        if "z" in live:
            out.append("c->zf = r == 0;")
        if "s" in live:
            out.append("c->sf = (uint8_t)(r >> %d);" % top)
        if "p" in live:
            out.append("c->pf = parity(r);")
        if m not in ("cmp", "test"):
            out.append(self.write(dst, "r"))
        else:
            out.append("(void)r;")
        return out

    def shift(self, ins, m, live):
        dst = ins.operands[0]
        n = dst.size * 8
        mask = "0x%xu" % ((1 << n) - 1)
        cnt = self.read(ins.operands[1], 1) if len(ins.operands) > 1 else "1u"
        out = ["uint32_t a = %s;" % self.read(dst), "uint32_t k = %s & 31u;" % cnt, "if (k) {"]
        if m in ("shl", "sal"):
            out.append("uint32_t r = (uint32_t)((uint64_t)a << k) & %s;" % mask)
            cf = "(uint8_t)((((uint64_t)a << k) >> %d) & 1)" % n
            of = "(uint8_t)((r >> %d) ^ c_)" % (n - 1)
        elif m == "shr":
            out.append("uint32_t r = a >> k;")
            cf = "(uint8_t)((a >> (k - 1)) & 1)"
            of = "(uint8_t)((a >> %d) & 1)" % (n - 1)
        else:
            out.append("int32_t s = (int32_t)(a << %d) >> %d;" % (32 - n, 32 - n))
            out.append("uint32_t r = (uint32_t)(s >> k) & %s;" % mask)
            cf = "(uint8_t)((s >> (k - 1)) & 1)"
            of = "0"
        if live & set("co"):
            out.append("uint8_t c_ = %s; (void)c_;" % cf)
            if "c" in live:
                out.append("c->cf = c_;")
            if "o" in live:
                out.append("c->of = %s;" % of)
        if "z" in live:
            out.append("c->zf = r == 0;")
        if "s" in live:
            out.append("c->sf = (uint8_t)(r >> %d);" % (n - 1))
        if "p" in live:
            out.append("c->pf = parity(r);")
        out.append(self.write(dst, "r"))
        out.append("}")
        return out

    def rotate(self, ins, m, live):
        dst = ins.operands[0]
        n = dst.size * 8
        mask = "0x%xu" % ((1 << n) - 1)
        cnt = self.read(ins.operands[1], 1) if len(ins.operands) > 1 else "1u"
        out = ["uint32_t r = %s;" % self.read(dst), "uint32_t k = %s & 31u;" % cnt,
               "uint32_t i; uint8_t cy = c->cf;", "for (i = 0; i < k; i++) {"]
        if m == "rol":
            out.append("cy = (uint8_t)((r >> %d) & 1); r = ((r << 1) | cy) & %s;" % (n - 1, mask))
        elif m == "ror":
            out.append("cy = (uint8_t)(r & 1); r = (r >> 1) | ((uint32_t)cy << %d);" % (n - 1))
        elif m == "rcl":
            out.append("uint8_t t = (uint8_t)((r >> %d) & 1); r = ((r << 1) | cy) & %s; cy = t;" % (n - 1, mask))
        else:
            out.append("uint8_t t = (uint8_t)(r & 1); r = (r >> 1) | ((uint32_t)cy << %d); cy = t;" % (n - 1))
        out.append("}")
        out.append("if (k) {")
        out.append("c->cf = cy;")
        if m in ("rol", "rcl"):
            out.append("c->of = (uint8_t)((r >> %d) ^ cy);" % (n - 1))
        else:
            out.append("c->of = (uint8_t)(((r >> %d) ^ (r >> %d)) & 1);" % (n - 1, n - 2))
        out.append(self.write(dst, "r"))
        out.append("}")
        return out

    def muldiv(self, ins, m, live):
        ops = ins.operands
        signed = m in ("imul", "idiv")
        if m == "imul" and len(ops) > 1:
            dst = ops[0]
            a, b = (ops[0], ops[1]) if len(ops) == 2 else (ops[1], ops[2])
            st = "int%d_t" % (dst.size * 8)
            out = ["int64_t p = (int64_t)(%s)%s * (int64_t)(%s)%s;" % (
                st, self.read(a, dst.size), st, self.read(b, dst.size))]
            if live & set("co"):
                out.append("c->cf = c->of = p != (int64_t)(%s)p;" % st)
            out.append(self.write(dst, "(uint32_t)p"))
            return out
        src = ops[0]
        n = src.size * 8
        s = self.read(src)
        if m in ("mul", "imul"):
            t = "int%d_t" % n if signed else "uint%d_t" % n
            w = "int64_t" if signed else "uint64_t"
            out = ["%s p = (%s)(%s)c->r[0] * (%s)(%s)(%s);" % (w, w, t, w, t, s)]
            if n == 8:
                out.append("c->r[0] = (c->r[0] & 0xffff0000u) | ((uint32_t)p & 0xffffu);")
            elif n == 16:
                out.append("c->r[0] = (c->r[0] & 0xffff0000u) | ((uint32_t)p & 0xffffu);")
                out.append("c->r[2] = (c->r[2] & 0xffff0000u) | (((uint32_t)p >> 16) & 0xffffu);")
            else:
                out.append("c->r[0] = (uint32_t)p; c->r[2] = (uint32_t)((uint64_t)p >> 32);")
            out.append("c->cf = c->of = p != (%s)(%s)p;" % (w, t))
            return out
        trap = 'x86_trap(c, 0x%xu, "divide error");' % ins.address
        w = "int64_t" if signed else "uint64_t"
        if n == 32:
            num = "(%s)(((uint64_t)c->r[2] << 32) | c->r[0])" % w
            if signed:
                small = "c->r[2] == (uint32_t)((int32_t)c->r[0] >> 31) && e != 0xffffffffu"
                fast = "int32_t n = (int32_t)c->r[0], q = n / (int32_t)e; c->r[2] = (uint32_t)(n - q * (int32_t)e); c->r[0] = (uint32_t)q;"
            else:
                small = "c->r[2] == 0u"
                fast = "uint32_t n = c->r[0], q = n / e; c->r[2] = n - q * e; c->r[0] = q;"
            return ["uint32_t e = %s;" % s, "if (e == 0) %s" % trap, "else if (%s) { %s }" % (small, fast),
                    "else { %s num = %s, d = (%s)(%s)e, q = num / d, rem = num %% d;" % (
                        w, num, w, "int32_t" if signed else "uint32_t"),
                    "c->r[0] = (uint32_t)q; c->r[2] = (uint32_t)rem; }"]
        elif n == 16:
            num = "(%s)(%sint32_t)((c->r[2] << 16) | (c->r[0] & 0xffffu))" % (w, "" if signed else "u")
        else:
            num = "(%s)(%sint16_t)c->r[0]" % (w, "" if signed else "u")
        t = "int%d_t" % n if signed else "uint%d_t" % n
        out = ["%s num = %s;" % (w, num), "%s d = (%s)(%s)(%s);" % (w, w, t, s),
               "if (d == 0) %s" % trap,
               "else {",
               "%s q = num / d, rem = num %% d;" % w]
        if n == 32:
            out.append("c->r[0] = (uint32_t)q; c->r[2] = (uint32_t)rem;")
        elif n == 16:
            out.append("c->r[0] = (c->r[0] & 0xffff0000u) | ((uint32_t)q & 0xffffu);")
            out.append("c->r[2] = (c->r[2] & 0xffff0000u) | ((uint32_t)rem & 0xffffu);")
        else:
            out.append("c->r[0] = (c->r[0] & 0xffff0000u) | ((uint32_t)q & 0xffu) | (((uint32_t)rem & 0xffu) << 8);")
        out.append("}")
        return out

    def x87(self, ins):
        """Decoded from the raw opcode: exact, unlike operand order in disassembly text."""
        b = ins.bytes
        i = 0
        while b[i] in (0x26, 0x2E, 0x36, 0x3E, 0x64, 0x65, 0x66, 0x67):
            i += 1
        op, modrm = b[i], b[i + 1]
        reg, rm = (modrm >> 3) & 7, modrm & 7
        bad = Unsupported("x87 %02x %02x" % (op, modrm))
        arith = ["ST(0) += v;", "ST(0) *= v;", "fcompare(c, ST(0), v);",
                 "fcompare(c, ST(0), v); fpop(c);", "ST(0) -= v;", "ST(0) = v - ST(0);",
                 "ST(0) /= v;", "ST(0) = v / ST(0);"]
        if modrm < 0xC0:
            mem = [o for o in ins.operands if o.type == X.X86_OP_MEM]
            a = self.ea(mem[0])
            if op in (0xD8, 0xDA, 0xDC, 0xDE):
                v = {0xD8: "rdf32(%s)", 0xDC: "rdf64(%s)", 0xDA: "(int32_t)rd32(%s)",
                     0xDE: "(int16_t)rd16(%s)"}[op] % a
                return ["double v = %s;" % v, arith[reg]]
            table = {
                (0xD9, 0): "fpush(c, rdf32({a}));",
                (0xD9, 2): "wrf32({a}, (float)ST(0));",
                (0xD9, 3): "wrf32({a}, (float)ST(0)); fpop(c);",
                (0xD9, 5): "c->fcw = rd16({a});",
                (0xD9, 7): "wr16({a}, c->fcw);",
                (0xDB, 0): "fpush(c, (int32_t)rd32({a}));",
                (0xDB, 2): "wr32({a}, fist32(c, ST(0)));",
                (0xDB, 3): "wr32({a}, fist32(c, ST(0))); fpop(c);",
                (0xDB, 5): "fpush(c, fld80({a}));",
                (0xDB, 7): "fst80({a}, ST(0)); fpop(c);",
                (0xDD, 0): "fpush(c, rdf64({a}));",
                (0xDD, 2): "wrf64({a}, ST(0));",
                (0xDD, 3): "wrf64({a}, ST(0)); fpop(c);",
                (0xDD, 7): "wr16({a}, fstatus(c));",
                (0xDF, 0): "fpush(c, (int16_t)rd16({a}));",
                (0xDF, 2): "wr16({a}, fist16(c, ST(0)));",
                (0xDF, 3): "wr16({a}, fist16(c, ST(0))); fpop(c);",
                (0xDF, 5): "fpush(c, (double)(int64_t)rd64({a}));",
                (0xDF, 7): "wr64({a}, fist64(c, ST(0))); fpop(c);",
            }
            if (op, reg) not in table:
                raise bad
            return [table[op, reg].format(a=a)]
        sti = "ST(%d)" % rm
        if op == 0xD8:
            return ["double v = %s;" % sti, arith[reg]]
        if op == 0xD9:
            if reg == 0:
                return ["double v = %s; fpush(c, v);" % sti]
            if reg == 1:
                return ["double v = ST(0); ST(0) = %s; %s = v;" % (sti, sti)]
            one = {
                0xD0: "", 0xE0: "ST(0) = -ST(0);", 0xE1: "ST(0) = fabs(ST(0));",
                0xE4: "fcompare(c, ST(0), 0.0);", 0xE8: "fpush(c, 1.0);",
                0xE9: "fpush(c, 3.321928094887362);", 0xEA: "fpush(c, 1.4426950408889634);",
                0xEB: "fpush(c, 3.141592653589793);", 0xEC: "fpush(c, 0.30102999566398120);",
                0xED: "fpush(c, 0.69314718055994531);", 0xEE: "fpush(c, 0.0);",
                0xF0: "ST(0) = expm1(ST(0) * 0.69314718055994531);",
                0xF1: "ST(1) = ST(1) * log2(ST(0)); fpop(c);",
                0xF2: "if (trig_range(c, ST(0))) { ST(0) = tan(ST(0)); fpush(c, 1.0); }",
                0xF3: "ST(1) = atan2(ST(1), ST(0)); fpop(c);",
                0xF8: "ST(0) = fmod(ST(0), ST(1)); c->fsw &= ~0x400;",
                0xF9: "ST(1) = ST(1) * log2(ST(0) + 1.0); fpop(c);",
                0xFA: "ST(0) = sqrt(ST(0));",
                0xFB: "if (trig_range(c, ST(0))) { double v = ST(0); ST(0) = sin(v); fpush(c, cos(v)); }",
                0xFC: "ST(0) = fround(c, ST(0));",
                0xFD: "ST(0) = ldexp(ST(0), (int)trunc(ST(1)));",
                0xFE: "if (trig_range(c, ST(0))) ST(0) = sin(ST(0));",
                0xFF: "if (trig_range(c, ST(0))) ST(0) = cos(ST(0));",
            }
            if modrm not in one:
                raise bad
            return [one[modrm]]
        if op == 0xDA and modrm == 0xE9:
            return ["fcompare(c, ST(0), ST(1)); fpop(c); fpop(c);"]
        if op == 0xDB and modrm == 0xE2:
            return []
        if op == 0xDB and modrm == 0xE3:
            return ["c->fcw = 0x37f; c->fsw = 0; c->top = 0;"]
        if op in (0xDC, 0xDE):
            pop = " fpop(c);" if op == 0xDE else ""
            if op == 0xDE and modrm == 0xD9:
                return ["fcompare(c, ST(0), ST(1)); fpop(c); fpop(c);"]
            body = {0: "{d} += ST(0);", 1: "{d} *= ST(0);", 4: "{d} = ST(0) - {d};",
                    5: "{d} -= ST(0);", 6: "{d} = ST(0) / {d};", 7: "{d} /= ST(0);"}
            if reg not in body:
                raise bad
            return [body[reg].format(d=sti) + pop]
        if op == 0xDD:
            t = {0: "", 2: "%s = ST(0);" % sti, 3: "%s = ST(0); fpop(c);" % sti,
                 4: "fcompare(c, ST(0), %s);" % sti, 5: "fcompare(c, ST(0), %s); fpop(c);" % sti}
            if reg not in t:
                raise bad
            return [t[reg]]
        if op == 0xDF and modrm == 0xE0:
            return ["c->r[0] = (c->r[0] & 0xffff0000u) | fstatus(c);"]
        raise bad

    def insn(self, ins, live):
        m = ins.mnemonic
        if m.startswith("lock "):
            m = m[5:]
        ops = ins.operands
        va, nxt = ins.address, ins.address + ins.size
        parts = m.split()
        base = parts[-1]

        first = next(x for x in ins.bytes if x not in (0x26, 0x2E, 0x36, 0x3E, 0x64, 0x65, 0x66, 0x67))
        if 0xD8 <= first <= 0xDF:
            return self.x87(ins)
        if base in ("movsb", "movsw", "movsd", "stosb", "stosw", "stosd", "lodsb", "lodsw",
                    "lodsd", "scasb", "scasw", "scasd", "cmpsb", "cmpsw", "cmpsd"):
            rep = 0
            if len(parts) == 2:
                rep = 2 if parts[0] == "repne" else 1
                if base[:4] not in ("scas", "cmps"):
                    rep = 1
            size = {"b": 1, "w": 2, "d": 4}[base[-1]]
            return ["x86_%s(c, %d, %d);" % (base[:4], size, rep)]
        if m == "mov":
            return [self.write(ops[0], self.read(ops[1], ops[0].size))]
        if m in ("add", "adc", "sub", "sbb", "cmp", "and", "or", "xor", "test", "inc", "dec", "neg"):
            return self.alu(ins, m, live)
        if m == "not":
            return [self.write(ops[0], "~(%s)" % self.read(ops[0]))]
        if m in ("shl", "sal", "shr", "sar"):
            return self.shift(ins, m, live)
        if m in ("rol", "ror", "rcl", "rcr"):
            return self.rotate(ins, m, live)
        if m in ("mul", "imul", "div", "idiv"):
            return self.muldiv(ins, m, live)
        if m in ("shld", "shrd"):
            if ops[0].size != 4:
                raise Unsupported(m + " 16-bit")
            out = ["uint32_t a = %s, b = %s, k = %s & 31u;" % (
                self.read(ops[0]), self.read(ops[1]), self.read(ops[2], 1)), "if (k) {"]
            if m == "shld":
                out.append("uint32_t r = (a << k) | (b >> (32 - k)); uint8_t cy = (a >> (32 - k)) & 1;")
            else:
                out.append("uint32_t r = (a >> k) | (b << (32 - k)); uint8_t cy = (a >> (k - 1)) & 1;")
            out += ["c->cf = cy; c->zf = r == 0; c->sf = (uint8_t)(r >> 31); c->pf = parity(r);",
                    "c->of = (uint8_t)((a ^ r) >> 31);", self.write(ops[0], "r"), "}"]
            return out
        if m == "lea":
            seg = ops[1].mem.segment
            if seg == X.X86_REG_FS:
                raise Unsupported("lea fs")
            return [self.write(ops[0], self.ea(ops[1]))]
        if m in ("movzx", "movsx"):
            v = self.read(ops[1])
            if m == "movsx":
                v = "(uint32_t)(int32_t)(int%d_t)%s" % (ops[1].size * 8, v)
            return [self.write(ops[0], v)]
        if m == "xchg":
            return ["uint32_t a = %s, b = %s;" % (self.read(ops[0]), self.read(ops[1])),
                    self.write(ops[0], "b"), self.write(ops[1], "a")]
        if m == "push":
            if ops[0].size == 2 and ops[0].type != X.X86_OP_IMM:
                raise Unsupported("push 16-bit")
            return ["uint32_t v = %s; push32(c, v);" % self.read(ops[0], 4)]
        if m == "pop":
            if ops[0].size != 4:
                raise Unsupported("pop 16-bit")
            return ["uint32_t v = pop32(c);", self.write(ops[0], "v")]
        if m == "pushal":
            return ["uint32_t sp = c->r[4];"] + ["push32(c, %s);" % (
                "sp" if i == 4 else "c->r[%d]" % i) for i in range(8)]
        if m == "popal":
            return ["c->r[7] = pop32(c); c->r[6] = pop32(c); c->r[5] = pop32(c); c->r[4] += 4;",
                    "c->r[3] = pop32(c); c->r[2] = pop32(c); c->r[1] = pop32(c); c->r[0] = pop32(c);"]
        if m == "pushfd":
            return ["push32(c, 0x202u | c->cf | (c->pf << 2) | (c->zf << 6) | (c->sf << 7) | (c->df << 10) | (c->of << 11));"]
        if m == "popfd":
            return ["uint32_t v = pop32(c);",
                    "c->cf = v & 1; c->pf = (v >> 2) & 1; c->zf = (v >> 6) & 1;",
                    "c->sf = (v >> 7) & 1; c->df = (v >> 10) & 1; c->of = (v >> 11) & 1;"]
        if m == "sahf":
            return ["uint32_t h = c->r[0] >> 8;",
                    "c->cf = h & 1; c->pf = (h >> 2) & 1; c->zf = (h >> 6) & 1; c->sf = (h >> 7) & 1;"]
        if m == "leave":
            return ["c->r[4] = c->r[5]; c->r[5] = pop32(c);"]
        if m == "cdq":
            return ["c->r[2] = (uint32_t)((int32_t)c->r[0] >> 31);"]
        if m == "cwde":
            return ["c->r[0] = (uint32_t)(int32_t)(int16_t)c->r[0];"]
        if m == "cbw":
            return ["c->r[0] = (c->r[0] & 0xffff0000u) | (uint16_t)(int16_t)(int8_t)c->r[0];"]
        if m == "cwd":
            return ["c->r[2] = (c->r[2] & 0xffff0000u) | ((c->r[0] & 0x8000u) ? 0xffffu : 0u);"]
        if m in ("bt", "bts", "btr", "btc"):
            change = {"bts": "a | bit", "btr": "a & ~bit", "btc": "a ^ bit"}.get(m)
            if ops[0].type == X.X86_OP_REG:
                out = ["uint32_t a = %s, k = %s & %du;" % (
                    self.read(ops[0]), self.read(ops[1], 1), ops[0].size * 8 - 1)]
                out += ["uint32_t bit = 1u << k;", "c->cf = (a & bit) != 0;"]
                if change:
                    out.append(self.write(ops[0], change))
                return out
            if ops[0].size != 4:
                raise Unsupported(m + " narrow memory")
            # a register bit index can reach outside the addressed dword (bit string)
            if ops[1].type == X.X86_OP_REG:
                out = ["int32_t n = (int32_t)%s;" % self.read(ops[1]),
                       "uint32_t ea = %s + (uint32_t)((n >> 5) * 4);" % self.ea(ops[0])]
            else:
                out = ["int32_t n = %s;" % self.read(ops[1], 1), "uint32_t ea = %s;" % self.ea(ops[0])]
            out += ["uint32_t a = rd32(ea), bit = 1u << (n & 31);", "c->cf = (a & bit) != 0;"]
            if change:
                out.append("wr32(ea, %s);" % change)
            return out
        if m.startswith("set") and condition(m[3:]):
            return [self.write(ops[0], condition(m[3:])[0])]
        if m in ("nop", "wait"):
            return []
        if m == "cld":
            return ["c->df = 0;"]
        if m == "std":
            return ["c->df = 1;"]
        if m == "cpuid":
            return ["x86_cpuid(c);"]
        if m == "rdtsc":
            return ["x86_rdtsc(c);"]
        if m.startswith("loop"):
            cond = {"loop": "", "loope": " && c->zf", "loopne": " && !c->zf"}[m]
            return ["if (--c->r[1] != 0%s) %s" % (cond, self.goto(ops[0].imm & 0xFFFFFFFF))]
        if m == "jecxz":
            return ["if (c->r[1] == 0) %s" % self.goto(ops[0].imm & 0xFFFFFFFF)]
        if m == "jmp":
            op = ops[0]
            if op.type == X.X86_OP_IMM:
                return [self.goto(op.imm & 0xFFFFFFFF)]
            out = ["uint32_t t = %s;" % self.read(op)]
            table = self.f.tables.get(va)
            if table:
                out.append("switch (t) {")
                for t in sorted(set(table)):
                    out.append("case 0x%xu: %s" % (t, self.goto(t)))
                out.append("default: break; }")
            out.append("dispatch(c, t); return;")
            return out
        if m.startswith("j") and condition(m[1:]):
            return ["if (%s) %s" % (condition(m[1:])[0], self.goto(ops[0].imm & 0xFFFFFFFF))]
        if m == "call":
            op = ops[0]
            if op.type == X.X86_OP_IMM:
                t = op.imm & 0xFFFFFFFF
                call = "f_%08x(c);" % t if t in self.entries else "dispatch(c, 0x%xu);" % t
                return ["push32(c, 0x%xu); %s" % (nxt, call)]
            return ["uint32_t t = %s;" % self.read(op), "push32(c, 0x%xu); dispatch(c, t);" % nxt]
        if m == "ret":
            extra = ops[0].imm if ops else 0
            return ["c->r[4] += %du; return;" % (4 + extra)]
        raise Unsupported(m)

    def inlinable(self, depth=0):
        """Small, no calls except to functions that are themselves inlinable, no jumps out, nothing special."""
        e = self.f.entry
        if e in INLINABLE:
            return INLINABLE[e]
        INLINABLE[e] = False
        order = self.body()
        if len(order) > INLINE_LIMIT or self.f.tables or order[0] != e:
            return False
        for a in order:
            ins = self.f.insns[a]
            if a in PATCHES or a in HOOKS or a in POOL_RESETS or a in WHOLE or a in TIMED:
                return False
            m = ins.mnemonic.split()[-1]
            if m[:4] in ("movs", "stos", "lods", "scas", "cmps") and m not in ("movsx",) or m in (
                    "div", "idiv", "cpuid", "rdtsc", "pushfd", "popfd", "int3", "hlt", "leave") or m.startswith("loop"):
                return False
            jump = X.X86_GRP_JUMP in ins.groups
            if (jump or X.X86_GRP_CALL in ins.groups) and ins.operands[0].type != X.X86_OP_IMM:
                return False
            if jump and not self.local(ins.operands[0].imm & 0xFFFFFFFF):
                return False
            if X.X86_GRP_CALL in ins.groups:
                t = ins.operands[0].imm & 0xFFFFFFFF
                if depth > 2 or t not in self.funcs or not self.sub(t).inlinable(depth + 1):
                    return False
            end = m in ("jmp", "ret")
            if not end and not self.local(a + ins.size):
                return False
            try:
                self.insn(ins, ALL)
            except Unsupported:
                return False
        INLINABLE[e] = True
        return True

    def sub(self, t):
        fe = FuncEmitter(self.ana, self.funcs[t], self.entries)
        fe.funcs = self.funcs
        return fe

    def inline(self, call, nxt):
        """The steps and jump targets of a call to an inlinable function, copied in place."""
        global copies
        copies += 1
        tag = "_%d" % copies
        code, targets = self.sub(call).steps()
        out = [(None, ["push32(c, 0x%xu);" % nxt])]
        marks = set()
        end = "E%s" % tag
        for a, lines in code:
            lines = [re.sub(r"\bL_([0-9a-f]{8}\b)", r"L_\1" + tag, l) for l in lines]
            if lines and lines[-1].endswith("return;"):
                lines[-1] = lines[-1][:-7] + "goto %s;" % end
            key = a if isinstance(a, str) else "%08x%s" % (a, tag) if a else None
            if a in targets:
                marks.add(key)
            out.append((key, lines))
        if out[-1][1] and out[-1][1][-1].endswith("goto %s;" % end):      # falls through to the end
            out[-1][1][-1] = out[-1][1][-1][:-len("goto %s;" % end)].rstrip()
        if any("goto %s;" % end in l for _, ls in out for l in ls):
            marks.add(end)
            out.append((end, []))
        return out, marks

    def emit(self):
        code, targets = self.steps()
        return self.assemble(code, targets)

    def steps(self):
        order = self.body()
        live = self.liveness(order)
        targets = set()
        for a in order:
            ins = self.f.insns[a]
            succ = self.successors(ins)
            jumps = X.X86_GRP_JUMP in ins.groups or ins.mnemonic.startswith("loop")
            targets.update(s for s in succ if jumps or s != a + ins.size)
        code = []
        for i, a in enumerate(order):
            ins = self.f.insns[a]
            if a in WHOLE:
                return [(a, WHOLE[a][:1])] + [(None, [l]) for l in WHOLE[a][1:]], set()
            if ins.mnemonic == "call" and a not in PATCHES and a not in HOOKS and ins.operands[0].type == X.X86_OP_IMM:
                t = ins.operands[0].imm & 0xFFFFFFFF
                if t in self.funcs and self.local(a + ins.size) and self.sub(t).inlinable():
                    got, marks = self.inline(t, a + ins.size)
                    got[0] = (a, got[0][1])
                    code += got
                    targets |= marks
                    if i + 1 == len(order) or order[i + 1] != a + ins.size:
                        targets.add(a + ins.size)
                        code.append((None, [self.goto(a + ins.size)]))
                    continue
            try:
                lines = [PATCHES[a]] if a in PATCHES else self.insn(ins, live[a])
                if a in HOOKS:
                    lines = [HOOKS[a]] + list(lines)
                if a in POOL_RESETS:
                    lines = ["extern void pool_forget(uint32_t pool); pool_forget(c->r[1]);"] + list(lines)
            except Unsupported as e:
                self.traps[str(e)] += 1
                lines = ['x86_trap(c, 0x%xu, "%s %s");' % (a, ins.mnemonic, ins.op_str)]
            code.append((a, lines))
            nxt = a + ins.size
            ends = ins.id == X.X86_INS_JMP or X.X86_GRP_RET in ins.groups or \
                ins.id in (X.X86_INS_INT3, X.X86_INS_HLT, X.X86_INS_IRETD)
            if not ends and (i + 1 == len(order) or order[i + 1] != nxt):
                if self.local(nxt):
                    targets.add(nxt)
                code.append((None, [self.goto(nxt)]))      # its own step: x87 values are written back before it
        if order and order[0] != self.f.entry:
            targets.add(self.f.entry)
            code.insert(0, (None, ["goto L_%08x;" % self.f.entry]))
        return code, targets

    def assemble(self, code, targets):
        body = []
        fp = FloatStack()
        for a, lines in code:
            if a in targets:
                if fp.known:
                    body.append("    " + " ".join(fp.flush()))
                fp.reset()
                body.append("%s:;" % (a if isinstance(a, str) and a[0] == "E" else "L_" + a if isinstance(a, str) else "L_%08x" % a))
            text = " ".join(lines)
            calls = CALL.search(text) or CHECK.search(text)
            leaves = calls or "goto " in text or "return;" in text
            if leaves and fp.known:
                body.append("    " + " ".join(fp.flush()))
            lines = fp.run(lines)
            if calls:
                fp.reset()
            if lines:
                body.append("    { " + "\n      ".join(lines) + " }")
        return self.finish(body)

    def finish(self, body):
        """Registers and flags become local variables, written back around calls and returns."""
        text = "\n".join(body)
        text = CHECK.sub(r"{ int stop_; SYNC \1(c); LOAD if (stop_) return; }".replace(r"\1(c)", r"stop_ = \1(c)"), text)
        flags = "x86_scas" in text or "x86_cmps" in text

        def call(m):
            f, ret = m.group(1), m.group(2)
            if ret:
                return "{ SYNC %s; RETURN; }" % f
            if f.startswith(("x86_scas", "x86_cmps")):
                return "{ SYNC SYNCF %s; LOAD LOADF }" % f
            return "{ SYNC %s; LOAD }" % f
        text = CALL.sub(call, text)
        text = re.sub(r"\breturn;", "{ SYNC RETURN; }", text)
        text = text.replace("pool_forget(c->r[1])", "pool_forget(r1)")
        text = re.sub(r"\bpush32\(c, ", "PUSH(", text).replace("pop32(c)", "POP()")
        text = re.sub(r"c->r\[(\d)\]", r"r\1", text)
        text = re.sub(r"c->(cf|zf|sf|of|pf)\b", r"\1", text)
        stack = "PUSH(" in text or "POP()" in text
        used = {int(k) for k in re.findall(r"\br([0-7])\b", text)} | ({4} if stack else set())
        written = {int(k) for k in re.findall(r"\br([0-7]) [-+]?= ", text)} | {int(k) for k in re.findall(r"--r([0-7])\b", text)}
        written |= {4} if stack else set()
        fused = [f for f in FLAGS if flags or re.search(r"\b%s\b" % f, text)]
        macro = {
            "SYNCF": " ".join("c->%s = %s;" % (f, f) for f in fused),
            "LOADF": " ".join("%s = c->%s;" % (f, f) for f in fused),
            "SYNC": " ".join("c->r[%d] = r%d;" % (k, k) for k in sorted(written)),
            "LOAD": " ".join("r%d = c->r[%d];" % (k, k) for k in sorted(used)),
            "RETURN": "return",
        }
        text = re.sub(r"\b(SYNCF|LOADF|SYNC|LOAD|RETURN)\b", lambda m: macro[m.group(1)], text)
        out = ["void f_%08x(CPU *c)" % self.f.entry, "{"]
        timed, marked = self.f.entry in TIMED, len(self.f.insns) >= MARK_LIMIT
        if timed or marked:
            k = list(TIMED).index(self.f.entry) if timed else 0
            out = ["static void t_%08x(CPU *c);" % self.f.entry, *out]
            if marked: out.append("    uint32_t was = g_where; g_where = 0x%xu;" % self.f.entry)
            if timed: out.append("    extern uint32_t g_stage_us[]; uint32_t t = stage_clock();")
            out.append("    t_%08x(c);" % self.f.entry)
            if timed: out.append("    g_stage_us[%d] += stage_clock() - t;" % k)
            if marked: out.append("    g_where = was;")
            out += ["}", "static void t_%08x(CPU *c)" % self.f.entry, "{"]
        if re.search(r"\b(rd|wr)f?\d+\(|PUSH\(|POP\(", text):
            out.append("    const uintptr_t D = g_delta;")
        if used:
            out.append("    uint32_t " + ", ".join("r%d = c->r[%d]" % (k, k) for k in sorted(used)) + ";")
        if fused:
            out.append("    uint8_t " + ", ".join("%s = 0" % f for f in fused) + ";")
        fregs = sorted(set(re.findall(r"\bx([0-7])\b", text)))
        if fregs:
            out.append("    double " + ", ".join("x%s = 0" % k for k in fregs) + ";")
        if re.search(r"\bT\b", text):
            out.append("    int T;")
        return "\n".join(out) + "\n" + text + "\n}\n"


def write_if_changed(path, text):
    if os.path.exists(path):
        with open(path) as f:
            if f.read() == text:
                return
    with open(path, "w") as f:
        f.write(text)


def main(exe, outdir, per_file=160):
    img = Image(exe)
    ana = Analyzer(img)
    funcs = ana.run()
    entries = set(funcs)
    os.makedirs(outdir, exist_ok=True)
    order = sorted(entries)
    traps, trapped_funcs = Counter(), set()
    chunks = []
    for n in range(0, len(order), per_file):
        chunk = ['#include "funcs.h"\n']
        for e in order[n:n + per_file]:
            fe = FuncEmitter(ana, funcs[e], entries)
            fe.funcs = funcs
            chunk.append(fe.emit())
            if fe.traps:
                traps.update(fe.traps)
                trapped_funcs.add(e)
        name = "code_%03d.c" % (n // per_file)
        chunks.append(name)
        write_if_changed(os.path.join(outdir, name), "\n".join(chunk))
    with open(os.path.join(outdir, "funcs.h"), "w") as f:
        f.write('#pragma once\n#include "cpu.h"\n#include "gen.h"\n')
        f.writelines("void f_%08x(CPU *c);\n" % e for e in order)
    with open(os.path.join(outdir, "table.c"), "w") as f:
        f.write('#include "funcs.h"\nconst uint32_t g_func_addr[] = {\n')
        f.writelines("0x%xu,\n" % e for e in order)
        f.write("};\nconst GuestFn g_func_ptr[] = {\n")
        f.writelines("f_%08x,\n" % e for e in order)
        f.write("};\nconst unsigned g_func_count = %du;\n" % len(order))
    with open(os.path.join(outdir, "stages.c"), "w") as f:
        f.write("#include <stdint.h>\nuint32_t g_stage_us[%d];\nconst char *const g_stage_name[] = {%s, 0};\n" % (
            len(TIMED), ", ".join('"%s"' % n for n in TIMED.values())))
    with open(os.path.join(outdir, "trapped.txt"), "w") as f:
        f.writelines("%08x\n" % e for e in sorted(trapped_funcs))
    print("functions: %d  files: %d  copied into callers: %d functions, %d places" % (
        len(order), len(chunks), sum(INLINABLE.values()), copies))
    print("functions containing an untranslated instruction: %d" % len(trapped_funcs))
    print("untranslated instructions:", sum(traps.values()))
    for k, v in traps.most_common(30):
        print("   %5d  %s" % (v, k))


if __name__ == "__main__":
    main(sys.argv[1], sys.argv[2])
