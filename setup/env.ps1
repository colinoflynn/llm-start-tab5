# Activate ESP-IDF for this repo in the current PowerShell (Windows).
#
#   . .\setup\env.ps1                     # in a PowerShell window, from the repo folder
#   powershell -NoProfile -ExecutionPolicy Bypass -Command ". .\setup\env.ps1; idf.py -C tour build"
#                                         # one-off command (Claude Code / Git Bash / scripts)
#
# Uses what setup\setup.ps1 recorded in setup\local.env; run setup\setup.ps1 first.
# Set $env:TAB5_ENV_QUIET = "1" to print nothing on success.
# NOT YET RUN ON A REAL WINDOWS MACHINE. Please report problems.

$t5Here = Split-Path -Parent $MyInvocation.MyCommand.Path
$t5Env = Join-Path $t5Here "local.env"
$t5Ok = $false
if (-not (Test-Path $t5Env)) {
    Write-Error "setup\env.ps1: ESP-IDF is not set up yet (no setup\local.env). Run: powershell -NoProfile -ExecutionPolicy Bypass -File setup\setup.ps1"
} else {
    $t5 = @{}
    foreach ($l in Get-Content $t5Env) {
        if ($l -match '^([A-Z0-9_]+)=(.*)$') { $t5[$Matches[1]] = $Matches[2] }
    }
    $t5Idf = $t5["TAB5_IDF_PATH"]
    if (-not $t5Idf -or -not (Test-Path (Join-Path $t5Idf "export.ps1"))) {
        Write-Error "setup\env.ps1: ESP-IDF not found at '$t5Idf' (moved or deleted?). Run setup\setup.ps1 again."
    } else {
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
}
Remove-Variable t5Here, t5Env -ErrorAction SilentlyContinue
if (-not $t5Ok) { $global:LASTEXITCODE = 1 }
