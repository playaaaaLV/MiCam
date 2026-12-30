# MiCam

Live view of Xiaomi cameras for Windows: a small native program instead of Xiaomi Camera Viewer.

- H.265 and H.264 video decoded on the graphics card, sound, HD / SD / Auto
- Pan and tilt: the arrow pad or the arrow keys, hold to keep turning
- Picture in picture above all windows, snapping to the screen edges and the taskbar
- Minimizes to the tray; picture in picture stays on the screen
- Turns the camera on and off, reconnects by itself

The video comes straight from the camera over the local network. Xiaomi's cloud supplies the list of cameras and the keys of each connection, so the internet is needed to connect.

Works with Xiaomi cameras that use the CS2 connection type. Pan, tilt and the power button depend on the model.

## Use

Install it with `MiCam-<version>-x64-Setup.exe` from the releases (64-bit Windows 10 or 11, no administrator rights needed). Start it, press **Connect** and sign in on Xiaomi's page.

| Key | |
|---|---|
| Arrows | turn the camera |
| P | picture in picture |
| F, F11, double click | full screen |
| M | sound |
| Esc | back to the window |

Settings, the encrypted sign-in token and `log.txt` are in `%LOCALAPPDATA%\MiCam`.

## Build

Needs Visual Studio with the C++ tools.

```powershell
.\build.ps1             # builds, runs the tests, fills .\release
.\build.ps1 -SkipTests
.\build.ps1 -Iscc "C:\Program Files (x86)\Inno Setup 6\ISCC.exe"   # also the installer, in .\dist
```

## Sources

| | |
|---|---|
| `src/main.cpp` | window, sign-in, picture in picture, link to the page |
| `src/session.*` | one watched camera: connecting, media, commands, reconnecting |
| `src/cs2.*` | the CS2 transport over UDP or TCP |
| `src/cloud.*` | Xiaomi's cloud |
| `src/crypto.*` | X25519, Salsa20, ChaCha20, RC4 |
| `src/snap.h` | snapping of the picture-in-picture window |
| `ui/` | the page: decoding, sound, controls |
| `setup/` | the installer |
| `tests/` | cipher vectors, a scripted cloud, a mock camera |

The protocol follows [go2rtc](https://github.com/AlexxIT/go2rtc) (MIT, `third_party/go2rtc/LICENSE`).
