# Activate ESP-IDF for this repo in the current shell (bash or zsh, macOS/Linux).
# shellcheck disable=SC1090,SC1091
#
#   . setup/env.sh                                   # interactive terminal
#   bash -c '. setup/env.sh && idf.py -C tour build' # one-off command (Claude Code, scripts)
#
# Uses what setup/setup.sh recorded in setup/local.env; run setup/setup.sh first.
# Set TAB5_ENV_QUIET=1 to print nothing on success.
# (Sourced, not executed: no "set -e" or "exit" here.)

_t5_src=""
if [ -n "${BASH_SOURCE:-}" ]; then
    _t5_src="${BASH_SOURCE[0]}"
elif [ -n "${ZSH_VERSION:-}" ]; then
    eval '_t5_src="${(%):-%x}"'
fi
if [ -z "$_t5_src" ] && [ -f setup/env.sh ]; then _t5_src="setup/env.sh"; fi

_t5_main() {
    _t5_here="$(cd "$(dirname "$_t5_src")" && pwd)" || return 1
    _t5_env="$_t5_here/local.env"
    if [ ! -f "$_t5_env" ]; then
        echo "setup/env.sh: ESP-IDF is not set up yet (no setup/local.env). Run: setup/setup.sh" >&2
        return 1
    fi
    _t5_get() { sed -n "s/^$1=//p" "$_t5_env" | head -n1; }
    _t5_idf="$(_t5_get TAB5_IDF_PATH)"
    _t5_act="$(_t5_get TAB5_IDF_ACTIVATE)"
    _t5_venv="$(_t5_get TAB5_IDF_PYTHON_ENV)"
    _t5_shim="$(_t5_get TAB5_PYTHON_SHIM)"
    _t5_tools="$(_t5_get TAB5_IDF_TOOLS_PATH)"
    if [ ! -f "$_t5_idf/export.sh" ]; then
        echo "setup/env.sh: ESP-IDF not found at '$_t5_idf' (moved or deleted?). Run: setup/setup.sh" >&2
        return 1
    fi
    export IDF_PATH="$_t5_idf"
    [ -n "$_t5_tools" ] && export IDF_TOOLS_PATH="$_t5_tools"
    [ -n "$_t5_venv" ] && export IDF_PYTHON_ENV_PATH="$_t5_venv"
    [ -n "$_t5_shim" ] && [ -d "$_t5_shim" ] && export PATH="$_t5_shim:$PATH"
    _t5_log="$(mktemp "${TMPDIR:-/tmp}/tab5-env.XXXXXX")"
    if [ -n "$_t5_act" ]; then
        . "$_t5_act" >"$_t5_log" 2>&1
    else
        . "$_t5_idf/export.sh" >"$_t5_log" 2>&1
    fi
    if ! command -v idf.py >/dev/null 2>&1; then
        cat "$_t5_log" >&2
        rm -f "$_t5_log"
        echo "setup/env.sh: activating ESP-IDF failed (output above). Run: setup/setup.sh" >&2
        return 1
    fi
    rm -f "$_t5_log"
    command -v ccache >/dev/null 2>&1 && export IDF_CCACHE_ENABLE=1
    TAB5_REPO="$(dirname "$_t5_here")"
    export TAB5_REPO
    if [ "${TAB5_ENV_QUIET:-0}" != 1 ]; then
        echo "ESP-IDF $(sed -n 's/.*IDF_VERSION_MAJOR \([0-9]*\).*/\1/p' "$IDF_PATH/tools/cmake/version.cmake").$(sed -n 's/.*IDF_VERSION_MINOR \([0-9]*\).*/\1/p' "$IDF_PATH/tools/cmake/version.cmake").$(sed -n 's/.*IDF_VERSION_PATCH \([0-9]*\).*/\1/p' "$IDF_PATH/tools/cmake/version.cmake") ready: idf.py is on PATH ($IDF_PATH)"
    fi
    return 0
}

_t5_main
_t5_rc=$?
unset -f _t5_main _t5_get
unset _t5_src _t5_here _t5_env _t5_idf _t5_act _t5_venv _t5_shim _t5_tools _t5_log
[ "$_t5_rc" = 0 ]
