# imgv plan — GitHub releases + in-app updater

**Date:** 2027-01-01 · **Status:** implemented and verified (see Outcome).

## Goal (expected behavior)

1. Releases are created on GitHub from a version tag with a predictable artifact contract.
2. On launch, imgv checks the latest GitHub release in the background.
3. When a newer version exists, a button appears at the top right of the toolbar
   (`Update to vX.Y.Z`) telling the user an update is available.
4. The user clicks it: imgv downloads and verifies the new exe, closes the window, applies the
   update, and reopens the window with the same image (and window placement).
5. Any failure leaves the user with a working viewer and a clear status message; nothing is
   silently lost or written.

## Current state (verified)

- Repo `w3barsi/imgv`, branch `master`. No `.github/`, no tags/releases yet; `gh` CLI is not
  installed on the dev machine (web UI or `gh` install + login needed for publishing).
- Release build: `blood build imgv.main --release -o dist\imgv.exe` produces one standalone
  ~3.7 MB native Windows exe (no runtime DLLs). PE `ProductName`/`FileVersion` come from
  `package.blood` (`name`, `version: "0.1.0"`); icon/metadata come from the currently uncommitted
  `windows: Windows { icon: "win/imgv.ico" }` line plus `win/imgv.ico`. Commit those before the
  first release.
- The app version lives in two places: `package.blood` (`version`) and `app.blood` `--version`
  (hardcoded `"imgv 0.1.0"`).
- `main.blood` provides `std.sys.Host`, `std.tasks.PoolTasks`, `ui.WindowHost`,
  `windesk.Host.Live`, `windesk.DesktopSys`, `imgv.Wic` and calls `imgv.run_app()`.
- `run_app` (`app.blood`): parses `std.os.args()` (`--help`, `--version`, first non-dash arg = file),
  opens `ui.app.Runner`, loads the file, runs the `r.next(...)` loop with `pump_refine` and
  `drain_gpu` between turns, and joins the `refine_worker` thread via channels. `scope` joins
  every task on exit, so any update worker must finish promptly on quit or be cancelled.
- Toolbar: `draw_toolbar` (`app.blood` ~920-958) has left actions, a `tb-grow` fill spacer, then
  right-aligned Copy / Paste / Save / Save As / Info. Buttons use `v.button_styled(id, label,
  style, Msg)`; the theme exposes `accent`. `State` holds `path`, `title`, `modified`,
  `has_image`, `status`, `fullscreen`; `Msg.Quit` calls `cmds.quit()`; fullscreen uses
  `cmds.fullscreen()`. `ui.app.Runner` also exposes `window_handle(ui.app.MAIN)` (the UI host's
  opaque shell handle, not a Win32 HWND, 0 before open), `request_quit()` (safe from the loop
  body), `invalidate(id)` and `send(id, msg, on)`.
- Window: `shell` declares `sh.window(ui.app.MAIN, s.title, 1080.0, 720.0)`; app code has no
  window-placement API. `windesk.open_url(url)` exists (strict https/http/mailto validation).
  C window placement helpers accept a real HWND (tests/harness) or a host handle; for a host
  handle they resolve the process's visible top-level window (verified on Windows).
- Windows FFI pattern: `win/wic.c` + `package.blood` (`ffi.symbols: ["imgv_wic_*"]`,
  `c_sources`, libs) + `shareable extern service` in `wic.blood` (callable from worker threads).
- Blood std: `std.json` (typed + Cursor), `std.sys.Fs` (read/write/atomic/mutations), `std.os.args`,
  `std.tasks`/`fork`/channels; no SHA-256 in std. Official `http`/`tls` packages exist, but Blood
  TLS/crypto is documented pre-alpha and unaudited, so it must not guard downloading and running an
  executable. Use Windows WinHTTP + CNG (`bcrypt`) in the C shim instead.
- Windows locks a running exe against overwrite/delete; a running exe may be renamed, but the
  updater must not rely on moving its own running image. The replacement must be a same-volume
  atomic move of a *separate* staged file. No modal dialog system inside imgv; statuses go to
  `s.status`. The helper has no window and may use `MessageBoxW`.
- Blood 0.0.26 on Windows is installed from a release archive (`blood-0.0.26-windows-x86_64.zip`,
  SHA-256 `99ce754484151e748bb0a02d67c5e2889c25ba56f1b1a805a28bc4d96d3f3cbb`); `blood toolchain
  install/default` do not work on Windows. Clang 16+ is required. `blood test` supports `-k` but no
  exclude filter; `loader_tests.blood:76` decodes AVIF/HEIC with WIC codecs that bare Windows
  runners may not have.

## Design

### 1. Release contract and GitHub automation

