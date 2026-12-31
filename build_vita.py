"""Compile the translated code and runtime for the Vita (objects + static library)."""
import glob
import os
import struct
import subprocess
import sys
import time
from concurrent.futures import ThreadPoolExecutor

SDK = os.environ.get("VITASDK", r"C:\vitasdk" if os.name == "nt" else "/usr/local/vitasdk")
EXE = ".exe" if os.name == "nt" else ""
CC = os.path.join(SDK, "bin", "arm-vita-eabi-gcc" + EXE)
HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, "build", "vita")
FLAGS = ["-O2", "-mcpu=cortex-a9", "-mfpu=neon", "-fno-strict-aliasing", "-fno-math-errno", "-fno-trapping-math",
         # gcc otherwise gathers the guest registers in vector registers to store them: a long stall on this CPU
         "-fno-tree-vectorize", "-fno-tree-slp-vectorize",
         "-I", os.path.join(HERE, "runtime"), "-I", os.path.join(HERE, "gen"), "-I", os.path.join(HERE, "loader")]

# made by build_ffmpeg.sh; without it the movies are skipped
MOVIES = os.path.join(HERE, "build", "ffmpeg")
MOVIE_LIBS = [os.path.join(MOVIES, "lib", "lib%s.a" % n) for n in ("avformat", "avcodec", "swscale", "swresample", "avutil")]
if all(map(os.path.isfile, MOVIE_LIBS)):
    FLAGS += ["-DMOVIES", "-I", os.path.join(MOVIES, "include")]
else:
    MOVIE_LIBS = []


def compile_one(src):
    kind = "_movies.o" if MOVIE_LIBS and os.sep + "loader" + os.sep in src else ".o"      # so either can follow the other
    obj = os.path.join(OUT, os.path.basename(src)[:-2] + kind)
    deps = [src, os.path.join(HERE, "runtime", "cpu.h"), os.path.join(HERE, "runtime", "gen.h")]
    if os.sep + "loader" + os.sep in src:
        deps += glob.glob(os.path.join(HERE, "loader", "*.h")) + MOVIE_LIBS
    if os.path.exists(obj) and os.path.getmtime(obj) > max(map(os.path.getmtime, deps)):
        return src, obj, 0, ""
    p = subprocess.run([CC, *FLAGS, "-c", src, "-o", obj], capture_output=True, text=True)
    return src, obj, p.returncode, p.stderr


def main():
    os.makedirs(OUT, exist_ok=True)
    print("movies:", "yes" if MOVIE_LIBS else "no, they will be skipped (build_ffmpeg.sh has not been run)")
    srcs = glob.glob(os.path.join(HERE, "gen", "*.c")) + glob.glob(os.path.join(HERE, "runtime", "*.c"))
    srcs += [s for s in glob.glob(os.path.join(HERE, "loader", "*.c")) if not s.endswith(("host_pc.c", "gl_pc.c"))]
    t = time.time()
    with ThreadPoolExecutor(max_workers=max(1, os.cpu_count() - 2)) as ex:
        results = list(ex.map(compile_one, srcs))
    failed = [r for r in results if r[2]]
    for src, _, _, err in failed[:5]:
        print(os.path.basename(src), "\n".join(err.splitlines()[:8]))
    print("compiled %d/%d files in %.0fs" % (len(results) - len(failed), len(results), time.time() - t))
    if failed:
        sys.exit(1)
    package([r[1] for r in results])


def tool(name, *args, produces=None):
    """Run a VitaSDK tool. On this host the packer can crash on exit after
    writing a good file, so judge it by the output."""
    if produces and os.path.exists(produces):
        os.remove(produces)
    p = subprocess.run([os.path.join(SDK, "bin", name + EXE), *args], capture_output=True, text=True, cwd=OUT)
    if (produces and not os.path.exists(produces)) or (not produces and p.returncode):
        sys.exit("%s failed: %s" % (name, (p.stderr or p.stdout)[-2000:]))
    return p.stdout


def segments():
    """end of the code and start of the data in summoner.elf"""
    d = open(os.path.join(OUT, "summoner.elf"), "rb").read(52 + 32 * 8)
    off, num = struct.unpack_from("<I", d, 28)[0], struct.unpack_from("<H", d, 44)[0]
    load = [p for p in (struct.unpack_from("<8I", d, off + 32 * i) for i in range(num)) if p[0] == 1]
    return load[0][2] + load[0][5], load[1][2]


def link(objs):
    with open(os.path.join(OUT, "objs.rsp"), "w") as f:
        f.writelines('"%s"\n' % o.replace("\\", "/") for o in objs)
    tool("arm-vita-eabi-gcc", "-Wl,-q", "@objs.rsp", *MOVIE_LIBS, "-lvitaGL", "-lvitashark", "-lSceShaccCgExt", "-lSceShaccCg_stub", "-ltaihen_stub",
         "-lmathneon", "-lSceGxm_stub", "-lSceAudio_stub", "-lSceDisplay_stub", "-lSceCtrl_stub", "-lSceTouch_stub", "-lScePower_stub", "-lSceAppMgr_stub",
         "-lSceCommonDialog_stub", "-lSceKernelDmacMgr_stub", "-lSceRazorCapture_stub", "-lstdc++", "-lm", "-lSceSysmem_stub", "-lSceKernelThreadMgr_stub",
         "-lSceIofilemgr_stub", "-o", "summoner.elf", produces=os.path.join(OUT, "summoner.elf"))


def package(objs):
    link(objs)
    # vita-elf-create puts some 3.5 KB of its own between code and data and corrupts its memory when the two are
    # closer than that, so move the end of the code to the start of a page if need be
    end, data = segments()
    if data - end < 0xF00:
        pad = os.path.join(OUT, "pad.c")
        with open(pad, "w") as f:
            f.write("__attribute__((used)) const unsigned char build_padding[%d] = {1};\n" % (data - end + 32))
        subprocess.run([CC, "-c", pad, "-o", pad[:-2] + ".o"], check=True)
        link(objs + [pad[:-2] + ".o"])
        was, (end, data) = data - end, segments()
        print("room after the code was %d bytes, now %d" % (was, data - end))
        if data - end < 0xF00:
            sys.exit("not enough room between code and data")
    print("ARM size (text data bss):", tool("arm-vita-eabi-size", "summoner.elf").splitlines()[-1])
    tool("vita-elf-create", "summoner.elf", "summoner.velf", produces=os.path.join(OUT, "summoner.velf"))
    tool("vita-make-fself", "-c", "summoner.velf", "eboot.bin", produces=os.path.join(OUT, "eboot.bin"))
    tool("vita-mksfoex", "-s", "TITLE_ID=SUMRECOMP", "-d", "ATTRIBUTE2=12", "Summoner", "param.sfo",
         produces=os.path.join(OUT, "param.sfo"))
    tool("vita-pack-vpk", "-s", "param.sfo", "-b", "eboot.bin",
         *[x for f in ("icon0.png", "livearea/contents/bg.png", "livearea/contents/startup.png", "livearea/contents/template.xml")
           for x in ("-a", os.path.join(HERE, "sce_sys", f).replace("\\", "/") + "=sce_sys/" + f)], "summoner.vpk",
         produces=os.path.join(OUT, "summoner.vpk"))
    print("packaged build/vita/summoner.vpk, %d KB" % (os.path.getsize(os.path.join(OUT, "summoner.vpk")) // 1024))


if __name__ == "__main__":
    main()
