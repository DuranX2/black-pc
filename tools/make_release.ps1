# Packs the built loader into a release zip: dist\black-pc-<version>-win32.zip with one folder, port\, holding
# black.exe, blackrt.dll, README.md and LICENSE.txt. Extracted next to the user's game
# folder, port\black.exe finds ..\game and keeps what it writes in port\ (savedata\, black.ini, black.log, cache\).
# Nothing game-derived: the build's black.exe has no icon (tools\set_exe_icon.py only stamps local copies).
# blackrt.pdb and blackrt.map go into a separate -symbols zip, kept to read crash reports of that build.
# With Inno Setup 6 installed (ISCC.exe), also dist\black-pc-<version>-setup.exe from installer\black.iss.
# Build first: cmake --build loader\build\win32 --config RelWithDebInfo (-Build local: the folder build_port.bat uses)
param([string]$Config = 'RelWithDebInfo', [string]$Build = 'win32', [string]$Iscc = '')
$ErrorActionPreference = 'Stop'

$root = Split-Path -Parent $PSScriptRoot
$cmake = Get-Content "$root\loader\CMakeLists.txt" -Raw
if ($cmake -notmatch 'project\(\S+ VERSION (\d+\.\d+\.\d+)') { throw 'no project VERSION in loader\CMakeLists.txt' }
$version = $Matches[1]
$bin = "$root\loader\build\$Build\$Config"
$name = "black-pc-$version-win32"
$dist = "$root\dist"
New-Item -ItemType Directory -Force $dist | Out-Null

# Staged under %TEMP% so nothing in the project folder has to be deleted.
$stage = Join-Path $env:TEMP "$name-$PID"
$sym = "$stage-symbols"
$port = "$stage\port"
New-Item -ItemType Directory -Force $port, $sym | Out-Null
Copy-Item "$bin\black.exe", "$bin\blackrt.dll" $port
Copy-Item "$root\README.md" "$port\README.md"
Copy-Item "$root\LICENSE" "$port\LICENSE.txt"
Copy-Item "$bin\blackrt.pdb", "$bin\blackrt.map" $sym

Compress-Archive -Path "$stage\*" -DestinationPath "$dist\$name.zip" -Force
Compress-Archive -Path "$sym\*" -DestinationPath "$dist\$name-symbols.zip" -Force
$outputs = @("$dist\$name.zip", "$dist\$name-symbols.zip")
# ISCC.exe: -Iscc <path>, else on PATH, else Inno Setup's install folder (registry, then the usual folders)
$iscc = $Iscc
if (-not $iscc) { $c = Get-Command ISCC.exe -ErrorAction SilentlyContinue; if ($c) { $iscc = $c.Source } }
if (-not $iscc) {
    foreach ($k in 'HKLM:\SOFTWARE\WOW6432Node\Microsoft\Windows\CurrentVersion\Uninstall\*',
                   'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\*',
                   'HKCU:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\*') {
        $e = Get-ItemProperty $k -ErrorAction SilentlyContinue | Where-Object { $_.DisplayName -like 'Inno Setup*' -and $_.InstallLocation } |
             Select-Object -First 1
        if ($e -and (Test-Path (Join-Path $e.InstallLocation 'ISCC.exe'))) { $iscc = Join-Path $e.InstallLocation 'ISCC.exe'; break }
    }
}
if (-not $iscc) {
    $iscc = @("${env:ProgramFiles(x86)}", "$env:ProgramFiles", "$env:LOCALAPPDATA\Programs") |
        ForEach-Object { Get-ChildItem -Path $_ -Filter 'Inno Setup*' -Directory -ErrorAction SilentlyContinue } |
        ForEach-Object { Join-Path $_.FullName 'ISCC.exe' } | Where-Object { Test-Path $_ } | Select-Object -First 1
}
if ($iscc) {
    "Inno Setup: $iscc"
    & $iscc /Q "/DAppVersion=$version" "/DSourceDir=$port" "/O$dist" "$root\installer\black.iss"
    if ($LASTEXITCODE -ne 0) { throw "the installer build failed (ISCC exit $LASTEXITCODE)" }
    $outputs += "$dist\black-pc-$version-setup.exe"
} else {
    'Inno Setup not found (give -Iscc <path to ISCC.exe>): no installer, zips only'
}
Remove-Item -Recurse -Force $stage, $sym

foreach ($z in $outputs) {
    $bytes = [System.IO.File]::ReadAllBytes($z)
    $sha = [System.Security.Cryptography.SHA256]::Create().ComputeHash($bytes)
    $h = [System.BitConverter]::ToString($sha).Replace('-', '').ToLower()
    '{0}  {1:N0} bytes  sha256 {2}' -f (Split-Path $z -Leaf), (Get-Item $z).Length, $h
}
