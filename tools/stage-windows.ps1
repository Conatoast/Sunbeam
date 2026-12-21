<#
.SYNOPSIS
    Stage an updated Sunbeam Windows binary without failing on a locked running executable.

.DESCRIPTION
    Copies the new sunbeam.exe into <Prefix>\staged\sunbeam-<version>-<hash>.exe, syncs assets,
    computes SHA-256, and atomically writes %LOCALAPPDATA%\Sunbeam\staged-update.json so
    Moonbeam's "Restart & Reconnect" spawns the staged binary cleanly.
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string]$SourceExe,
    [string]$AssetsSource = '',
    [string]$Prefix = '',
    [string]$StateDir = '',
    [string]$Version = '',
    [string]$Commit = '',
    [string]$Notes = ''
)

$ErrorActionPreference = 'Stop'

if (-not (Test-Path $SourceExe)) {
    throw "SourceExe not found: $SourceExe"
}
if (-not $Prefix) {
    $Prefix = Join-Path $env:LOCALAPPDATA 'Sunbeam'
}
if (-not $StateDir) {
    $StateDir = if ($env:SUNBEAM_STATE_DIR) { $env:SUNBEAM_STATE_DIR } else { Join-Path $env:LOCALAPPDATA 'Sunbeam' }
}

if (-not $Version) {
    $propFile = Join-Path $Prefix 'sunbeam-version.properties'
    if (Test-Path $propFile) {
        $major = 0; $minor = 0; $patch = 0; $beta = 0
        foreach ($line in Get-Content $propFile) {
            if ($line -match '^major=(\d+)$') { $major = [int]$Matches[1] }
            elseif ($line -match '^minor=(\d+)$') { $minor = [int]$Matches[1] }
            elseif ($line -match '^patch=(\d+)$') { $patch = [int]$Matches[1] }
            elseif ($line -match '^beta=(\d+)$') { $beta = [int]$Matches[1] }
        }
        $Version = if ($beta -gt 0) { "$major.$minor.$patch-beta.$beta" } else { "$major.$minor.$patch" }
    } else {
        $Version = 'dev'
    }
}

$sha = (Get-FileHash -Algorithm SHA256 -Path $SourceExe).Hash.ToLower()
$shortSha = $sha.Substring(0, 8)

$stagedDir = Join-Path $Prefix 'staged'
New-Item -ItemType Directory -Path $stagedDir, $StateDir -Force | Out-Null

$stagedExe = Join-Path $stagedDir "sunbeam-$Version-$shortSha.exe"
Copy-Item -Force $SourceExe $stagedExe

if ($AssetsSource -and (Test-Path $AssetsSource)) {
    $dstAssets = Join-Path $Prefix 'assets'
    New-Item -ItemType Directory -Path $dstAssets -Force | Out-Null
    Copy-Item -Recurse -Force (Join-Path $AssetsSource '*') $dstAssets
}

$manifest = [ordered]@{
    version    = $Version
    commit     = $Commit
    notes      = $Notes
    sha256     = $sha
    stagedAt   = (Get-Date).ToUniversalTime().ToString('o')
    binaryPath = $stagedExe
}

$manifestPath = Join-Path $StateDir 'staged-update.json'
$tmpPath = "$manifestPath.tmp.$PID"
$manifest | ConvertTo-Json | Set-Content -Path $tmpPath -Encoding UTF8
Move-Item -Force $tmpPath $manifestPath

Write-Host "Staged Sunbeam v$Version ($shortSha) -> $stagedExe" -ForegroundColor Green
Write-Host "Manifest updated -> $manifestPath"
