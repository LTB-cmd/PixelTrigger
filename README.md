# PixelTrigger (console build)

A minimal Windows x64 console program. No Dear ImGui, no graphical interface, and no external dependencies.

It scans a centered square region of the primary display for four configured RGB colors and sends a keyboard key on a match.

## Configuration
Edit the constants near the top of \`src/main.cpp\`:
- \`REGION_SIZE\`, \`RGB_TOLERANCE\`
- \`SCAN_INTERVAL_MS\`
- \`PRE_DELAY_MIN_MS\`, \`PRE_DELAY_MAX_MS\`
- \`KEY_HOLD_MS\`, \`COOLDOWN_MS\`
- \`TRIGGER_KEY\` and \`TARGET_COLORS\`

## Build
Requires Windows 10/11, Visual Studio 2022 C++ tools, and CMake 3.20+.

\`\`\`powershell
cmake -S . -B build -A x64
cmake --build build --config Release
.\build\Release\PixelTrigger.exe
\`\`\`

Press Ctrl+C in the console to stop the program. The program uses standard Windows GDI screen capture and SendInput keyboard input. Timing options are ordinary scheduling controls, not anti-cheat or monitoring bypasses. Use only where automated input is permitted.
