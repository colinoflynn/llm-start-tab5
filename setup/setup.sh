#!/usr/bin/env bash
# Install everything needed to build and flash this repo on macOS or Linux:
# ESP-IDF v5.5.6 (Espressif's SDK + compiler for the ESP32-P4), then build the
# smallest demo to prove it works.
#
#   setup/setup.sh              # check, install what is missing, test-build
#   setup/setup.sh --no-build   # skip the test build
#   setup/setup.sh --check      # only report, change nothing
#   setup/setup.sh --idf-dir DIR  # where to install ESP-IDF (default ~/esp/esp-idf-v5.5.6)
#
# Safe to run again at any time: it reuses what is already there.
# It never runs sudo. When something needs administrator rights it prints the
# exact command and stops; run that command yourself, then run this script again.
#
# Environment variables it respects:
#   IDF_PATH        an existing ESP-IDF v5.5.x checkout to reuse
#   IDF_TOOLS_PATH  where ESP-IDF keeps compilers and its Python env (default ~/.espressif)
#   TAB5_IDF_GIT_URL  clone from this URL instead of GitHub (mirrors)
#
# Exit codes: 0 ready; 1 failed (message says why); 2 a step needs you (command printed).

set -u
# shellcheck disable=SC1090,SC1091,SC2030,SC2031

IDF_VERSION="v5.5.6"
IDF_SERIES="5.5"
IDF_GIT_URL="${TAB5_IDF_GIT_URL:-https://github.com/espressif/esp-idf.git}"
TARGET="esp32p4"
SMALL_DEMO="demos/hello_touch/standalone"

HERE="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$HERE/.." && pwd)"
LOCAL_ENV="$HERE/local.env"
LOG="$HERE/setup.log"

DO_BUILD=1
CHECK_ONLY=0
IDF_DIR_ARG=""
while [ $# -gt 0 ]; do
    case "$1" in
        --no-build) DO_BUILD=0 ;;
        --check) CHECK_ONLY=1; DO_BUILD=0 ;;
        --idf-dir) shift; IDF_DIR_ARG="${1:-}" ;;
        -h|--help) sed -n '2,22p' "$0"; exit 0 ;;
        *) echo "Unknown option: $1 (try --help)"; exit 1 ;;
    esac
    shift
done

# ---- output helpers -------------------------------------------------------------
STEP=0
step() { STEP=$((STEP + 1)); printf '\n[%d] %s\n' "$STEP" "$*"; }
ok()   { printf '    OK    %s\n' "$*"; }
info() { printf '    ..    %s\n' "$*"; }
warn() { printf '    NOTE  %s\n' "$*"; }
need() { printf '    TODO  %s\n' "$*"; }
die()  { printf '\nFAILED: %s\n' "$*"; exit 1; }
# Stop because the user (or their assistant) must run something first.
stop_for_user() {
    printf '\nACTION NEEDED: %s\n' "$1"
    shift
    for c in "$@"; do printf '    %s\n' "$c"; done
    printf 'Then run setup/setup.sh again.\n'
    exit 2
}

OS="$(uname -s)"
case "$OS" in
    Darwin) OS=mac ;;
    Linux) OS=linux ;;
    MINGW*|MSYS*|CYGWIN*)
        echo "This is Windows (Git Bash). Use the PowerShell script instead:"
        echo "    powershell -NoProfile -ExecutionPolicy Bypass -File setup\\setup.ps1"
        exit 1 ;;
    *) die "Unsupported system '$OS'. This script supports macOS and Linux." ;;
esac
ARCH="$(uname -m)"

echo "tab5-starter setup: ESP-IDF $IDF_VERSION for $TARGET on $OS ($ARCH)"
echo "Repo: $REPO"
[ "$CHECK_ONLY" = 1 ] && echo "(--check: reporting only, nothing is changed)"

version_ge() {  # version_ge 3.16.2 3.16 -> true
    [ "$(printf '%s\n%s\n' "$2" "$1" | sort -t. -k1,1n -k2,2n -k3,3n | head -n1)" = "$2" ]
}

# ---- 1. basic tools ----------------------------------------------------------------
step "Basic tools (git, Python)"

