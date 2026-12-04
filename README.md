# ResourceMonitor

A tiny, fast system meter that lives in the Windows taskbar, next to the clock.

[Läs på svenska](README.sv.md)

![ResourceMonitor in the taskbar](docs/taskbar.png)

- **CPU** load and package temperature
- **GPU** load and temperature (NVIDIA)
- **RAM** free
- **System disk** free space
- **Network** download ▼ and upload ▲ in Mbit/s
- Click **CPU** to see the load (and temperature) of every core
- Click **GPU** for core, memory bus, video encode/decode, VRAM, clocks, power,
  fan and the apps using the GPU the most
- Click **RAM** for memory in use, available, cached and committed, and the apps
  using the most memory
- Click **Network** for the addresses using the most traffic right now – host
  name, app, download and upload

![Per-core view](docs/cores.png)

## Why

Most hardware monitors are big apps or overlays. ResourceMonitor is one ~250 KB
executable written in plain C against the Win32 API – no runtime, no framework,
no background services. All sampling runs on worker threads, so the meter never
freezes, even if a driver hangs. The detail views only collect data while they
are open. Typical memory use is a few MB.

## Install

1. Download `ResourceMonitor-x.y.z-setup.exe` from
   [Releases](../../releases/latest) and run it.
2. Choose what to install:
   - **Start with Windows** – starts the meter when you sign in.
   - **PawnIO driver** – needed for the CPU temperature (Intel CPUs). The
     installer downloads the official signed driver from
     [PawnIO](https://pawnio.eu) and runs its installer.

Windows releases from 1.3.2 carry a timestamped signature from **Stensiö Media
Enterprise AB**. To check a downloaded executable, open **Properties → Digital
Signatures** in File Explorer.

Requires 64-bit Windows 10 or 11.

## Use

| Action | What happens |
| --- | --- |
| Click **CPU** | Opens the per-core view (Esc or click outside closes it) |
| Click **GPU** / **RAM** | Opens the GPU or memory details with the top apps |
| Click **Network** | Opens the top addresses by traffic (needs administrator, see below) |
| Drag | Moves the meter; the position is remembered |
| Right-click | Status line for the CPU temperature, *Start with Windows*, *Reset position*, *Exit* |

The text is drawn with DirectWrite, with the same contrast enhancement Windows
uses for its own text, so it stays crisp on the transparent taskbar.

The meter hides itself while a full-screen app (game, video) is active and
follows the light/dark Windows theme. Temperatures turn amber and red as they
get hot.

## CPU temperature

Windows does not let normal programs read the CPU's temperature sensor – that
takes a kernel driver. ResourceMonitor uses the signed, open-source
[PawnIO](https://github.com/namazso/PawnIO) driver with its `IntelMSR` module
(shipped next to the exe) and reads the package and per-core sensors directly.

PawnIO only accepts programs running as administrator, so when the driver is
installed ResourceMonitor runs elevated. With *Start with Windows* enabled it is
started by a Task Scheduler logon task with highest privileges – no UAC prompt
at sign-in.

Without PawnIO, everything else works; the CPU temperature is shown as “–”.
If [LibreHardwareMonitor](https://github.com/LibreHardwareMonitor/LibreHardwareMonitor)
is running, its value is used as a fallback.

Currently Intel CPUs are supported for the temperature reading.

## Network view

Clicking **Network** lists the remote addresses with the most traffic, with the
app behind each one. It uses the same source as Windows Resource Monitor: the
`Microsoft-Windows-Kernel-Network` event trace (ETW), which reports every TCP
and UDP send and receive – so QUIC traffic (YouTube, Chrome) is included. The
trace runs only while the view is open.

ETW requires administrator rights. ResourceMonitor already runs elevated when
PawnIO is installed; otherwise the view shows totals only.

Host names come from the Windows DNS cache – the name the app actually looked
up – and otherwise from a reverse DNS lookup. Addresses without a name are
shown as IP addresses.

## Privacy

ResourceMonitor collects nothing and sends nothing anywhere. The only network
traffic it causes is reverse DNS lookups through your normal DNS server, for
addresses shown in the Network view while it is open. The only download is the
optional PawnIO driver, fetched by the installer from
`github.com/namazso/PawnIO.Setup`.

## Uninstall

*Settings → Apps → Installed apps → ResourceMonitor → Uninstall.* This removes
the program, its autostart task and its settings. The PawnIO driver is left
installed (other tools may use it) and can be removed separately.

## Build

Cross-compiles from Linux or WSL with MinGW-w64 and NSIS:

```bash
sudo apt install gcc-mingw-w64-x86-64 binutils-mingw-w64-x86-64 nsis
./build.sh 1.3.2          # → dist/ResourceMonitor.exe and dist/ResourceMonitor-1.3.2-setup.exe
RM_DIAG=1 ./build.sh      # troubleshooting build: writes diagnos.txt next to the exe
```

The GitHub Actions workflow builds the same artifacts on every push.

| Data | Source |
| --- | --- |
| CPU load | PDH `\Processor Information(_Total)\% Processor Utility` (same as Task Manager) |
| Per-core load | `NtQuerySystemInformation(SystemProcessorPerformanceInformation)` |
| CPU temperature | PawnIO + `IntelMSR` (`IA32_PACKAGE_THERM_STATUS`, `IA32_THERM_STATUS`, `TjMax`) |
| GPU | NVIDIA NVML (`nvml.dll` from the display driver) |
| GPU per app | PDH `\GPU Engine(*)\Utilization Percentage` (same as Task Manager) |
| RAM | `GlobalMemoryStatusEx`, `GetPerformanceInfo` |
| RAM per app | Private working set from `NtQuerySystemInformation(SystemProcessInformation)` |
| System disk | `GetDiskFreeSpaceEx` on the Windows drive |
| Network | `GetIfEntry2` on the adapter with the default route |
| Network per address | ETW `Microsoft-Windows-Kernel-Network`; names from the DNS cache or reverse DNS |

## License

MIT – see [LICENSE](LICENSE). Third-party components (Barlow Condensed font,
PawnIO modules) are listed in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
