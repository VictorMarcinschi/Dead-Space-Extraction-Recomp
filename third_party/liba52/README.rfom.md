# liba52 (third-party)

AC3 (ATSC A/52) decoder used by `runtime/src/media_decode.cpp` for cellAdec (this Windows has
no Dolby decoder in Media Foundation).

- Source: liba52 from the a52dec 0.7.4 release, `a52dec_0.7.4.orig.tar.gz` (241,507 bytes) from
  `https://deb.debian.org/debian/pool/main/a/a52dec/` (Debian's copy of the upstream tarball;
  the upstream site no longer hosts it).
- SHA-256 `a21d724ab3b3933330194353687df82c475b5dfb997513eef4c25de6c865ec33`, matching
  Debian's `a52dec_0.7.4-22.dsc`.
- Copied unchanged: `liba52/*.c`, `liba52/*.h`, `include/a52.h`, `include/attributes.h`,
  `include/mm_accel.h`, `COPYING`, `AUTHORS`, `README`. Added here: `config.h`, this file.
- License: GPL-2.0-or-later (`COPYING`). The project is private and never distributed.
- Built as the static library `liba52` (CMakeLists.txt).
