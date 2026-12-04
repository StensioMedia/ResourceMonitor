# ResourceMonitor

A tiny, fast system meter that lives in the Windows taskbar, next to the clock.

[Läs på svenska](README.sv.md)

![ResourceMonitor in the taskbar](docs/taskbar.png)

- **CPU** load and package temperature
- **GPU** load on adapters with Windows GPU Engine counters, plus temperature on NVIDIA through NVML
- **RAM** free
- **System disk** free space
- **Network** download ▼ and upload ▲ in Mbit/s
- Click **CPU** to see each core’s load and the available Intel per-core temperatures
- Click **GPU** for engine load and the busiest apps. NVIDIA also provides memory bus,
  video encode/decode, VRAM, clocks, power and fan data when available
- Click **RAM** for memory in use, available, cached and committed, and the apps
  using the most memory
- Click **Network** for the addresses using the most traffic right now – host
  name, app, download and upload

![Per-core view](docs/cores.png)

## Why

Most hardware monitors are big apps or overlays. ResourceMonitor is one ~260 KiB
executable written in plain C against the Win32 API – no runtime, no framework,
no background services. All sampling runs on worker threads, so the meter never
freezes, even if a driver hangs. The detail views only collect data while they
are open. Typical memory use is a few MB.

## Install

The hardware and autostart changes below apply to the unreleased 1.4.0 build. The Releases page lists the current signed version.

1. Download `ResourceMonitor-x.y.z-setup.exe` from
   [Releases](../../releases/latest) and run it.
2. Choose what to install:
   - **Start with Windows** – starts the meter when you sign in.
   - **PawnIO driver** – reads Intel temperatures and package temperature on AMD families 17h and 19h.
     The installer verifies the checksum and publisher of the pinned driver setup from
     [PawnIO](https://pawnio.eu) before running it.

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
[PawnIO](https://github.com/namazso/PawnIO) driver and the signed module next to
the executable. On Intel, `IntelMSR.bin` reads the package and supported
per-core sensors. On AMD families 17h and 19h, `AMDFamily17.bin` reads package
temperature (Tctl/Tdie), including model-specific cooling offsets.

PawnIO requires administrator rights. With *Start with Windows* enabled, an
installed copy in a protected Program Files directory can use a Task Scheduler
logon task for the signed-in user. A portable copy in Downloads uses that
user's Run entry and starts without elevation or a UAC prompt at sign-in.
Install the meter in its default directory or use *Restart as administrator*
for a session with direct sensor access. A manual launch retains its usual
elevation prompt when PawnIO and a supported module are available.

Unavailable readings appear as “–”. On supported processors,
[LibreHardwareMonitor](https://github.com/LibreHardwareMonitor/LibreHardwareMonitor)
can also supply the temperature through WMI.

## Network view

Clicking **Network** lists the remote addresses with the most traffic, with the
app behind each one. It uses the same source as Windows Resource Monitor: the
`Microsoft-Windows-Kernel-Network` event trace (ETW), which reports every TCP
and UDP send and receive – so QUIC traffic (YouTube, Chrome) is included. The
trace runs only while the view is open.

ETW requires administrator rights. An elevated session shows per-address traffic.
A standard session shows totals only.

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
./build.sh                # reads VERSION; builds dist/ResourceMonitor.exe and dist/ResourceMonitor-1.4.0-setup.exe
RM_DIAG=1 ./build.sh      # troubleshooting build: writes diagnos.txt next to the exe
```

The GitHub Actions workflow builds the same artifacts on every push.

| Data | Source |
| --- | --- |
| CPU load | PDH `\Processor Information(_Total)\% Processor Utility` (same as Task Manager) |
| Per-core load | `NtQuerySystemInformation(SystemProcessorPerformanceInformation)` |
| CPU temperature | PawnIO with `IntelMSR` on Intel, or `AMDFamily17` on supported AMD processors |
| GPU | NVIDIA NVML for load and temperature, or Windows GPU Engine counters for load |
| GPU per app | PDH `\GPU Engine(*)\Utilization Percentage` (same as Task Manager) |
| RAM | `GlobalMemoryStatusEx`, `GetPerformanceInfo` |
| RAM per app | Private working set from `NtQuerySystemInformation(SystemProcessInformation)` |
| System disk | `GetDiskFreeSpaceEx` on the Windows drive |
| Network | `GetIfEntry2` on the adapter with the default route |
| Network per address | ETW `Microsoft-Windows-Kernel-Network`; names from the DNS cache or reverse DNS |

## License

MIT – see [LICENSE](LICENSE). Third-party components (Barlow Condensed font,
PawnIO modules) are listed in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