if [ "$OS" = mac ]; then
    if ! xcode-select -p >/dev/null 2>&1; then
        stop_for_user "Install Apple's command line developer tools (git, compiler basics). A window opens; click Install (about 5 minutes):" \
            "xcode-select --install"
    fi
    ok "Xcode command line tools: $(xcode-select -p)"
    if ! command -v brew >/dev/null 2>&1; then
        for b in /opt/homebrew/bin/brew /usr/local/bin/brew; do
            [ -x "$b" ] && eval "$("$b" shellenv)" && break
        done
    fi
    if command -v brew >/dev/null 2>&1; then
        ok "Homebrew: $(brew --prefix)"
    else
        stop_for_user "Install Homebrew (the macOS package manager; asks for your password once). Paste this in Terminal:" \
            '/bin/bash -c "$(curl -fsSL https://raw.githubusercontent.com/Homebrew/install/HEAD/install.sh)"' \
            "and follow the 'Next steps' it prints (they add brew to your PATH)."
    fi
fi

command -v git >/dev/null 2>&1 || {
    if [ "$OS" = mac ]; then stop_for_user "git is missing:" "xcode-select --install"; fi
    MISSING_GIT=1
}

# Python: ESP-IDF 5.5 needs 3.9 or newer. Python 3.15 is too new for one of its
# packages (tree_sitter has no 3.15 build), so prefer 3.10-3.14.
py_ok() {  # prints "3.12" if usable, else nothing
    "$1" -c 'import sys, venv, ensurepip, ssl
v = sys.version_info
print("%d.%d" % v[:2] if (3, 9) <= v[:2] < (3, 15) else "")' 2>/dev/null
}
# On macOS skip Apple's own Python 3.9 (part of the command line tools): Homebrew's
# python@3.13 is installed instead. On Linux 3.9 is accepted as a last resort.
MIN_MINOR=10
PY=""
PY_VER=""
for pass in 1 2; do
    for cand in python3.13 python3.12 python3.11 python3.14 python3.10 python3 python3.9; do
        p="$(command -v "$cand" 2>/dev/null)" || continue
        v="$(py_ok "$p")"
        [ -n "$v" ] || continue
        if [ "$pass" = 1 ] && [ "${v#3.}" -lt "$MIN_MINOR" ]; then continue; fi
        PY="$p"; PY_VER="$v"; break 2
    done
    [ "$OS" = mac ] && break
done
if [ "$OS" = mac ] && [ -z "$PY" ]; then
    for p in "$(brew --prefix 2>/dev/null)"/opt/python@3.1[0-4]/bin/python3.1[0-4]; do
        [ -x "$p" ] || continue
        v="$(py_ok "$p")"; [ -n "$v" ] && { PY="$p"; PY_VER="$v"; break; }
    done
fi
SYS_PY_VER="$(python3 -c 'import sys; print("%d.%d" % sys.version_info[:2])' 2>/dev/null || echo none)"
PY_TOO_NEW=0
if [ -z "$PY" ] && [ "$SYS_PY_VER" != none ] && python3 -c 'import sys, venv, ensurepip; sys.exit(sys.version_info[:2] < (3, 15))' 2>/dev/null; then
    # Only a too-new Python. Fine if ESP-IDF is already installed with it; a new
    # install needs an older one (checked in step 5).
    PY="$(command -v python3)"; PY_VER="$SYS_PY_VER"; PY_TOO_NEW=1
fi

# ---- 2. system packages -----------------------------------------------------------
step "System packages"
LINUX_CMD=""
if [ "$OS" = mac ]; then
    want=""
    [ -z "$PY" ] && want="$want python@3.13"
    command -v dfu-util >/dev/null 2>&1 || want="$want dfu-util"
    [ -e "$(brew --prefix)/opt/libusb/lib/libusb-1.0.0.dylib" ] || want="$want libusb"
    command -v ccache >/dev/null 2>&1 || want="$want ccache"
    if [ -n "$want" ]; then
        if [ "$CHECK_ONLY" = 1 ]; then
            need "would run: brew install$want"
        else
            info "brew install$want   (no password needed)"
            # shellcheck disable=SC2086
            brew install $want >>"$LOG" 2>&1 || die "brew install$want failed; see $LOG"
            ok "installed:$want"
        fi
        if [ -z "$PY" ]; then
            p="$(brew --prefix)/opt/python@3.13/bin/python3.13"
            [ -x "$p" ] && { PY="$p"; PY_VER="$(py_ok "$p")"; }
        fi
    else
        ok "Homebrew packages present (dfu-util, libusb, ccache)"
    fi
    [ -z "$PY" ] && [ "$CHECK_ONLY" = 0 ] && die "No usable Python 3.9-3.14 found even after 'brew install python@3.13'."
