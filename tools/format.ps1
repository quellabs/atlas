# Reformats every C source in place with clang-format, following .clang-format
# (rule 5 in CLAUDE.md). The build only checks the layout; run this to fix
# what it reports.
#
#   powershell -ExecutionPolicy Bypass -File .\tools\format.ps1
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
$exe  = Get-Command 'clang-format' -ErrorAction SilentlyContinue
if ($exe) {
    $exe = $exe.Source
} elseif (Test-Path 'C:\Program Files\LLVM\bin\clang-format.exe') {
    $exe = 'C:\Program Files\LLVM\bin\clang-format.exe'
} else {
    throw 'clang-format not found: install LLVM (winget install LLVM.LLVM)'
}
$files = 'include', 'src', 'tests', 'tools' | ForEach-Object {
    Get-ChildItem (Join-Path $root $_) -Recurse -Include '*.c', '*.h'
}
# Some alignments only settle on the second pass.
foreach ($pass in 1..2) {
    & $exe -i --style=file @($files.FullName)
    if ($LASTEXITCODE -ne 0) { throw "clang-format failed ($LASTEXITCODE)" }
}
Write-Host "Formatted $($files.Count) files"