- **Versioning:** SemVer `MAJOR.MINOR.PATCH`. Single source of truth for the app: new `version.blood`
  exports `APP_VERSION: str = "0.1.0"`, plus the repository identity constants used by the check,
  URL policy, page URL and test overrides: `REPO_OWNER = "w3barsi"`, `REPO_NAME = "imgv"`.
  `--version` prints `imgv ${APP_VERSION}`. `package.blood` `version` must match `APP_VERSION`;
  `version_tests.blood` reads `package.blood` (relative to the package root, like existing tests
  read `testdata/`) and asserts equality. The release workflow fails if tag / `package.blood` /
  `APP_VERSION` disagree.
- **Toolchain pin:** add `toolchain: "0.0.26"` to `workspace.blood` (matches the release workflow
  binary and `package.lock` dependency tag v0.0.26).
- **Tag:** annotated `vX.Y.Z` (e.g. `v0.1.0`), pushed to `origin/master`.
- **Release assets** (stable names, required by the updater):
  - `imgv.exe` — the release build.
  - `imgv.exe.sha256` — `<lowercase hex>  imgv.exe\n` (fallback when the release API asset
    `digest` field is unavailable). Generated with a lowercase hash, two spaces, filename, LF.
- **Workflow `.github/workflows/release.yml`:**
  - Trigger: `push` of tags `v*` only. No `workflow_dispatch` in v1 (branch dispatch conflicts
    with the tag contract). Release flow is tag push.
  - `permissions: { contents: write }`, `runs-on: windows-latest`, PowerShell steps.
  - Install pinned Blood: download the official v0.0.26 Windows archive
    `blood-0.0.26-windows-x86_64.zip`, verify SHA-256
    `99ce754484151e748bb0a02d67c5e2889c25ba56f1b1a805a28bc4d96d3f3cbb` before extraction,
    extract under the runner temp/profile, add its `bin` directory to `PATH`, and assert
    `blood --version` reports 0.0.26. Verify `clang --version` is 16+ (windows-latest ships
    LLVM; fail early with a clear message if not).
  - Verify `github.ref_name` == `v` + `package.blood` version == `v` + `version.blood`
    `APP_VERSION` (simple PowerShell regex; tag check covers the tag side, the unit test covers
    package vs APP_VERSION).
  - `blood check`, `blood test`, `blood lint` (0 imgv findings), then
    `blood build imgv.main --release -o dist\imgv.exe` (create `dist` if needed).
  - CI codec handling: edit the `load_file opens ICO, AVIF and HEIC samples` test in
    `loader_tests.blood` to probe each codec with `Wic.info`; when it returns 3 (Unsupported),
    skip only that format's AVIF/HEIC decode assertions and keep the ICO check. No CI test filter
    and no Store codec installation; CI stays green on a bare runner without hiding other loader
    failures. Codec tests still assert full decodes on machines that have the codecs.
  - Write `dist\imgv.exe.sha256` from the built exe (lowercase SHA-256).
  - Publish idempotently: if no release exists for the tag, create a **draft** release
    (`title imgv vX.Y.Z`, generated notes); upload `imgv.exe` and `imgv.exe.sha256` with
    `gh release upload --clobber` (works on reruns after a failed upload); verify both assets are
    listed; then publish the draft (`gh release edit --draft=false`). If rerun after publication,
    re-upload with `--clobber` and keep it published. Drafts and prereleases are ignored by
    `releases/latest`, so users never see a half-uploaded release.
- **Release flow:** bump `version.blood` + `package.blood` → commit → annotated tag
  `git tag -a vX.Y.Z -m "imgv vX.Y.Z"` → `git push origin vX.Y.Z` → workflow publishes. Manual
  fallback remains the web UI upload of the same two assets as a published release.

### 2. Update check (background, silent)

- `GET https://api.github.com/repos/w3barsi/imgv/releases/latest` (built from `REPO_OWNER`/
  `REPO_NAME`) with headers `User-Agent: imgv/<APP_VERSION>`,
  `Accept: application/vnd.github+json`, `X-GitHub-Api-Version: 2022-11-28`.
- Response cap 1 MiB; only HTTP 200. Timeouts 5 s connect / 10 s total per request. Any network,
  TLS, HTTP, timeout, cancel, size-cap, JSON or parse failure is silent: phase returns to `Idle`
  (no button, no status).
- Fields used: `tag_name`, `assets[].name`, `assets[].browser_download_url`, `assets[].digest`
  (`sha256:<hex>`), `assets[].size`, `html_url`.
