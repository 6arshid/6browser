# Engine patches

Changes to CEF itself that 6browser can use but that the stock engine (the
CDN build, or `E:\6browser-cef\cef_codecs` as built on 2026-10-29) does not
have. Nothing here is applied by the normal build. Background and
measurements: `docs/ENGINE.md`, "Echo in calls and shared tab audio".

## Sound of other tabs in a screen share

A screen share with audio carries the computer's sound without 6browser's
own, so a video playing in another 6browser tab is not shared. Adding the
other tabs back needs a tap on each tab's sound, and stock CEF silences a tab
while it is tapped.

1. `unmuted_audio_tap.patch`: the CEF change (one line). Apply it in the CEF
   checkout and build CEF as for the codecs build (`E:\cef_build\build.bat`).
2. Put an empty `UNMUTED_AUDIO_TAP.txt` in the root of the finished
   distribution.
3. `tab_audio_tap_plugin.diff`: the plugin side. From the repository root:
   `git apply tool/cef_patches/tab_audio_tap_plugin.diff`. It taps tabs only
   when step 2's file is there, so a build against a stock engine stays as it
   is.
4. Check with the probe (see `tool/echo_probe/probe.mjs`):
   - `--scenario=share-tab --query="meet=1&tone=3000&level=0.02&nomic=1"`:
     `shareTone` rises to about -37 dB while the other tab plays;
   - `--scenario=share-page-webaudio` with the same query: `shareTone` stays
     at the floor (the sharing tab's own sound is left out);
   - the other tab is still heard on the speakers the whole time. On the stock
     engine this is what fails: heard for a moment, then silent.
