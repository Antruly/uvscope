# WinDivert 2.2.2 (x64)

These are unmodified binaries from the official **WinDivert 2.2.2-A** release:

- upstream: https://github.com/basil00/WinDivert/releases/tag/v2.2.2
- files: `WinDivert.dll`, `WinDivert64.sys`, `LICENSE.LGPLv3`
- checksums: see `SHA256SUMS` (same as the upstream release archive)

WinDivert is dual-licensed **LGPLv3 / GPLv2**; uvscope redistributes it under the
**LGPLv3** option. The license text is in `LICENSE.LGPLv3`; the upstream source is
available at the URL above and from https://github.com/basil00/WinDivert.

uvscope loads `WinDivert.dll` at run time and does not modify it, so the
relinking condition is met by the dynamic load. The uvscope Windows installer
and portable archive carry this directory (binaries, license and this notice);
the installer only copies it into the application directory when the
"WinDivert" component is selected (it is unchecked by default). The licensing
obligations apply whenever these binaries are distributed, whether or not a
particular installation copied them.

Transparent capture needs administrator rights: WinDivert installs its kernel
service on first use. Uninstalling uvscope does not remove that service; use
`sc stop WinDivert` and `sc delete WinDivert` (or delete it from the Windows
service list) if you want to remove it.
