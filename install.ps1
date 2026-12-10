# Windows front end of install.sh. It runs the Linux installer inside WSL (Windows Subsystem for Linux).
#   install.bat                      (asks for the disc image)
#   install.bat C:\path\game.iso     (extra options such as --yes or --no-movies are passed on)
param([Parameter(ValueFromRemainingArguments = $true)] [string[]]$All)
$ErrorActionPreference = 'Stop'
$env:WSL_UTF8 = '1'   # wsl.exe prints UTF-16 by default

function Stop-Here($msg) { Write-Host "`n$msg" -ForegroundColor Yellow; exit 1 }

if (-not (Get-Command wsl.exe -ErrorAction SilentlyContinue)) {
    Stop-Here "WSL is not installed. Open a Command Prompt as administrator, run:`n    wsl --install -d Ubuntu`nrestart the PC, finish the Ubuntu setup (user name and password), then run install.bat again."
}
$distros = @(& wsl.exe -l -q 2>$null) | ForEach-Object { ($_ -replace "`0", '').Trim() } | Where-Object { $_ }
if (-not ($distros | Where-Object { $_ -like 'Ubuntu*' -or $_ -like 'Debian*' })) {
    Stop-Here "No Ubuntu or Debian distribution found in WSL. Open a Command Prompt as administrator, run:`n    wsl --install -d Ubuntu`nrestart the PC if it asks, finish the Ubuntu setup, then run install.bat again."
}

$Iso = $All | Where-Object { $_ -notlike '-*' } | Select-Object -First 1
$Rest = @($All | Where-Object { $_ -like '-*' })
if (-not $Iso) { $Iso = (Read-Host "Path of your Fatal Frame (US) disc image (.iso), or drag the file here").Trim('"', ' ') }
if (-not (Test-Path -LiteralPath $Iso -PathType Leaf)) { Stop-Here "Disc image not found: $Iso" }
$Iso = (Resolve-Path -LiteralPath $Iso).Path

# Windows path -> WSL path, done here: backslashes and spaces do not survive a wsl.exe command line reliably
function To-Wsl($p) {
    if ($p -notmatch '^([A-Za-z]):\\(.*)$') { Stop-Here "Only paths on a drive letter work (for example C:\games\ff.iso), not: $p" }
    return '/mnt/' + $Matches[1].ToLower() + '/' + ($Matches[2] -replace '\\', '/')
}
$isoWsl = To-Wsl $Iso
$repoWsl = To-Wsl $PSScriptRoot
if ($repoWsl -match '\s') { Stop-Here "This folder has a space in its path ($PSScriptRoot). Move it to a path without spaces, for example C:\fatalframe-3ds." }
Write-Host "Note: the build runs on a Windows drive through WSL. It works, but it is slower than on Linux." -ForegroundColor Yellow

# The paths and options go through environment variables (WSLENV), so nothing needs quoting on the wsl.exe command line.
$env:FF_ISO = $isoWsl
$env:FF_REPO = $repoWsl
$env:FF_ARGS = ($Rest -join ' ')
$env:WSLENV = "FF_ISO:FF_REPO:FF_ARGS" + $(if ($env:WSLENV) { ":" + $env:WSLENV } else { "" })
& wsl.exe --exec bash -c 'cd $FF_REPO && exec bash ./install.sh $FF_ARGS'
if ($LASTEXITCODE -ne 0) { Stop-Here "The installer stopped (exit code $LASTEXITCODE). Read the message above; run install.bat again after fixing it." }

$sd = Join-Path $PSScriptRoot 'build\sdcard'
Write-Host "`nDone. The SD card folder in Windows Explorer:`n    $sd" -ForegroundColor Green
Write-Host "Copy the contents of that folder to the root of the SD card, then follow the next steps printed above."
