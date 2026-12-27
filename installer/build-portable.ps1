param([Parameter(Mandatory)][string]$Version)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
$vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
$crt = Get-ChildItem "$vs\VC\Redist\MSVC\*\x64\Microsoft.VC*.CRT" -Directory |
    Sort-Object { [version]$_.Parent.Parent.Name } -Descending | Select-Object -First 1
if (!$crt) { throw 'Missing x64 Visual C++ redistributable files' }

$stage = Join-Path ([IO.Path]::GetTempPath()) ("Lumina-" + [guid]::NewGuid())
$app = Join-Path $stage 'Lumina'
$out = Join-Path $PSScriptRoot 'output'
try {
    New-Item -ItemType Directory "$app\extras" | Out-Null
    New-Item -ItemType Directory $out -Force | Out-Null
    Copy-Item "$root\x64\Release\Lumina.exe" $app
    Copy-Item "$root\x64\Release\LuminaShell.dll" "$app\extras"
    Copy-Item "$PSScriptRoot\PORTABLE_README.txt" "$app\README.txt"
    New-Item -ItemType File "$app\portable.flag" | Out-Null
    foreach ($name in 'LICENSE', 'THIRD-PARTY-NOTICES.md', 'third-party-licenses') {
        Copy-Item "$root\$name" $app -Recurse
    }
    foreach ($dll in 'msvcp140.dll', 'msvcp140_atomic_wait.dll', 'vcruntime140.dll', 'vcruntime140_1.dll') {
        Copy-Item (Join-Path $crt.FullName $dll) $app
    }
    Compress-Archive -Path $app -DestinationPath "$out\Lumina-$Version-x64-Portable.zip" -Force
}
finally {
    if (Test-Path -LiteralPath $stage) { Remove-Item -LiteralPath $stage -Recurse -Force }
}
