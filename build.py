"""Build summoner.vpk from your own copy of Summoner.

    python build.py --game "C:\\GOG Games\\Summoner"

Checks what is needed, translates your Sum.exe into C (gen/) and compiles that together with the
port's own code. Everything it makes stays on your PC. gen/ and the finished VPK contain the game's
own program in another form: do not share them.
"""
import argparse
import hashlib
import os
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
SUPPORTED = "b1bed70960ddd8aa0e6b1612611dd552e2e4e413b89b91357939a2fed15f1740"     # GOG version, 1,785,856 bytes
LIBRARIES = {"libvitaGL.a": "vitaGL", "libvitashark.a": "vitaShaRK", "libSceShaccCgExt.a": "SceShaccCgExt",
             "libmathneon.a": "libmathneon", "libtaihen_stub.a": "taihen"}


def main():
    p = argparse.ArgumentParser(description="build summoner.vpk from your own copy of the game")
    p.add_argument("--game", default=os.environ.get("SUMMONER_GAME", os.path.join(HERE, "game")),
                   help="your Summoner folder, the one with Sum.exe in it")
    p.add_argument("--check", action="store_true", help="only check that everything needed is there")
    a = p.parse_args()
    wrong = []

    if sys.version_info < (3, 10):
        wrong.append("Python 3.10 or newer is needed, this is %s" % sys.version.split()[0])
    try:
        import capstone                                                     # noqa: F401
    except ImportError:
        wrong.append("the Python package capstone is missing:  python -m pip install -r requirements.txt")

    exe = os.path.join(a.game, "Sum.exe")
    if not os.path.isfile(exe):
        wrong.append("no Sum.exe in %s:  give your Summoner folder with --game" % a.game)
    else:
        with open(exe, "rb") as f:
            found = hashlib.sha256(f.read()).hexdigest()
        if found != SUPPORTED:
            wrong.append("this Sum.exe is another version than the one supported (GOG)\n"
                         "      found  %s\n      needed %s" % (found, SUPPORTED))

    from build_vita import CC, SDK
    if not os.path.isfile(CC):
        wrong.append("VitaSDK was not found in %s:  install it, or set VITASDK to its folder" % SDK)
    else:
        lib = os.path.join(SDK, "arm-vita-eabi", "lib")
        missing = [name for f, name in LIBRARIES.items() if not os.path.isfile(os.path.join(lib, f))]
        if missing:
            wrong.append("VitaSDK libraries are missing:  vdpm install %s" % " ".join(missing))

    if wrong:
        print("Not ready yet:")
        for w in wrong:
            print("  - " + w)
        sys.exit(1)
    print("Everything needed is here.")
    if a.check:
        return

    t = time.time()
    print("\n1/2  Translating Sum.exe (a few minutes)...", flush=True)
    if subprocess.run([sys.executable, os.path.join(HERE, "emit.py"), exe, os.path.join(HERE, "gen")]).returncode:
        sys.exit("the translation failed")
    print("\n2/2  Compiling for the Vita (a few minutes, uses most of the processor)...", flush=True)
    if subprocess.run([sys.executable, os.path.join(HERE, "build_vita.py")]).returncode:
        sys.exit("compiling failed")
    print("\nDone in %.0f minutes: %s" % ((time.time() - t) / 60, os.path.join(HERE, "build", "vita", "summoner.vpk")))
    print("It contains the game's own program: keep it to yourself. README.md says how to install it.")


if __name__ == "__main__":
    main()
