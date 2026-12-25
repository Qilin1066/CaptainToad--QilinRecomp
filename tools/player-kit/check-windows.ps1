# Checks the Windows download as a player gets it (CI, on Windows, under
# Windows PowerShell 5.1), after check-windows.sh has checked its files:
#   powershell -File tools/player-kit/check-windows.ps1 -Zip <download.zip> -Place <empty folder> -Package <PACKAGE>
#
# Unpacks it into a folder whose name has spaces, brackets and letters
# outside the ANSI code page, then: its own qilin.exe starts and answers the
# identify contract for a file that isn't the game; its Python loads the
# lifter and what it needs; its shader translator starts; and its own
# compiler builds the game as the launcher does (build.cpp: build-flags.txt's
# flags, $kit as ..\kit from work\, -march=native), with link_check.cpp
# standing in for the lifted code, and the game starts and stops at its usage.
param([Parameter(Mandatory)][string]$Zip, [Parameter(Mandatory)][string]$Place, [Parameter(Mandatory)][string]$Package)
$ErrorActionPreference = "Stop"
$here = $PSScriptRoot
function Fail([string]$why) { throw "check-windows: $why" }

$folder = Join-Path $Place ("Kit [check] " + [char]0x00e9 + [char]0x0142)
Add-Type -AssemblyName System.IO.Compression.FileSystem
if (-not [System.IO.File]::Exists($Zip)) { Fail "no $Zip" }
[System.IO.Compression.ZipFile]::ExtractToDirectory($Zip, $folder)   # not Expand-Archive: its destination is a wildcard pattern
$top = Join-Path $folder $Package
$kit = Join-Path $top "kit"
if (-not [System.IO.Directory]::Exists($kit)) { Fail "no $Package\kit in the download" }
$work = Join-Path $top "work"
[System.IO.Directory]::CreateDirectory((Join-Path $work "obj")) | Out-Null

# A program of the kit's, run in $where: its exit code and what it said.
# (Not `&`: a program writing to standard error would end this script under PowerShell 5.1.)
function Invoke-Kit([string]$program, [string[]]$arguments, [string]$where) {
    $info = New-Object System.Diagnostics.ProcessStartInfo
    $info.FileName = $program
    $info.Arguments = ($arguments | ForEach-Object { if ($_ -match '\s') { "`"$_`"" } else { $_ } }) -join " "
    $info.WorkingDirectory = $where
    $info.UseShellExecute = $false
    $info.RedirectStandardError = $true
    $info.RedirectStandardOutput = $true
    Write-Host "> $([System.IO.Path]::GetFileName($program)) $($info.Arguments)"
    $process = [System.Diagnostics.Process]::Start($info)
    $stderr = $process.StandardError.ReadToEndAsync()
    $stdout = $process.StandardOutput.ReadToEndAsync()
    if (-not $process.WaitForExit(600000)) { $process.Kill(); Fail "$program didn't stop" }
    $said = $stdout.Result + $stderr.Result
    if ($said) { Write-Host $said.TrimEnd() }
    return [pscustomobject]@{ Code = $process.ExitCode; Said = $said }
}

# qilin, with the identify contract the launcher reads: JSON, "ok": false, exit 2 (not the game).
$qilin = Join-Path $kit "qilin.exe"
if ((Invoke-Kit $qilin @("--version") $top).Code -ne 0) { Fail "qilin --version failed" }
$standin = Join-Path $work ("standin " + [char]0x0142 + ".bin")
[System.IO.File]::WriteAllBytes($standin, [byte[]](9, 0))
$answer = Invoke-Kit $qilin @("identify", $standin, "--json") $top
if ($answer.Code -ne 2 -or $answer.Said -notmatch '"ok": false') { Fail "qilin identify said $($answer.Code)" }

# The lifter's Python with its packages, and the scripts that build the shaders.
$python = Join-Path $kit "python\python.exe"
[System.IO.File]::WriteAllText((Join-Path $work "check.py"), @'
import sys
sys.path[:0] = sys.argv[1:]
import capstone, lz4.block, recomp.nso, shader_archives, nso_info
md = capstone.Cs(capstone.CS_ARCH_ARM64, capstone.CS_MODE_ARM)
assert next(md.disasm(bytes.fromhex("c0035fd6"), 0)).mnemonic == "ret"
assert lz4.block.decompress(lz4.block.compress(b"qilin" * 100)) == b"qilin" * 100
print("python", sys.version.split()[0], "capstone", capstone.__version__)
'@)
$run = Invoke-Kit $python @("-I", "-B", (Join-Path $work "check.py"), (Join-Path $kit "lift"), (Join-Path $kit "gpu"), (Join-Path $kit "switch")) $work
if ($run.Code -ne 0) { Fail "the kit's Python can't load the lifter" }
$run = Invoke-Kit (Join-Path $kit "bin\shader_xlate.exe") @() $work
if ($run.Code -ne 2 -or $run.Said -notmatch "usage: shader_xlate") { Fail "the kit's shader translator didn't start ($($run.Code))" }
Write-Host "recompiler: ok"

# The game's build, as the launcher does it, in work\.
[System.IO.File]::Copy((Join-Path $here "link_check.cpp"), (Join-Path $work "link_check.cpp"))
$flags = @{}
foreach ($line in [System.IO.File]::ReadAllLines((Join-Path $kit "build-flags.txt"))) {
    if ($line -match '^\s*([A-Za-z0-9_.]+)\s*=\s*(.*)$') { $flags[$Matches[1]] = $Matches[2] }
}
function Split-Flags([string]$name) {
    if (-not $flags.ContainsKey($name)) { return @() }
    return @($flags[$name] -split '\s+' | Where-Object { $_ } | ForEach-Object { $_.Replace('$kit', '../kit') })
}
$native = if ($flags.ContainsKey("native")) { Split-Flags "native" } else { @("-march=native") }
$compiler = Join-Path $kit "toolchain\bin\x86_64-w64-mingw32-clang++.exe"
$run = Invoke-Kit $compiler (@(Split-Flags "cxxflags") + $native + @("-c", "link_check.cpp", "-o", "obj/link_check.o")) $work
if ($run.Code -ne 0) { Fail "the compiler said $($run.Code)" }
$run = Invoke-Kit $compiler (@(Split-Flags "ldflags") + @("-o", "obj/game.exe", "obj/link_check.o") + @(Split-Flags "libs")) $work
if ($run.Code -ne 0) { Fail "the linker said $($run.Code)" }

# Started without its game folder, it stops at once with its usage (exit 2,
# game.conf's USAGE_EXIT), having loaded every library it links.
$run = Invoke-Kit (Join-Path $work "obj\game.exe") @() $top
if ($run.Code -ne 2 -or $run.Said -notmatch "usage: ") { Fail "the stand-in game ended with $($run.Code), not its usage" }
Write-Host "check-windows: the download is good"
