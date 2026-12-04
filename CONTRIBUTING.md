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

## Releases

Releases are built, signed and published by the maintainer. Pull requests never
have access to the signing setup.
