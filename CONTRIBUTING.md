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

## Releases

Releases are built, signed and published by the maintainer. Pull requests never
have access to the signing setup.