else
    # Linux: list what is missing and print one install command for this distro.
    . /etc/os-release 2>/dev/null || true
    fam="${ID:-unknown} ${ID_LIKE:-}"
    miss=""
    [ "${MISSING_GIT:-0}" = 1 ] && miss="$miss git"
    [ -z "$PY" ] && miss="$miss python"
    # ESP-IDF's install checks its OpenOCD tool, which needs libusb-1.0 (install fails without it)
    if ! { ldconfig -p 2>/dev/null || /sbin/ldconfig -p 2>/dev/null; } | grep -q 'libusb-1\.0\.so\.0'; then
        miss="$miss libusb-1.0"
    fi
    [ -z "$PY" ] && [ "$SYS_PY_VER" != none ] && warn "python3 $SYS_PY_VER cannot create virtual environments (the 'venv' package is missing); ESP-IDF needs that."
    command -v ccache >/dev/null 2>&1 || OPT_CCACHE=1
    if [ -n "$miss" ] || [ "${OPT_CCACHE:-0}" = 1 ]; then
        case "$fam" in
            *debian*|*ubuntu*)
                LINUX_CMD="sudo apt-get install -y git wget flex bison gperf python3 python3-pip python3-venv cmake ninja-build ccache libffi-dev libssl-dev dfu-util libusb-1.0-0" ;;
            *fedora*|*rhel*|*centos*)
                LINUX_CMD="sudo dnf install -y git wget flex bison gperf python3 python3-pip cmake ninja-build ccache dfu-util libusb1" ;;
            *arch*)
                LINUX_CMD="sudo pacman -S --needed gcc git make flex bison gperf python cmake ninja ccache dfu-util libusb python-pip" ;;
            *suse*)
                LINUX_CMD="sudo zypper install -y git wget flex bison gperf python3 python3-pip cmake ninja ccache dfu-util libusb-1_0-0" ;;
            *)
                LINUX_CMD="(install with your package manager) git wget python3 (3.9-3.14, with venv and pip) ccache" ;;
        esac
    fi
    if [ -n "$miss" ]; then
        stop_for_user "Missing:$miss. Install the packages ESP-IDF needs (Espressif's list for ${PRETTY_NAME:-your Linux}):" "$LINUX_CMD"
    fi
    ok "git $(git --version | awk '{print $3}')"
    if [ "${OPT_CCACHE:-0}" = 1 ]; then
        warn "ccache is not installed (optional; makes rebuilds after a clean faster). Espressif's full package list: $LINUX_CMD"
    else
        ok "ccache"
    fi
fi
if [ "$PY_TOO_NEW" = 1 ]; then
    warn "Python $PY_VER is newer than ESP-IDF 5.5 supports for a NEW install (one package has no $PY_VER build). OK if ESP-IDF is already installed; otherwise step 5 says what to do."
else
    ok "Python $PY_VER found ($PY): used if ESP-IDF needs installing"
fi

# ---- 3. USB serial access (Linux) --------------------------------------------------
if [ "$OS" = linux ]; then
    step "Access to the Tab5's USB serial port"
    grp=""
    for d in /dev/ttyACM*; do [ -e "$d" ] && grp="$(stat -c %G "$d")" && break; done
    if [ -z "$grp" ]; then
        if getent group dialout >/dev/null; then grp="dialout"; elif getent group uucp >/dev/null; then grp="uucp"; fi
    fi
    if [ -z "$grp" ]; then
        warn "No serial group found (no /dev/ttyACM* now and no dialout/uucp group). Plug in the Tab5 and run tools/doctor.py."
    elif id -nG | tr ' ' '\n' | grep -qx "$grp"; then
        ok "you are in group '$grp' (can open /dev/ttyACM*)"
    elif id -nG "$(id -un)" | tr ' ' '\n' | grep -qx "$grp"; then
        warn "you were added to '$grp' but this login does not have it yet: log out and back in (or reboot)."
    else
        warn "you are not in group '$grp', so flashing will fail with 'Permission denied'. Fix (needs your password once, then log out and in):"
        printf '            sudo usermod -aG %s %s\n' "$grp" "$(id -un)"
        warn "Alternative without re-login (desktop sessions): give the logged-in user access to Espressif USB devices:"
        printf '            echo '\''SUBSYSTEM=="tty", ATTRS{idVendor}=="303a", MODE="0660", TAG+="uaccess"'\'' | sudo tee /etc/udev/rules.d/70-tab5-espressif.rules\n'
        printf '            sudo udevadm control --reload-rules && sudo udevadm trigger\n'
        warn "(this does not block the install; tools/doctor.py checks it again later)"
    fi
