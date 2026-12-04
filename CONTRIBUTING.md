# Contributing

Thanks for your interest in ResourceMonitor. It is a small hobby project
maintained by one person, so answers can take a few days.

## Reporting bugs

Open an issue with the bug report form. Include your ResourceMonitor version,
Windows version, CPU and GPU, and whether the PawnIO driver is installed. A
troubleshooting build (`RM_DIAG=1 ./build.sh`) writes `diagnos.txt` next to the
executable, which often shows what went wrong.

## Pull requests

- Keep changes small and focused. Open an issue first for anything larger.
- The program is plain C against the Win32 API with no runtime dependencies.
  Please keep it that way.
- Build with `./build.sh` and make sure there are no compiler warnings
  (`-Wall -Wextra`).
- Test on real Windows: the taskbar, the detail views, sleep and resume, and a
  restart of Explorer.

## Updating the pinned PawnIO setup

Choose a tagged release of `namazso/PawnIO.Setup`. Download `PawnIO_setup.exe`
from that tag onto a Windows test machine. Compare `Get-FileHash -Algorithm
SHA256 .\PawnIO_setup.exe` with the release asset digest. Check
`Get-AuthenticodeSignature .\PawnIO_setup.exe` for a valid signature and inspect
the signing certificate. The expected publisher is `CN=namazso.eu, O=namazso`.
Review any publisher change independently before changing the verifier.

Update `PAWNIO_VERSION` and `PAWNIO_SHA256` in `installer/ResourceMonitor.nsi`
together. On a clean Windows test machine, check the normal PawnIO setup path.
Build a second installer with `makensis -DPAWNIO_SHA256=incorrect ResourceMonitor.nsi`
from the installer directory. The verification message should appear and the
driver should remain uninstalled.

## Bundled AMD temperature module

`third_party/pawnio/AMDFamily17.bin` comes from the official
[PawnIO.Modules 0.2.12 release](https://github.com/namazso/PawnIO.Modules/releases/tag/0.2.12).
SHA-256 of `release_0_2_12.zip` is `09698897ce19b92f1043a2e322cfcf0b1fe823e0b576971b178a65244fb0af9d`.
The signed module SHA-256 is `dae74615761b78bdf064dfb3e136252ddcc6fc727d88f14738d0e5800d427a91`.
ResourceMonitor reads the package temperature using the module's `ioctl_read_smn`
entry point on CPU families 17h and 19h. Release testing requires a physical
supported Ryzen and an Intel or AMD display adapter with WDDM GPU engine counters.

## Releases

Releases are built, signed and published by the maintainer. Pull requests never
have access to the signing setup.

Before signing, complete the [Windows release checks](docs/testing.md) and record
the hardware, commit and results.

## WinGet manifest

The files under `winget/1.4.0/` are a draft for the upcoming release. The
installer URL is provisional and the all-zero SHA-256 is a placeholder.
After the release has been signed and published, confirm the exact HTTPS
asset URL and download the installer from that URL. Check its Authenticode
signature and timestamp. Use `Get-FileHash -Algorithm SHA256` on that signed file,
compare it with the published `SHA256SUMS.txt`, then replace the placeholder.
Run `winget validate --manifest winget/1.4.0` before submitting to WinGet.
