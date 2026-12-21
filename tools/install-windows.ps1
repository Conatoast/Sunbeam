<#
.SYNOPSIS
    Install, update, or uninstall Sunbeam (Windows host) in Admin or User/Portable mode.

.DESCRIPTION
    Supports both personal PCs (Admin mode: Program Files, Windows service, firewall rules,
    Tailscale, SudoVDA / MTT Virtual Display Driver) and non-admin / locked-down laptops
    (User/Portable mode: %LOCALAPPDATA%\Sunbeam, per-user startup shortcut, LAN-ready even
    when Tailscale or virtual display driver installation is unavailable).

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File .\install-windows.ps1 -DryRun
    powershell -ExecutionPolicy Bypass -File .\install-windows.ps1 -UserMode
    powershell -ExecutionPolicy Bypass -File .\install-windows.ps1 -FromGitHub -UserMode
    powershell -ExecutionPolicy Bypass -File .\install-windows.ps1 -Admin -VirtualDisplayDriver sudovda
#>
[CmdletBinding()]
param(
    [switch]$DryRun,
    [string]$Prefix = '',
    [switch]$Portable,
    [switch]$UserMode,
    [switch]$Admin,
    [string]$ZipPath = '',
    [switch]$FromGitHub,
    [string]$Repo = 'Conatoast/Sunbeam',
    [string]$Branch = 'master',
    [switch]$BuildLocal,
    [string]$MsysRoot = 'C:\msys64',
    [switch]$NoTailscale,
    [switch]$InstallTailscale,
    [ValidateSet('auto', 'sudovda', 'mtt', 'none')]
    [string]$VirtualDisplayDriver = 'auto',
    [switch]$NoStartup,
    [switch]$SkipTests,
    [switch]$Uninstall,
    [switch]$PurgeConfig,
    [switch]$Help
)

$ErrorActionPreference = 'Stop'

if ($Help) {
    Get-Help $MyInvocation.MyCommand.Path -Detailed
    exit 0
}

function Write-Step {
    param([string]$Message)
    Write-Host "`n==> $Message" -ForegroundColor Cyan
}

function Invoke-Action {
    param(
        [string]$Description,
        [scriptblock]$Script
    )
    if ($DryRun) {
        Write-Host "  [dry-run] $Description" -ForegroundColor DarkGray
    } else {
        & $Script
    }
}

function Test-IsAdministrator {
    $identity = [Security.Principal.WindowsIdentity]::GetCurrent()
    $principal = New-Object Security.Principal.WindowsPrincipal($identity)
    return $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}

function Read-SunbeamVersion {
    param([string]$SearchDir)
    $propFile = Join-Path $SearchDir 'sunbeam-version.properties'
    if (-not (Test-Path $propFile)) {
        return 'dev'
    }
    $major = 0; $minor = 0; $patch = 0; $beta = 0
    foreach ($line in Get-Content $propFile) {
        if ($line -match '^major=(\d+)$') { $major = [int]$Matches[1] }
        elseif ($line -match '^minor=(\d+)$') { $minor = [int]$Matches[1] }
        elseif ($line -match '^patch=(\d+)$') { $patch = [int]$Matches[1] }
        elseif ($line -match '^beta=(\d+)$') { $beta = [int]$Matches[1] }
    }
    if ($beta -gt 0) { return "$major.$minor.$patch-beta.$beta" }
    return "$major.$minor.$patch"
}

function Get-LanIpv4Addresses {
    $ips = @()
    try {
        $addrs = Get-NetIPAddress -AddressFamily IPv4 -ErrorAction Stop |
            Where-Object {
                $_.IPAddress -ne '127.0.0.1' -and
                $_.IPAddress -notlike '169.254.*' -and
                $_.PrefixOrigin -ne 'WellKnown'
            }
        foreach ($a in $addrs) {
            if ($ips -notcontains $a.IPAddress) {
                $ips += $a.IPAddress
            }
        }
    } catch {
        # Fallback to .NET DNS if NetTCPIP cmdlets are restricted.
        try {
            $hostEntry = [System.Net.Dns]::GetHostEntry([System.Net.Dns]::GetHostName())
            foreach ($ip in $hostEntry.AddressList) {
                if ($ip.AddressFamily -eq [System.Net.Sockets.AddressFamily]::InterNetwork) {
                    $s = $ip.IPAddressToString
                    if ($s -ne '127.0.0.1' -and $s -notlike '169.254.*' -and ($ips -notcontains $s)) {
                        $ips += $s
                    }
                }
            }
        } catch {}
    }
    return $ips
}

