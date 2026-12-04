# Security policy

ResourceMonitor runs with administrator rights when the PawnIO driver is
installed, so security reports are taken seriously.

## Reporting a vulnerability

Please do **not** open a public issue for a security problem. Use GitHub's
private reporting instead: **Security → Report a vulnerability** on this
repository.

Include the ResourceMonitor version, your Windows version and, if you can, the
steps to reproduce. You will get an answer as soon as possible. This is a hobby
project maintained by one person, so allow a few days.

## Supported versions

Only the latest release receives fixes.

## Release integrity

From 1.3.2 on, `ResourceMonitor.exe`, the installer and the uninstaller carry a
timestamped Authenticode signature from **Stensiö Media Enterprise AB**. Every
release also lists SHA-256 checksums in `SHA256SUMS.txt`. Do not run a build
from another source that claims to be the official one.
