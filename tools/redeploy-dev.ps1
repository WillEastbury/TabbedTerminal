<#
.SYNOPSIS
    Redeploy the locally-built dev TabbedTerminal into its AppX layout and re-register it.

.DESCRIPTION
    Detects the repo root relative to this script, picks the newest built configuration
    (Release or Debug), copies freshly-built binaries into the registered WindowsTerminalDev
    AppX/Loose layout, bumps the manifest version so Windows accepts the re-register, and
    runs Add-AppxPackage -Register.

    It NEVER calls Remove-AppxPackage, so settings.json and state.json are preserved.

.PARAMETER NoRelaunch
    Skip relaunching the app after registering (useful when invoked manually).
#>
[CmdletBinding()]
param(
    [switch]$NoRelaunch
)

$ErrorActionPreference = 'Stop'

$repoRoot = Split-Path $PSScriptRoot -Parent
$pkgDir   = Join-Path $repoRoot 'src\cascadia\CascadiaPackage'

# Pick the newest build output between Release and Debug
$candidates = @(
    (Join-Path $pkgDir 'bin\x64\Release'),
    (Join-Path $pkgDir 'bin\x64\Debug')
) | Where-Object { Test-Path (Join-Path $_ 'TerminalApp.dll') }

if (-not $candidates) {
    Write-Error "No built TerminalApp.dll found under $pkgDir\bin\x64\{Release,Debug} - build the solution first."
    exit 1
}

$src = $candidates | Sort-Object { (Get-Item (Join-Path $_ 'TerminalApp.dll')).LastWriteTime } -Descending | Select-Object -First 1
Write-Host "Using build output: $src"

# Detect registered AppX/Loose layout (preserve whatever Windows currently has registered)
$pkg = Get-AppxPackage -Name 'WindowsTerminalDev' -ErrorAction SilentlyContinue
$looseDir = Join-Path $pkgDir 'AppPackages\CascadiaPackage_0.0.1.0_x64_Test\Loose'
$appxSubDir = Join-Path $src 'AppX'
$appx = $null
if ($pkg -and $pkg.InstallLocation -and (Test-Path (Join-Path $pkg.InstallLocation 'AppxManifest.xml'))) {
    $appx = $pkg.InstallLocation
} elseif (Test-Path (Join-Path $looseDir 'AppxManifest.xml')) {
    $appx = $looseDir
} elseif (Test-Path (Join-Path $appxSubDir 'AppxManifest.xml')) {
    $appx = $appxSubDir
} elseif (Test-Path (Join-Path $src 'AppxManifest.xml')) {
    $appx = $src
} else {
    $appx = $looseDir
}

$manifest = Join-Path $appx 'AppxManifest.xml'
if (-not (Test-Path $manifest)) {
    Write-Error "AppxManifest not found at $manifest - build the solution first."
    exit 1
}
Write-Host "Target AppX layout: $appx"

# 1. Wait (up to ~10s) for any dev terminal running from the AppX layout to exit,
#    otherwise its locked DLLs can't be overwritten.
for ($i = 0; $i -lt 40; $i++) {
    $running = Get-Process WindowsTerminal -ErrorAction SilentlyContinue |
        Where-Object { $_.Path -and $_.Path.StartsWith($appx, [System.StringComparison]::OrdinalIgnoreCase) }
    if (-not $running) { break }
    Start-Sleep -Milliseconds 250
}

# 2. Copy any newer build outputs into the layout (skip if layout is already $src).
$srcNorm  = [System.IO.Path]::GetFullPath($src).TrimEnd('\')
$appxNorm = [System.IO.Path]::GetFullPath($appx).TrimEnd('\')
$copied = 0
if (-not $srcNorm.Equals($appxNorm, [System.StringComparison]::OrdinalIgnoreCase)) {
    Get-ChildItem $src -Recurse -File | ForEach-Object {
        $srcFile = $_.FullName
        $srcTime = $_.LastWriteTime
        $rel = $srcFile.Substring($src.Length).TrimStart('\')
        if ($rel -like 'AppX\*') { return }
        if ($rel -eq 'AppxManifest.xml') { return }
        $dest = Join-Path $appx $rel
        if (-not (Test-Path $dest) -or $srcTime -gt (Get-Item $dest).LastWriteTime) {
            $destDir = Split-Path $dest -Parent
            if (-not (Test-Path $destDir)) { New-Item -ItemType Directory -Path $destDir -Force | Out-Null }
            try {
                Copy-Item $srcFile $dest -Force
                $copied++
            } catch {
                $lockedDir = Join-Path $repoRoot 'obj\locked'
                if (-not (Test-Path $lockedDir)) { New-Item -ItemType Directory -Path $lockedDir -Force | Out-Null }
                $stamp = Get-Date -Format 'yyyyMMddHHmmssfff'
                $leaf = Split-Path $dest -Leaf
                $backup = Join-Path $lockedDir "$leaf.$stamp.old"
                try {
                    if (Test-Path $dest) {
                        Move-Item -Path $dest -Destination $backup -Force
                    }
                    Copy-Item $srcFile $dest -Force
                    $copied++
                    Write-Host "Replaced locked file $rel (moved previous to obj\locked)."
                } catch {
                    Write-Warning "Could not copy $rel ($($_.Exception.Message)) - is the app still running?"
                }
            }
        }
    }
    Write-Host "Copied $copied newer file(s) into $appx."
} else {
    Write-Host "Target layout is the build output folder; skipping copy."
}

# 3. Bump the 4th version component so the re-register is accepted.
$content = Get-Content $manifest -Raw
$content = [regex]::Replace(
    $content,
    '(<Identity\b[^>]*\bVersion=")(\d+)\.(\d+)\.(\d+)\.(\d+)(")',
    {
        param($m)
        $next = [int]$m.Groups[5].Value + 1
        "$($m.Groups[1].Value)$($m.Groups[2].Value).$($m.Groups[3].Value).$($m.Groups[4].Value).$next$($m.Groups[6].Value)"
    },
    [System.Text.RegularExpressions.RegexOptions]::Singleline)
Set-Content $manifest $content -NoNewline
if ($content -match '<Identity\b[^>]*\bVersion="([\d.]+)"') {
    Write-Host "Manifest version is now $($Matches[1])."
}

# 4. Register (keeps settings - does NOT remove the package).
Add-AppxPackage -Register $manifest -ForceApplicationShutdown
Write-Host "Re-registered WindowsTerminalDev."

# 5. Relaunch unless asked not to.
if (-not $NoRelaunch) {
    Start-Sleep -Seconds 1
    Start-Process 'shell:AppsFolder\WindowsTerminalDev_8wekyb3d8bbwe!App'
}