function Get-TailscaleExe {
    $cmd = Get-Command 'tailscale.exe' -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }
    $candidates = @(
        (Join-Path $env:ProgramFiles 'Tailscale\tailscale.exe'),
        (Join-Path ${env:ProgramFiles(x86)} 'Tailscale\tailscale.exe')
    )
    foreach ($c in $candidates) {
        if ($c -and (Test-Path $c)) { return $c }
    }
    return $null
}

function Get-TailscaleIpv4 {
    $ts = Get-TailscaleExe
    if (-not $ts) { return $null }
    try {
        $out = & $ts ip -4 2>$null
        if ($LASTEXITCODE -eq 0 -and $out) {
            $ip = ($out | Select-Object -First 1).Trim()
            if ($ip -match '^100\.\d+\.\d+\.\d+$') {
                return $ip
            }
        }
    } catch {}
    return $null
}

function Merge-SunshineConfig {
    param(
        [string]$ConfigPath,
        [string[]]$Origins,
        [int]$Port = 47989
    )
    $configDir = Split-Path -Path $ConfigPath -Parent
    $lines = @()
    if (Test-Path $ConfigPath) {
        $lines = @(Get-Content $ConfigPath)
    }

    $existingOrigins = @()
    $csrfIndex = -1
    for ($i = 0; $i -lt $lines.Count; $i++) {
        if ($lines[$i] -match '^\s*csrf_allowed_origins\s*=\s*(.*)$') {
            $csrfIndex = $i
            $raw = $Matches[1].Trim()
            if ($raw) {
                $existingOrigins = @($raw -split ',' | ForEach-Object { $_.Trim() } | Where-Object { $_ })
            }
            break
        }
    }

    $merged = @()
    foreach ($o in $existingOrigins) { if ($merged -notcontains $o) { $merged += $o } }
    foreach ($o in $Origins) { if ($o -and ($merged -notcontains $o)) { $merged += $o } }
    $csrfLine = "csrf_allowed_origins = $($merged -join ',')"

    if ($csrfIndex -ge 0) {
        $lines[$csrfIndex] = $csrfLine
    } else {
        $lines += $csrfLine
    }

    Invoke-Action "Write merged config to $ConfigPath ($csrfLine)" {
        if (-not (Test-Path $configDir)) {
            New-Item -ItemType Directory -Path $configDir -Force | Out-Null
        }
        Set-Content -Path $ConfigPath -Value $lines -Encoding UTF8
    }
}

$isElevated = Test-IsAdministrator
$useAdmin = $false
if ($Admin) {
    if (-not $isElevated) {
        throw 'Admin mode (-Admin) requires running PowerShell as Administrator.'
    }
    $useAdmin = $true
} elseif (-not $Portable -and -not $UserMode -and $isElevated) {
    $useAdmin = $true
}

if (-not $Prefix) {
    if ($useAdmin) {
        $Prefix = Join-Path $env:ProgramFiles 'Sunbeam'
    } else {
        $Prefix = Join-Path $env:LOCALAPPDATA 'Sunbeam'
    }
}

$stateDir = if ($env:SUNBEAM_STATE_DIR) { $env:SUNBEAM_STATE_DIR } else { Join-Path $env:LOCALAPPDATA 'Sunbeam' }
$configDir = Join-Path $Prefix 'config'
$configPath = Join-Path $configDir 'sunshine.conf'
$startupShortcut = Join-Path ([Environment]::GetFolderPath('Startup')) 'Sunbeam.lnk'
$manifestPath = Join-Path $stateDir 'staged-update.json'
$scriptDir = Split-Path -Path $MyInvocation.MyCommand.Path -Parent

Write-Step ("Sunbeam Windows Installer ({0} mode)" -f ($(if ($useAdmin) { 'Admin' } else { 'User/Portable' })))
Write-Host "  Prefix:    $Prefix"
Write-Host "  Config:    $configPath"
Write-Host "  StateDir:  $stateDir"
Write-Host "  Elevated:  $isElevated"

