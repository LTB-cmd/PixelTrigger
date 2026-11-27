# PixelTrigger

A Windows 10/11 x64 desktop utility with a Dear ImGui interface. It scans a small centered region of the primary display for up to four RGB targets and can send a configurable keyboard key when a match is found.

## Features
- Dark, purple-accented Dear ImGui interface (Win32 + Direct3D 11)
- Four editable RGB targets and per-channel tolerance
- Adjustable center capture region and scan interval
- Configurable key, hold duration, randomized pre-press delay range, and cooldown
- Background capture worker and live counters

## Build
Requirements: Windows 10/11, Visual Studio 2022 (Desktop development with C++), CMake 3.20+.

\`\`\`powershell
cmake -S . -B build -A x64
cmake --build build --config Release
.\build\Release\PixelTrigger.exe
\`\`\`

Dear ImGui is fetched from its upstream Git repository at configure time. An internet connection is required for the first configure.

## GitHub Actions
Every push to \`main\` runs the Windows x64 build. Download \`PixelTrigger-windows-x64\` from the workflow run's **Artifacts** section.

## Notes
- Capture uses GDI BitBlt on the primary display and scans the centered square region.
- Input is sent through the standard Windows \`SendInput\` API.
- Timing randomization is ordinary configurable scheduling; this project does not attempt to bypass anti-cheat, monitoring, or other detection systems.
- Use only in software and environments where automated input is permitted.
