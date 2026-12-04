# Third-party notices

ResourceMonitor itself is MIT licensed (see `LICENSE`). It ships or uses the
following third-party components.

## Barlow Condensed (font)

- Copyright 2017 The Barlow Project Authors (https://github.com/jpt/barlow)
- License: SIL Open Font License 1.1 – see `src/fonts/OFL.txt`
- Modifications: subset to Latin characters, tabular figures made the default,
  renamed to "RM Broadcast" (as required for modified versions under the OFL).
  The fonts are embedded in `ResourceMonitor.exe` and loaded privately by the
  program; nothing is installed in Windows.

## PawnIO modules – `IntelMSR.bin` and `AMDFamily17.bin`

- Copyright (C) 2025 namazso – https://github.com/namazso/PawnIO.Modules
- License: GNU Lesser General Public License 2.1 or later – see
  `third_party/pawnio/COPYING`
- Shipped unmodified (signed binary from the official release). Source code:
  https://github.com/namazso/PawnIO.Modules

The unmodified AMD module comes from PawnIO.Modules release 0.2.12 and uses the same LGPL license text.

## PawnIO driver

- https://pawnio.eu – https://github.com/namazso/PawnIO (GPL-2.0-or-later)
- **Not bundled.** The installer optionally downloads the official
  `PawnIO_setup.exe` from https://github.com/namazso/PawnIO.Setup/releases and
  runs it. ResourceMonitor talks to the driver through its documented IOCTL
  interface.

## NVIDIA NVML

- `nvml.dll` is part of the NVIDIA display driver and is loaded at runtime if
  present. It is not distributed with ResourceMonitor.