- Pure release parsing (`release_from_json` in `version.blood`):
  - Show only when `tag_name` parses strictly as `vMAJOR.MINOR.PATCH` and is strictly newer than
    `APP_VERSION`. Prerelease/build-suffixed tags, malformed JSON, missing asset, older/equal
    version → treated as “no update”. Numeric components compared as integers.
  - Select asset named exactly `imgv.exe`; its URL must pass the asset URL policy (below). If
    `size` is present and > `MAX_UPDATE_BYTES` (20 MiB), reject as no update.
  - **Digest resolution (always verified before `Available`):**
    - If asset `digest` is a string `sha256:<64 hex>`, normalize to lowercase and use it.
    - If `digest` is present but malformed, reject the release as no update (do not fall back to a
      weaker/ambiguous path).
    - If `digest` is absent/null, require an `imgv.exe.sha256` asset with a URL passing the same
      asset URL policy; mark `UpdateInfo.checksum_url` for a second fetch. If that asset is missing
      or its URL is invalid, reject as no update.
  - Validate `html_url` as the release page URL (`https://github.com/w3barsi/imgv/releases/...`);
    keep it as `UpdateInfo.page_url` (empty if invalid; page URL is only used for helper failure
    text, never for download).
- **Checksum fallback fetch** (in the update worker, still during `Checking`, silent on failure):
  `GET checksum_url` with the same headers/timeouts/cancel and a 4 KiB cap. Parse pure
  `parse_checksum_file`: trim outer whitespace/CR/LF, first token must be exactly 64 hex chars
  (normalize lowercase), optional second token must be `imgv.exe` or `*imgv.exe` when present; any
  other content or fetch failure → no update (`Idle`). Available is only entered with a valid
  64-hex `sha256`.
- Runs once per normal launch on a worker thread (`fork` + request/result channels, same shape as
  `refine_worker` / `pump_refine`), with a `pump_update` in the `run_app` loop and a shell timer
  (`sh.every("update-poll", UPDATE_POLL_NS = 50 ms)`) only while `Checking` or `Downloading` is
  declared in `State`. Skip the check entirely for `--help`, `--version`, `--apply-update`, and
  `IMGV_NO_UPDATE_CHECK=1` (exact value `"1"`). A `--reopen` relaunch is a normal launch and may
  check (it normally finds the same version).
- **Cancellation/lifecycle:** one cancel context per run (`UpdateSys.cancel_new()`), passed to
  every C HTTP call. The C shim runs WinHTTP asynchronously and waits on completion or the cancel
  event; signalling aborts the request promptly (connect/read/total timeouts also bound it). Right
  after the `while r.next(...)` loop ends, the scope signals cancel **before** closing the request
  channel and joining the update worker (refine worker joins as today). Closing the window during
  a check or download therefore exits promptly instead of waiting for the network; the cancelled
  download deletes its `.part` file. The worker checks cancellation between phases.
- New `State` fields:
  - `update_phase` (`Idle` / `Checking` / `Available` / `Downloading`) — no `Failed` phase; check
    failures return to `Idle` silently.
  - `update_version`, `update_asset_url`, `update_sha256`, `update_asset_size`,
    `update_page_url`, `update_gen`, `update_busy`, `update_pending`.
- Worker/channel flow:
  - `UpdateReq` (`Check { gen }` / `Download { url, sha256, version, gen }`), `UpdateRes` with
    echoed `gen` and typed outcome. Capacity 1 request / 2 results.
  - On launch with checks enabled: state starts `Checking`; worker is spawned in the scope; the
    initial `Check { gen: 1 }` is sent before the first `r.next` turn and `update_busy = true`.
    When checks are disabled, no request is sent and phase stays `Idle` (an idle worker waiting on
    the channel is closed and joined at exit, or the worker is skipped; either way no timer).
  - `handle_msg` only changes state. `pump_update` (loop body, never blocks):
    1. Drain every `UpdateRes`; ignore results whose `gen != update_gen`. `update_busy = false`.
       - Check result: on success adopt `UpdateInfo` → `Available`; failure → `Idle` (silent).
       - Download result: success → capture relaunch state and spawn helper (below); spawn failure
         → `Available`, `s.status = "Couldn't start the update."`; network/HTTP/I/O failure →
         `Available`, `s.status = "Couldn't download the update."`; checksum mismatch →
         `Available`, `s.status = "Couldn't verify the update."`. Never transition to a hidden
         error state; clicking retries. `Cancelled` only happens during quit (no UI).
       - Call `r.invalidate(ui.app.MAIN)` whenever phase/button/status changed.
    2. If `update_pending` and !`update_busy`: clear `update_pending`, bump `update_gen`, send
       `Download` via `req_ch.try_send`. If the send fails, revert to `Available` with
       `"Couldn't download the update."` and invalidate.
    3. On successful helper spawn: call `r.request_quit()` (not `cmds.quit()`, which is only
       available inside the update closure) and let the loop exit. The window closes, the old
       process exits, and the helper takes over.
  - Shell timer: `sh.every("update-poll", 50 ms, Msg.UpdateTick)` while `update_phase` is
    `Checking` or `Downloading` (including while `update_pending`); omitted when `Idle` or
    `Available`, so idle costs nothing. `Msg.UpdateTick` has an empty handler like `RefineTick`.

### 3. Toolbar button (top right)

