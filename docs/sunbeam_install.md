# Installing Sunbeam and Moonbeam (Linux)

`tools/install.sh` builds and installs the Sunbeam Linux host (with its systemd user service) and downloads the official Moonbeam Android APK from `Conatoast/Moonbeam-Releases` (with an opt-in path to build a side-by-side debug APK from a local checkout). Re-running it updates an existing installation.

## Quick start

```bash
# Preview every step on this PC without changing anything
./tools/install.sh --dry-run

# Install or update Sunbeam and the official Moonbeam release APK
./tools/install.sh
```

Useful flags:

- `--dry-run`: checks packages, capture/udev status, systemd units, config, release feed (or SDK/NDK with `--build-moonbeam`), and `adb`, and prints every command without modifying anything.
- `--prefix <dir>`: install into a custom prefix instead of `~/.local` (also isolates state and systemd unit paths under `<dir>` unless overridden).
- `--no-moonbeam`: skip downloading/building and installing Moonbeam.
- `--build-moonbeam` / `--moonbeam-dir <dir>` / `--moonbeam-abi <abis>` / `--android-home <dir>`: opt into building a local `nonRootDebug` APK from a Moonbeam checkout (default: `../Moonbeam`; requires Java 17+ and Android SDK/NDK `29.0.14206865`). Passing `--moonbeam-dir` or `--moonbeam-abi` implies `--build-moonbeam`.
- `--no-sunbeam` / `--no-service` / `--restart` / `--skip-build` / `--skip-tests` / `--jobs <n>`: narrow what runs (builds default to `nice -n 10` and `-j 8`; incremental re-runs skip `web-ui` when its sources and lockfile are unchanged).
- `--clean-legacy-streamscreen`: remove legacy StreamScreen `stream-start.sh`/`stream-stop.sh` entries from `global_prep_cmd` in `sunshine.conf`.
- `--uninstall` (with optional `--purge-config`): stops and removes `sunbeam.service`, `~/.local/bin/sunbeam`, `~/.local/share/sunbeam/assets`, `~/.local/state/sunbeam/staged-update.json`, and the KWin permission desktop entry. Config and pairings in `~/.config/sunshine` are kept unless `--purge-config` is passed.

## System packages

The script never runs `sudo`. On Arch/CachyOS it checks required build and runtime packages (including `at-spi2-core` for KDE auto-keyboard focus detection, `qt6-base`/`qt6-svg` for the tray icon, `libpipewire`/`wayland` for capture, `libkscreen` for `kscreen-doctor` on KDE virtual displays and Isolated Desktop mode, and `cuda` when an NVIDIA GPU is present without `/opt/cuda`) and prints a single `sudo pacman -S --needed ...` command if anything is missing. Boost falls back to CMake's pinned CPM build automatically when static Boost libraries are not installed.

## Screen capture and staged updates

On KDE Plasma Wayland, Sunbeam supports three Wayland-compatible capture backends (auto-probed in `src/platform/linux/misc.cpp` in order `kms` → `kwin` → `portal`):

- **KWin ScreenCast (`kwin`, recommended):** connects directly to `zkde_screencast_unstable_v1` + PipeWire. It needs **no `sudo` or file capabilities** — only a user `.desktop` entry with `X-KDE-Wayland-Interfaces=zkde_screencast_unstable_v1,org_kde_kwin_fake_input` and `Exec=<path to sunbeam>`, which both the installer and `tools/stage.sh` write to `~/.local/share/applications/dev.lizardbyte.app.Sunshine.kwin.desktop` (refreshing KDE's cache with `kbuildsycoca6` when available). That grants capture, built-in KDE virtual outputs, Dual Cursor Memory, and Isolated Desktop co-op mode. On KDE Wayland, the installer also sets `capture = kwin` in `sunshine.conf` if `capture` is not already configured. Because `tools/stage.sh` replaces `~/.local/bin/sunbeam` at the same path, KWin permissions keep working after staged updates with no `sudo`.
- **XDG Desktop Portal (`portal`):** also needs no `sudo` or capabilities; prompts once and stores a restore token in `~/.config/sunshine/portal_token.kde`.
- **DRM/KMS (`kms`):** direct framebuffer capture (works before login), but requires `sudo setcap cap_sys_admin,cap_sys_nice+p ~/.local/bin/sunbeam`. Replacing the binary during a staged update creates a new file that loses its capabilities, so KMS requires re-running `setcap` after each update (or leaving capture on auto/KWin so KDE falls back cleanly).

Virtual mouse/keyboard/gamepad injection also needs read/write access to `/dev/uinput` and `/dev/uhid`. If `/usr/lib/udev/rules.d/60-sunshine.rules` (or `/etc/udev/rules.d/60-sunshine.rules`) is missing, the installer prints the one-time `sudo` commands to install `src_assets/linux/misc/60-sunshine.rules` and `60-sunshine.conf`.

## Systemd service, settings, and pairings

- **Service:** installed to `~/.config/systemd/user/sunbeam.service` (wanted by `graphical-session.target`), running `~/.local/bin/sunbeam`. If stock Sunshine's user unit (`app-dev.lizardbyte.app.Sunshine.service` / `sunshine.service`) is enabled or active, the installer disables it so the two do not fight over ports — unless a stream is currently active (`CLIENT CONNECTED` in `sunshine.log`), in which case it defers the handover and leaves the live stream running. On a re-run while `sunbeam.service` is already active, the installer does **not** restart it (and `--restart` also refuses while `CLIENT CONNECTED` is active); the new binary is staged via `staged-update.json` and applies from Moonbeam's update sheet (Restart & Reconnect) or on the next restart. Staged updates re-exec in place (`execv`), so systemd keeps tracking the service across updates.
- **Settings and pairings:** Sunbeam reads `~/.config/sunshine` (`sunshine.conf`, `sunshine_state.json`, `credentials/`, `apps.json`), so an existing Sunshine setup carries over automatically.
- **Remote web UI & pairing:** By default Sunshine only accepts web UI requests from localhost origins, which causes a CSRF error when opening the PIN page at a LAN or Tailscale address (`https://<ip>:47990`). The installer detects the PC's Tailscale (when present) and LAN IPv4 addresses and merges `https://<ip>:<port+1>` into `csrf_allowed_origins` in `~/.config/sunshine/sunshine.conf` without removing any existing entries. When pairing a phone, enter the PIN in the web UI **while the phone is still waiting** — restarting Sunbeam cancels any pending pairing request.

## Moonbeam APK

- **Official release (default):** fetches the `stable` entry from `Conatoast/Moonbeam-Releases` (`updates.json`), downloads the APK into `~/.local/state/sunbeam/downloads/`, verifies its SHA-256 checksum, and installs it via `adb install -r` if one phone is connected (or prints the APK path and phone steps). No Moonbeam source checkout, JDK, Android SDK, or NDK is needed. Official APKs are signed with Josh's release key, so Moonbeam's built-in updater can install future releases in place.
- **Local debug build (`--build-moonbeam`):** builds `assembleNonRootDebug` (`com.joshpefinis.moonbeam.debug`, label `Moonbeam (Debug)`), signed with this PC's `~/.android/debug.keystore`. Because its package ID has the `.debug` suffix, it installs alongside the official app without a signing conflict.
- **Switching signers:** Android refuses to overwrite `com.joshpefinis.moonbeam` when the installed copy has a different signer (for example, replacing an earlier local release build with the official release). If `adb` hits a signature mismatch, the installer tells you to uninstall the old copy first (`adb uninstall com.joshpefinis.moonbeam`, which clears its pairings) and then install the official APK.
