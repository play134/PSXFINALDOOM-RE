# build_all.ps1 - compile main.exe, build the CD image, and repeat once if the LBA tables moved.
$root = Split-Path $PSScriptRoot -Parent
$src  = Join-Path $root "PSXDOOM"
$game = Join-Path $src "GAME"
for ($pass = 1; $pass -le 3; $pass++) {
    $b = cmd /c "cd /d `"$src`" && call .\MAKEFILE.bat < nul" 2>&1 | ForEach-Object { "$_" }
    $errs = $b | Select-String -Pattern "error|warning" | Where-Object { $_ -notmatch "0 error\(s\)" }
    if ($errs) { $errs; Write-Error "compile failed"; exit 1 }
    $c = cmd /c "cd /d `"$game`" && .\mkpsxiso.exe -y -makeabs -lba2 doom.txt -lba doom_.txt PSXDOOMCD.xml" 2>&1 | ForEach-Object { "$_" }
    if (-not ($c -match "generated successfully")) { $c | Select-Object -Last 10; Write-Error "mkpsxiso failed"; exit 1 }
    $same = -not (Compare-Object (Get-Content "$game\PSXCDABS.C") (Get-Content "$src\PSXCDABS.C")) -and
            -not (Compare-Object (Get-Content "$game\PSXCDABS.H") (Get-Content "$src\PSXCDABS.H"))
    if ($same) { Write-Output "build ok (pass $pass): $((Get-Item "$src\main.exe").Length) bytes, CD $game\PSXDOOM.cue"; exit 0 }
    Copy-Item "$game\PSXCDABS.C", "$game\PSXCDABS.H" $src -Force
    Write-Output "LBA tables moved, rebuilding (pass $pass)"
}
Write-Error "LBA tables did not settle"; exit 1
