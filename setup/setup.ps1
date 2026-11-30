# Install everything needed to build and flash this repo on Windows 10/11:
# ESP-IDF v5.5.6 (Espressif's SDK + compiler for the ESP32-P4), then build the
# smallest demo to prove it works.
#
#   powershell -NoProfile -ExecutionPolicy Bypass -File setup\setup.ps1
#   ... -File setup\setup.ps1 -NoBuild        # skip the test build
#   ... -File setup\setup.ps1 -Check          # only report, change nothing
#   ... -File setup\setup.ps1 -IdfDir C:\esp\esp-idf-v5.5.6
#
# Safe to run again: it reuses what is there. It does not need administrator
# rights. When something must be installed first (Git, Python), it prints the
# exact command and stops; run it, open a NEW terminal, run this again.
#
# Route: the same as ESP-IDF's documented command-line route (git clone, then
# install.ps1 / export.ps1). An ESP-IDF 5.5 already installed with Espressif's
# Windows installer or the EIM installation manager is found and reused.
#
# Exit codes: 0 ready; 1 failed (message says why); 2 a step needs you.
#
# NOT YET RUN ON A REAL WINDOWS MACHINE. Please report problems.

param(
    [switch]$NoBuild,
    [switch]$Check,
    [string]$IdfDir = ""
)

# "Continue": in Windows PowerShell 5.1, "Stop" turns any stderr line of git/python
# into a fatal error. Every native command is checked through $LASTEXITCODE instead.
$ErrorActionPreference = "Continue"
Set-StrictMode -Version 2

$IdfVersion = "v5.5.6"
$IdfSeries = "5.5"
$Target = "esp32p4"
$IdfGitUrl = if ($env:TAB5_IDF_GIT_URL) { $env:TAB5_IDF_GIT_URL } else { "https://github.com/espressif/esp-idf.git" }
$SmallDemo = "demos/hello_touch/standalone"

$Here = Split-Path -Parent $MyInvocation.MyCommand.Path
$Repo = Split-Path -Parent $Here
$LocalEnv = Join-Path $Here "local.env"
$Log = Join-Path $Here "setup.log"
if ($Check) { $NoBuild = $true }

# Child PowerShell runs use the same PowerShell as this one (powershell.exe or pwsh.exe).
$PSExe = (Get-Process -Id $PID).Path
function RunPS([string]$command) {
    $global:LASTEXITCODE = 1
    try { & $PSExe -NoProfile -ExecutionPolicy Bypass -Command $command *>> $Log } catch { Log "$_"; return 1 }
    return $LASTEXITCODE
}

$script:StepNo = 0
function Step($t) { $script:StepNo++; Write-Host ""; Write-Host "[$script:StepNo] $t" }
function Ok($t)   { Write-Host "    OK    $t" }
function Info($t) { Write-Host "    ..    $t" }
function Note($t) { Write-Host "    NOTE  $t" }
function Todo($t) { Write-Host "    TODO  $t" }
function Fail($t) { Write-Host ""; Write-Host "FAILED: $t"; exit 1 }
function StopForUser($why, [string[]]$cmds) {
    Write-Host ""
    Write-Host "ACTION NEEDED: $why"
    foreach ($c in $cmds) { Write-Host "    $c" }
    Write-Host "Then open a NEW terminal (so PATH is refreshed) and run setup\setup.ps1 again."
    exit 2
}
function Log($t) { Add-Content -Path $Log -Value $t }

Write-Host "tab5-starter setup: ESP-IDF $IdfVersion for $Target on Windows ($env:PROCESSOR_ARCHITECTURE)"
Write-Host "Repo: $Repo"
if ($Check) { Write-Host "(-Check: reporting only, nothing is changed)" }

function IsPlainPath($p) { return ($p -notmatch '[\s()]') -and ($p -match '^[\x20-\x7e]+$') }

# ---- 1. Git and Python ------------------------------------------------------------
Step "Git and Python"
$haveWinget = [bool](Get-Command winget -ErrorAction SilentlyContinue)
$git = Get-Command git -ErrorAction SilentlyContinue
if (-not $git) {
    $c = if ($haveWinget) { "winget install --id Git.Git -e --source winget" } else { "Download and install Git for Windows: https://git-scm.com/download/win" }
    StopForUser "Git is missing." @($c)
}
Ok ("git: " + (& git --version))

