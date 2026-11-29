# Third-party notices

uvscope itself is licensed under the MIT License (see `LICENSE`). The Windows
packages also redistribute the following component.

## WinDivert 2.2.2

- Files: `WinDivert.dll`, `WinDivert64.sys` (Windows x64)
- Upstream: https://github.com/basil00/WinDivert (tag `v2.2.2`)
- License: dual-licensed LGPLv3 / GPLv2; uvscope uses the **LGPLv3** option
- License text: `packaging/windivert/LICENSE.LGPLv3` (shipped next to the binaries)

The binaries are unmodified. uvscope loads `WinDivert.dll` dynamically at run
time, which satisfies the LGPL relinking condition. Source code is available at
the upstream URL.

The Windows installer offers WinDivert as an optional component, unchecked by
default; the portable archive ships the same directory with this notice and the
license. The LGPLv3 obligations apply to any distribution of these binaries,
regardless of the checkbox state.

Transparent capture requires administrator rights, because WinDivert installs a
kernel service on first use. Uninstalling uvscope does not remove that service;
remove it with `sc stop WinDivert` and `sc delete WinDivert` if desired.
