# Third-party software

Nothing below is included in this repository. You install it yourself, and the build links it into the
VPK that you make for your own use.

| Component | Licence | Source |
| --- | --- | --- |
| VitaSDK | see the project | https://github.com/vitasdk |
| vitaGL | LGPL-3.0 | https://github.com/Rinnegatamante/vitaGL |
| vitaShaRK | LGPL-3.0 | https://github.com/Rinnegatamante/vitaShaRK |
| SceShaccCgExt | LGPL-2.1 | https://github.com/bythos14/SceShaccCgExt |
| math-neon | MIT | https://github.com/Rinnegatamante/math-neon |
| taiHEN (stub library) | MIT | https://github.com/yifanlu/taiHEN |
| FFmpeg 8.1.2 (optional, for the movies; unmodified) | LGPL-2.1 or later | https://ffmpeg.org |
| Capstone (Python package, used while building) | BSD-3-Clause | https://github.com/capstone-engine/capstone |

To use a changed version of one of the libraries, install it into your VitaSDK and run `build.py` again. For FFmpeg,
replace what `build_ffmpeg.sh` put into `build/ffmpeg`. That script leaves out FFmpeg's GPL and non-free parts.
