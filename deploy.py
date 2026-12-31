"""Send the VPK and your own game files to your Vita over VitaShell's FTP.

    python deploy.py VITA_ADDRESS --game "path to your Summoner folder"
    python deploy.py VITA_ADDRESS --build-only          (just the VPK)

Creates only ux0:data/summoner/. Files already there with the right size are
skipped, so an interrupted copy resumes. Install the .vpk from VitaShell.
"""
import argparse
import glob
import os
import sys
import time
from ftplib import FTP, error_perm

HERE = os.path.dirname(os.path.abspath(__file__))
PORT = 1337


def connect(host):
    f = FTP()
    f.connect(host, PORT, timeout=60)
    f.login()
    return f


def listing(f, path):
    lines = []
    f.cwd("/")
    f.cwd(path)
    f.retrlines("LIST", lines.append)
    return {l.split(None, 8)[-1]: int(l.split()[4]) for l in lines if l.startswith("-")}


def send(f, local, folder, name, always=False):
    size = os.path.getsize(local)
    if not always and listing(f, folder).get(name) == size:
        print("already there:", name, flush=True)
        return
    t = time.time()
    f.cwd("/")
    f.cwd(folder)
    with open(local, "rb") as src:
        f.storbinary("STOR " + name, src, blocksize=65536)
    if listing(f, folder).get(name) != size:
        sys.exit("size mismatch after sending %s: is the memory card full?" % name)
    print("sent %s  %.0f MB  %.1f MB/s" % (name, size / 1e6, size / 1e6 / max(time.time() - t, 0.001)), flush=True)


def main():
    p = argparse.ArgumentParser(description="send the VPK and your game files to your Vita")
    p.add_argument("address", help="what VitaShell shows, for example 192.168.0.5")
    p.add_argument("--game", default=os.environ.get("SUMMONER_GAME", os.path.join(HERE, "game")))
    p.add_argument("--build-only", action="store_true")
    a = p.parse_args()
    game = a.game
    if not a.build_only and not os.path.exists(os.path.join(game, "Sum.exe")):
        sys.exit("no Sum.exe in %s: give your Summoner folder with --game" % game)
    f = connect(a.address.replace("ftp://", "").split(":")[0].strip("/"))
    for d in ("ux0:/data/summoner", "ux0:/data/summoner/game", "ux0:/data/summoner/game/data", "ux0:/data/summoner/game/data/movies"):
        try:
            f.mkd(d)
        except error_perm:
            pass                                    # already exists
    send(f, os.path.join(HERE, "build", "vita", "summoner.vpk"), "ux0:/data/summoner", "summoner.vpk", always=True)
    if not a.build_only:
        # loose .tbl/.vim/.tga files override what is in the packfiles, as on the PC
        there = listing(f, "ux0:/data/summoner/game")
        loose = [p for p in sorted(glob.glob(os.path.join(game, "*"))) if p.lower().endswith((".tbl", ".vim", ".tga"))]
        todo = [p for p in loose if there.get(os.path.basename(p)) != os.path.getsize(p)]
        f.cwd("/")
        f.cwd("ux0:/data/summoner/game")
        for p in todo:
            with open(p, "rb") as src:
                f.storbinary("STOR " + os.path.basename(p), src, blocksize=65536)
        there = listing(f, "ux0:/data/summoner/game")
        bad = [os.path.basename(p) for p in loose if there.get(os.path.basename(p)) != os.path.getsize(p)]
        if bad:
            sys.exit("these did not arrive intact: %s" % ", ".join(bad))
        print("loose data files: %d sent, %d already there" % (len(todo), len(loose) - len(todo)), flush=True)
        files = [os.path.join(game, "Sum.exe")] + sorted(glob.glob(os.path.join(game, "*.vpp")), key=os.path.getsize)
        for p in files:
            send(f, p, "ux0:/data/summoner/game", os.path.basename(p))
        for p in sorted(glob.glob(os.path.join(game, "data", "movies", "*.bik")), key=os.path.getsize):
            send(f, p, "ux0:/data/summoner/game/data/movies", os.path.basename(p))
    f.quit()
    print("done")


if __name__ == "__main__":
    main()