# Python 3.10-3.14 (ESP-IDF 5.5 needs 3.9+; 3.15 is too new for one of its packages).
# Ignore the Microsoft Store stub (...\WindowsApps\python.exe), which only opens the Store.
function PyVersion($exe, [string[]]$pre) {
    try {
        $v = & $exe @pre -c "import sys, venv, ssl; print('%d.%d' % sys.version_info[:2])" 2>$null
        if ($LASTEXITCODE -eq 0 -and $v) { return "$v".Trim() }
    } catch { }
    return $null
}
function PyPath($exe, [string[]]$pre) {
    try { return ("" + (& $exe @pre -c "import sys; print(sys.executable)" 2>$null)).Trim() } catch { return $null }
}
$Py = $null; $PyVer = $null
$cands = @()
if (Get-Command py -ErrorAction SilentlyContinue) {
    foreach ($m in @("3.13", "3.12", "3.11", "3.14", "3.10")) { $cands += ,@("py", @("-$m")) }
}
foreach ($n in @("python", "python3")) {
    $cmd = Get-Command $n -ErrorAction SilentlyContinue
    if ($cmd -and $cmd.Source -notmatch 'WindowsApps') { $cands += ,@($cmd.Source, @()) }
}
foreach ($c in $cands) {
    $v = PyVersion $c[0] $c[1]
    if ($v -and ([version]$v -ge [version]"3.9") -and ([version]$v -lt [version]"3.15")) {
        $Py = PyPath $c[0] $c[1]; $PyVer = $v; break
    }
}
if (-not $Py) {
    $c = if ($haveWinget) { "winget install --id Python.Python.3.13 -e --source winget" } else { "Install Python 3.13 from https://www.python.org/downloads/windows/ (tick 'Add python.exe to PATH')" }
    StopForUser "No usable Python 3.10-3.14 found (ESP-IDF needs one; a newer Python can stay installed alongside)." @($c)
}
Ok "Python $PyVer for ESP-IDF: $Py"

# ---- 2. ESP-IDF ----------------------------------------------------------------------
Step "ESP-IDF $IdfVersion"
function IdfVersionOf($p) {
    $f = [IO.Path]::Combine($p, "tools", "cmake", "version.cmake")
    if (-not (Test-Path -LiteralPath $f)) { return $null }
    $t = Get-Content -LiteralPath $f -Raw
    $a = [regex]::Match($t, 'IDF_VERSION_MAJOR\s+(\d+)').Groups[1].Value
    $b = [regex]::Match($t, 'IDF_VERSION_MINOR\s+(\d+)').Groups[1].Value
    $c = [regex]::Match($t, 'IDF_VERSION_PATCH\s+(\d+)').Groups[1].Value
    if (-not $a) { return $null }
    return "$a.$b.$c"
}
$userEsp = Join-Path $env:USERPROFILE "esp"
$DefaultIdfDir = if (IsPlainPath $env:USERPROFILE) { Join-Path $userEsp "esp-idf-$IdfVersion" } else { "C:\esp\esp-idf-$IdfVersion" }
$recorded = $null
if (Test-Path $LocalEnv) {
    $m = Select-String -Path $LocalEnv -Pattern '^TAB5_IDF_PATH=(.*)$' | Select-Object -First 1
    if ($m) { $recorded = $m.Matches[0].Groups[1].Value }
}
$cands = @($IdfDir, $env:IDF_PATH, $recorded, $DefaultIdfDir,
    "C:\esp\esp-idf-$IdfVersion", "C:\Espressif\frameworks\esp-idf-$IdfVersion",
    "C:\esp\$IdfVersion\esp-idf", "C:\Espressif\$IdfVersion\esp-idf",
    (Join-Path $env:USERPROFILE ".espressif\$IdfVersion\esp-idf"), (Join-Path $userEsp "esp-idf"))
