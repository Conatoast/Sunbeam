# Sunbeam Fork Guidelines

Sunbeam is a private fork of Sunshine (`origin` = `Conatoast/Sunbeam`, `upstream` = `LizardByte/Sunshine` with push disabled). Upstream C++/test/formatting rules live in `AGENTS.md` — keep Sunbeam-specific rules here in `GEMINI.md` to avoid merge conflicts with upstream.

> For machine-specific paths, systemd service details, active-stream safety rules, and cross-repo coordination with Moonbeam/StreamScreen, also consult the user-level `streambeams` skill (and any local `.agents/rules/local-safety.md`).

## Versioning (3-Point SemVer Pre-1.0; Beta at 1.0.0+)

Sunbeam uses `MAJOR.MINOR.PATCH[-beta.N]` via `--bump <kind>` in `tools/stage.sh`:
- **Pre-1.0 (`0.x.y`):** Use 3-point SemVer (`MAJOR.MINOR.PATCH`, `beta=0`) with **no `-beta.N` releases** until `1.0.0`:
  - `patch`: bug fixes, polish, asset updates, or diagnostic tweaks (`0.2.11` → `0.2.12`).
  - `minor`: new user-facing features, settings, or host/client endpoints (`0.2.11` → `0.3.0`).
- **At/after `1.0.0`:** Re-enable the `-beta.N` channel:
  - `major-beta`: open `1.0.0-beta.1` (and later major beta cycles).
  - `beta`: iterate on an active beta (`X.Y.Z-beta.N` → `beta.N+1`).
  - `minor-beta`: start a post-1.0 feature beta (`1.0.0` → `1.1.0-beta.1`).
  - `stable`: promote a tested `-beta.N` to stable (`X.Y.Z-beta.N` → `X.Y.Z`).

## Configure (Clean Build Dir)

Decouple installed assets from the git checkout path so moving repos never breaks shaders/tray icons:
```bash
cmake -S . \
      -B build \
      -G Ninja \
      -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_INSTALL_PREFIX="$HOME/.local" \
      -DSUNSHINE_ASSETS_DIR="share/sunbeam/assets" \
      -DBUILD_TESTS=ON
```
Build `sunshine`, `test_sunshine`, and `web-ui` on a fresh build directory. Do not hardcode `-DCMAKE_CUDA_ARCHITECTURES`; CMake detects it automatically.

## Shipping & Staging (Always Ship Changes)

1. Build with the stream-aware dynamic throttler (`sunbeam-build-run` auto-throttles to `CPUQuota=200%` while streaming and lifts to full cores immediately when the stream ends):
   ```bash
   sunbeam-build-run -- cmake --build build --target sunshine test_sunshine
   ```
2. Run Sunbeam unit tests:
   ```bash
   build/tests/test_sunshine --gtest_filter="SunbeamTextInputTests.*:SunbeamUpdateTests.*:SunbeamTrayTests.*:SunbeamSettingsTests.*:SunbeamAppsTests.*:SunbeamCursorFxTests.*:SunbeamVirtualDisplayTests.*:SunbeamIsolatedSessionTests.*"
   ```
3. Commit code changes on `master` (don't change remotes; `upstream` push URL is disabled).
4. Stage via:
   ```bash
   bash tools/stage.sh --bump <kind> --notes "<summary>"
   ```
   Choose `<kind>` per the Versioning rules above (or add `--skip-build --skip-test` right after steps 1–2). `tools/stage.sh` atomically installs the binary to `~/.local/bin/sunbeam`, syncs dereferenced assets including `shaders/` to `~/.local/share/sunbeam/assets`, and writes `~/.local/state/sunbeam/staged-update.json`.
5. Commit `sunbeam-version.properties` (`Bump version to <version>`) and push `master` to `origin`.
6. Restart the live Sunshine/Sunbeam service **only when no stream is active** (or if explicitly asked). Otherwise, leave it staged so Moonbeam surfaces **Restart & Reconnect** in-stream.

## Active-Stream Discipline

- Check `~/.config/sunshine/sunshine.log` (or `SUNSHINE_LOG`): when `sunbeam`/`sunshine` is running and the last `CLIENT (CONNECTED|DISCONNECTED)` line is `CLIENT CONNECTED`, avoid heavy unthrottled builds and never restart the live service unless explicitly asked.
