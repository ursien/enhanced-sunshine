<#
.SYNOPSIS
    One-command Windows launcher for Hydra's enhanced Sunshine worker build.

.DESCRIPTION
    Invokes third-party/sunshine/build-windows.sh inside an MSYS2 UCRT64 shell.
    All parameters are optional; defaults come from third-party/sunshine/upstream.env.

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File third-party\sunshine\build-windows.ps1
.EXAMPLE
    powershell -ExecutionPolicy Bypass -File third-party\sunshine\build-windows.ps1 -FfmpegMode hw-only
.EXAMPLE
    # From an unpacked Corresponding Source archive (sunshine-<ver>-source.tar.gz):
    powershell -ExecutionPolicy Bypass -File hydra\third-party\sunshine\build-windows.ps1 -SourceDir upstream
#>
param(
    [string]$Msys2Root = 'C:\msys64',
    [string]$WorkDir = 'C:\hydra-sunshine-build',
    [string]$OutDir = '',
    [string]$SourceDir = '',
    [ValidateSet('', 'upstream-prebuilt', 'hw-only')]
    [string]$FfmpegMode = '',
    [int]$Jobs = 0,
    [switch]$SkipPacman,
    [switch]$SkipTests,
    [switch]$WithTray,
    [switch]$NoStrip
)

$ErrorActionPreference = 'Stop'

$bash = Join-Path $Msys2Root 'usr\bin\bash.exe'
if (-not (Test-Path $bash)) {
    throw "MSYS2 bash not found at $bash. Install MSYS2 (https://www.msys2.org/) or pass -Msys2Root."
}

function Convert-ToMsysPath([string]$winPath) {
    # Resolves against PowerShell's current location; [IO.Path]::GetFullPath would use the process directory.
    $full = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($winPath)
    $out = & $bash -lc "cygpath -u '$($full.Replace("'", "'\''"))'"
    if ($LASTEXITCODE -ne 0) { throw "cygpath failed for $winPath" }
    return ($out | Select-Object -Last 1).Trim()
}

$scriptSh = Convert-ToMsysPath (Join-Path $PSScriptRoot 'build-windows.sh')
$argsList = @("'$scriptSh'", '--work-dir', "'$(Convert-ToMsysPath $WorkDir)'")
if ($OutDir)      { $argsList += @('--out-dir', "'$(Convert-ToMsysPath $OutDir)'") }
if ($SourceDir)   { $argsList += @('--source-dir', "'$(Convert-ToMsysPath $SourceDir)'") }
if ($FfmpegMode)  { $argsList += @('--ffmpeg-mode', "'$FfmpegMode'") }
if ($Jobs -gt 0)  { $argsList += @('--jobs', "$Jobs") }
if ($SkipPacman)  { $argsList += '--skip-pacman' }
if ($SkipTests)   { $argsList += '--skip-tests' }
if ($WithTray)    { $argsList += '--with-tray' }
if ($NoStrip)     { $argsList += '--no-strip' }

$env:MSYSTEM = 'UCRT64'
$env:CHERE_INVOKING = '1'
$env:MSYS2_PATH_TYPE = 'inherit'
$env:MSYS2_ROOT = $Msys2Root.Replace('\', '/')

$cmd = $argsList -join ' '
& $bash -lc $cmd
exit $LASTEXITCODE
