# Windows release checks

Use this checklist on a real Windows desktop before signing ResourceMonitor 1.4.0. Record the commit, Windows build, CPU, GPU and driver versions, display scaling and whether PawnIO is installed. For each item, record the result or the hardware that is still needed.

## Installation and autostart

- [ ] Upgrade an installed 1.3.2 copy that already starts with Windows. Install in the default Program Files directory. In Task Scheduler, check that there is a single ResourceMonitor task, assigned to the signed-in user and pointing to the new executable.
- [ ] Turn **Start with Windows** on. Sign out and back in, then restart Windows. The meter should appear once without a UAC prompt. With working PawnIO and supported hardware, the CPU temperature should appear.
- [ ] From a standard user account, install using administrator credentials. Check the scheduled task's account and the autostart setting of the original user. Verify that the administrator's personal startup settings are preserved.
- [ ] On a clean test profile, unpack the portable ZIP in Downloads. Turn on **Start with Windows** and check the user's Run entry. On the next sign-in, expect one meter, no elevated task and no UAC prompt. Check the CPU temperature explanation in the menu when the portable app has no elevated access.
- [ ] With an installed copy configured for autostart, launch a separate portable copy manually. Check that the installed copy still owns its startup entry until the user explicitly changes autostart.
- [ ] Turn autostart off and uninstall the installed copy. Check that the ResourceMonitor task and Run entry have been removed. On the next sign-in, the meter should stay closed.

- [ ] On a clean disposable Windows machine, run the wrong-hash installer described in CONTRIBUTING interactively. Confirm that the verification message appears and PawnIO remains uninstalled. Repeat with the correct signed driver download, then verify the sensor on supported hardware.

## Sensors

- [ ] On Intel with PawnIO, compare package temperature with a separate hardware monitor, both idle and under a familiar workload. Open the CPU panel and check per-core readings where the processor supports them.
- [ ] Repeat on supported AMD Ryzen hardware, recording the processor model and family (17h or 19h). Compare the reading with the corresponding Tctl or Tdie sensor. Record both sensor labels when the CPU applies an offset.
- [ ] On an AMD or Intel GPU without NVML, compare the load while idle and during video playback or another GPU workload with the busiest engine in Task Manager. The taskbar should show a dash for unavailable temperature. Check the notice about unavailable temperature and VRAM in the GPU panel. On a multi-GPU system, note which physical adapter is active.
- [ ] On NVIDIA, check that the existing NVML load, temperature and detail rows still update. Also check CPU load, RAM, system drive space, and network send and receive activity.
- [ ] Check the app on a test system without PawnIO. The meter and its panels should continue working when the CPU sensor is unavailable.

## Desktop, recovery and long run

- [ ] Use two displays with different DPI settings. Move the meter and open each details panel on both displays. Check text size, hit targets, panel position and saved placement after restart.
- [ ] Exercise each taskbar edge supported by the Windows version, then enable automatic hiding. Show and hide the taskbar several times and open Start. Check that the meter follows the taskbar and its menu remains reachable.
- [ ] Restart Windows Explorer in Task Manager with a details panel open. Check that exactly one meter returns, the panel can be reopened and autostart still has the expected state.
- [ ] Sleep and resume. Check that sampling restarts, changing values appear in all available sensors and the taskbar controls respond. Repeat after a normal system restart.
- [ ] Run for at least 24 hours. In Task Manager, record the meter's CPU use and memory near startup, during normal use and at the end. Repeatedly open and close the CPU, GPU, RAM and network panels. Record any sustained growth, frozen reading or loss of responsiveness, with the time and hardware configuration.
