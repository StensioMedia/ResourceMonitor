# Changelog

All notable changes to ResourceMonitor. Versions follow [semantic versioning](https://semver.org).

## 1.4.0 – (ej släppt)

- Elevated autostart now uses Task Scheduler directly and the signed-in account. Portable copies use a per-user Run entry.
- The installer verifies the SHA-256 and Authenticode publisher of the pinned PawnIO 2.2.0 setup before running it.
- Unit tests cover CPU load, network normalization, XML escaping and display formatting.
- AMD Family 17h/19h processors can report package temperature through PawnIO. GPU utilization falls back to Windows GPU engine counters.
- The native application now builds from separate sampling, hardware, autostart and window modules.
- GitHub Actions are pinned and checked by Dependabot. A draft WinGet manifest accompanies the 1.4.0 build.
- Added a real-Windows release checklist for installation, sensors, display recovery and a 24-hour run.

## 1.3.2 – 2026-12-04

- The application, the installer and the uninstaller carry timestamped Authenticode signatures from Stensiö Media Enterprise AB. The portable ZIP contains the same signed application.
- Detail windows reuse the last sample when Windows repaints them, and resize only when the height of their rows changes.

## 1.3.1 – 2026-12-04

- GPU, memory and network detail windows open immediately while the first sample is collected.
- The meter reuses text measurements while the taskbar height and display settings are stable.
- Closing a detail window stops network tracing promptly and releases temporary resources.
- Swedish user guide (`README.sv.md`).

## 1.3.0 – 2026-11-09

- The meter is embedded in the taskbar, so it stays visible when Search or Start is open.

## 1.2.0 – 2026-10-31

- Network view: the remote addresses with the most traffic, with host name and app.

## 1.1.1 – 2026-10-23

- Sharper taskbar text: DirectWrite rendering with a GDI fallback.

## 1.1.0 – 2026-10-23

- GPU and RAM detail views.

## 1.0.0 – 2026-10-18

- First release: CPU, GPU, RAM, system disk and network in the taskbar, per-core view and CPU temperature through PawnIO.
