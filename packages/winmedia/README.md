# winmedia

Windows' Direct3D, screen capture, sound and video encoders, and what a program in the background needs of the desktop. It's for programs that record, stream or show what a PC does.

| Module | |
| --- | --- |
| `winmedia` | Handles, events, COM, errors and the performance counter, which the others stand on |
| `d3d11`, `d3d12` | Textures, copies, sharing between devices, BGRA to NV12, and fences ([Direct3D and capture](graphics.md)) |
| `capture`, `screen` | Capturing a window or a display ([Direct3D and capture](graphics.md#capture)) |
| `scripted`, `pattern` | A capture that follows a script, and numbered pictures, for tests |
| `encoding`, `nvenc`, `amf`, `vpl`, `mf` | Encoding video on the GPU ([encoders](encoding.md)) |
| `wasapi` | Sound from the system, a program or a microphone ([sound](sound.md)) |
| `ui` | An icon, notices, hotkeys and one loop for them ([the desktop](ui.md)) |

A program that uses it still builds on Linux and macOS, where every call fails with `NOT_IMPLEMENTED`. On Windows it takes the import libraries of the Windows SDK or of the toolchain, and no other library: the vendors' encoders are opened as the program runs. A static library that uses it is linked by its host, with the libraries under `[c.windows]` in [calx.toml](calx.toml).

Its tests are in `tests`, run by `tests/packages/winmedia_*.calx` of the repository. They use software devices, scripts and objects of their own, so they capture nothing, play nothing and need no GPU. The few that need the real thing run only where `CALX_HARDWARE` names it.
