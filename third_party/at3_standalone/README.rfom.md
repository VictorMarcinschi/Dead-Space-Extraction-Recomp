# at3_standalone (third-party)

ATRAC3 / ATRAC3plus decoder used by `runtime/src/cell_sail.cpp` for the sound of the game's PAMF movies
(Windows has no ATRAC decoder).

- What it is: FFmpeg's ATRAC3 and ATRAC3plus decoders (libavcodec, © Maxim Poliakovski and the FFmpeg
  developers), extracted into a self-contained set of sources by the PPSSPP project.
- Source: `ext/at3_standalone` of `https://github.com/hrydgard/ppsspp`, at the commit named in `UPSTREAM.txt`
  (23 files, 384 KB, downloaded file by file from raw.githubusercontent.com).
- Copied unchanged: every file in this folder except the ones named below. `compat.cpp` is **not built** (it
  logs through PPSSPP's logger); `CMakeLists.txt` is the upstream one and not used.
- Added here: `rfom_shim/ppsspp_config.h` and `rfom_shim/Common/MemoryUtil.h` (stand-ins for the two PPSSPP
  headers the sources include), `rfom_shim/av_log.cpp` (the log function), `UPSTREAM.txt`, this file.
- License: LGPL-2.1-or-later (the FFmpeg license header in each source file).
- Built as the static library `at3_standalone` (the project's CMakeLists.txt).
