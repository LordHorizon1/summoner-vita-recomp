# Summoner for PS Vita (unofficial recompilation)

This project lets you play the PC version of **Summoner** (Volition, 2001) on a PS Vita, using your own copy
of the game. It translates the game's PC program into code that runs directly on the Vita.

> **There is no VPK to download here, on purpose.** A finished VPK contains the game's own program in translated
> form, so it can't be shared. You build it on your PC from your own `Sum.exe`. Please don't upload the VPK or the
> `gen` folder anywhere, and please don't ask for them.

This is a free fan project. It isn't affiliated with or endorsed by THQ Nordic, Volition, GOG or Sony.

## How well does it run?

- Locked to 30 FPS. In play on a real Vita it usually holds 30, with dips while loading.
- Tested on one Vita, running at about 500 MHz, from the start of the game to the sewers. **Later parts are untested.**
- Saving, sound, menus, shops, fights and chain attacks work with buttons and touch.
- The game's movies play if you build the optional movie player (see step 2). Without it they are skipped.
  In this version they have only been tested in an emulator so far.
- Not working: multiplayer.

## What you need

**On your PC**
- Windows 10 or 11, 64-bit. One person has built it on macOS. Linux might work but hasn't been tried.
- [Python](https://www.python.org/downloads/) 3.10 or newer, and [Git](https://git-scm.com/downloads)
- Your own copy of Summoner from [GOG](https://www.gog.com/en/game/summoner), installed. Only this version is
  supported; the build script checks it.
- About 5 GB of free space

**On your Vita**
- HENkaku or Enso, with **Enable Unsafe Homebrew** switched on in HENkaku Settings
- [VitaShell](https://github.com/TheOfficialFloW/VitaShell)
- `libshacccg.suprx` in `ur0:data/`. It belongs to Sony, so it isn't included here. It has to come from your own console.
- About 1.5 GB free on `ux0:`

## Step 1: Install the tools (once)

Open PowerShell and install [VitaSDK](https://github.com/vitasdk/vdpm):

```powershell
git clone https://github.com/vitasdk/vdpm
cd vdpm
.\bootstrap-vitasdk.ps1
$env:VITASDK = 'C:\vitasdk'
$env:PATH = "$env:VITASDK\bin;$env:PATH"
vdpm install vitaGL vitaShaRK SceShaccCgExt libmathneon taihen
cd ..
```

If Windows refuses to run the script, enter `Set-ExecutionPolicy -Scope Process Bypass` first. It only applies to
that window.

## Step 2: Build your VPK

In the same window:

```powershell
git clone https://github.com/LordHorizon1/summoner-vita-recomp
cd summoner-vita-recomp
python -m pip install -r requirements.txt
python build.py --game "C:\GOG Games\Summoner"
```

Put your own Summoner folder in the last line: the one with `Sum.exe` in it. The script tells you if something is
missing. When it's done, your VPK is `build\vita\summoner.vpk`.

**Movies (optional):** to see the opening logos and the other movie, build the movie player once, before
`python build.py`. It uses a small part of [FFmpeg](https://ffmpeg.org/), which the script downloads from
ffmpeg.org and checks. It needs `make`, and on Windows it can take 10 minutes or more:

```powershell
winget install ezwinports.make
```

Open a new PowerShell window so that `make` is found, go back to the `summoner-vita-recomp` folder, and enter:

```powershell
$env:VITASDK = 'C:\vitasdk'
& "C:\Program Files\Git\bin\bash.exe" build_ffmpeg.sh
```

`build.py` then says `movies: yes` while it compiles.

If you open a new window later, set `$env:VITASDK = 'C:\vitasdk'` again first if your SDK isn't in that folder.

## Step 3: Copy everything to your Vita

Put these files from your Summoner folder into `ux0:data/summoner/game/`:

- `Sum.exe`
- all `.vpp` files
- all `.tbl`, `.vim` and `.tga` files directly in the Summoner folder (not in its subfolders)
- for the movies: the `.bik` files in `data\movies`, into `ux0:data/summoner/game/data/movies/`

You can do that by USB with VitaShell, or let the script do it. Open VitaShell, press **Select** to start FTP, and use
the address it shows:

```powershell
python deploy.py 192.168.0.5 --game "C:\GOG Games\Summoner"
```

This also copies the VPK to `ux0:data/summoner/summoner.vpk`. If the copy stops, run it again and it carries on. After a
new build, `--build-only` sends just the VPK.

## Step 4: Install and play

Open `summoner.vpk` in VitaShell and press X to install it. Then start **Summoner** from the home screen.

The game asks for 444 MHz by itself and leaves a higher speed alone. It has only been tested at about 500 MHz, which
needs an overclocking plugin. Overclocking adds heat and uses more battery, and it's your choice.
[CapUnlocker](https://github.com/GrapheneCt/CapUnlocker) is optional and only used for measuring.

## Controls

| Button | In the world |
| --- | --- |
| Left stick | Walk and run |
| Right stick | Turn and zoom the camera |
| X | Talk, attack, open, pick up, search a box, chain attack |
| Circle | Spells |
| Square | Skills |
| Triangle | Game menu, skip a scene |
| D-pad | Chain attacks |
| L | Draw or put away weapon |
| R | Solo mode on or off |
| Start | Pause |
| Select | Map |
| Rear pad, upper part | Next party member |
| Rear pad, lower left | Camera mode |
| Rear pad, lower right | Inventory |
| Touchscreen | Touch anything, as with the mouse |

In menus, the D-pad or left stick chooses, X confirms, Circle goes back, and L and R change pages.

**Casting on someone:** after you pick a spell, the pointer goes to a suitable target. The D-pad switches between targets, X casts and Circle cancels. Move the left stick to aim freely.

**Movies:** Triangle or Start skips one. Select on the title screen plays the comedy movie that otherwise only comes at the
end of the credits.

**Deleting a save:** on the Save or Load screen, choose a save and press Square, then choose Yes.

## If something goes wrong

- **Your saves** are in `ux0:data/summoner/user/savegame/`. Copy them somewhere safe before you delete anything.
- **The game freezes or closes:** don't restart it yet. Copy `ux0:data/summoner/log.txt` first, because the next start
  overwrites it.
- **The bubble shows an old picture:** delete the bubble, restart the Vita and install the VPK again. Your saves aren't
  in the bubble.
- **Reporting a bug:** open an issue with where you were, what you did, and the log. Don't attach game files, the VPK
  or `gen` files.

## How it works

- `analyze.py` finds the functions in your `Sum.exe`, and `emit.py` writes each one as C. The result goes into `gen`.
- `runtime` has the pieces the translated code needs, such as processor flags and floating-point behaviour.
- `loader` loads the data parts of `Sum.exe`, stands in for Windows, and handles graphics (through vitaGL), sound,
  files, buttons and sharing work between processor cores. A few heavy drawing routines are rewritten by hand there to
  hold 30 FPS.
- `test/run.py` runs original and translated functions side by side on a PC and compares them. `build_pc.py` makes a PC
  version for testing. Both need Visual Studio Build Tools and are only for development.

Most of the code was written with an AI assistant (Claude).

Thanks to [DannyDLux90](https://github.com/DannyDLux90), who wrote the movie player.

## Licence

The code in this repository is under the [MIT licence](LICENSE). That doesn't cover Summoner, or anything made from
it, such as the `gen` folder and the VPK. Those belong to the game's owner. "Summoner" is used here only to say which
game this is for. The libraries used are listed in [THIRD_PARTY.md](THIRD_PARTY.md).