fi

# ---- 4. ESP-IDF itself ------------------------------------------------------------
step "ESP-IDF $IDF_VERSION"

idf_version_of() {  # prints 5.5.6 for an ESP-IDF tree, nothing if not one
    f="$1/tools/cmake/version.cmake"
    [ -f "$f" ] || return 0
    a="$(sed -n 's/.*IDF_VERSION_MAJOR \([0-9]*\).*/\1/p' "$f")"
    b="$(sed -n 's/.*IDF_VERSION_MINOR \([0-9]*\).*/\1/p' "$f")"
    c="$(sed -n 's/.*IDF_VERSION_PATCH \([0-9]*\).*/\1/p' "$f")"
    [ -n "$a" ] && echo "$a.$b.$c"
}

DEFAULT_IDF_DIR="$HOME/esp/esp-idf-$IDF_VERSION"
IDF_DIR=""
IDF_FOUND_HOW=""
ACTIVATE=""
recorded=""
[ -f "$LOCAL_ENV" ] && recorded="$(sed -n 's/^TAB5_IDF_PATH=//p' "$LOCAL_ENV" | head -n1)"
for cand in "$IDF_DIR_ARG" "${IDF_PATH:-}" "$recorded" "$DEFAULT_IDF_DIR" \
            "$HOME/.espressif/$IDF_VERSION/esp-idf" "$HOME/esp/$IDF_VERSION/esp-idf" "$HOME/esp/esp-idf"; do
    [ -n "$cand" ] || continue
    v="$(idf_version_of "$cand")"
    if [ -z "$v" ]; then
        [ "$cand" = "$IDF_DIR_ARG" ] && [ -e "$cand" ] && die "--idf-dir $cand exists but is not an ESP-IDF checkout."
        continue
    fi
    case "$v" in
        "$IDF_SERIES".*)
            IDF_DIR="$(cd "$cand" && pwd)"
            IDF_FOUND_HOW="found existing install"
            [ "v$v" != "$IDF_VERSION" ] && warn "ESP-IDF v$v found at $IDF_DIR; this repo is tested with $IDF_VERSION (same series, should work)."
            break ;;
        *)
            info "ignoring ESP-IDF v$v at $cand (this repo needs $IDF_SERIES.x; both can live side by side)" ;;
    esac
done
[ -n "$IDF_DIR_ARG" ] && [ -z "$IDF_DIR" ] && IDF_TARGET_DIR="$IDF_DIR_ARG" || IDF_TARGET_DIR="$DEFAULT_IDF_DIR"

if [ -n "$IDF_DIR" ]; then
    ok "$IDF_FOUND_HOW: $IDF_DIR (v$(idf_version_of "$IDF_DIR"))"
    # Installed by Espressif's EIM installer? Then use its activation script.
    for a in "$HOME/.espressif/tools/activate_idf_$IDF_VERSION.sh" "$(dirname "$(dirname "$IDF_DIR")")/tools/activate_idf_$IDF_VERSION.sh"; do
        [ -f "$a" ] && ACTIVATE="$a" && info "EIM activation script found: $a" && break
    done
else
    if [ "$CHECK_ONLY" = 1 ]; then
        need "would download ESP-IDF $IDF_VERSION into $IDF_TARGET_DIR (~0.7 GB on disk)"
    else
        avail_kb="$(df -Pk "$(dirname "$IDF_TARGET_DIR")" 2>/dev/null | awk 'NR==2{print $4}')"
        [ -d "$(dirname "$IDF_TARGET_DIR")" ] || avail_kb="$(df -Pk "$HOME" | awk 'NR==2{print $4}')"
        if [ -n "$avail_kb" ] && [ "$avail_kb" -lt 6000000 ]; then
            die "Only $((avail_kb / 1024)) MB free. ESP-IDF, its compiler and a first build need about 6 GB. Free some space and run again."
        fi
        if [ -e "$IDF_TARGET_DIR" ]; then
            die "$IDF_TARGET_DIR exists but is not an ESP-IDF $IDF_SERIES tree (half-finished download?). Delete it and run again: rm -rf \"$IDF_TARGET_DIR\""
        fi
        mkdir -p "$(dirname "$IDF_TARGET_DIR")"
        info "downloading ESP-IDF $IDF_VERSION from $IDF_GIT_URL (shallow copy, ~0.7 GB on disk; about a minute)"
        t0=$(date +%s)
        if ! git clone -q -b "$IDF_VERSION" --depth 1 --recursive --shallow-submodules -j 8 \
                "$IDF_GIT_URL" "$IDF_TARGET_DIR.partial" >>"$LOG" 2>&1; then
            rm -rf "$IDF_TARGET_DIR.partial"
            die "git clone failed (network? see $LOG). Run again to retry."
        fi
        mv "$IDF_TARGET_DIR.partial" "$IDF_TARGET_DIR"
        IDF_DIR="$IDF_TARGET_DIR"
        ok "downloaded to $IDF_DIR in $(( $(date +%s) - t0 )) s"
    fi