if ($Uninstall) {
    Write-Step 'Uninstalling Sunbeam'
    Invoke-Action 'Stop running sunbeam/sunshine processes' {
        Get-Process -Name 'sunbeam', 'sunshine' -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
    }
    if (Test-Path $startupShortcut) {
        Invoke-Action "Remove startup shortcut $startupShortcut" { Remove-Item -Force $startupShortcut }
    }
    if ($useAdmin) {
        $svc = Get-Service -Name 'SunshineService' -ErrorAction SilentlyContinue
        if ($svc) {
            Invoke-Action 'Stop and delete SunshineService' {
                Stop-Service -Name 'SunshineService' -Force -ErrorAction SilentlyContinue
                sc.exe delete SunshineService | Out-Null
            }
        }
        $delFw = Join-Path $Prefix 'scripts\firewall\delete-firewall-rule.bat'
        if (Test-Path $delFw) {
            Invoke-Action 'Remove Windows Firewall rules' { cmd.exe /c "`"$delFw`"" | Out-Null }
        }
        Invoke-Action 'Remove Sunbeam Windows Firewall rules' {
            Remove-NetFirewallRule -DisplayName 'Sunbeam*' -ErrorAction SilentlyContinue
        }
    }
    foreach ($item in @('sunbeam.exe', 'sunshine.exe', 'zlib1.dll', 'assets', 'tools', 'scripts', 'staged', 'install-windows.ps1', 'stage-windows.ps1', 'sunbeam-version.properties')) {
        $p = Join-Path $Prefix $item
        if (Test-Path $p) {
            Invoke-Action "Remove $p" { Remove-Item -Recurse -Force $p }
        }
    }
    if (Test-Path $manifestPath) {
        Invoke-Action "Remove $manifestPath" { Remove-Item -Force $manifestPath }
    }
    if ($PurgeConfig -and (Test-Path $configDir)) {
        Invoke-Action "Purge config directory $configDir" { Remove-Item -Recurse -Force $configDir }
    }
    Write-Host "`nDone." -ForegroundColor Green
    exit 0
}

# --- Step 1: Acquire Sunbeam portable payload ---
$sourceDir = $null
$tempExtract = $null

try {
    if ($ZipPath) {
        if (-not (Test-Path $ZipPath)) { throw "ZipPath not found: $ZipPath" }
        Write-Step "Extracting $ZipPath"
        $tempExtract = Join-Path $env:TEMP ("sunbeam-extract-" + [Guid]::NewGuid().ToString('N'))
        Invoke-Action "Expand-Archive $ZipPath -> $tempExtract" {
            Expand-Archive -Path $ZipPath -DestinationPath $tempExtract -Force
        }
        $sourceDir = $tempExtract
    } elseif ($BuildLocal) {
        Write-Step "Building Sunbeam locally via MSYS2 UCRT64 ($MsysRoot)"
        $bashExe = Join-Path $MsysRoot 'usr\bin\bash.exe'
        if (-not (Test-Path $bashExe)) {
            throw "MSYS2 bash not found at $bashExe. Install MSYS2 or pass -FromGitHub / -ZipPath."
        }
        $repoRoot = Split-Path -Path $scriptDir -Parent
        $buildCmd = "cd `"$(& $bashExe -lc "cygpath -u '$repoRoot'")`" && cmake -B build -G Ninja -S . -DBUILD_WERROR=ON -DBUILD_TESTS=ON -DCMAKE_BUILD_TYPE=RelWithDebInfo -DSUNSHINE_ASSETS_DIR=assets -DSUNSHINE_PUBLISHER_NAME=Conatoast && ninja -C build sunshine test_sunbeam dxgi-info audio-info sunshinesvc web-ui sync_sunbeam_tray_icons"
        Invoke-Action "Run MSYS2 build: $buildCmd" {
            $env:MSYSTEM = 'UCRT64'
            $env:CHERE_INVOKING = '1'
            & $bashExe -lc $buildCmd
            if ($LASTEXITCODE -ne 0) { throw "MSYS2 build failed ($LASTEXITCODE)" }
        }
        if (-not $SkipTests) {
            Invoke-Action 'Run test_sunbeam.exe' {
                $testExe = Join-Path $repoRoot 'build\tests\test_sunbeam.exe'
                & $testExe --gtest_color=yes
                if ($LASTEXITCODE -ne 0) { throw "test_sunbeam.exe failed ($LASTEXITCODE)" }
            }
        }
        $tempExtract = Join-Path $env:TEMP ("sunbeam-local-stage-" + [Guid]::NewGuid().ToString('N'))
        Invoke-Action "Stage local build outputs to $tempExtract" {
            New-Item -ItemType Directory -Path $tempExtract, (Join-Path $tempExtract 'tools'), (Join-Path $tempExtract 'scripts'), (Join-Path $tempExtract 'assets') | Out-Null
            Copy-Item (Join-Path $repoRoot 'build\sunshine.exe') (Join-Path $tempExtract 'sunbeam.exe')
            Copy-Item (Join-Path $repoRoot 'build\sunshine.exe') (Join-Path $tempExtract 'sunshine.exe')
            $zlib = Join-Path $MsysRoot 'ucrt64\bin\zlib1.dll'
            if (Test-Path $zlib) { Copy-Item $zlib (Join-Path $tempExtract 'zlib1.dll') }
            Copy-Item (Join-Path $repoRoot 'build\tools\*.exe') (Join-Path $tempExtract 'tools\')
            Copy-Item -Recurse -Force (Join-Path $repoRoot 'src_assets\common\assets\*') (Join-Path $tempExtract 'assets\') -Exclude 'web'
            Copy-Item -Recurse -Force (Join-Path $repoRoot 'src_assets\windows\assets\*') (Join-Path $tempExtract 'assets\')
            if (Test-Path (Join-Path $repoRoot 'build\assets\web')) {
                Copy-Item -Recurse -Force (Join-Path $repoRoot 'build\assets\web') (Join-Path $tempExtract 'assets\web')
            }
            Copy-Item -Recurse -Force (Join-Path $repoRoot 'src_assets\windows\misc\*') (Join-Path $tempExtract 'scripts\')
            Copy-Item (Join-Path $repoRoot 'tools\install-windows.ps1') (Join-Path $tempExtract 'install-windows.ps1')
            Copy-Item (Join-Path $repoRoot 'tools\stage-windows.ps1') (Join-Path $tempExtract 'stage-windows.ps1')
            if (Test-Path (Join-Path $repoRoot 'sunbeam-version.properties')) {
                Copy-Item (Join-Path $repoRoot 'sunbeam-version.properties') (Join-Path $tempExtract 'sunbeam-version.properties')
            }
        }
        $sourceDir = $tempExtract
    } elseif ($FromGitHub) {
        Write-Step "Downloading Sunbeam-Windows-AMD64-portable from GitHub ($Repo @ $Branch)"
        $tempExtract = Join-Path $env:TEMP ("sunbeam-gh-" + [Guid]::NewGuid().ToString('N'))
        $gh = Get-Command 'gh' -ErrorAction SilentlyContinue
        if (-not $gh) {
            throw 'GitHub CLI (gh) is required for -FromGitHub. Install gh or download the artifact zip manually and pass -ZipPath.'
        }
        Invoke-Action "gh run download latest successful sunbeam-windows.yml artifact from $Repo" {
            New-Item -ItemType Directory -Path $tempExtract -Force | Out-Null
            $runId = (& gh run list -R $Repo --workflow sunbeam-windows.yml --branch $Branch --status success -L 1 --json databaseId --jq '.[0].databaseId').Trim()
            if (-not $runId) { throw "No successful sunbeam-windows.yml run found on $Repo ($Branch)" }
            & gh run download $runId -R $Repo -n 'Sunbeam-Windows-AMD64-portable' -D $tempExtract
            if ($LASTEXITCODE -ne 0) { throw "gh run download failed ($LASTEXITCODE)" }
            $zipFile = Join-Path $tempExtract 'Sunbeam-Windows-AMD64-portable.zip'
            if (-not (Test-Path $zipFile)) { throw "Downloaded artifact missing $zipFile" }
            $unzipped = Join-Path $tempExtract 'payload'
            Expand-Archive -Path $zipFile -DestinationPath $unzipped -Force
            $script:sourceDir = $unzipped
        }
        if ($DryRun) { $sourceDir = $scriptDir }
    } elseif ((Test-Path (Join-Path $scriptDir 'sunbeam.exe')) -and (Test-Path (Join-Path $scriptDir 'assets'))) {
        $sourceDir = $scriptDir
    } else {
        throw 'No Sunbeam payload found next to install-windows.ps1. Pass -ZipPath <zip>, -FromGitHub, or -BuildLocal.'
    }

    # --- Step 2: Install binaries, assets, tools, scripts ---
    Write-Step "Installing Sunbeam files to $Prefix"
    Invoke-Action "Create directories under $Prefix and $stateDir" {
        New-Item -ItemType Directory -Path $Prefix, $configDir, $stateDir -Force | Out-Null
    }

    $running = Get-Process -Name 'sunbeam', 'sunshine' -ErrorAction SilentlyContinue
    if ($running -and (Test-Path (Join-Path $Prefix 'sunbeam.exe'))) {
        Write-Host '  Sunbeam appears to be running; delegating to stage-windows.ps1 for lock-safe update.' -ForegroundColor Yellow
        $stager = Join-Path $sourceDir 'stage-windows.ps1'
        if (-not (Test-Path $stager)) { $stager = Join-Path $scriptDir 'stage-windows.ps1' }
        Invoke-Action "Stage update via $stager" {
            & $stager -SourceExe (Join-Path $sourceDir 'sunbeam.exe') -AssetsSource (Join-Path $sourceDir 'assets') -Prefix $Prefix -StateDir $stateDir -Notes 'Updated via install-windows.ps1'
        }
    } else {
        foreach ($file in @('sunbeam.exe', 'sunshine.exe', 'zlib1.dll', 'install-windows.ps1', 'stage-windows.ps1', 'sunbeam-version.properties')) {
            $src = Join-Path $sourceDir $file
            if (Test-Path $src) {
                Invoke-Action "Copy $file -> $Prefix" { Copy-Item -Force $src (Join-Path $Prefix $file) }
            }
        }
        foreach ($dir in @('assets', 'tools', 'scripts')) {
            $src = Join-Path $sourceDir $dir
            if (Test-Path $src) {
                $dst = Join-Path $Prefix $dir
                Invoke-Action "Sync $dir -> $dst" {
                    if (Test-Path $dst) { Remove-Item -Recurse -Force $dst }
                    Copy-Item -Recurse -Force $src $dst
                }
            }
        }

        $version = Read-SunbeamVersion -SearchDir $Prefix
        Invoke-Action "Write initial staged-update.json for v$version" {
            $exePath = Join-Path $Prefix 'sunbeam.exe'
            $sha = if (Test-Path $exePath) { (Get-FileHash -Algorithm SHA256 $exePath).Hash.ToLower() } else { '' }
            $manifest = [ordered]@{
                version    = $version
                commit     = ''
                notes      = 'Installed via install-windows.ps1'
                sha256     = $sha
                stagedAt   = (Get-Date).ToUniversalTime().ToString('o')
                binaryPath = $exePath
            }
            $manifest | ConvertTo-Json | Set-Content -Path $manifestPath -Encoding UTF8
        }
    }

    # --- Step 3: Tailscale detection / optional install ---
    Write-Step 'Checking Tailscale (optional remote access)'
    $tsIp = Get-TailscaleIpv4
    $tsExe = Get-TailscaleExe
    if ($tsIp) {
        Write-Host "  Tailscale connected: $tsIp" -ForegroundColor Green
    } elseif ($tsExe) {
        Write-Host "  Tailscale is installed ($tsExe) but not currently connected." -ForegroundColor Yellow
        Write-Host '  Run `tailscale up` later if you want remote streaming outside your LAN.'
    } elseif ($NoTailscale) {
        Write-Host '  Skipped (-NoTailscale).'
    } elseif ($useAdmin -or $InstallTailscale) {
        if (-not $isElevated) {
            Write-Host '  NOTE: Tailscale is not installed and installing it requires Administrator rights.' -ForegroundColor Yellow
            Write-Host '        Continuing cleanly in LAN-only mode (same Wi-Fi streaming still works).'
        } else {
            $winget = Get-Command 'winget' -ErrorAction SilentlyContinue
            if ($winget) {
                Invoke-Action 'Install Tailscale via winget' {
                    & winget install --id Tailscale.Tailscale --exact --accept-source-agreements --accept-package-agreements
                }
                Write-Host '  After sign-in, re-run install-windows.ps1 to merge your 100.x.y.z IP into csrf_allowed_origins.'
            } else {
                Write-Host '  winget not found; install Tailscale from https://tailscale.com/download if needed.' -ForegroundColor Yellow
            }
        }
    } else {
        Write-Host '  NOTE: Tailscale is not installed (or blocked by corporate VPN/WARP). Continuing in LAN-only mode.' -ForegroundColor Yellow
        Write-Host '        Re-run with Admin rights (or -InstallTailscale) on personal PCs to enable away-from-home access.'
    }

    # --- Step 4: Merge LAN + optional Tailscale origins into sunshine.conf ---
    Write-Step 'Configuring csrf_allowed_origins in sunshine.conf'
    $origins = @()
    foreach ($ip in (Get-LanIpv4Addresses)) {
        $origins += "https://${ip}:47990"
    }
    if ($tsIp) {
        $origins += "https://${tsIp}:47990"
    }
    if ($origins.Count -gt 0) {
        Merge-SunshineConfig -ConfigPath $configPath -Origins $origins
    } else {
        Write-Host '  No active non-loopback IPv4 address detected; leaving csrf_allowed_origins unchanged.' -ForegroundColor Yellow
    }

    # --- Step 5: Virtual Display Driver check / optional Admin install ---
    Write-Step 'Checking Virtual Display Driver (SudoVDA / MTT VDD)'
    $hasSudoVda = $false
    $hasMttVdd = $false
    try {
        $pnp = Get-PnpDevice -Class Display -PresentOnly -ErrorAction SilentlyContinue
        if ($pnp) {
            if ($pnp | Where-Object { $_.InstanceId -match 'SUDOMAKER|SUDOVDA' -or $_.FriendlyName -match 'SudoVDA|SudoMaker' }) {
                $hasSudoVda = $true
            }
            if ($pnp | Where-Object { $_.FriendlyName -match 'VDD by MTT|Virtual Display Driver|MttVDD|IddSampleDriver' }) {
                $hasMttVdd = $true
            }
        }
    } catch {}

    if ($hasSudoVda) {
        Write-Host '  SudoVDA detected (primary dynamic resolution backend ready).' -ForegroundColor Green
    } elseif ($hasMttVdd) {
        Write-Host '  MTT Virtual Display Driver detected (fallback backend ready).' -ForegroundColor Green
    } elseif ($VirtualDisplayDriver -eq 'none') {
        Write-Host '  Virtual display driver setup skipped (-VirtualDisplayDriver none).'
    } elseif (-not $useAdmin) {
        Write-Host '  NOTE: No virtual display driver detected, and driver installation requires Admin rights.' -ForegroundColor Yellow
        Write-Host '        Sunbeam will capture your physical display until SudoVDA or MTT VDD is installed.'
    } else {
        if ($VirtualDisplayDriver -eq 'mtt') {
            $winget = Get-Command 'winget' -ErrorAction SilentlyContinue
            if ($winget) {
                Invoke-Action 'Install MTT Virtual Display Driver via winget (if available)' {
                    Write-Host '  Please download and run the installer from https://github.com/VirtualDrivers/Virtual-Display-Driver/releases'
                    Write-Host '  Then add your Fold resolutions (e.g. 1812x2176, 904x2316) to C:\VirtualDisplayDriver\vdd_settings.xml'
                }
            }
        } else {
            Write-Host '  To install SudoVDA (recommended for dynamic Fold inner/outer aspect ratios):' -ForegroundColor Yellow
            Write-Host '    1. Download the SudoVDA driver package from https://github.com/ClassicOldSong/Apollo/tree/master/src_assets/windows/drivers/sudovda'
            Write-Host '    2. Run install.bat as Administrator (or use the bundled nefconc.exe + sudovda.cer).'
        }
    }

    # --- Step 6: Firewall & Startup ---
    Write-Step 'Configuring Firewall and Startup'
    $sunbeamExe = Join-Path $Prefix 'sunbeam.exe'
    if ($useAdmin) {
        $addFw = Join-Path $Prefix 'scripts\firewall\add-firewall-rule.bat'
        if (Test-Path $addFw) {
            Invoke-Action "Run $addFw" { cmd.exe /c "`"$addFw`"" | Out-Null }
        }
        Invoke-Action 'Add inbound Windows Firewall rules for sunbeam.exe' {
            Remove-NetFirewallRule -DisplayName 'Sunbeam TCP*' -ErrorAction SilentlyContinue
            Remove-NetFirewallRule -DisplayName 'Sunbeam UDP*' -ErrorAction SilentlyContinue
            New-NetFirewallRule -DisplayName 'Sunbeam TCP' -Direction Inbound -Action Allow -Protocol TCP `
                -LocalPort 47984, 47989, 47990, 48010 -Program $sunbeamExe -Profile Any | Out-Null
            New-NetFirewallRule -DisplayName 'Sunbeam UDP' -Direction Inbound -Action Allow -Protocol UDP `
                -LocalPort 47998, 47999, 48000, 48010 -Program $sunbeamExe -Profile Any | Out-Null
        }
        $svcScript = Join-Path $Prefix 'scripts\service\install-service.bat'
        if ((Test-Path $svcScript) -and (-not $NoStartup)) {
            Invoke-Action 'Register and start SunshineService' {
                cmd.exe /c "`"$svcScript`"" | Out-Null
            }
        }
    } else {
        # Report firewall status clearly for non-admin users.
        try {
            $profiles = Get-NetFirewallProfile -ErrorAction SilentlyContinue
            $activeProfiles = Get-NetConnectionProfile -ErrorAction SilentlyContinue
            if ($activeProfiles) {
                foreach ($np in $activeProfiles) {
                    $cat = $np.NetworkCategory
                    $fp = $profiles | Where-Object { $_.Name -eq $cat } | Select-Object -First 1
                    $inAction = if ($fp) { $fp.DefaultInboundAction } else { 'Unknown' }
                    Write-Host "  Active network '$($np.Name)' is [$cat] (DefaultInboundAction=$inAction)"
                }
            }
            $rules = Get-NetFirewallRule -Direction Inbound -Enabled True -Action Allow -ErrorAction SilentlyContinue |
                Where-Object { $_.DisplayName -match 'Sunbeam|Sunshine' }
            if ($rules) {
                Write-Host '  Inbound Sunbeam/Sunshine firewall allow rule detected.' -ForegroundColor Green
            } else {
                Write-Host '  NOTE: No inbound Sunbeam/Sunshine firewall rule found.' -ForegroundColor Yellow
                Write-Host '        If your Fold cannot connect over Wi-Fi, allow sunbeam.exe in Windows Firewall (requires Admin).'
            }
        } catch {}

        if (-not $NoStartup) {
            Invoke-Action "Create per-user Startup shortcut $startupShortcut" {
                $wsh = New-Object -ComObject WScript.Shell
                $sc = $wsh.CreateShortcut($startupShortcut)
                $sc.TargetPath = $sunbeamExe
                $sc.WorkingDirectory = $Prefix
                $sc.Description = 'Sunbeam Game Stream Host'
                $sc.Save()
            }
        }
    }

    Write-Step 'Sunbeam Windows setup complete'
    Write-Host "  Binary:         $sunbeamExe"
    Write-Host "  Web UI (local): https://localhost:47990"
    foreach ($o in $origins) { Write-Host "  Web UI (net):   $o" }
    Write-Host '  Monitor Mover:  Tray menu | Win+Alt+M (picker) | Win+Alt+S (send to Stream/next) | Shift+Right-Click'
    Write-Host "`n  Start now with: Start-Process `"$sunbeamExe`"" -ForegroundColor Green
} finally {
    if ($tempExtract -and (Test-Path $tempExtract)) {
        Remove-Item -Recurse -Force $tempExtract -ErrorAction SilentlyContinue
    }
}
