# CellTV 0.2.1 - notices

CellTV is a PlayStation 3 IPTV player based on OpenTV (https://github.com/opentvproject/opentv,
commit 6e1a7b1), Copyright (C) 2026 The OpenTV Contributors. It was rewritten in C in December 2026;
the playlist and Xtream Codes handling follow OpenTV's. It is not made or endorsed by the OpenTV
project. The name and icon are CellTV's own.

License: GNU General Public License, version 3 or later (see LICENSE). NO WARRANTY.
If you pass on the .pkg, you must also offer the source code.

Included parts:
- Decoder settings from Movian (ps3_vdec.c), Copyright (C) 2007-2015 Lonelycoder AB, GPL v3 or later
- FFmpeg 4.4.5, LGPL v2.1 or later, with the patch in deps/
- Mbed TLS 2.28.8, Apache License 2.0 or GPL v2 or later
- PSL1GHT (commit e083c23), MIT License
- stb_truetype by Sean Barrett, public domain / MIT
- DejaVu Sans Condensed font, Bitstream Vera license and public domain (see data/font-license.txt)
- Certificate authorities from Mozilla, MPL 2.0

PlayStation, PS3 and the button symbols are trademarks of Sony Interactive Entertainment. CellTV is
not made, endorsed or approved by Sony.
