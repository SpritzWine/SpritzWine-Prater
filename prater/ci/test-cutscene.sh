#!/usr/bin/env bash
#
# Opt-in Media Session cutscene regression.
#
# Usage: prater/ci/test-cutscene.sh RUNNER_DIR INPUT.mp4
# Env: IMAGE=... (default: spritzwine-prater-build:steamrt4), KEEP=1
#
# The runner, C source and input are read-only. The container has no network
# and gets a fresh HOME, Wine prefix and GStreamer registry.
set -uo pipefail

die() { printf 'cutscene: %s\n' "$*" >&2; exit 2; }

if [ "$#" -ne 2 ]; then
    printf 'usage: prater/ci/test-cutscene.sh /path/to/extracted/runner /path/to/input.mp4\n' >&2
    exit 2
fi

runner=$1
input=$2
image=${IMAGE:-spritzwine-prater-build:steamrt4}
keep=${KEEP:-0}
timeout_seconds=600

[ -d "$runner" ] || die "runner is not a directory: $runner"
[ -f "$input" ] && [ -r "$input" ] || die "input is not a readable file: $input"
runner=$(cd "$runner" && pwd) || die "cannot resolve runner path"
input_dir=$(cd "$(dirname "$input")" && pwd) || die "cannot resolve input path"
input=$input_dir/$(basename "$input")

ci_dir=$(cd "$(dirname "$(readlink -f "$0")")" && pwd) || die "cannot resolve script directory"
c_source=$ci_dir/mf-cutscene.c
[ -f "$c_source" ] && [ -r "$c_source" ] || die "missing readable C fixture: $c_source"
[ -x "$runner/files/bin/wine" ] || die "runner has no executable files/bin/wine"
command -v docker >/dev/null 2>&1 || die "docker is required"
command -v timeout >/dev/null 2>&1 || die "timeout is required"

if ! work=$(mktemp -d "${TMPDIR:-/tmp}/prater-cutscene.XXXXXX"); then
    printf 'cutscene: cannot create temporary directory\n' >&2
    exit 1
fi
cleanup() {
    rc=$?
    if [ "$rc" -ne 0 ]; then
        printf 'cutscene: work dir kept: %s\n' "$work" >&2
    elif [ "$keep" != "1" ]; then
        rm -rf -- "$work"
    fi
    exit "$rc"
}
trap cleanup EXIT

log=$work/docker.log
# Non-TTY Docker connects the container stdout to the client pipe, even though
# the client itself writes to this log file.
timeout -k 10 "$timeout_seconds" docker run -i --rm --network none \
    --security-opt label=disable --user "$(id -u):$(id -g)" \
    -e CCACHE_DISABLE=1 -e HOME=/work/home \
    -v "$runner:/runner:ro" \
    -v "$input:/fixture/scene.mp4:ro" \
    -v "$c_source:/src/mf-cutscene.c:ro" \
    -v "$work:/work" -w /work "$image" bash -s \
    >"$log" 2>&1 <<'EOF'
set -euo pipefail

runner=/runner
work=/work
export CCACHE_DISABLE=1
export HOME="$work/home"
export TMPDIR="$work/tmp"
export WINEPREFIX="$work/prefix"
export WINEARCH=win64
export WINEDEBUG=-all
export XDG_CACHE_HOME="$work/cache"
export XDG_CONFIG_HOME="$work/config"
export WINE_GST_REGISTRY_DIR="$XDG_CACHE_HOME/gstreamer-1.0"
export GST_REGISTRY="$WINE_GST_REGISTRY_DIR/registry.bin"
export GST_REGISTRY_1_0="$WINE_GST_REGISTRY_DIR/registry.x86_64.bin"

lib=/runner/files/lib
ld_path=$lib/x86_64-linux-gnu:$lib/aarch64-linux-gnu:$lib/i386-linux-gnu
dll_path=$lib/vkd3d:$lib/wine
gst_plugin_path=$lib/x86_64-linux-gnu/gstreamer-1.0:$lib/aarch64-linux-gnu/gstreamer-1.0:$lib/i386-linux-gnu/gstreamer-1.0
mkdir -p "$HOME" "$TMPDIR" "$WINEPREFIX" "$XDG_CACHE_HOME" "$XDG_CONFIG_HOME" "$WINE_GST_REGISTRY_DIR"

cd "$work"
x86_64-w64-mingw32-gcc -std=gnu11 -O2 -Wall -Wextra \
    -o mf-cutscene.exe /src/mf-cutscene.c -lmf -lmfplat -lmfuuid -lole32 -luuid -lpropsys -lwinmm

# env -i keeps host library, GStreamer and Wine settings out of the probe.
wine_env=(env -i
    PATH="${PATH:-/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin}"
    HOME="$HOME"
    TMPDIR="$TMPDIR"
    WINEPREFIX="$WINEPREFIX"
    WINEARCH="$WINEARCH"
    WINEDEBUG="$WINEDEBUG"
    LD_LIBRARY_PATH="$ld_path"
    WINEDLLPATH="$dll_path"
    GST_PLUGIN_SYSTEM_PATH="$gst_plugin_path"
    GST_PLUGIN_SYSTEM_PATH_1_0="$gst_plugin_path"
    WINE_GST_REGISTRY_DIR="$WINE_GST_REGISTRY_DIR"
    GST_REGISTRY="$GST_REGISTRY"
    GST_REGISTRY_1_0="$GST_REGISTRY_1_0"
    XDG_CACHE_HOME="$XDG_CACHE_HOME"
    XDG_CONFIG_HOME="$XDG_CONFIG_HOME"
    CCACHE_DISABLE=1
)
stop_wineserver() {
    "${wine_env[@]}" timeout -k 2s 15s "$runner/files/bin/wineserver" -k \
        >/dev/null 2>&1 || true
}
trap stop_wineserver EXIT

"${wine_env[@]}" timeout -k 5s 180 "$runner/files/bin/wine" wineboot.exe -u
stop_wineserver
"${wine_env[@]}" timeout -k 5s 120 "$runner/files/bin/wine" \
    "$work/mf-cutscene.exe" 'Z:\fixture\scene.mp4'
EOF
rc=$?

if [ "$rc" -ne 0 ]; then
    printf 'cutscene: command failed (exit %s)\n' "$rc" >&2
    cat "$log" >&2 || true
    exit "$rc"
fi

# A zero exit without the fixture's final success line is not a pass.
last_line=$(tail -n 1 "$log" 2>/dev/null)
case "$last_line" in
    PASS\ *) ;;
    *)
        printf 'cutscene: missing final PASS line\n' >&2
        cat "$log" >&2 || true
        exit 1
        ;;
esac

if [ "$keep" = "1" ]; then
    printf 'cutscene: work dir kept: %s\n' "$work" >&2
fi
if ! cat "$log"; then
    printf 'cutscene: cannot read captured log\n' >&2
    exit 1
fi
exit 0