fi

# ---- 5. compiler and Python environment ---------------------------------------------
step "Compiler and Python packages for $TARGET (ESP-IDF install.sh)"
TOOLS_PATH="${IDF_TOOLS_PATH:-$HOME/.espressif}"

# A folder with "python3" -> the chosen Python, put first on PATH so ESP-IDF's
# scripts (which run "python3") use it.
SHIM="$HERE/.python-shim"
# Small wrapper scripts, not symlinks: a venv made through a symlink would
# remember the shim folder as its Python and break if the folder went away.
write_shim() {  # write_shim /path/to/real/python
    rm -rf "$SHIM"; mkdir -p "$SHIM"
    for n in python3 python; do
        printf '#!/bin/sh\nexec "%s" "$@"\n' "$1" >"$SHIM/$n"
        chmod +x "$SHIM/$n"
    done
}
make_shim() { write_shim "$PY"; }
VENV="$TOOLS_PATH/python_env/idf${IDF_SERIES}_py${PY_VER}_env"

# Is the environment usable already? Try it in a throwaway shell.
env_works() {
    [ -n "$IDF_DIR" ] || return 1
    (
        export IDF_PATH="$IDF_DIR"
        export IDF_PYTHON_ENV_PATH="$VENV"
        export PATH="$SHIM:$PATH"
        if [ -n "$ACTIVATE" ]; then . "$ACTIVATE"; else . "$IDF_DIR/export.sh"; fi
        command -v riscv32-esp-elf-gcc && idf.py --version && cmake --version && ninja --version
    ) >>"$LOG" 2>&1
}

