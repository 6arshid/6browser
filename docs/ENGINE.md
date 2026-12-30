# 6browser engine decision

Status: accepted (phase 1). Revisit after the Chrome-runtime spike (see below).

## Decision

Use **CEF via the `webview_cef` Flutter plugin** (off-screen rendering into a
Flutter texture) for the first phase, hidden behind an `Engine` interface in
`lib/engine`. Before the extensions step, run a time-boxed spike on a custom
native plugin using **CEF's Chrome runtime in windowed mode**, the only route
with a realistic chance of full extension support.

## Options considered

| Option | Extensions | Effort | Notes |
|---|---|---|---|
| A. `webview_cef` (OSR) | Poor (Alloy runtime) | Low | CEF 149, GPU zero-copy on Windows/macOS, software path on Linux |
| B. Custom native CEF plugin, Chrome runtime, windowed | Best | High | Flutter overlays over a native child window are awkward |
| C. Embed real Chromium with `--load-extension` | Full | Medium, fragile | Window embedding differs per OS; not a true CEF integration |

## Extension limitations (known / unverified)

- CEF extension code lives in Chromium's `chrome/` layer, while CEF builds on
  the Content layer (CEF issue #1947). The Alloy runtime has minimal support.
- The Chrome runtime is opt-in and, per CEF docs, aimed at windowed mode.
  Whether it works with off-screen rendering is **unverified**; assume not.
- `webview_cef` documents no extension support. **With option A, expect
  Chrome extensions (MV3 service workers, toolbar popups, Web Store install)
  to NOT work.** Extension features will not be faked in the UI.
- Fallback if the spike fails: implement a subset of APIs through a native
  bridge, or fall back to option C. Document exactly which APIs are missing.

## Consequences

- All engine access goes through `lib/engine` so the backend can be swapped
  without touching features.
- Build needs CMake, a C++20 toolchain (Visual Studio C++ workload on Windows)
  and Flutter >= 3.27.

## Findings from the step 3 build (Windows, webview_cef 0.6.2, CEF 149)

- The Windows runner **must** call `initCEFProcesses(instance)` first in
  `wWinMain` and forward messages with `handleWndProcForCEF`. Without it CEF
  aborts at start-up (`CefTask_0_CToCpp called with invalid version -1`).
- The zero-copy GPU texture path failed here (`Could not create external
  texture`, blank page, with and without Impeller). `windows/CMakeLists.txt`
  sets `WEBVIEW_CEF_GPU_TEXTURE=OFF` to use the software pixel-buffer path.
  This costs performance; re-test the GPU path on other machines.
- `webview_cef` exposes no stop-loading call, so the Stop button is not
  implemented (`BrowserView.supportsStop == false`).
- The CEF log shows Chrome's own extension code
  (`chrome/browser/extensions/external_registry_loader_win.cc`) running, so
  this CEF build includes some Chrome-layer extension machinery. It is
  unverified whether extensions can actually be loaded; this goes in the
  step 6 spike.

## Extension spike results (step 4.5)

Question: can `webview_cef` (option A) run Chrome extensions?

**Answer: no, not with this architecture.** Based on CEF documentation and
issue tracker (not yet confirmed by a running experiment). **Superseded by
spike #4 below: an experiment showed extensions do run in OSR browsers.**

- `webview_cef` creates browsers with `SetAsWindowless` (off-screen
  rendering). CEF docs state windowless browsers always use the **Alloy**
  runtime style; Chrome style is only available for windowed browsers
  (`CefWindowInfo.runtime_style`). Chrome-style OSR is an open feature request
  (CEF issue #3293).
- CEF maintainers state extensions are only supported with Chrome-style windows
  that show part of the Chrome UI (e.g. the toolbar).
- Therefore MV3 extensions, the extension toolbar/popups and Web Store install
  cannot work in option A. Not faked in the UI.

## Security findings in webview_cef 0.6.2 (affects option A)

`common/webview_app.cc` unconditionally adds these Chromium switches:

| Switch | Effect |
|---|---|
| `disable-web-security` | Disables same-origin policy: any page can read other origins |
| `allow-running-insecure-content` | Mixed content allowed on HTTPS pages |
| `no-sandbox` | Renderer sandbox off |
| `disable-features=SameSiteByDefaultCookies,CookiesWithoutSameSiteMustBeSecure` | Weakens cookie protections |

This is acceptable for an embedded webview demo, **not for a general-purpose
browser**. Before 6browser is used on real sites we must patch or fork the
plugin (e.g. `dependency_overrides` with a vendored copy) to remove them.
Status: **fixed except `no-sandbox`.** webview_cef is vendored in
`third_party/webview_cef` (pubspec path dependency) and patched in
`common/webview_app.cc`: `disable-web-security`, `allow-running-insecure-content`,
the SameSite feature overrides and `ignore-certificate-errors` are removed.
Verified by inspecting the command lines of the running browser6.exe processes.
`no-sandbox` remains: CEF's sandbox needs the executable linked against
`cef_sandbox`, which the Flutter runner does not do. Renderer processes are
therefore unsandboxed; this must be revisited before any public release.
When upgrading webview_cef, re-apply the patch (search for `6browser patch`).

## Site permissions, page dialogs and screen sharing (2026-11-08)

Replaces the native MessageBox prompts of 2026-10. Everything a page asks the
user is forwarded to Flutter and drawn in 6browser's style
(`lib/features/site_permissions`, `screen_share`, `page_dialogs`; one
`SiteRequestsHost` per tab).

**Permissions.** `OnShowPermissionPrompt` (Chromium's prompt layer) and
`OnRequestMediaAccessPermission` (the device request that follows for
getUserMedia, asked again on every call) both become
`onPermissionRequest(requestId, origin, cef_permission_request_types_t bits)`;
device bits are mapped to CAMERA_STREAM / MIC_STREAM so the app sees one
vocabulary. The app answers from the `SitePermissions` table (schema v5) or
shows "<site> wants to ... Block / Allow" and saves the answer *before*
replying, so the device request right after the prompt is answered from the
table. Closing the prompt (X) refuses this time only. Kinds the engine cannot
deliver (notifications, VR...) are dismissed without asking. Private tabs keep
answers in memory until 6browser closes; saved blocks apply there too.
Chromium persists prompt answers itself (Accept/Deny are not one-time), so
changes made under Settings > Site permissions are mirrored with
`CefRequestContext::SetContentSetting` (`setSitePermission`). Old Chromium-side
blocks from the MessageBox era (user clicked No) still block until changed.

**Page dialogs.** A `CefJSDialogHandler` sends alert/confirm/prompt and
beforeunload ("Leave site?" / "Reload site?") to the app; `OnResetDialogState`
withdraws them. Tabs close with `CloseBrowser(true)`, so beforeunload never
blocks closing a tab.

**Screen sharing.** Alloy has no source picker: `getDisplayMedia` captured the
whole desktop (`media_access_query.cc` uses `screen:-1` when no device id is
given), and its system audio is a plain endpoint `"loopback"` (hard-coded for
desktop audio) that contains this browser's own playback, so people in a
Google Meet call heard themselves (why audio was refused until now). Now:

- `webview_app.cc` injects `kScreenShareShim` into every frame before page
  scripts run. It replaces `MediaDevices.prototype.getDisplayMedia`; its
  native functions (`pick`, `audio`) are passed into a closure, never exposed
  to the page. Measured in-app: at `OnContextCreated` Blink has not yet
  exposed secure-context APIs. `navigator.mediaDevices` exists by the first
  microtask, `window.MediaDevices`, `CaptureController` and
  `documentPictureInPicture` only a task later. The shim therefore takes the
  prototype from `navigator.mediaDevices` and retries (microtask, then
  `setTimeout 0`). The video Picture-in-Picture shim of 2026-10-25 had the
  same problem (it returned early on every page) and now retries too.
- Without a `CefJSDialogHandler`, OSR browsers cancelled every alert/confirm/
  prompt ("Default dialog implementation requires a parent window handle"),
  so page dialogs were silently broken before this change.
- `pick` asks the browser process, which shows the Flutter picker (screens and
  windows with live thumbnails from `capture_sources.dart`, Win32 GDI in an
  isolate). Ids are Chromium's `DesktopMediaID` strings: `screen:<index of
  the active display in EnumDisplayDevices>:0` (webrtc's numbering, also used
  by its WGC screen capturer) or `window:<HWND>:0`.
- The shim then calls the original getUserMedia with the legacy
  `{chromeMediaSource: 'desktop', chromeMediaSourceId}` constraints, which CEF
  parses with `DesktopMediaID::Parse`. The browser allows exactly one desktop
  request per pick (same tab and frame, within 10 s, video only); any other
  desktop request is refused and closes an open picker, so a page cannot slip
  in its own source id (e.g. the whole screen when the user chose a window).
- "Also share system audio": `system_audio_win.cc` captures with Windows
  process loopback, *excluding* this process tree (as Chrome's
  `loopbackWithoutChrome` does for `restrictOwnAudio`). Needs build 20348+;
  the checkbox is hidden elsewhere. 20 ms chunks of 48 kHz stereo s16 go to
  the frame as process messages; the shim schedules them into a
  MediaStreamAudioDestinationNode 150 ms ahead and adds that track to the
  stream. Stopping the audio track, the video ending, navigation or closing
  the tab stops the capture. Limitation: sound from other 6browser tabs is
  left out too; see "Echo in calls and shared tab audio" below for why and
  for the engine patch that lifts it.

Tests: `test/site_permissions_test.dart`, `test/screen_share_test.dart`,
`test/page_dialogs_test.dart`, `node --test tool/desktop_screen_share_test.cjs`
(the shim), and `integration_test/site_requests_test.dart` (real engine: build
with `flutter build windows --profile -t integration_test/site_requests_test.dart`,
copy `6browser.exe` to `browser6.exe` in the Profile folder, then
`flutter drive --profile -d windows --driver=test_driver/integration_test.dart
--target=integration_test/site_requests_test.dart`). Windows privacy settings
must allow desktop apps to use the camera and microphone.

## Downloads (step 5)

`webview_cef` 0.6.2 has no download handler, so downloads silently did
nothing. The vendored copy now has a second patch (`6browser patch` markers in
`common/webview_handler.{h,cc}`, `common/webview_plugin.cc`,
`lib/src/webview_manager.dart`): a `CefDownloadHandler` that saves into the
user's Downloads folder (Windows: `FOLDERID_Downloads`, never overwriting an
existing file) and reports progress to Dart (`WebviewManager.downloadEvents`).

Verified on Windows by loading a `Content-Disposition: attachment` URL: the file
was written and the database row reached `complete`.

Limitations:
- No pause/cancel/resume yet (needs a method-channel call into the native
  `CefDownloadItemCallback`).
- Linux/macOS fall back to CEF's own save dialog; untested.
- Incognito (step 7) must not persist downloads or history.

## Profile and incognito (step 7)

Findings and patches in the vendored plugin:

- **No persistent profile upstream.** `webview_cef` never set `cache_path`, so
  CEF ran fully in memory (cookies/localStorage lost on every start). On
  Windows `startCEF` now uses `%APPDATA%\6arshid\6browser\cef_profile`
  as `root_cache_path`/`cache_path`. Linux/macOS are NOT patched yet.
  Side effect: a second 6browser instance on the same profile exits (CEF
  singleton lock).
- **Incognito** = tab-level, not a separate OS window. Private tabs get a shared
  in-memory `CefRequestContext` (`createIncognito` method); it is dropped when
  the last private tab closes. Private tabs: no history, no list entry for
  downloads (the file itself is still saved), nothing written to the profile.
  Flutter has no stable multi-window support, hence tabs instead of a window.
- Start private from the command line: `browser6.exe --incognito [url]`.

Verified on Windows with the real app: a cookie with `Max-Age` set in a normal
tab appeared in `cef_profile\Default\Network\Cookies`; the same cookie set in a
`--incognito` run did not. (The private run's page load was not observed
directly.)

## Extension spike #2: CEF Chrome style, windowed (2026-10-15)

Setup: CEF 149's own `cefsimple` sample, built from the downloaded distribution
(outside the repo, `E:\6b_spike`), run with `--use-native` (windowed, Chrome
style, top-level native window - not yet a child of the Flutter window),
`--load-extension=<uBOL>,<Dark Reader>`, `--remote-debugging-port`.
Extensions: uBlock Origin Lite 2026.1012.1545 (MV3) and Dark Reader 4.9.133
(MV3), official GitHub release zips. Everything checked via the DevTools
protocol, no desktop input.

| Check | Result |
|---|---|
| `--load-extension` (unpacked MV3) | Works: both service workers running |
| uBOL `declarativeNetRequest` blocking | Works: ad script request blocked, normal request loaded |
| Dark Reader content scripts | Works: 8 `style.darkreader` tags, light page turned dark |
| `chrome.tabs.create` | Works (Dark Reader opened its help tab) |
| Extension popup pages | Render with `chrome.*` APIs when opened as a tab |
| `chrome://extensions` management page | Works (list, enable/disable, remove, details) |
| Chrome Web Store | `chrome.webstorePrivate` present, "Add to Chrome" button exists, but the store shows "Switch to Chrome". **Clicking install not tested** (needs a click in Chrome's native confirmation dialog) |
| Toolbar icons / badge / anchored popups | **Not available**: native mode has no Chrome toolbar, and CEF has no C++ API to list extensions, read badges or open an action popup for our own toolbar |
| External extensions from the Windows registry | Picked up (McAfee WebAdvisor appeared, disabled). Must be turned off for 6browser |

Conclusion: the extension *engine* works in CEF Chrome style. The open problems
are (1) the toolbar/popup UI, (2) Web Store install confirmation, (3) hosting
the windowed browser as a child of the Flutter window, and (4) ignoring other
programs' registry-installed extensions. These decide whether option B is
viable for 6browser.

## Crash fix: "Add to Chrome" on the Web Store (2026-10-15)

Reported by the user: clicking "Add to Chrome" closed 6browser. Reproduced via
CDP: the **browser process** crashed in `libcef.dll` (access violation, offset
`0x42520b5`) right after the click. The Alloy/OSR engine still exposes
`chrome.webstorePrivate` on the store, but calling its install path crashes.

Fix (`6browser patch` in `common/webview_handler.cc`, `OnLoadEnd`): after a Web
Store page loads, delete `chrome.webstorePrivate` from the page. Doing it in the
renderer's `OnContextCreated` did not work, because Chrome's bindings add the
property after that point. The store then cannot start an install. The Flutter UI
shows a notice on Web Store pages that points to "Add to 6browser" (spike #4).

Verified: two runs, click "Add to Chrome" via CDP, app alive, no crash events.
Residual risk: a click during the page load, before `OnLoadEnd`, could still
reach the old path.

## Extension spike #3: Chrome toolbar and child-window hosting (2026-10-15)

Scripts kept in `spikes/` (`patch_cefsimple_child_host.py` adds a
`--child-host` mode to CEF's `cefsimple`; `cdp_check.mjs` is the CDP checker).
Both runs used the same uBlock Origin Lite + Dark Reader builds as spike #2.

| Mode | Extensions run | Extension UI | Notes |
|---|---|---|---|
| `cefclient --use-views --show-chrome-toolbar` | Yes | **Full Chrome UI**: tab strip, toolbar, extensions (puzzle) button | It is a whole Chrome window, not our UI |
| `cefsimple --child-host` (Chrome style, `SetAsChild` inside our own parent window) | **Yes**: uBOL blocked the ad request, Dark Reader darkened a light page (8 styles) | None (no toolbar) | This is the mode 6browser would use inside the Flutter window |

New findings:
- **Extension-opened tabs escape the host.** Dark Reader's `chrome.tabs.create`
  opened a separate, full Chrome window ("Help – Dark Reader - Chromium")
  outside our parent window. A real integration must intercept new tabs/popups
  (to verify: `CefLifeSpanHandler::OnBeforePopup` / Chrome-style new-tab hooks).
- **Child bounds:** the page appeared to cover the 64 px "Flutter toolbar" strip
  reserved via `SetAsChild(parent, CefRect(0, 64, ...))`. A later measurement
  was unreliable (window state changed). To verify; the host will have to
  position the browser HWND itself on every resize anyway.
- **External registry extensions** can be turned off with
  `--disable-features=ExternalExtensions` (McAfee did not appear in these runs).

What a 6browser on Chrome-style CEF would need to build itself, since CEF has no
API for it: an extensions toolbar (read installed extensions' manifests from the
profile for name/icon/popup), popups as small CEF child browsers
(`chrome-extension://<id>/<popup>`; active-tab context and badge text are not
available that way), and routing extension-created tabs into Flutter tabs.
Still untested: Web Store "Add to Chrome" in Chrome style (needs a manual click).

## Proprietary codecs: YouTube live (2026-10-19)

> **In effect since the engine build of 2026-12-30.** Up to 1.0.12 the app
> shipped the *stock* engine (`libcef.dll` MD5 `6602c82c...`), although
> `cef_codecs` was believed to have the codecs. With the new build
> `canPlayType` and MSE accept H.264 and AAC, an H.264 MP4 plays to the end,
> and Instagram reels play. HEVC is still off. After any engine change run
> `tool/engine_probe.dart` against an H.264 file; do not go by the folder name.

YouTube live streams showed "Your browser can't play this video". Live streams
are served only as H.264 video with AAC audio (there is no Opus track for
live), and the CEF builds from the Spotify CDN are built without proprietary
codecs, so MSE rejects them. Normal videos still play (VP9/AV1 + Opus).

There is no runtime switch: CEF must be built from source with
`proprietary_codecs=true ffmpeg_branding=Chrome`. (CEF issue #3559, using only
the OS decoders, works for H.264 on Windows but still has no AAC decoder.)

- Build setup lives in `E:\cef_build` (`build.bat` + `retry.sh`): CEF branch
  7827, commit `2f1bfd8` (same as the CDN version), Chromium source from the
  official tarball `chromium-149.0.7827.156.tar.xz` (git fetches from
  googlesource kept failing on this network), `--minimal-distrib-only`.
  Needs the Windows SDK "Debugging Tools" (installed) and VS Build Tools on E:.
- What the build needed on Windows (all in `E:\cef_build`):
  - The tarball has symlinks `tar` cannot create here, in the Linux sysroots
    and in about 56 other places (`ash/webui/camera_app_ui`, mold, ...).
    `extract.sh` unpacks in two passes and tolerates only those errors.
  - `depot_tools` must be at the commit pinned in Chromium's `DEPS`
    (`45dedc4c3`), otherwise CEF's `tarball_gclient` patch does not apply.
  - The tarball lacks five Windows-only git dependencies: `gperf`, `perl`,
    `microsoft_dxheaders/src`, `microsoft_webauthn/src`, `openxr/src` (all
    under `third_party`). Fetch them at the commits in `DEPS`.
  - `run_ninja.ps1` compiles (and resumes), `stop_ninja.ps1` stops it with the
    state saved, `distrib.bat` makes the minimal distribution.
  - Windows puts a hidden build in Efficiency mode: 20 compilers shared about
    one core and speed dropped to a fifth. `unthrottle.ps1` turns that off for
    the build's own processes.
- Finished distribution goes to `E:\6browser-cef\cef_codecs`. The plugin uses
  it when the `CEF_CUSTOM_DISTRIB` environment variable points to it (a
  directory, archive or URL); `scripts/build_windows.ps1` and
  `scripts/build_msix.ps1` set it automatically when that folder exists.
  Delete `third_party/webview_cef/third/cef/version.txt` to force a re-copy.
- Licensing: shipping a software H.264/AAC decoder in a distributed app can
  require patent licences (Via LA). This is the publisher's decision; the CDN
  build stays the default for anyone without the custom distribution.

## Keyboard shortcuts (2026-10-19)

Chrome's shortcuts are listed once in `lib/ui/browser_commands.dart` and run by
the shell; the main menu and the "Keyboard shortcuts" page read their labels
from there. On Windows the plugin hands keys to CEF from the window procedure
*and* Flutter sees them, so the page also receives e.g. Esc. The plugin was
extended (`stopLoad`, `reloadIgnoreCache`, `zoom` with the resulting level
reported per site, `find`/`stopFinding` with `CefFindHandler` results, and
`print`) for find in page, zoom, hard reload, stop and print. Not available on
the Android WebView backend (`supportsPageTools` is false).

## Extension spike #4: extensions in OSR, and installing them (2026-10-25)

Experiment, not documentation: CEF 149's `cefclient` with
`--off-screen-rendering-enabled` (windowless, so Alloy style, the same kind of
browser `webview_cef` creates), uBlock Origin Lite and Dark Reader, checked over
the DevTools protocol without desktop input.

| Check | Result in OSR / Alloy style |
|---|---|
| MV3 service workers | Run |
| uBOL `declarativeNetRequest` blocking | Works (ad request blocked, normal request loaded) |
| Dark Reader content scripts | Work (page turned dark) |
| Extension pages (`chrome-extension://<id>/popup.html`) in an OSR browser | Load, with `chrome.runtime` / `chrome.storage` |
| `chrome.tabs.query` / `chrome.windows.getAll` | **Empty**: OSR browsers are not Chrome tabs |
| `chrome.tabs.create` | **Does nothing** (returns `{}`) |
| DevTools `Extensions.loadUnpacked` / `uninstall` / `getExtensions` | Work, but **only on the browser target**; page sessions get "Method not available" and `Target.attachToBrowserTarget` is "Not allowed" |
| Extensions loaded that way after a restart | **Not kept**: the app must load them again at every start |

So the earlier conclusion was wrong for everything except tabs: the extension
engine works in option A; only Web Store install and the `chrome.tabs` /
`chrome.windows` APIs are missing.

Implementation (no engine change):

- **Private DevTools pipe** (`common/webview_plugin.cc`, `webview_app.cc`):
  before `CefInitialize`, two anonymous pipes are created in the app process and
  their Chromium ends are passed with `--remote-debugging-pipe
  --remote-debugging-io-pipes=<read>,<write>` (Windows; Chromium adopts the
  handles with `_open_osfhandle`). No network port, handles are not
  inheritable, so no other program can reach it. Dart sends browser-target
  commands with `WebviewManager().devTools(method, params)` (plugin method
  `devToolsSend`, replies come back as `devToolsMessage`). If the pipe
  disconnected, Chromium would close the browser; our end stays open for the
  life of the process. Windows only for now (macOS/Linux would need fds 3/4).
- `ExternalExtensions` is disabled, so extensions other programs register for
  Chrome in the Windows registry are not loaded.
- **Install** (`lib/features/extensions`): "Add to 6browser" next to the
  address bar on a Web Store item downloads the `.crx` (same update URL as
  themes); a theme goes to the theme installer, an extension gets Chrome's
  "Add …? It can: …" dialog, is unpacked to `<profile>/extensions/<id>/` with
  the developer's public key from the CRX3 header written to the manifest's
  `"key"`, and is loaded with `Extensions.loadUnpacked`. With the key, the
  engine gives it its **Web Store id** (verified with uBOL and Dark Reader),
  so its storage survives reinstalls and sites that talk to it by id work.
  `extensions.json` lists them; `TabsController.start` loads the enabled ones
  before the first tab. Also: `.crx`/`.zip` files and "Load unpacked".
- **Turning off** takes effect at the next start: `Extensions.uninstall` is the
  only way to unload, and it deletes the extension's data. Remove uses it.
- **Toolbar**: pinned extension icons and a puzzle menu. Popups are the
  extension's `default_popup` page in a small OSR browser in a Flutter
  overlay; it is sized from the page's scroll size (25x25 to 800x600) and
  `window.close()` closes it. Popups that ask `chrome.tabs` for the current
  tab show less (uBOL's popup is nearly empty); `action.onClicked` cannot be
  sent. Options pages open in a tab.
- **No auto-update**: unpacked extensions are not updated by the engine; adding
  the item again from the store updates it in place (same folder, data kept).

Still open: `chrome.tabs`/`chrome.windows` for our tabs would need a CEF source
patch (Chromium's `ExtensionTabUtil` only knows Chrome `Browser` windows);
"Add to Chrome" on the store itself (its `webstorePrivate` path crashes this
engine and stays removed); badges; macOS/Linux pipe.


**Developer mode (2026-12-24).** A switch on the Extensions page (setting
`extensionsDeveloperMode`), as on chrome://extensions. It adds a bar with
"Load unpacked" and "Install .crx or .zip", and on every card the manifest
version, where the files are, and:

- **Reload**: reads manifest.json again and sends `Extensions.loadUnpacked`
  for the same folder, which replaces the running copy (same id; the service
  worker restarts). A rejected reload keeps the engine's reason on the card.
- **Background console**: `Target.getTargets` finds the extension's
  `service_worker` (or `background_page`) target, `Target.attachToTarget
  {flatten: true}` opens a session on the private pipe, and `Runtime.enable` +
  `Log.enable` deliver what it logs (the engine replays what it remembers).
  A line of JavaScript runs there with `Runtime.evaluate` (replMode).
  `lib/engine/cdp_console.dart` turns the messages into lines;
  `lib/features/extensions/extension_console.dart` is the page. A service
  worker that is not running has no target: the page says so. When it stops,
  the session detaches and the console says so.

Checked in the real engine with `node tool/echo_probe/probe.mjs
--scenario=extension` (loads a small MV3 extension, reloads it, evaluates in
its worker, reads its console, unloads it).

## Echo in calls and shared tab audio (2026-12-24)

Report: sound echoes in Google Meet, with and without a screen share, and
"share screen with audio" does not share the audio.

**Tool.** `tool/engine_probe.dart` (the real engine with every site request
answered) and `tool/echo_probe/` (a page and a node script) measure, on the
computer's real speaker and microphone, how much of a sound comes back through
the microphone with and without echo cancellation, and what a share's audio
track carries. `--target=edge` gives a baseline. For a computer that is busy
playing something else, `tone=3000` uses a quiet tone and reports its level
alone. Build the probe with `flutter build windows --profile -t
tool/engine_probe.dart`.

**What the engine cancels.** Chromium's echo canceller removes what *the
browser* plays (measured 30 to 34 dB, down to the room's noise floor, for call
audio and for page audio). It does not know about other programs: their sound
came back through the microphone untouched (0.5 dB), also while that same
sound was being shared as system audio, so the others heard it twice. That is
the echo with a share.

- `SystemLoopbackAsAecReference` is in this CEF and makes the canceller use
  everything the computer plays as its reference. Enabling the feature alone
  changes nothing; its parameter `forced_on/true` does (other programs'
  sound: cancelled by 25 dB; call audio still 33 dB). It costs about 170 ms of
  microphone delay (179 ms against 9 ms measured). A page can also ask per
  stream with `echoCancellation: "all"`; `applyConstraints` on a live track
  does nothing.
- So: `WebviewApp::SetCancelAllEcho` (plugin method `setCancelAllEcho`, before
  `init`) appends the feature with its parameter. Settings > Calls > "Cancel
  echo from all sound on this computer" (setting `echoCancellation`, on unless
  it is "browser") decides at start; a change needs a restart.
- No fault was found for echo without a share when only the browser plays.
  The new mode also covers other programs; what no browser can fix: the same
  call open on two devices in one room, and the other side's own echo.

**Other tabs in a share.** The system audio capture leaves out the whole
process tree, so a video in another 6browser tab is not shared (another
program's sound is: measured). The intended fix is Chrome's restrictOwnAudio:
add every tab but the sharing one back, by tapping each tab with
`CefAudioHandler`. Built and measured: the other tab's tone arrives in the
share at exactly its level and the sharing tab's own stays out. **But stock CEF
silences a tab while it is tapped** (`mute_source = true` in
`libcef/browser/audio_loopback_stream_creator.cc`; the handler was made for
apps like OBS that play the sound themselves): the tab is heard for a moment
and then only the tap gets it. CEF asks for the handler when a tab becomes
audible, so the tap cannot be limited to the time of a share either. This
cannot be shipped on the stock engine.

- `tool/cef_patches/unmuted_audio_tap.patch`: the one-line CEF change (applies
  to the checkout in `E:\cef_build\cg\cef`). Not in the 2026-12-30 build; it needs an
  incremental rebuild (the Chromium tree is still in `E:\cef_build\cg`).
- `tool/cef_patches/tab_audio_tap_plugin.diff`: the plugin side (tap in
  `webview_handler`, mixer in `system_audio_win`), parked until the engine is
  rebuilt. It turns itself on only when the distribution carries
  `UNMUTED_AUDIO_TAP.txt`. To check when enabling: the mix is driven by the
  clock, so listen for drift against the capture device over a long share.
- Not possible without a patch: CEF answers every desktop audio request with
  the plain `"loopback"` device (`media_access_query.cc`), so Chromium's own
  restrictOwnAudio path (Chrome's `desktop_capture_devices_util`) is never
  reached.

## Document Picture-in-Picture windows (2026-12-29)

Google Meet's window (and `<video>` PiP, which is built on it) is a native CEF
popup with its own `PipClient` (`webview_handler.cc`). Measured with
`tool/engine_probe.dart` (`PROBE_HIDE_AFTER` hides the page like a tab switch):

- **The page behind it froze on a tab switch.** `WasHidden(true)` on an
  off-screen browser stops its `requestAnimationFrame`, so whatever the page
  draws into the window from its own side stopped too. Chrome keeps painting
  such a tab. `setVisible(false)` now waits until the window closes
  (`pipClosed`). Meanwhile the page sees `visibilityState` "visible".
- **The size the page asks for was lost**: `CefPopupFeatures` is empty for PiP,
  so every window was 480x270. The shim sends it as `kPipSizeMessage` before
  calling the real `requestWindow`; it may also arrive after the window.
- The window gets a dark title bar, the site's host, the app icon, and only a
  close button. Its links open as tabs.

## Voice commands (2026-11-08)

A microphone in the address bar on every page (and in the New Tab page's
search box), Ctrl+Shift+Space (`BrowserCommand.voiceCommand`; on a web
page it arrives as an unhandled page key) and "Voice commands" in the main
menu turn voice commands on and off: "search Iran", «جستجو کن ایران», "open
YouTube", «برو به یوتیوب», "new tab", «برگرد», "open the second link",
«صفحه بعد گوگل»... The words go through `parseVoiceCommand`
(`lib/features/voice/voice_commands.dart`): browser commands (the
`BrowserCommand` table), searches (also on YouTube, Wikipedia...), sites by
name, numbered search results, pages of results, "stop listening", and
otherwise the same as typing in the address bar.

**Always listening while on** (2026-11-08, `VoiceDock` in
`lib/features/voice/voice_panel.dart`, `voiceModeProvider`): a card in the
bottom right corner of the page area listens, carries the command out in
the selected tab and listens again, until its × (or the mic, the shortcut,
"stop listening", «دیگه گوش نده»). Silence just starts over (three
failures within 1.5 s of starting in a row stop it, so a broken microphone
does not spin); other errors stop it until the mic is tapped. It pauses
while a page, dialog or menu covers the browser (the shell's route is not
current) and while 6browser is minimized/hidden, not merely unfocused. In
English, Persian and Danish words that are not a command are **not**
searched for (`searchFreeText: false`): a video playing, people talking or
a Whisper invention would otherwise replace the page with a search. Other
languages, which have no commands, still search what is said.

**Numbered results and pages** (`lib/features/voice/search_results.dart`):
on Google, Bing, DuckDuckGo and YouTube results pages, "open the second
link" / «لینک دوم گوگل رو باز کن» / «دومین نتیجه» (1-10 in words, any
number in digits, "in a new tab" works) runs a page script that lists the
visible results (Google `#search a h3`, ads are outside #search; Bing
`#b_results > li.b_algo h2 a`; DuckDuckGo `article[data-testid=result]
a[data-testid=result-title-a]`; YouTube `ytd-search ytd-video-renderer
a#video-title`, videos only) and sends back the address with a per-call
token; the app opens it only if it is http(s). Selectors and the generated
scripts were checked on the live sites in Chrome on 2026-11-08 (result 2
was the second title on each). "Next page", «صفحه بعد گوگل», «صفحه سوم»
change Google's `start` / Bing's `first`; on DuckDuckGo "next page" presses
"More results"; YouTube has no pages. A plain "next page" / «صفحه بعد» away
from results pages is Forward; "previous page" is always Back.

**Scrolling and closing the browser** (2026-11-09): "scroll" / "scroll
down" / «اسکرول» / «برو پایین» / "rul ned" scroll about a screen (80% of the
window), "scroll up" / «برو بالا» back, "scroll to the top" / «برو بالای
صفحه» / "to the bottom" / «ته صفحه» to the ends (`VoiceScroll`,
`lib/features/voice/page_scroll.dart`). These and "close the browser" /
«مرورگر رو ببند» / "luk browseren" (`BrowserCommand.closeWindow`: the whole
app; on Android `SystemNavigator.pop`) are also understood in the main
other languages (de, fr, es, pt, it, nl, sv, no, tr, ru, uk, pl, ar, he,
hi, zh, ja, ko, id, vi), and any short phrase with the loanword "scroll"
(«اسکرول», "скролл", "skrollaa") scrolls, up when it says so. The page
script scrolls the document when it can move that way, else the scrolling
box under the middle of the window or around it, else the largest one on
screen (web mail, chats); if the box that would scroll is at its end it
answers `moved: false` and the dock says "This is the end of the page."
Checked in headless Edge with `--force-prefers-reduced-motion` on a long
page, a Gmail-like page (document fixed, sidebar + main box) and a page
with a fixed overlay in the middle; without reduced motion the scroll is
`behavior: smooth` (not visible headless).

**First-run tour** (`lib/features/voice/voice_tour.dart`): 1.2 s after the
first tabs appear, if the `voiceTourSeen` setting is unset, a spotlight
closes in on the address bar microphone and a three-step card explains it
(the demo types example commands in the chosen voice language). Tapping the
spotlighted microphone or "Try it now" turns voice commands on; Skip/Esc just
closes. Either way `voiceTourSeen` is set. It is skipped for this launch if
another page or dialog is open, or in full screen. Settings > Voice
commands > "Show the voice tour" replays it. `voiceTourEnabledProvider` is
off by default and turned on in `main()`, so other widget tests never see
it.

- **Windows: whisper.cpp, offline.** Windows' own recognizer
  (`Windows.Media.SpeechRecognition`) has no Persian at all (this PC offers
  only en-US/en-GB), so the `packages/whisper_voice` plugin records the
  microphone (waveIn, 16 kHz mono) and runs whisper.cpp 1.9.5, downloaded at
  build time into `packages/whisper_voice/third` (pinned SHA-256; or set
  `WHISPER_CPP_DIR`). Built with MSVC, CPU only, `GGML_BACKEND_DL` +
  `GGML_CPU_ALL_VARIANTS`: nine `ggml-cpu-*.dll` (x64 ... icelake,
  alderlake) and ggml loads the best for the CPU, so old CPUs work and new
  ones use AVX2/AVX-512/VNNI. Backends load only from the exe's folder. No
  OpenMP (would need vcomp140.dll).
- **Models** are downloaded on first use into `%APPDATA%\6arshid\6browser\
  speech` (shared by profiles), from Hugging Face with resume, through the
  Windows proxy setting (Dart's HttpClient ignores it), checked by SHA-256.
  "Choose file" installs one downloaded elsewhere. Standard = small q5_1
  (190 MB), Accurate = large-v3-turbo q5_0 (574 MB).
- **Speed** (i9-14900HX, 8 threads, whisper-cli, English TTS commands):
  small, 30 s window: 1.4 s, with auto language detection 2.5 s; small with
  `audio_ctx` 512: 0.6 s. Turbo: 7 s per encoder pass at 30 s, 3.8 s at
  768, and at 384 it repeats itself endlessly (so 768 minimum for turbo).
  The plugin sizes `audio_ctx` to the recording (no less than the model's
  minimum) and trims silence first. It can still detect the language among
  given candidates ("auto"; Whisper's own detection picks among ~100), but
  the app no longer asks for that (below). The detection pass runs at the
  context size of the previous `whisper_full` call, so an idle "prime" run
  on silence at 256 keeps it cheap.
- **The language is chosen by hand** (Settings > Voice commands, or the
  globe button in the voice dock; default: the first of the system's
  languages Whisper handles well, 57 in all). Automatic detection between
  Persian and English was the first default, but speech in any other
  language (Danish) came out as English or Persian gibberish, and forcing
  Persian on English speech garbles it too ("search Iran" became «سر
  چیران»). A fixed language also skips the detection pass (~0.6 s instead
  of ~1 s on this PC). Commands are understood in English, Persian and
  Danish; in other languages what is said is searched for.
- Persian accuracy was **not measured** (no Persian test audio could be
  fetched); English TTS commands were recognized correctly.
- End of speech: `EndpointDetector` on the 50 ms levels (1.2 s of quiet after
  speech; gives up after 6 s without speech; 10 s at most). Known Whisper
  inventions on silence ("Thank you.", «زیرنویس ...») count as nothing heard.
- **Android**: the phone's `SpeechRecognizer` (Google's on most phones;
  Persian and Danish are supported), with partial results, in the chosen
  language (its BCP 47 tag).
- Not done: GPU (a Vulkan ggml backend would make turbo fast, but needs the
  Vulkan SDK to build); macOS/Linux/iOS have no voice button.