- In `draw_toolbar`, add a button at the far right after `tb-info`, visible only while
  `update_phase` is `Available` or `Downloading`:
  - `Available`: accent styling (`bg: theme.accent`, contrasting text, visibly distinct
    hover_bg/pressed_bg), label `Update to vX.Y.Z` (shorten to `Update vX.Y.Z` if it does not fit
    at 1080 pt), sends `Msg.UpdateClick`.
  - `Downloading`: label `Updating…`, click ignored.
  - Hidden otherwise (`Idle`/`Checking`), so the normal toolbar is unchanged and silent check
    failures add no chrome.
- On `Msg.UpdateClick`:
  - If `s.modified` → `s.status = "Save your changes before updating."`, do nothing (protects
    unsaved rotate/flip edits and pasted images, which cannot be restored on relaunch).
  - Otherwise if `Available` → set `Downloading`, `update_pending = true`, and
    `s.status = "Downloading update…"`. `pump_update` performs the channel send (above).
  - Ignore clicks in any other phase (`Downloading` disables retry until the attempt finishes).
- Failure behavior: download/verification/spawn failure returns to `Available` with the matching
  status above; clicking retries. The toolbar button stays visible so retry is obvious. No modal
  dialog in the viewer.

### 4. Download and verification

- Download directory: `%LOCALAPPDATA%\imgv\updates\` obtained via `UpdateSys.local_appdata()`
  (`SHGetKnownFolderPath(FOLDERID_LocalAppData)` in the live C shim; no dependence on the env var
  being present). Create the directory (`make_dir_all`). Target final file
  `imgv-<version>.exe`.
- Atomic download: C writes to `imgv-<version>.exe.part`, hashes incrementally with BCrypt
  (`bcrypt.lib`) and verifies against the expected digest, flushes/closes, then renames
  `.part` → final with `MoveFileExW(..., MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)`.
  On any failure/mismatch/cancel the `.part` file is deleted; the final path is never left with an
  unverified file.
- `win/update.c` via WinHTTP asynchronous mode (internal status callback + per-call completion
  event; no Blood callbacks): `WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY` with system proxy fallback,
  system TLS/certificate validation, explicit redirect policy
  `WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP`, max 5 redirects. Connect timeout 5 s,
  idle receive timeout 10 s, total download timeout 120 s, sized cap `MAX_UPDATE_BYTES` =
  20 MiB checked while streaming (and against Content-Length when present). Every wait also
  watches the run's cancel event; cancel closes handles and returns `Cancelled` promptly.
- **URL policy (pure `version.blood`, enforced before any request and again in C for scheme):**
  - Asset and checksum URLs: `https` scheme exactly, host exactly `github.com` (case-insensitive),
    no userinfo/port, no query/fragment, path starts `/w3barsi/imgv/releases/download/` after
    percent-decoding/rejecting `..` segments. Only the initial API-provided URL is checked;
    WinHTTP redirects are followed only over HTTPS (GitHub redirects assets to
    `release-assets.githubusercontent.com`), with HTTPS→HTTP downgrade disabled.
  - Page URL: `https://github.com/w3barsi/imgv/releases/...` (used only for helper message text
    and optional browser open).
  - Digest format: exactly 64 hex chars after normalizing; compare lowercase.
- No progress percentage in v1 (3.7 MB download); deterministic status text. A progress callback
  can be added later via `allow_callbacks` + FFI callback if wanted.
- Startup cleanup (normal viewer launch only, never helper mode): best-effort delete
  `updates\*.part` older than 1 hour, `updates\imgv-*.exe` older than 1 day, and
  `<current_exe>.new` older than 1 day. Age thresholds avoid racing a helper, a just-finished
  download, or a concurrently started second instance; stale files are removed on a later launch.

### 5. Apply, replace, relaunch

Expected UX: click → window closes → exe replaced → new version reopens the window and file.