# An earlier install may have used another Python version: try each env that exists.
existing_env() {
    for v in "$VENV" "$TOOLS_PATH/python_env/idf${IDF_SERIES}_py"*_env; do
        [ -x "$v/bin/python" ] || continue
        VENV="$v"
        # python3 in the shim = the Python this env was made from (export.sh checks the version)
        base="$("$v/bin/python" -c 'import os, sys; print(os.path.realpath(getattr(sys, "_base_executable", "") or sys.executable))' 2>/dev/null)"
        case "$base" in ""|"$v"/*) continue ;; esac
        [ -x "$base" ] || continue
        write_shim "$base"
        env_works && return 0
    done
    return 1
}

if [ -n "$ACTIVATE" ] && env_works; then
    ok "ESP-IDF environment works (via EIM activation script)"
elif [ -n "$IDF_DIR" ] && existing_env; then
    ok "already installed: compiler and Python env $VENV"
    PY_VER="$(basename "$VENV" | sed 's/.*_py\([0-9.]*\)_env/\1/')"
elif [ "$CHECK_ONLY" = 1 ]; then
    need "would run: ${IDF_DIR:-$IDF_TARGET_DIR}/install.sh $TARGET   (downloads the RISC-V compiler: ~350 MB, ~2.6 GB on disk in $TOOLS_PATH)"
else
    [ -n "$IDF_DIR" ] || die "no ESP-IDF directory (this should not happen)"
    if [ "$PY_TOO_NEW" = 1 ]; then
        case "${ID:-} ${ID_LIKE:-}" in
            *fedora*|*rhel*) pyfix="sudo dnf install -y python3.13" ;;
            *debian*|*ubuntu*) pyfix="sudo apt-get install -y python3.12 python3.12-venv   (or python3.13 if your release has it)" ;;
            *) pyfix="install Python 3.12 or 3.13 with your package manager" ;;
        esac
        [ "$OS" = mac ] && pyfix="brew install python@3.13"
        stop_for_user "Your Python is $PY_VER; ESP-IDF 5.5 installs cleanly with 3.10-3.14. Install a second, older Python (it does not replace yours):" \
            "$pyfix" \
            "or, without admin rights:  curl -LsSf https://astral.sh/uv/install.sh | sh && ~/.local/bin/uv python install 3.13"
    fi
    ACTIVATE=""
    make_shim
    [ "$SYS_PY_VER" != "$PY_VER" ] && info "using Python $PY_VER for ESP-IDF (python3 on PATH is $SYS_PY_VER; setup/env.sh takes care of that)"
    info "running $IDF_DIR/install.sh $TARGET (downloads ~350 MB, ~2.3 GB on disk; 1-10 minutes depending on your connection). Log: $LOG"
    t0=$(date +%s)
    ( export PATH="$SHIM:$PATH"; unset IDF_PYTHON_ENV_PATH; cd "$IDF_DIR" && ./install.sh "$TARGET" ) >>"$LOG" 2>&1 || {
        tail -n 25 "$LOG"
        die "ESP-IDF install.sh failed (last lines above, full log $LOG). Running setup again resumes; network errors are the usual cause."
    }
    # cmake and ninja: use the system ones if new enough, else let ESP-IDF fetch its own (no sudo needed).
    need_tools=""
    if ! command -v cmake >/dev/null 2>&1 || ! version_ge "$(cmake --version | awk 'NR==1{print $3}')" 3.16; then need_tools="cmake"; fi
    command -v ninja >/dev/null 2>&1 || need_tools="$need_tools ninja"
    if [ -n "$need_tools" ]; then
        info "installing ESP-IDF's own copy of:$need_tools"
        # shellcheck disable=SC2086
        ( export PATH="$SHIM:$PATH"; "$PY" "$IDF_DIR/tools/idf_tools.py" install $need_tools ) >>"$LOG" 2>&1 \
            || die "could not install$need_tools (see $LOG)"
    fi
    ok "installed in $(( $(date +%s) - t0 )) s"
    env_works || { tail -n 25 "$LOG"; die "ESP-IDF installed but 'idf.py --version' does not run (see $LOG)."; }
    ok "idf.py runs"
fi

if [ "$CHECK_ONLY" = 1 ]; then
    printf '\nCheck finished (nothing changed). Run setup/setup.sh without --check to install.\n'
    exit 0
fi

# Remember what we found for setup/env.sh, tools/doctor.py and the next run.
{
    echo "# Written by setup/setup.sh on $(date '+%Y-%m-%d'). Safe to delete: setup recreates it."
    echo "TAB5_IDF_PATH=$IDF_DIR"
    echo "TAB5_IDF_TOOLS_PATH=$TOOLS_PATH"
    if [ -n "$ACTIVATE" ]; then
        echo "TAB5_IDF_ACTIVATE=$ACTIVATE"
    else
        echo "TAB5_IDF_PYTHON_ENV=$VENV"
        echo "TAB5_PYTHON_SHIM=$SHIM"
    fi
} >"$LOCAL_ENV"
ok "wrote $LOCAL_ENV (used by setup/env.sh)"

# ---- 6. test build -------------------------------------------------------------------
if [ "$DO_BUILD" = 1 ]; then
    step "Test build: $SMALL_DEMO (first build 1-3 minutes; downloads ~330 MB of libraries once)"
    t0=$(date +%s)
    ( cd "$REPO" && TAB5_ENV_QUIET=1 . "$HERE/env.sh" && idf.py -C "$SMALL_DEMO" build ) >>"$LOG" 2>&1 || {
        tail -n 30 "$LOG"
        die "Test build failed (last lines above, full log $LOG). Try: rm -rf $SMALL_DEMO/build, then run setup again."
    }
    bin="$(ls "$REPO/$SMALL_DEMO"/build/*.bin 2>/dev/null | head -n1)"
    ok "built $(basename "${bin:-?}") in $(( $(date +%s) - t0 )) s"
fi

cat <<EOF

Ready. ESP-IDF $IDF_VERSION: $IDF_DIR

In a new terminal, activate it with:   . setup/env.sh      (from the repo root)
From a script or Claude Code, one line per command:
    bash -c '. setup/env.sh && idf.py -C tour build'
Next: plug in the Tab5 and run   python3 tools/doctor.py
EOF
exit 0
