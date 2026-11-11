# SDL3 (third-party)

Controller layer used by `runtime/src/cell_pad.cpp` for cellPad port 0 (Xbox / DualSense /
DualShock 4 through SDL's gamepad API: hot-plug, rumble, gyro / accelerometer).

- Source: SDL 3.4.18 release tarball `SDL3-3.4.18.tar.gz` (15,651,004 bytes) from
  `https://github.com/libsdl-org/SDL/releases/download/release-3.4.18/SDL3-3.4.18.tar.gz`
  (git revision `release-3.4.18-0-g829a65d76`, `.git-hash` kept).
- SHA-256 `9c75cf16330322c217dedd2e0609f1124f1b54b8633e763467b4684d0f4334a3`.
- Copied unchanged: `src/` (without `src/test/`, the SDL3_test library), `include/`, `cmake/`,
  `CMakeLists.txt`, `LICENSE.txt`, `README.md`, `REVISION.txt`, `WhatsNew.txt`, `CREDITS.md`,
  `.git-hash`. Left out: `test/`, `examples/`, `docs/`, `build-scripts/`, `android-project/`,
  `VisualC*/`, `Xcode/`, `wayland-protocols/`. Added here: this file.
- License: zlib (`LICENSE.txt`).
- Built as the static library `SDL3-static` by `add_subdirectory` from the top-level
  CMakeLists.txt with only the joystick / gamepad / HIDAPI / events subsystems (no audio, video,
  render, GPU, camera, haptic, sensor, power, dialog, tray; no shared library, tests, examples or
  install). Nothing of it is bundled or published: the project is private.
