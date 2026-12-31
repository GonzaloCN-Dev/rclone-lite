# Rclone Lite — Agent Notes

Windows-only (10/11 x64) GUI for the external `rclone` binary. C++20 + Slint 1.19.0 (compiled via CMake FetchContent) + nlohmann/json. User-facing strings and README are in Spanish; keep UI text in Spanish.

## Build

- Use `cmd /c .\build.bat` (defaults to `Release`; optional arg `Debug`). It locates Visual Studio's `vswhere.exe`, `vcvars64.bat`, bundled CMake and Ninja — CMake/Ninja do not need to be on `PATH`. Rust stable toolchain is required (Slint build).
- **Reconfigure gotcha:** `build.bat` only runs `cmake -S . -B build` when `build\build.ninja` does not exist. After editing `CMakeLists.txt` sources/options or switching Release↔Debug, re-run CMake configure yourself from a VS dev shell (or delete `build\build.ninja` / `build\CMakeCache.txt` first):
  `cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build build`
- First configure needs internet (fetches Slint `v1.19.0` and `nlohmann/json` `v3.12.0`). Output is `build\RcloneLite.exe` next to `slint_cpp.dll`.
- Renderer is intentionally software: CMake disables Skia, enables FemtoVG + software renderer, and `src/main.cpp` forces `SLINT_BACKEND=winit-software` when unset (OpenGL shows a blank window on some drivers). Do not switch renderers casually.
- Sources must stay UTF-8 (MSVC `/utf-8` is set; `resources/app.rc` has `#pragma code_page(65001)`). In Windows PowerShell 5.1, use `Get-Content -Encoding utf8` to avoid mojibake.

## Tests

- Run: `ctest --test-dir build --output-on-failure` (after building).
- Both test binaries use a plain `main()` + `require(...)` helper — **no GoogleTest/Catch2 and no per-test-case filter**. Filter by binary only: `ctest --test-dir build -R RcloneLiteLogicTests --output-on-failure`. You can also run `build\RcloneLiteLogicTests.exe` directly.
- Test targets compile only `diagnostics`, `platform`, `proc`, `rclone`, `scheduler`, `store` (plus the test file). Logic in `controller.cpp` or `updater.cpp` is **not linked into tests**; testable pure logic belongs in one of the linked modules or headers like `src/close_policy.h`.
- `RcloneLiteLogicTests` redirects process `APPDATA` to a temp folder for `Store` tests. Setting `RCLONE_LITE_TEST_TASK_SCHEDULER=1` additionally creates and deletes a real per-user Windows Scheduled Task (`schtasks.exe`); leave it unset locally unless testing Task Scheduler integration (CI sets it).
- `RcloneLiteRcloneIntegrationTests` returns code 77 (CTest `SKIP_RETURN_CODE 77`, shown as skipped) unless `RCLONE_EXE` points to a real `rclone.exe`. It tests local-to-local transfers in `%TEMP%` only — no cloud credentials needed.

## Architecture & conventions

- **Entry points & modes:** `src/main.cpp` handles `--minimized`, `--run-due-jobs` (headless scheduled jobs via `rl::run_scheduled_jobs_headless()`, no UI window), and `rclonelite://` retry URIs. Normal launches call `signal_existing_instance()` and exit if an instance is already running — launching a second copy of the exe will not open a new window.
- **UI wiring:** `ui/app.slint` is the root (`slint_target_sources` generates `app.h`). Shared state and callbacks live in the `Backend` global singleton in `ui/backend.slint`; `src/controller.cpp` (~3.5k lines) implements `run_app` and binds those callbacks. When adding UI features, touch `ui/backend.slint` + `.slint` pages/components + `controller.cpp` together.
- **Threading rules in `controller.cpp`:** blocking rclone calls run on detached worker threads via `spawn(...)`; UI properties are updated only via `post(...)` (`slint::invoke_from_event_loop`). Keep both wrappers: worker exceptions must never escape (they `std::terminate` the app).
- **rclone is a child process, not a library:** `src/proc.cpp` runs processes; `src/rclone.cpp` builds and validates arguments. Path/flag validation (e.g. `valid_path_spec` rejecting leading `--flags` and comma-backend-option injection) is deliberate — preserve it when changing imports or job options.
- **One transfer at a time** is enforced by the global named mutex `Local\RcloneLiteTransferInProgress` (`transfer_lock_busy()`), and updates/exit also defer while transfers run. Preserve this invariant.
- **Data & secrets:** app state is stored in `%APPDATA%\RcloneLite` (`src/store.cpp`, with backup recovery). Remote credentials belong to rclone's own config (`%APPDATA%\rclone\rclone.conf`) — never commit or log them.
- **Slint licensing:** Slint attribution must remain visible in **Ajustes → Acerca de** (see `README.md`).

## Release / installer

- Source of truth for `APP_VERSION` and updater checks is `CMakeLists.txt` (`project(... VERSION ...)`). On a version bump, update together: `CMakeLists.txt`, `installer/RcloneLite.iss` (`AppVersion`), `README.md` (installer URLs/names), and `RELEASE_NOTES.md`. (`resources/app.rc` `FILEVERSION` is currently stale `1.1.6` — do not rely on it.)
- Build installer: run `build.bat` first, then `powershell -ExecutionPolicy Bypass -File .\installer\build-installer.ps1`. It bundles `build\RcloneLite.exe`, `slint_cpp.dll` and MSVC redist CRT DLLs into `installer/payload/` and runs Inno Setup 6 `ISCC.exe`, writing `dist\RcloneLite-Setup-<ver>.exe`.
- Releases are tag-driven: pushing `v*` runs `.github/workflows/windows.yml`, which tests against pinned rclone (`v1.76.0`), builds the installer, and publishes a GitHub Release with `--notes-file RELEASE_NOTES.md`. The script does not create releases locally.