- **Old instance, after download verification succeeds (in `pump_update`):**
  1. Capture relaunch state: absolute `s.path` via `UpdateSys.full_path` (when non-empty; folder
     position is restored by `Folder.scan(path)`), the `fullscreen` flag, the validated
     `update_page_url`, and — when not fullscreen — window placement from
     `UpdateSys.placement_get(Runner.window_handle(ui.app.MAIN))` (the host handle resolves to the
     viewer's top-level window; `GetWindowPlacement`: normal rect + maximized flag). If the window
     is currently fullscreen, omit `--window` and pass
     `--fullscreen` only; the new instance reopens fullscreen at its default normal size (exiting
     fullscreen returns to 1080×720 rather than the pre-fullscreen rect). Zoom/pan are not
     preserved (reopens at Fit); unsaved changes were already blocked.
  2. Build the helper command line with the pure helper-arg builder and spawn the downloaded exe
     detached, *before* quitting:
     `"<updates>\imgv-<ver>.exe" --apply-update "<current_exe>" <current_pid> [--reopen "<abs file>"] [--window x,y,w,h,max] [--fullscreen] [--page "<url>"]`
     (`current_exe` from `GetModuleFileNameW`, pid from `GetCurrentProcessId`, proper Windows argv
     quoting in C; paths resolved absolute). If spawn fails → `Available`, status
     `"Couldn't start the update."`, stay open.
  3. On spawn success call `r.request_quit()`; the Runner tears down, old process exits.
- **Helper mode** (`--apply-update` handled at the very top of `run_app`, before `Runner.open`
  and before normal arg parsing; no window, no update check):
  1. Parse and validate helper args purely. Bad/missing args → exit 2 without touching files or
     relaunching.
  2. Wait for old PID exit (`OpenProcess(SYNCHRONIZE)` + `WaitForSingleObject`, 15 s timeout;
     treating an already-gone process as exited). Timeout means the old process is still alive:
     show the error box (with validated page URL) and exit **without** replacing or starting a
     second old instance.
  3. Stage: copy the helper's own running exe to `<old_exe>.new` in the install directory
     (`CopyFileW`, retry on `ERROR_ACCESS_DENIED`/`ERROR_SHARING_VIOLATION` for ~10 s). This works
     across volumes and never moves the running helper image. If staging fails, the old exe is
     untouched: delete `.new` best-effort, show the error box, start the old exe again with the
     relaunch args, exit.
  4. Replace: `MoveFileExW(<old_exe>.new, old_exe, MOVEFILE_REPLACE_EXISTING |
     MOVEFILE_WRITE_THROUGH)` retrying on `ERROR_ACCESS_DENIED`/`ERROR_SHARING_VIOLATION` for
     ~10 s (antivirus, another imgv instance). This is a same-volume atomic replacement after the
     old process exited; there is no `.old` rename, so a failure or crash leaves the old exe
     intact at its path and never a missing exe. On failure delete `.new`, show the error box,
     start the old exe with the relaunch args, exit.
  5. Success: start `<old_exe>` with the relaunch args (`--reopen`, `--window`/`--fullscreen`),
     exit helper. Helper's own updates-dir exe is left for age-based startup cleanup (it cannot
     delete its running image).
  6. Error box: `MessageBoxW` with a Yes/No prompt (“imgv couldn't install the update. The
     current version was kept. Open the release page?”); Yes opens `page_url` with
     `ShellExecuteW` only when it passes the page URL policy. If restarting the old exe fails, the
     message says to launch imgv manually. No silent self-elevation.
- **New instance startup:**
  - Parse `--reopen <abs path>`, `--window x,y,w,h,max`, `--fullscreen` before normal arg parsing;
    load the file as today. On the first loop turn where `Runner.window_handle(ui.app.MAIN)` is
    non-zero, apply placement via `UpdateSys.placement_apply(hwnd, ...)` (`SetWindowPlacement`;
    `r.wake_now()` before the first turn so this does not wait for the idle sleep when update
    checks are disabled); if `--fullscreen`, send an internal `Msg.RestoreFullscreen` (or
    equivalent) through the normal handler so `s.fullscreen = true` and `cmds.fullscreen()` runs
    without the hint status.
  - Best-effort stale cleanup as in §4 (normal startup only).
- **Install location:** portable exe in a user-writable folder is the supported setup
  (`%LOCALAPPDATA%\Programs\imgv\imgv.exe` suggested). In an unwritable folder staging fails
  before anything is replaced; the helper shows the message and restarts the old version.
- **Edge cases:** user closes app during download (cancel aborts HTTP promptly; `.part` deleted by
  C, process exits without waiting for the network); old process already gone (wait returns
  immediately); old process stuck on exit (15 s wait timeout → message, no replacement, no duplicate
  launch); second instance holding the exe (replace retries ~10 s, then old intact recovered with
  message); crash after staging leaves only `<exe>.new` (old intact, stale cleanup age-based);
  crash during atomic replace yields either old or new at the path; no file open (reopens empty
  window); reopened file missing/unreadable (normal load error overlay); two update clicks
  (Downloading/pending disables click); fullscreen update (reopens fullscreen, normal placement not
  preserved).

### 6. Windows C shim — new `win/update.c`

Stateless per call (WinHTTP/process/file handles opened and closed inside) except for one
per-run cancel context (event + list of active asynchronous request handles); exposed through a
`shareable extern service UpdRaw` (like `Wic`), wrapped by `pub service UpdateSys` with `Live`
and `Memory` (scriptable fake) hosts for tests — same pattern as `windesk.Host`.

