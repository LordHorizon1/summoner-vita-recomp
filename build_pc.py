"""Build (incrementally) and run the headless PC host of the recompiled game."""
import glob
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, "build", "pc")
GAME = os.environ.get("SUMMONER_GAME", os.path.join(HERE, "game"))
VCVARS = os.environ.get("VCVARSALL", r"C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvarsall.bat")


def build():
    os.makedirs(OUT, exist_ok=True)
    srcs = [s for d in ("gen", "runtime", "loader") for s in glob.glob(os.path.join(HERE, d, "*.c"))
            if not s.endswith(("host_vita.c", "gl_vita.c"))]
    headers = glob.glob(os.path.join(HERE, "runtime", "*.h")) + glob.glob(os.path.join(HERE, "loader", "*.h"))
    objs = [os.path.join(OUT, os.path.basename(s)[:-2] + ".obj") for s in srcs]
    newest_header = max(map(os.path.getmtime, headers))

    def stale(src, obj):
        if not os.path.exists(obj):
            return True
        t = os.path.getmtime(obj)
        # generated files only depend on the runtime header
        dep = max(os.path.getmtime(os.path.join(HERE, "runtime", h)) for h in ("cpu.h", "gen.h")) if os.sep + "gen" + os.sep in src \
            else newest_header
        return t < max(os.path.getmtime(src), dep)

    todo = [s for s, o in zip(srcs, objs) if stale(s, o)]
    with open(os.path.join(OUT, "cl.rsp"), "w") as f:
        f.write('/nologo /c /O1 /Oi /MP10 /Zi /wd4244 /wd4018 /wd4146 /wd4996 /I "%s" /I "%s" /I "%s"\n' % (
            os.path.join(HERE, "runtime"), os.path.join(HERE, "gen"), os.path.join(HERE, "loader")))
        f.writelines('"%s"\n' % s for s in todo)
    with open(os.path.join(OUT, "link.rsp"), "w") as f:
        f.writelines('"%s"\n' % o for o in objs)
        f.write("/nologo /DEBUG /MAP:host.map /STACK:16777216 /DYNAMICBASE:NO /OUT:host.exe opengl32.lib gdi32.lib user32.lib winmm.lib\n")
    with open(os.path.join(OUT, "build.bat"), "w") as f:
        f.write('@call "%s" x64_x86 >nul\n' % VCVARS)
        if todo:
            f.write("@cl @cl.rsp || exit /b 1\n")
        f.write("@link @link.rsp\n")
    p = subprocess.run(["cmd", "/c", os.path.join(OUT, "build.bat")], cwd=OUT, capture_output=True, text=True)
    if p.returncode:
        print("\n".join(l for l in p.stdout.splitlines() if "error" in l)[:3000])
        sys.exit("PC build failed")


def main():
    build()
    if "build" in sys.argv: return
    seconds = sys.argv[1] if len(sys.argv) > 1 else "20"
    p = subprocess.run([os.path.join(OUT, "host.exe"), GAME, os.path.join(OUT, "userdata"), seconds])
    print("exit code", p.returncode)


if __name__ == "__main__":
    main()
