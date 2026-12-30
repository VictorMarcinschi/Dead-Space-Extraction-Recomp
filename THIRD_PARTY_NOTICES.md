# Third-party notices

The project's own source code is under the MIT license (`LICENSE`). This file lists the third-party code that is
in the repository, and the tools the project is built and developed with, with their licenses.

## Code in this repository

| Component | Where | Used for | License |
|---|---|---|---|
| **SDL 3.4.18** (Simple DirectMedia Layer), © Sam Lantinga and contributors | `third_party/SDL3/` | controller input (gamepad API, hot-plug, rumble, motion) | zlib, `third_party/SDL3/LICENSE.txt` |
| **HIDAPI** (inside SDL), © Alan Ott, Signal 11 Software and contributors | `third_party/SDL3/src/hidapi/` | USB / Bluetooth HID controllers | used under its BSD-style license option, `third_party/SDL3/src/hidapi/LICENSE-bsd.txt` (also offered under GPL-3.0 and the original HIDAPI license) |
| **liba52 0.7.4** (a52dec), © Aaron Holtzman and Michel Lespinasse | `third_party/liba52/` | AC3 audio decoding for cellAdec | **GPL-2.0-or-later**, `third_party/liba52/COPYING` |
| **FFmpeg's ATRAC3 / ATRAC3plus decoders** (libavcodec), © Maxim Poliakovski and the FFmpeg developers, as the standalone extraction `at3_standalone` made by the PPSSPP project | `third_party/at3_standalone/` | ATRAC3plus sound of the game's movies (cellSail) | **LGPL-2.1-or-later**, stated in each source file's header; license text: `third_party/at3_standalone/COPYING.LGPLv2.1` |

Each folder has a `README.rfom.md` with the exact release, download and SHA-256 it was taken from and what was
changed (nothing in the library code).

**liba52 and the GPL.** liba52 is linked statically into `rfom.exe`. The MIT license of this project's own
files is compatible with that, but an executable that contains liba52 is a combined work under
GPL-2.0-or-later: whoever distributes such a binary must offer its complete source under the GPL. The project
does not distribute `rfom.exe`: it is built on the user's PC. The `DeadSpaceExtraction.exe` in a release contains none
of the third-party code above; in the release zip the paths above are under `src/`.

## Tools used to build and develop the project

Not included in the repository; each is installed separately by whoever builds the project.

| Tool | Used for | License |
|---|---|---|
| **LLVM / Clang** (clang-cl) | compiling the runtime, the tools and the recompiled code | Apache-2.0 with LLVM exception |
| **CMake** (Kitware) | build configuration | BSD-3-Clause |
| **Ninja** | build execution | Apache-2.0 |
| **Microsoft Visual Studio Build Tools**, **Windows SDK** | linker, C/C++ runtime and Windows headers / libraries (Direct3D 12, DXGI, Media Foundation, WIC, WASAPI, XInput) | Microsoft Software License Terms |
| **DirectX Shader Compiler** (dxc, from the Windows SDK) | compiling the renderer's HLSL shaders | University of Illinois / NCSA Open Source License (with LLVM components under Apache-2.0 with LLVM exception) |
| **Eclipse Temurin JDK 21** (OpenJDK) | running the single-file Java tools in `tools/` | GPL-2.0 with Classpath Exception |
| **Ghidra** (National Security Agency) | static analysis of the game's executable; the scripts in `tools/ghidra/` run inside it | Apache-2.0 |
| **RPCS3** | unpacking and decrypting the user's own copy of the game (`INSTALL.PKG`, `EBOOT.BIN`); the setup runs the user's RPCS3 or, if they ask for it, one it downloads from RPCS3's GitHub releases. No RPCS3 code is used or copied, and no release here contains it | GPL-2.0 |
| **Git for Windows** | version control | GPL-2.0 |

Optional, only for the automated test bot in `tools/autoplay/`:

| Tool | Used for | License |
|---|---|---|
| **Python 3**, **Pillow**, **NumPy** | the bot and its report scripts | PSF License; MIT-CMU (HPND); BSD-3-Clause |
| **llama.cpp** | running a local vision model that watches test runs | MIT |
| **Qwen3-VL-8B-Instruct** (Alibaba Cloud, Qwen team) | the vision model | Apache-2.0 |
| **FFmpeg** (fetched by `tools/autoplay/get_ffmpeg.ps1`, never committed) | recording test runs | LGPL-2.1-or-later / GPL-2.0-or-later, depending on the build |

The licenses' full texts are in the components' own folders (for code in this repository) or are distributed with
each tool.