$Idf = $null
foreach ($c in $cands) {
    if (-not $c) { continue }
    $v = IdfVersionOf $c
    if (-not $v) { continue }
    if ($v.StartsWith("$IdfSeries.")) {
        $Idf = (Resolve-Path $c).Path
        Ok "found existing install: $Idf (v$v)"
        if ("v$v" -ne $IdfVersion) { Note "this repo is tested with $IdfVersion; v$v is the same series and should work" }
        break
    } else {
        Info "ignoring ESP-IDF v$v at $c (this repo needs $IdfSeries.x; both can live side by side)"
    }
}
$IdfTarget = if ($IdfDir) { $IdfDir } else { $DefaultIdfDir }

# Tools folder: ESP-IDF's default is %USERPROFILE%\.espressif; it must not contain spaces.
$ToolsPath = $env:IDF_TOOLS_PATH
if (-not $ToolsPath) {
    $ToolsPath = Join-Path $env:USERPROFILE ".espressif"
    if (-not (IsPlainPath $ToolsPath)) { $ToolsPath = "C:\esp\.espressif" }
    # reuse the tools of an Espressif installer install
    if ($Idf -and $Idf.StartsWith("C:\Espressif") -and (Test-Path "C:\Espressif\tools")) { $ToolsPath = "C:\Espressif" }
}

# An EIM install comes with an activation script; prefer it.
$Activate = $null
if ($Idf) {
    $base = Split-Path -Parent (Split-Path -Parent $Idf)
    $dirs = @("C:\esp\tools", "C:\Espressif\tools")
    if ($base) { $dirs = @([IO.Path]::Combine($base, "tools")) + $dirs }
    foreach ($d in $dirs) {
        if (Test-Path -LiteralPath $d) {
            $s = Get-ChildItem -Path $d -Filter "*$IdfVersion*.ps1" -ErrorAction SilentlyContinue | Where-Object { $_.Name -match 'activate|profile' } | Select-Object -First 1
            if ($s) { $Activate = $s.FullName; Info "EIM activation script found: $Activate"; break }
        }
    }
}

if (-not $Idf) {
    if (-not (IsPlainPath $IdfTarget) -or $IdfTarget.Length -gt 60) {
        Fail "Install folder '$IdfTarget' contains spaces/brackets or is long; ESP-IDF does not allow that. Use -IdfDir C:\esp\esp-idf-$IdfVersion"
    }
    if ($Check) {
        Todo "would download ESP-IDF $IdfVersion into $IdfTarget (~0.7 GB on disk)"
    } else {
        $drive = (Split-Path -Qualifier $IdfTarget).TrimEnd(':')
        $free = (Get-PSDrive $drive).Free
        if ($free -lt 6GB) { Fail ("Only {0:N1} GB free on {1}:. ESP-IDF, its compiler and a first build need about 6 GB." -f ($free / 1GB), $drive) }
        if (Test-Path $IdfTarget) { Fail "$IdfTarget exists but is not ESP-IDF $IdfSeries (half-finished download?). Delete it and run again." }
        New-Item -ItemType Directory -Force -Path (Split-Path -Parent $IdfTarget) | Out-Null
        Info "downloading ESP-IDF $IdfVersion (shallow copy, ~0.7 GB; a few minutes)"
        $t0 = Get-Date
        $partial = "$IdfTarget.partial"
        if (Test-Path $partial) { Remove-Item -Recurse -Force $partial }
        & git -c core.longpaths=true clone -q -b $IdfVersion --depth 1 --recursive --shallow-submodules -j 8 $IdfGitUrl $partial *>> $Log
        if ($LASTEXITCODE -ne 0) {
            Remove-Item -Recurse -Force $partial -ErrorAction SilentlyContinue
            Fail "git clone failed (network? see $Log). Run again to retry."
        }
        & git -C $partial config core.longpaths true
        Rename-Item $partial (Split-Path -Leaf $IdfTarget)
        $Idf = $IdfTarget
        Ok ("downloaded to $Idf in {0:N0} s" -f ((Get-Date) - $t0).TotalSeconds)
    }
}

# ---- 3. compiler and Python packages ---------------------------------------------------
Step "Compiler and Python packages for $Target (ESP-IDF install.ps1)"
$PyDir = Split-Path -Parent $Py
$Venv = Join-Path $ToolsPath "python_env\idf$($IdfSeries)_py$($PyVer)_env"

