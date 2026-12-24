"""Build the differential harness with MSVC (x86) and run it in parallel shards."""
import collections
import glob
import os
import subprocess
import sys
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, ROOT)
from analyze import Analyzer, Image          # noqa: E402
from emit import FuncEmitter                 # noqa: E402

EXE = os.path.join(os.environ.get("SUMMONER_GAME", os.path.join(ROOT, "game")), "Sum.exe")
OUT = os.path.join(ROOT, "build", "test")
VCVARS = os.environ.get("VCVARSALL", r"C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvarsall.bat")
SKIP = ("call", "int", "int1", "int3", "in", "out", "cpuid", "rdtsc", "hlt", "cli", "sti",
        "insb", "insd", "outsb", "outsd", "iretd", "retf", "les", "lds", "rdmsr", "std")


def candidates():
    img = Image(EXE)
    ana = Analyzer(img)
    funcs = ana.run()
    entries = set(funcs)
    out = []
    for e in sorted(entries):
        fe = FuncEmitter(ana, funcs[e], entries)
        fe.funcs = funcs
        body = [funcs[e].insns[a] for a in fe.body()]
        fe.emit()
        if fe.traps or not any(i.mnemonic == "ret" for i in body):
            continue
        # calls are fine when the callee is copied in: then nothing outside the function is needed
        if any((i.mnemonic in SKIP and not (i.mnemonic == "call" and i.op_str.startswith("0x")
                                            and int(i.op_str, 16) in funcs and fe.sub(int(i.op_str, 16)).inlinable()))
               or "fs:" in i.op_str or "gs:" in i.op_str for i in body):
            continue
        if any(i.mnemonic.startswith("j") and i.op_str.startswith("0x") and not fe.local(int(i.op_str, 16))
               for i in body):
            continue
        if any(i.mnemonic == "jmp" and not i.op_str.startswith("0x") and i.address not in funcs[e].tables
               for i in body):
            continue
        out.append((e, len(body)))
    return img, out, len(entries)


def build(img, cands):
    os.makedirs(OUT, exist_ok=True)
    open(os.path.join(OUT, "image.bin"), "wb").write(img.mem)
    header = os.path.join(OUT, "candidates.h")
    old = open(header).read() if os.path.exists(header) else None
    stamp = os.path.getmtime(header) if old is not None else None
    with open(header, "w") as f:
        f.write("static const struct { uint32_t va; GuestFn fn; } candidates[] = {\n")
        f.writelines("{0x%xu, f_%08x},\n" % (e, e) for e, _ in cands)
        f.write("};\n#define CANDIDATE_COUNT %d\n" % len(cands))
    if old == open(header).read():
        os.utime(header, (stamp, stamp))
    headers = [os.path.join(ROOT, "runtime", "cpu.h"), os.path.join(OUT, "candidates.h")]
    srcs = [os.path.join(HERE, "harness.c")] + glob.glob(os.path.join(ROOT, "gen", "*.c")) + \
        glob.glob(os.path.join(ROOT, "runtime", "*.c"))
    objs = [os.path.join(OUT, os.path.basename(s)[:-2] + ".obj") for s in srcs]

    def stale(src, obj):
        deps = [src, headers[0], os.path.join(ROOT, "runtime", "gen.h")] + ([headers[1]] if src.endswith("harness.c") else [])
        return not os.path.exists(obj) or os.path.getmtime(obj) < max(map(os.path.getmtime, deps))

    todo = [s for s, o in zip(srcs, objs) if stale(s, o)]
    rsp = os.path.join(OUT, "cl.rsp")
    with open(rsp, "w") as f:
        f.write('/nologo /O1 /Oi /MP10 /wd4244 /wd4018 /wd4146 /I "%s" /I "%s" /I "%s"\n' % (
            os.path.join(ROOT, "runtime"), os.path.join(ROOT, "gen"), OUT))
        f.write("/c\n")
        f.writelines('"%s"\n' % s for s in todo)
    with open(os.path.join(OUT, "link.rsp"), "w") as f:
        f.writelines('"%s"\n' % o for o in objs)
        f.write("/nologo /OUT:harness.exe /BASE:0x20000000 /DYNAMICBASE:NO /FIXED /NXCOMPAT:NO\n")
    bat = os.path.join(OUT, "build.bat")
    with open(bat, "w") as f:
        f.write('@call "%s" x64_x86 >nul\n' % VCVARS)
        if todo:
            f.write("@cl @cl.rsp || exit /b 1\n")
        f.write("@link @link.rsp\n")
    t = time.time()
    p = subprocess.run(["cmd", "/c", bat], cwd=OUT, capture_output=True, text=True)
    if p.returncode:
        print("\n".join(l for l in p.stdout.splitlines() if "error" in l)[:3000])
        sys.exit("harness build failed")
    print("harness built in %.0fs" % (time.time() - t))


def shard(first, step, count, results):
    exe = os.path.join(OUT, "harness.exe")
    k = first
    while k < count:
        p = subprocess.Popen([exe, os.path.join(OUT, "image.bin"), str(k), str(step)],
                             stdout=subprocess.PIPE, text=True, cwd=OUT)
        timer = threading.Timer(600, p.kill)
        timer.start()
        current, done = None, False
        for line in p.stdout:
            w = line.split()
            if not w:
                continue
            if w[0] == "AT":
                current = (int(w[1]), w[2])
            elif w[0] == "DONE":
                done = True
            elif w[0] in ("PASS", "FAIL", "UNTESTED"):
                results[w[1]] = (w[0], line.strip())
                current = None
            elif w[0] == "NOBASE":
                print("could not map the game image:", line.strip())
                return
        p.wait()
        timer.cancel()
        if done or current is None:
            return
        results[current[1]] = ("CRASH", "CRASH " + current[1])
        k = current[0] + step


def main():
    img, cands, total = candidates()
    print("self-contained functions: %d of %d" % (len(cands), total))
    build(img, cands)
    results, n = {}, 8
    threads = [threading.Thread(target=shard, args=(i, n, len(cands), results)) for i in range(n)]
    t = time.time()
    for x in threads:
        x.start()
    for x in threads:
        x.join()
    print("ran in %.0fs" % (time.time() - t))
    tally = collections.Counter(r[0] for r in results.values())
    print(dict(tally))
    bad = [r[1] for r in results.values() if r[0] in ("FAIL", "CRASH")]
    open(os.path.join(OUT, "failures.txt"), "w").write("\n".join(sorted(bad)))
    kinds = collections.Counter(b.split(":")[0].split(" ", 2)[-1] for b in bad)
    print(kinds.most_common(10))
    print("\n".join(sorted(bad)[:25]))


if __name__ == "__main__":
    main()