| Function | Purpose |
|---|---|
| `imgv_upd_cancel_new() -> u64` | Create/reference a cancel context (manual-reset event + active-handle list) |
| `imgv_upd_cancel_signal(handle)` | Signal cancel; abort in-flight WinHTTP request(s) |
| `imgv_upd_cancel_free(handle)` | Release context after worker join |
| `imgv_upd_http_get(url, headers, out_buf, cap, out_len, cancel) -> i32` | Async HTTPS GET for release JSON / fallback checksum; timeouts, redirect policy, status codes, cap |
| `imgv_upd_download(url, dest_path, expected_sha256, max_bytes, cancel) -> i32` | Async streaming HTTPS GET to `<dest>.part`, incremental BCrypt SHA-256, verify, atomic rename, delete `.part` on failure |
| `imgv_upd_local_appdata(out_buf, cap, out_len) -> i32` | `SHGetKnownFolderPath(FOLDERID_LocalAppData)`, UTF-8 |
| `imgv_upd_exe_path(out_buf, cap, out_len) -> i32` | `GetModuleFileNameW`, UTF-8 |
| `imgv_upd_full_path(in, out_buf, cap, out_len) -> i32` | `GetFullPathNameW`, UTF-8 absolute path |
| `imgv_upd_pid() -> u32` | `GetCurrentProcessId` |
| `imgv_upd_spawn(exe, args, detach) -> i32` | `CreateProcessW` with correct Windows argument quoting |
| `imgv_upd_wait_pid(pid, timeout_ms) -> i32` | Wait for old instance exit (`0` exited/already gone, `1` timeout, `2` error) |
| `imgv_upd_stage_self(old_exe, timeout_ms) -> i32` | Copy own running exe to `<old_exe>.new` (overwriting a stale `.new`) with retry |
| `imgv_upd_replace_exe(old_exe, timeout_ms) -> i32` | Retry `MoveFileExW(.new → old, REPLACE_EXISTING | WRITE_THROUGH)`; delete `.new` on failure |
| `imgv_upd_window_placement_get(hwnd, out x, y, w, h, max) -> i32` | `GetWindowPlacement` on the given HWND, or the process's visible top-level window when given the UI host handle (normal rect + maximized) |
| `imgv_upd_window_placement_apply(hwnd, x, y, w, h, max) -> i32` | `SetWindowPlacement` on the given HWND / resolved own top-level window |
| `imgv_upd_error(text, page_url) -> i32` | Helper `MessageBoxW` Yes/No + validated `ShellExecuteW` release page |

- **C return codes** (documented in `update_sys.blood` and mapped to typed Blood results):
  `0` ok, `1` cancelled, `2` network/TLS/timeout, `3` HTTP non-success, `4` response too large /
  buffer too small, `5` file I/O, `6` checksum mismatch, `7` invalid argument/URL. Functions use
  the applicable subset. `UpdateSys` distinguishes download failure (1/2/3/4/5) from verification
  failure (6) for the two status messages.
- `UpdateSys` contract (T3 delivers before T4):
  - Types: `HttpGetResult` (`Ok(Vec<u8>)` / `Cancelled|Network|HttpStatus|TooLarge|Invalid`),
    `DownloadResult` (`Ok` / `Cancelled|Network|HttpStatus|TooLarge|Io|ChecksumMismatch|Invalid`),
    `Placement { x, y, w, h, max }`, `WaitOutcome { Exited, Timeout, Error }`.
  - Methods: `cancel_new() -> u64`, `cancel_signal(u64)`, `cancel_free(u64)`,
    `http_get(url, max_bytes, cancel) -> HttpGetResult`,
    `download(url, dest, sha256, max_bytes, cancel) -> DownloadResult`,
    `local_appdata() -> str`, `exe_path() -> str`, `full_path(path) -> str`, `pid() -> u32`,
    `spawn(exe, args, detach) -> bool`, `wait_pid(pid, timeout_ms) -> WaitOutcome`,
    `stage_self(old_exe, timeout_ms) -> bool`, `replace_exe(old_exe, timeout_ms) -> bool`,
    `placement_get(hwnd) -> Option<Placement>`, `placement_apply(hwnd, placement) -> bool`,
    `error_box(text, page_url)`.
  - `Memory` host records calls and returns scripted results for every method (including
    download outcome, wait/stage/replace outcomes, placement round-trip, spawn failure) so T4 can
    test orchestration without touching disk/network/windows.
- `package.blood`: add `win/update.c` to `windows.c_sources`, `imgv_upd_*` to `ffi.symbols`,
  `winhttp` + `bcrypt` to `windows.libs` (T3 owns these manifest additions; keep existing fields
  and the uncommitted icon line intact).
- `main.blood`: provide `UpdateSys.Live` in the existing `provide { ... }` list; adjust
  `run_app`'s `needs` list (`blood check` enforces this).

### 7. Pure update model — new `version.blood`

- `APP_VERSION`, `REPO_OWNER`, `REPO_NAME`, `UpdateInfo { version, tag, asset_url, sha256,
  checksum_url, size, page_url }`, `semver_parse` / `semver_newer(local, remote)`,
  `release_from_json(body)` (parse with `std.json.Cursor`; asset selection; digest/checksum URL
  rules; size cap; URL checks), `parse_checksum_file(text)`, `is_valid_sha256` /
  `normalize_sha256`, asset/checksum/page URL policy predicates,
  helper/relaunch argument build + parse (`--apply-update`, `--reopen`, `--window`, `--fullscreen`,
  `--page`), window placement struct/parse, status/button label helpers. All pure and
  unit-tested; no I/O or FFI here.