function EnvWorks {
    # Try activating in a child PowerShell so this one stays clean.
    $act = if ($Activate) { ". '$Activate'" } else { "`$env:IDF_PATH='$Idf'; `$env:IDF_TOOLS_PATH='$ToolsPath'; `$env:IDF_PYTHON_ENV_PATH='$Venv'; `$env:PATH='$PyDir;' + `$env:PATH; . '$Idf\export.ps1'" }
    $cmd = "$act *> `$null; idf.py --version; if (-not (Get-Command riscv32-esp-elf-gcc -ErrorAction SilentlyContinue)) { exit 3 }; exit `$LASTEXITCODE"
    return ((RunPS $cmd) -eq 0)
}

if ($Idf -and (EnvWorks)) {
    Ok "already installed: compiler and Python env in $ToolsPath"
} elseif (-not $Idf -or $Check) {
    Todo "would run: install.ps1 $Target  (downloads the RISC-V compiler, ~2.6 GB on disk in $ToolsPath)"
} else {
    $Activate = $null
    Info "running $Idf\install.ps1 $Target (downloads ~400 MB, ~3 GB on disk; 3-15 minutes). Log: $Log"
    $t0 = Get-Date
    $env:IDF_TOOLS_PATH = $ToolsPath
    Remove-Item Env:IDF_PYTHON_ENV_PATH -ErrorAction SilentlyContinue
    $env:PATH = "$PyDir;$PyDir\Scripts;" + $env:PATH
    # (a child process does not inherit Push-Location, so change folder inside it)
    $rc = RunPS "Set-Location -LiteralPath '$Idf'; & '.\install.ps1' $Target; exit `$LASTEXITCODE"
    if ($rc -ne 0) {
        Get-Content $Log -Tail 25
        Fail "install.ps1 failed (last lines above, full log $Log). Running setup again resumes; network errors are the usual cause."
    }
    Ok ("installed in {0:N0} s" -f ((Get-Date) - $t0).TotalSeconds)
    if (-not (EnvWorks)) { Get-Content $Log -Tail 25; Fail "ESP-IDF installed but idf.py does not run (see $Log)." }
    Ok "idf.py runs"
}

if ($Check) { Write-Host ""; Write-Host "Check finished (nothing changed). Run setup\setup.ps1 without -Check to install."; exit 0 }

$lines = @("# Written by setup/setup.ps1 on $(Get-Date -Format yyyy-MM-dd). Safe to delete: setup recreates it.",
    "TAB5_IDF_PATH=$Idf", "TAB5_IDF_TOOLS_PATH=$ToolsPath")
if ($Activate) { $lines += "TAB5_IDF_ACTIVATE=$Activate" } else { $lines += "TAB5_IDF_PYTHON_ENV=$Venv"; $lines += "TAB5_PYTHON_DIR=$PyDir" }
Set-Content -Path $LocalEnv -Value $lines -Encoding ascii
Ok "wrote $LocalEnv (used by setup\env.ps1)"

# ---- 4. test build ----------------------------------------------------------------------
if (-not $NoBuild) {
    Step "Test build: $SmallDemo (first build 2-5 minutes; downloads ~330 MB of libraries once)"
    $t0 = Get-Date
    $cmd = "Set-Location '$Repo'; `$env:TAB5_ENV_QUIET='1'; . '$Here\env.ps1'; if (-not `$?) { exit 1 }; idf.py -C $SmallDemo build; exit `$LASTEXITCODE"
    if ((RunPS $cmd) -ne 0) {
        Get-Content $Log -Tail 30
        Fail "Test build failed (last lines above, full log $Log). Try deleting $SmallDemo\build and run setup again."
    }
    Ok ("built in {0:N0} s" -f ((Get-Date) - $t0).TotalSeconds)
}

Write-Host ""
Write-Host "Ready. ESP-IDF ${IdfVersion}: $Idf"
Write-Host ""
Write-Host "In a new PowerShell window, from the repo folder:   . .\setup\env.ps1"
Write-Host "From Git Bash / Claude Code, one line per command:"
Write-Host '    powershell -NoProfile -ExecutionPolicy Bypass -Command ". .\setup\env.ps1; idf.py -C tour build"'
Write-Host "Next: plug in the Tab5 and run   python tools\doctor.py"
exit 0
