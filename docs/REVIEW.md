# Code review before open-sourcing (December 2026)

A review of ResourceMonitor 1.3.2 before the source code was made public. It covers private information, security, stability and maintainability. Nothing here blocked the release. The points under "Should fix" are tracked as issues.

## Summary

ResourceMonitor is in good shape for an open-source release. It is a small, focused Win32 program with careful threading, bounds-checked parsing and a release process that verifies signatures and checksums before anything is published. The two points that matter most both concern code that runs with administrator rights: the elevated autostart task for the portable version, and the PawnIO download in the installer.

## Private information

- `gitleaks` over the whole development history (12 commits) found no secrets. A manual search for local paths, user names, e-mail addresses, IP addresses and machine details found nothing private in the code or its comments.
- The development history contained a private e-mail address in the commit metadata. The public repository therefore starts with a fresh history; the development history stays private. `CHANGELOG.md` describes every earlier version.
- `tools/artifact-signing.json` names the Azure Artifact Signing account and certificate profile. These are identifiers, not credentials: signing requires the maintainer's own Azure sign-in.
- An internal working note in Swedish, with a link to a private repository, is not included.
- The screenshots in `docs/` show only meter values, and the signed 1.3.2 binaries contain no local paths or personal data.

## What is good

- **Threading.** Sampling, temperature and detail collection run on their own threads. Shared values are exchanged with `Interlocked*`, and lists are protected by a critical section or an SRW lock. A hanging driver cannot freeze the taskbar meter.
- **DLL loading.** `nvml.dll` and `dwrite.dll` are loaded from System32 (`LOAD_LIBRARY_SEARCH_SYSTEM32`), with the NVIDIA fallback from a full path under Program Files. There is no search-path hijacking.
- **Parsing.** ETW network events are length-checked before they are read, and the flow table has a fixed capacity and a load limit.
- **ETW lifetime.** A stale session from a crashed run is stopped before a new one is started.
- **Build.** The code compiles with `-Wall -Wextra` without a single warning (MinGW-w64 GCC 13).
- **Releases.** The release workflow checks the publisher name, the timestamp, the version, the checksums and that the installer and the portable ZIP contain the same binary, and runs a start/quit smoke test before publishing.
- **Licensing.** The MIT license, the OFL font notice and the LGPL notice for the PawnIO module are all in place and shipped with both packages.

## Should fix

### 1. The elevated autostart task can point to a user-writable file (portable version)

`autostart_set()` and `task_create()` in `src/main.c` create a Task Scheduler task with `RunLevel=HighestAvailable` for `g_exePath`, wherever the executable is. In the installed version that is `C:\Program Files\ResourceMonitor`, which only administrators can change. In the portable version it can be the Downloads folder.

**Why it matters:** any program running as the same user can replace `ResourceMonitor.exe` in that folder and gets started with administrator rights at the next sign-in, without a UAC prompt. Microsoft does not treat UAC as a security boundary, but this is a well-known pattern that security reviewers will flag.

**Suggestion:** only create the elevated task when the executable is in a folder that standard users cannot write to (for example under `%ProgramFiles%`). Otherwise fall back to the non-elevated `Run` key and show that the CPU temperature needs the installed version or a manual start as administrator.

### 2. The installer runs the downloaded PawnIO setup without checking it

`installer/ResourceMonitor.nsi` (section `SecPawnIO`) downloads `PawnIO_setup.exe` from the latest GitHub release of `namazso/PawnIO.Setup` and runs it with administrator rights.

**Why it matters:** the download is over HTTPS from the official repository, but a compromised release or account would be installed without any check, and "latest" means the installer can change after ResourceMonitor's own release has been tested.

**Suggestion:** pin a known PawnIO version and verify its SHA-256 before running it, or at least check the Authenticode signature and the expected signer with `Get-AuthenticodeSignature` before `ExecWait`. Abort with the existing message box if the check fails.

### 3. The task XML goes through a file in `%TEMP%`

`task_create()` writes `resourcemonitor-task.xml` to the user's temp folder and then runs `schtasks /Create /XML`. Between the write and the read, another process of the same user can replace the file.

**Suggestion:** register the task with the Task Scheduler COM API (`ITaskService`, `ITaskFolder::RegisterTask` with the XML as a string). That removes the temp file and the extra `schtasks` processes. It also fits naturally with point 1.

### 4. The user for the task comes from environment variables

`task_create()` builds the user name from `USERDOMAIN` and `USERNAME`. If a standard user elevates with another administrator account, the elevated process runs as that administrator, and the task is created for the wrong user.

**Suggestion:** take the user from the interactive session (for example `WTSQuerySessionInformation` with `WTSUserName` and `WTSDomainName`), or document that *Start with Windows* requires the signed-in user to be an administrator.

### 5. CPU temperature only on Intel, GPU only on NVIDIA

Many users will have an AMD processor or an AMD or Intel graphics card, and will see "–".

**Suggestion:** PawnIO also has modules for AMD processors. GPU load for all vendors is available through the same PDH counters as in Task Manager (`\GPU Engine(*)\Utilization Percentage`), which the code already uses per app. Temperature for non-NVIDIA cards is harder and can wait.

### 6. Very few tests

`tests/architecture.c` checks the build architecture. Nothing tests the logic.

**Suggestion:** add small tests for the pure functions that are easy to get wrong: `net_norm_addr`, `xml_escape`, `log_bar`, the value formatting and the core-load calculation. They can run in the existing `test` job on `windows-latest`.

## Could improve

- **One file of 4,100 lines.** `src/main.c` has about 150 functions and 100 global variables. It is well organized with section comments, but splitting it into a few files (sampling, temperature, network, autostart, drawing) would make outside contributions much easier.
- **Comments are in Swedish.** The README is in English. For contributors, English comments would help. This can be done gradually.
- **Actions pinned by tag.** The workflows use `actions/checkout@v4` and similar. Pinning to a commit SHA protects the release workflow from a compromised action.
- **The release depends on the maintainer's machine.** Signing happens locally (`tools/sign.ps1`). That is a reasonable choice for a one-person project and is now documented in `CONTRIBUTING.md`.
- **Repository description.** It says about 200 KB, and the README says about 250 KB. The current executable is about 250 KB.
- **Distribution.** A winget manifest would make installation easier once there are users.

## Not verified in this review

The review was done by reading the code and building it on Linux with MinGW-w64. The following was not tested on real Windows here: memory and CPU use over time, sleep and resume, several monitors with different DPI, the taskbar on other screen edges, and a restart of Explorer. These should be part of the testing for the next release.