## Task breakdown

| Task | Owner | Depends | Owns (write) |
|---|---|---|---|
| T1 Release workflow + version contract | subagent | — | `.github/workflows/release.yml`, `workspace.blood`, `loader_tests.blood` (codec guard only) |
| T2 Pure update model | subagent | — | `version.blood`, `version_tests.blood` |
| T3 Windows update shim + Blood bindings | subagent | — | `win/update.c`, `update_sys.blood`, `update_sys_tests.blood`, `package.blood` (FFI/C-source/lib entries only) |
| T4 Update orchestration + worker + fake-host tests | subagent | T2, T3 | `update.blood`, `update_tests.blood` |
| T5 App integration | main session | T2, T3, T4 | `app.blood`, `main.blood` |
| T6 E2E release drill + fresh review | main + subagent | T1, T5 | none (review); PLAN.md outcome |

Acceptance per task:
- T1: on a fork/test repo, pushing a test tag runs check/test/lint/build and publishes a
  draft→published release with `imgv.exe` + `imgv.exe.sha256`; version mismatch fails the job;
  rerunning the workflow after the release exists succeeds via `--clobber`; CI passes without Store
  codecs thanks to the loader test probe guard.
- T2: tests cover strict semver, JSON variants (digest present, digest absent + `.sha256`, digest
  malformed, missing checksum asset, oversized asset, non-semver/prerelease tags, bad URLs),
  checksum file parsing, URL/redirect policy inputs, helper/relaunch arg round-trips with spaces,
  quotes, backslashes, non-ASCII and negative coordinates.
- T3: compiles `-std=c23 -Wall -Wextra -Wpedantic` clean (Windows SDK warnings suppressed only
  around headers if unavoidable); C scratch harness proves SHA-256 vectors, local/HTTPS fetch and
  status/cap handling, cancellation aborting a slow transfer promptly, download `.part`→final
  rename and digest-mismatch cleanup, `stage_self`/`replace_exe` on temp copies (including a
  different-volume install directory when available), locked-exe retry, wait timeout, placement
  get/apply on a real test window; `UpdateSys` Live + Memory compile and basic fake-host tests
  pass after the `package.blood` manifest addition.
- T4: fake `UpdateSys` tests cover no-update (404/malformed/older), available with digest,
  available via checksum fallback fetch, checksum fetch failure, modified guard, download failure,
  checksum failure, spawn failure, success (spawn + request_quit), cancel on quit, stale
  generation ignored, and pending-download send failure.
- T5: live: button appears for a newer release; click with an open image closes, replaces, and
  reopens the same file/window; `--apply-update` never opens UI or checks for updates; closing
  during download exits promptly; no update → no visual change; offline → silent; fullscreen
  relaunch opens fullscreen and exits to default size.
- T6: all gates + failure drills + review findings applied.

## Tests and verification

- `blood check`, `blood test`, `blood lint` (0 imgv findings), `blood build imgv.main --release
  -o dist\imgv.exe`, C strict compile.
- Unit tests: `version_tests.blood`; orchestration `update_tests.blood` with `UpdateSys.Memory`;
  `update_sys_tests.blood` for fake host; existing tests unchanged except the loader codec probe
  guard.
- C shim harness (out-of-tree scratch): SHA-256 known vectors; WinHTTP GET timeout/error/cap codes
  (local HTTP test server for transport plus the pure URL policy tests; cancellation uses a slow
  local endpoint); download + digest match/mismatch `.part` cleanup; spawn/wait/stage/replace/
  relaunch using copies in a temp directory (including a kept-open exe to exercise retries, and a
  second temp root on another volume when available); window placement get/apply.
- E2E drill: use a throwaway test GitHub repo, never `w3barsi/imgv`. Build v0.1.0 and v0.1.1 from
  a scratch worktree with the repo constants (`REPO_OWNER`/`REPO_NAME`) and versions swapped in the
  test copies only (no production env override for the repo URL is shipped), publish v0.1.1 there
  via the workflow or web UI, run v0.1.0 with an image open at a non-default window position/size
  → button appears → click → window closes → v0.1.1 reopens the same image at the same placement,
  footer/`--version` correct. Also exercise: close during download (prompt exit, no `.part` or
  final exe left behind), cross-volume install (exe on D:, updates on C:), fullscreen relaunch,
  stale cleanup (backdated `<exe>.new`, `updates\*.part`, `updates\imgv-*.exe` removed; fresh files
  kept), and no production test release. Failure drills: offline, tampered digest, digest-mismatch
  checksum fallback, read-only install dir, second instance holding the exe, modified document
  blocked, empty viewer, file deleted between close and reopen, old process still alive (helper
  timeout message, no duplicate launch).
- Fresh read-only review subagent against this plan before reporting done.

