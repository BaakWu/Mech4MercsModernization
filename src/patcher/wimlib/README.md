# Portable LZMS decoder

Setup includes the raw LZMS decoder from wimlib 1.14.4.
Copyright (C) 2013-2016, 2022 Eric Biggers.
The decoder is available under the GNU Lesser General Public License
version 3 or later. Some files also carry the MIT license. See
COPYING.LGPLv3, COPYING.GPLv3 and LICENSE.MIT. There is no warranty.

Upstream source at https://github.com/ebiggers/wimlib/tree/cd2a5e5d2e95c36e81d09077d06ad136f7d24950

This subset was adapted for MSVC x86 on 2026-12-31. It contains the four
codec source files and their required headers. The local compiler.h and
decoder.c supply MSVC definitions, allocation and a C interface. Changes
include removal of unused dependencies, explicit byte pointer arithmetic,
C11 initializers, array declarations and alignment. The rest of Setup
remains under the project license. You may modify or replace this decoder
and debug those changes.

## Rebuilding and relinking

Download the source archive for your Setup version from
https://github.com/BaakWu/Mech4MercsModernization/releases
and extract it. Modify the decoder in src/patcher/wimlib as desired.
With PowerShell 7 and the Visual Studio 2022 x86 C++ build tools and
Windows SDK installed, run from the repository root

    pwsh -NoProfile -File tools/New-Mw4Release.ps1 -SetupOnly

This compiles decoder.c as C11 and links the object into Setup and the
CLI. The rebuilt installer is artifacts/MW4Mercs-ModernizationPatch-Setup.exe.
No game or HD assets are needed to rebuild it.
