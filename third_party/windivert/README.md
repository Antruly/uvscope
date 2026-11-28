# WinDivert headers

`windivert.h` and `LICENSE.LGPLv3` are taken verbatim from the official
WinDivert **2.2.2-A** release (https://github.com/basil00/WinDivert/releases).

Only the header is vendored so the Windows helper target builds in CI. The
runtime is **not** bundled: `WinDivert.dll` and `WinDivert64.sys` must be
installed by the user (`uvscope-transparent --check-driver` prints where it
looked and the official download link).

WinDivert is dual-licensed LGPLv3/GPLv2; uvscope uses the LGPLv3 option. See
`LICENSE.LGPLv3` in this directory.
