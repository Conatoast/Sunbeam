# Installing Sunbeam and Moonbeam (Linux)

`tools/install.sh` builds and installs the Sunbeam Linux host (with its systemd user service) and builds the Moonbeam Android APK from a local checkout. Re-running it updates an existing installation.

## Quick start

```bash
# Preview every step on this PC without changing anything
./tools/install.sh --dry-run

# Install or update Sunbeam and Moonbeam (defaults to ../Moonbeam)
./tools/install.sh
```

Useful flags:

- `--dry-run`: checks packages, capture/udev status, systemd units, config, SDK/NDK, and `adb`, and prints every command without modifying anything.
- `--prefix <dir>`: install into a custom prefix instead of `~/.local` (also isolates state and systemd unit paths under `<dir>` unless overridden).
- `--moonbeam-dir <dir>` / `--moonbeam-abi <abis>` / `--no-moonbeam`: point at a Moonbeam checkout (default: `../Moonbeam`), optionally limit NDK ABIs (e.g. `--moonbeam-abi arm64-v8a`), or skip the APK.
- `--android-home <dir>`: Android SDK path (default: `$ANDROID_HOME` or `~/Android/Sdk`, requiring NDK `29.0.14206865`).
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

The installer builds `assembleNonRootRelease` (`com.joshpefinis.moonbeam`, label `Moonbeam`, R8-minified). In Moonbeam's `app/build.gradle`, `release` uses `signingConfigs.debug` (this PC's `~/.android/debug.keystore`, created automatically by Gradle if absent), so it installs on an unrooted phone without Josh's private signing keys and supports in-place updates from future builds on the same PC. If one phone is connected via `adb` (USB or Wireless Debugging), the installer runs `adb install -r`; otherwise it prints the APK path and install commands.

## Windows (Admin & Portable/User Mode)

Prebuilt Windows AMD64 portable archives (`Sunbeam-Windows-AMD64-portable.zip`) are built and tested by `.github/workflows/sunbeam-windows.yml`.

```powershell
# Preview every step without modifying anything
powershell -ExecutionPolicy Bypass -File .\tools\install-windows.ps1 -FromGitHub -UserMode -DryRun

# User / Portable install (%LOCALAPPDATA%\Sunbeam, no admin required)
powershell -ExecutionPolicy Bypass -File .\tools\install-windows.ps1 -FromGitHub -UserMode

# Admin install (%ProgramFiles%\Sunbeam, firewall rules, service, optional Tailscale & virtual display)
powershell -ExecutionPolicy Bypass -File .\tools\install-windows.ps1 -FromGitHub -Admin
```

Useful flags:

- `-ZipPath <zip>`: install from a downloaded `Sunbeam-Windows-AMD64-portable.zip`.
- `-FromGitHub` (`-Repo`, `-Branch`): download the latest passing `sunbeam-windows.yml` artifact using `gh`.
- `-BuildLocal` (`-MsysRoot C:\msys64`): compile locally with MSYS2 UCRT64 (matching CI) and run `test_sunbeam.exe`.
- `-UserMode` / `-Portable` vs `-Admin`: defaults automatically based on elevation. User mode installs to `%LOCALAPPDATA%\Sunbeam`, creates a per-user Startup shortcut (`-NoStartup` skips it), and checks/reports Windows Firewall status without failing.
- `-NoTailscale` / `-InstallTailscale`: detects Tailscale and merges its `100.x.y.z` IP into `csrf_allowed_origins` in `<Prefix>\config\sunshine.conf` alongside active LAN IPv4s. On non-admin or VPN-restricted laptops where Tailscale is missing, installation continues cleanly in LAN-only mode.
- `-VirtualDisplayDriver auto|sudovda|mtt|none`: probes SudoVDA (primary, dynamic client resolution & refresh rate) and MikeTheTech's Virtual Display Driver (fallback, modes via `C:\VirtualDisplayDriver\vdd_settings.xml`). If neither driver is installed (or on non-admin laptops), Sunbeam falls back cleanly to capturing the physical display.
- `-Uninstall` (`-PurgeConfig`): stops Sunbeam and removes binaries, assets, staged manifest, startup shortcut, and (in Admin mode) service/firewall rules.

### Windows Staged Updates

Because Windows locks running `.exe` files, `tools/stage-windows.ps1` copies new builds to `<Prefix>\staged\sunbeam-<version>-<hash>.exe`, syncs `assets/`, and atomically updates `%LOCALAPPDATA%\Sunbeam\staged-update.json`. Triggering **Restart & Reconnect** from Moonbeam spawns the staged executable via `CreateProcessW`.

### Windows Monitor Mover

Built into Sunbeam on Windows with **zero admin and zero DLL injection** (Defender/EDR-safe):

- **Tray submenu:** *Move Window to Monitor* lists active monitors (tagging the active virtual display as *Sunbeam Stream*) and up to 15 open windows.
- **Global hotkeys:** `Win+Alt+M` opens the monitor picker popup at the cursor; `Win+Alt+S` sends the active window to the Stream virtual display (or cycles monitors).
- **System Menu companion:** when a window's Win32 System Menu opens (`Shift+Right-Click` on taskbar, titlebar right-click, or `Alt+Space`), a non-activating *"Move to Monitor ▸"* button appears alongside it. Toggleable from the tray or `/sunbeam-settings` (`monitorMover.enabled`, `monitorMover.systemMenuCompanion`).