## Outcome (T6)

- Implemented: T1 release workflow/toolchain/codec guards; T2 `version.blood` + 31 tests; T3
  `win/update.c` + `update_sys.blood` + fake host (C harness 155/155 pass, strict compile clean);
  T4 `update.blood` + 23 tests; T5 `app.blood`/`main.blood` wiring; T6 fresh review + E2E drill.
- Gates: `blood check` ok; `blood test` 191 passed, 0 failed; `blood lint --json` 0 imgv findings
  (9 pre-existing vendor/windesk advice); release build ok (~3.9 MB); strict C compile clean.
- GitHub Actions verified on a throwaway repo: tag push v0.1.0 and v0.1.1 passed
  check/test/lint/build/checksum/publish (draft→published, assets + lowercase `.sha256`); force-push
  reruns on published releases re-uploaded with `--clobber` and stayed published.
- Live E2E drill: v0.1.0 installed on `D:` (updates on `C:`), image open at 200,150 900×600 →
  accent `Update v0.1.1` button visible → click → old process exits → helper replaces exe → new
  v0.1.1 process reopens the same image at the same 200,150 900×600 placement; exe SHA matches
  release v0.1.1; `--version` prints `imgv 0.1.1`; helper exits cleanly. Local fullscreen relaunch
  entered fullscreen (2560×1440). Failure drill with staging blocked (`imgv.exe.new` directory):
  helper showed the Yes/No error box, old exe stayed unchanged, old version relaunched with the
  same `--reopen`/`--window` args.
- Review fixes applied: wake layout promptly without update-poll timer; ignore clicks unless
  `Available`; re-check asset URL inside `download_update`; fail helper spawn if `full_path` fails;
  avoid signed-overflow math in placement capture; C page-URL validator accepts any
  `github.com/<owner>/<repo>/releases/...` (Blood still enforces configured repo); C placement
  resolves the UI host handle to the process window; tests no longer hardcode `APP_VERSION` for
  version bumps.
- E2E test repo cleanup note: the throwaway repo was made private after the drill; deleting it
  needs a token with `delete_repo` scope (`gh auth refresh -h github.com -s delete_repo`, then
  `gh repo delete w3barsi/imgv-upd-e2e-20270101-0827 --yes`).

## Security notes

- WinHTTP async + system certificate validation (no Blood pre-alpha TLS, no custom HTTP parsing in
  Blood); SHA-256 via Windows CNG (BCrypt).
- An update is only offered when a valid SHA-256 is available (API `digest` or fetched
  `imgv.exe.sha256`); verify before spawning the helper. Enforce HTTPS, exact repo host/path prefix
  for initial asset/checksum/page URLs, HTTPS-only redirects (no downgrade, max 5), digest format,
  response caps and download size cap; delete unverified `.part` files; never write into the install
  directory during download.
- Helper stages a copy into the install directory and uses atomic same-volume replace after the old
  process exits; no elevation, failure leaves the old exe intact and restarts it; page URL is
  validated before `ShellExecuteW`.
- Update check is one anonymous GitHub API GET per launch (plus a small checksum GET only if the
  API digest is absent; 60/hr/IP limit is ample); no tokens or user data embedded;
  `User-Agent: imgv/<version>`; `IMGV_NO_UPDATE_CHECK=1` opts out.
- Downloaded exe via WinHTTP has no Mark-of-the-Web, so relaunch does not raise SmartScreen;
  Authenticode signing + `WinVerifyTrust` is future hardening (unsigned releases are the baseline
  today).

## Out of scope (v1)

Installer/MSI, auto-start, delta updates, rollback UI or `.old` backup after a successful install,
beta/prerelease channels, update settings UI, preserving zoom/pan/unsaved edits, preserving the
normal window rect when updating from fullscreen, code signing, non-Windows platforms (imgv is
Windows-only).

## Decisions / defaults to confirm

1. Update check once per launch, silent on failure (alternative: cached interval).
2. Unsaved changes block updating with a status message (no save/discard modal).
3. Relaunch restores the open file + window placement/maximized, and fullscreen (if fullscreen was
   active, it reopens fullscreen and exiting fullscreen uses the default normal size; view zoom
   resets to Fit).
4. Release contract: tag `vX.Y.Z`, assets `imgv.exe` + `imgv.exe.sha256`, published automatically
   by the tag workflow as draft→published (rerun-safe, tag pushes only).
5. Supported install location is a user-writable folder; unwritable folders leave the old exe
   intact, recover to it, and show a message (no UAC prompt).
6. Button is an accent `Update to vX.Y.Z` at the far right of the toolbar, hidden unless an update
   is available/downloading.
7. Closing the window during an update check or download cancels the network request promptly and
   exits without waiting for timeouts.
8. A release without a verifiable SHA-256 (API digest or `.sha256` asset) is never offered as an
   update; the fallback checksum is fetched during the silent launch check.
