# Sunbeam

Josh's private fork of Sunshine (`origin` = `Conatoast/Sunbeam`, `upstream` = `LizardByte/Sunshine` with push disabled).

## Shipping & Staging (Always Ship Changes)

- **Always ship Sunbeam changes** after building and passing tests — don't leave builds un-staged or uncommitted:
  1. Build throttled while `sunshine` is running so the active stream never hiccups (`nice -n 19 cmake --build build --target sunshine test_sunshine -j 2`), and run unit tests (`build/tests/test_sunshine --gtest_filter="SunbeamTextInputTests.*:SunbeamUpdateTests.*"`).
  2. Commit your code changes on `master`.
  3. Stage the update via `bash tools/stage.sh --bump beta --notes "<summary>"` (or pass `--skip-build --skip-test` right after step 1).
  4. Commit `sunbeam-version.properties` (`Bump version to <version>`) and push `master` to `origin`.
- **Never restart `sunshine.service` while Josh is streaming** unless he explicitly asks. `tools/stage.sh` atomically installs the verified binary to `~/.local/bin/sunbeam` and writes `~/.local/state/sunbeam/staged-update.json`, so Moonbeam automatically surfaces **Restart & Reconnect** in-stream when he's ready.
