# Activate ESP-IDF for this repo in the current PowerShell (Windows).
#
#   . .\setup\env.ps1                     # in a PowerShell window, from the repo folder
#   powershell -NoProfile -ExecutionPolicy Bypass -Command ". .\setup\env.ps1; idf.py -C tour build"
#                                         # one-off command (Claude Code / Git Bash / scripts)
#
# Uses what setup\setup.ps1 recorded in setup\local.env. Without that file (ESP-IDF
# installed some other way) it looks for ESP-IDF 5.5.x in $env:IDF_PATH and the
# usual folders (%USERPROFILE%\esp, C:\esp, C:\Espressif, %USERPROFILE%\.espressif).
# Set $env:TAB5_ENV_QUIET = "1" to print nothing on success.
# NOT YET RUN ON A REAL WINDOWS MACHINE (the search without local.env included). Please report problems.

$t5Here = Split-Path -Parent $MyInvocation.MyCommand.Path
$t5Env = Join-Path $t5Here "local.env"
$t5Ok = $false
$t5 = @{}
if (Test-Path $t5Env) {
    foreach ($l in Get-Content $t5Env) {
        if ($l -match '^([A-Z0-9_]+)=(.*)$') { $t5[$Matches[1]] = $Matches[2] }
    }
    $t5Idf = $t5["TAB5_IDF_PATH"]
    if (-not $t5Idf -or -not (Test-Path (Join-Path $t5Idf "export.ps1"))) {
        Write-Host "setup\env.ps1: setup\local.env names '$t5Idf', which is gone; looking for another ESP-IDF 5.5"
        $t5 = @{}
    }
}
if (-not $t5["TAB5_IDF_PATH"]) {
    # No (usable) setup\local.env: ESP-IDF may be installed already (another project,
    # Espressif's installer). Same search order as setup\setup.ps1.
    $t5Cands = @($env:IDF_PATH, (Join-Path $env:USERPROFILE "esp\esp-idf-v5.5.6"),
        "C:\esp\esp-idf-v5.5.6", "C:\Espressif\frameworks\esp-idf-v5.5.6",
        "C:\esp\v5.5.6\esp-idf", "C:\Espressif\v5.5.6\esp-idf",
        (Join-Path $env:USERPROFILE ".espressif\v5.5.6\esp-idf"), (Join-Path $env:USERPROFILE "esp\esp-idf"))
    foreach ($c in $t5Cands) {
        if (-not $c) { continue }
        $f = [IO.Path]::Combine($c, "tools", "cmake", "version.cmake")
        if (-not (Test-Path -LiteralPath $f) -or -not (Test-Path -LiteralPath (Join-Path $c "export.ps1"))) { continue }
        $t = Get-Content -LiteralPath $f -Raw
        $v = [regex]::Match($t, 'IDF_VERSION_MAJOR\s+(\d+)').Groups[1].Value + "." +
             [regex]::Match($t, 'IDF_VERSION_MINOR\s+(\d+)').Groups[1].Value + "." +
             [regex]::Match($t, 'IDF_VERSION_PATCH\s+(\d+)').Groups[1].Value
        if ($v.StartsWith("5.5.")) {
            $t5["TAB5_IDF_PATH"] = (Resolve-Path -LiteralPath $c).Path
            $t5Ver = $v
            break
        }
    }
    if ($t5["TAB5_IDF_PATH"]) {
        $t5Idf = $t5["TAB5_IDF_PATH"]
        # an Espressif installer (C:\Espressif) keeps its tools there; EIM leaves an activation script
        if (-not $env:IDF_TOOLS_PATH -and $t5Idf.StartsWith("C:\Espressif") -and (Test-Path "C:\Espressif\tools")) {
            $t5["TAB5_IDF_TOOLS_PATH"] = "C:\Espressif"
        }
        $t5Base = Split-Path -Parent (Split-Path -Parent $t5Idf)
        $t5Dirs = @("C:\esp\tools", "C:\Espressif\tools")
        if ($t5Base) { $t5Dirs = @([IO.Path]::Combine($t5Base, "tools")) + $t5Dirs }
        foreach ($d in $t5Dirs) {
            if (Test-Path -LiteralPath $d) {
                $a = Get-ChildItem -Path $d -Filter "*v5.5.6*.ps1" -ErrorAction SilentlyContinue | Where-Object { $_.Name -match 'activate|profile' } | Select-Object -First 1
                if ($a) { $t5["TAB5_IDF_ACTIVATE"] = $a.FullName; break }
            }
        }
        if ($env:TAB5_ENV_QUIET -ne "1") {
            Write-Host "setup\env.ps1: using the ESP-IDF v$t5Ver found at $t5Idf (not in setup\local.env; to record it: setup\setup.ps1 -NoBuild)"
        }
    }
}
if (-not $t5["TAB5_IDF_PATH"]) {
    Write-Error "setup\env.ps1: no ESP-IDF 5.5 found (looked in setup\local.env, `$env:IDF_PATH, %USERPROFILE%\esp\esp-idf-v5.5.6, C:\esp, C:\Espressif, %USERPROFILE%\.espressif). Install it with: powershell -NoProfile -ExecutionPolicy Bypass -File setup\setup.ps1"
} else {
    $t5Idf = $t5["TAB5_IDF_PATH"]
    $env:IDF_PATH = $t5Idf
    if ($t5["TAB5_IDF_TOOLS_PATH"]) { $env:IDF_TOOLS_PATH = $t5["TAB5_IDF_TOOLS_PATH"] }
    if ($t5["TAB5_IDF_PYTHON_ENV"]) { $env:IDF_PYTHON_ENV_PATH = $t5["TAB5_IDF_PYTHON_ENV"] }
    if ($t5["TAB5_PYTHON_DIR"]) { $env:PATH = $t5["TAB5_PYTHON_DIR"] + ";" + $env:PATH }
    $t5Out = if ($t5["TAB5_IDF_ACTIVATE"]) { . $t5["TAB5_IDF_ACTIVATE"] *>&1 } else { . (Join-Path $t5Idf "export.ps1") *>&1 }
    if (Get-Command idf.py -ErrorAction SilentlyContinue) {
        $t5Ok = $true
        $env:TAB5_REPO = Split-Path -Parent $t5Here
        if (Get-Command ccache -ErrorAction SilentlyContinue) { $env:IDF_CCACHE_ENABLE = "1" }
        if ($env:TAB5_ENV_QUIET -ne "1") { Write-Host "ESP-IDF ready: idf.py is on PATH ($t5Idf)" }
    } else {
        $t5Out | Out-String | Write-Host
        Write-Error "setup\env.ps1: activating ESP-IDF failed (output above). Run setup\setup.ps1 again."
    }
}
Remove-Variable t5Here, t5Env, t5, t5Idf, t5Cands, t5Ver, t5Base, t5Dirs, t5Out -ErrorAction SilentlyContinue
if (-not $t5Ok) { $global:LASTEXITCODE = 1 }
