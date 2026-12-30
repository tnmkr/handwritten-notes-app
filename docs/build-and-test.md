# Building and testing

Commands for the Windows x64 desktop build and the Android debug APK. Run
Windows commands from the repository root in **Developer PowerShell for VS
2022**; run Android commands from `android\`.

## Prerequisites

- **Windows:** Visual Studio with the C++ Clang tools (`clang-cl`), CMake,
  Ninja, and LLVM (`clang-format`). The build uses the local Ink checkout at
  `..\ink` by default (override with `-DINK_SOURCE_DIR=<path>`). The first
  configure fetches SDL3, FreeType, RmlUi, Lua, sol2, and JSON into
  `build\windows-x64\_deps`.
- **Android:** Android SDK, NDK `27.0.12077973`, CMake `3.31.1`, a JDK for
  Gradle, and `adb`. The APK is `arm64-v8a` only, so testing needs an arm64
  device or emulator running Android 8.0+ with OpenGL ES 3.0. For a physical
  device, enable USB debugging and authorize the computer.

## Windows build and test

```powershell
cd C:\Users\Admin\Documents\gitclones\handwritten-notes-app

# Only needed for the first configure or after changing CMakeLists/presets
cmake --preset windows-x64

# Incremental rebuild after code changes
cmake --build --preset windows-x64

# Unit tests: pen_service, presenter, layout_store (no window/GL needed)
ctest --test-dir build\windows-x64 --output-on-failure

# Or run the test executable directly
.\build\windows-x64\notes_tests.exe

# Launch the desktop app
.\build\windows-x64\notes.exe
```

Useful runtime options:

```powershell
.\build\windows-x64\notes.exe --perf-log
.\build\windows-x64\notes.exe --msaa 4
.\build\windows-x64\notes.exe --swap-interval 0 --perf-log
```

The build copies the root `assets` directory to `build\windows-x64\assets` as
a post-build step on `notes.exe`. If you change only files under `assets` and
no C++ file relinks, that copy does not rerun; copy the updated assets
manually or rebuild `notes`.

**Windows smoke test:** launch the app, draw with the mouse, click through the
pen panel (colors/tools/tips), resize the window, and check the terminal for
errors. For UI or rendering changes, compare `--perf-log` output with and
without your change.

## Android build and test

```powershell
cd C:\Users\Admin\Documents\gitclones\handwritten-notes-app\android

# Build the debug APK and native code incrementally
.\gradlew.bat :app:assembleDebug

# APK output:
# app\build\outputs\apk\debug\app-debug.apk
```

With a device connected:

```powershell
adb devices

# Install/update
adb install -r .\app\build\outputs\apk\debug\app-debug.apk

# Clear old logs, then launch
adb logcat -c
adb shell am force-stop com.example.handwrittennotes
adb shell am start -n com.example.handwrittennotes/.NotesActivity

# Native/app logs and crash logs (Ctrl+C to stop)
adb logcat -s SDL/APP AndroidRuntime
```

Launch with runtime options using `app_args`; keep the inner quotes so the
device shell passes them as one extra:

```powershell
adb shell am start -n com.example.handwrittennotes/.NotesActivity --es app_args "'--perf-log --swap-interval 0'"
```

**Android smoke test:**

- The app opens to the editor without crashing.
- UI renders; pen panel controls and canvas drawing work.
- Finger/mouse and stylus input both draw. With a stylus on supported
  hardware, look for `[wetpad]` log lines.
- Pen/marker strokes lift without a momentary blur/thickened edge; logcat shows
  `[wetpad] handover ...`, `[wetpad] cover ... ready ...`, and eventually
  `[wetpad] pad hidden` (not the timed fallback). Launching with `--msaa N`
  disables the wet pad and logs `Wet pad: off (hardware MSAA...)`.
- Rotate the device and background/resume the app; strokes and layout survive.
- `adb logcat -s SDL/APP AndroidRuntime` shows no fatal errors or JNI/EGL
  failures.
- For latency-sensitive changes, launch with `--perf-log` and compare the
  `perf:` lines. See `docs/latency.md` and `docs/android-wet-pad.md` for the
  log format and measurement notes.

There are no Android unit or instrumentation tests configured. `notes_tests`
is built only for desktop, so Android verification is build + install + manual
on-device testing, while the pure logic tests run on Windows.

If Android native configuration gets stale after changing Gradle CMake
arguments, clean and rebuild:

```powershell
.\gradlew.bat clean
# If it is still stale, delete the generated app\.cxx cache, then rebuild:
.\gradlew.bat :app:assembleDebug
```

## Formatting C/C++

The repository uses a root `.clang-format` with `BasedOnStyle: Google`. VS
Code uses the installed C/C++ extension as the default formatter and formats
C/C++ files on save; `.vscode/settings.json` pins
`C:\Program Files\LLVM\bin\clang-format.exe` on this machine. Update or remove
that path on other machines.

To format all project C/C++ files manually from the repository root:

```powershell
$sources = Get-ChildItem src, tests -Recurse -File -Include *.cpp, *.h, *.hpp, *.cc, *.cxx
$sources | ForEach-Object { clang-format -i $_.FullName }

# Verify everything is formatted (no output means clean)
clang-format --dry-run --Werror $sources.FullName
```

There is currently no build-time formatting target in CMake.
