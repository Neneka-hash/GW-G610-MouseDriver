$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
if (-not $root) { $root = "C:\Users\peter\Downloads\G610 - MouseDriver" }

$vswhere = "C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe"
$vsPath = $null
if (Test-Path $vswhere) {
    $vsPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
}
if (-not $vsPath) { $vsPath = "C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools" }
$msvcRoot = Join-Path $vsPath "VC\Tools\MSVC"
$msvc = Get-ChildItem $msvcRoot -Directory -ErrorAction SilentlyContinue |
        Sort-Object Name -Descending | Select-Object -First 1 -ExpandProperty FullName
if (-not $msvc) { throw "找不到 MSVC 工具链: $msvcRoot" }

$sdk = "C:\Program Files (x86)\Windows Kits\10"
$ver = Get-ChildItem (Join-Path $sdk "Include") -Directory -ErrorAction SilentlyContinue |
       Where-Object { Test-Path (Join-Path $_.FullName "um\windows.h") } |
       Sort-Object Name -Descending | Select-Object -First 1 -ExpandProperty Name
if (-not $ver) { throw "找不到 Windows SDK: $sdk" }

$env:PATH    = "$msvc\bin\Hostx64\x64;$sdk\bin\$ver\x64;" + $env:PATH
$env:INCLUDE = "$msvc\include;$sdk\Include\$ver\ucrt;$sdk\Include\$ver\um;$sdk\Include\$ver\shared;$sdk\Include\$ver\winrt"
$env:LIB     = "$msvc\lib\x64;$sdk\Lib\$ver\ucrt\x64;$sdk\Lib\$ver\um\x64"

Push-Location $root
$log = "$root\build.log"
"=== rc ===" | Set-Content $log
& rc.exe /nologo /c65001 /fo G610.res G610.rc *>> $log
$rc = $LASTEXITCODE

"=== cl ===" | Add-Content $log
& cl.exe /nologo /W3 /O1 /Os /utf-8 /MT /Gy /Gw `
    /Fe:"$root\G610.exe" `
    G610.c G610.res `
    /link /SUBSYSTEM:WINDOWS /MANIFEST:NO `
    /OPT:REF /OPT:ICF /INCREMENTAL:NO /MERGE:.rdata=.text `
    user32.lib gdi32.lib hid.lib setupapi.lib *>> $log
$cl = $LASTEXITCODE
Pop-Location

"rc=$rc cl=$cl"
if ($cl -ne 0 -or $rc -ne 0) { Get-Content $log -Tail 30 }
else {
    $f = Get-Item "$root\G610.exe"
    "OK -> $($f.FullName)  $($f.Length) bytes"
}
