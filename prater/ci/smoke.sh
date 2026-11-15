#!/usr/bin/env bash
#
# Smoke gate for a built SpritzWine-Prater tree.
#
# Why this exists: every regression this fork has shipped compiled fine. The lsteamclient
# dist-root hack (which broke SteamAPI_Init for *every* Steam title) and the AFOP writecopy
# crash were both green `make redist` builds. A build that links proves almost nothing, so
# CI gates on behaviour.
#
# The sync lanes (4) earn their keep from the other direction: we once spent days convinced
# ntsync deadlocked 32-bit CEF launchers, shipped a per-game opt-out, and were wrong -- the
# threads we found parked in /dev/ntsync ioctls were a *healthy* process (under ntsync every
# wait is an ioctl). Running the same fixtures with ntsync on and off answers that question
# in minutes instead of days, in whichever direction the truth lies:
#
#   1. shape   -- the dist tree looks like a new-WoW64 Proton (no 32-bit unix .so, no
#                 dist-root steamclient64.dll, both PE arches present).  [the "shape" bugs]
#   2. gst     -- the dist's GStreamer has every element winegstreamer can request
#                 (prater/ci/gst-elements.txt). A trimmed-out plugin builds and boots; it
#                 only shows as a broken video in-game.            [the capssetter bug]
#   3. boot    -- `wineboot -u` in a *fresh* prefix, under a timeout.    [prefix-setup bugs]
#   4. sync    -- the two PE sync fixtures (prater/ci/synctest*.c), each bitness, run with
#                 ntsync ON (PROTON_NO_NTSYNC unset) and OFF (=1), under a timeout.
#                 synctest.c  = app-signaled primitives (events, WFMO any/all, alertable+APC,
#                               message pump, mutex/sem, cross-bitness named events)
#                 synctest2.c = server-signaled ones (overlapped pipes, waitable timer,
#                               process handle, IOCP) -- the lost-wakeup candidates.
#                 Any HANG/FAIL line, any non-zero exit, any timeout => the gate fails.
#
# The ntsync lane needs /dev/ntsync (kernel >= 6.14, and the device passed INTO this
# container -- see prater/ci/README.md). If it is absent we SKIP that lane loudly rather
# than fail: a runner without the device cannot answer the question either way.
#
# Usage:
#   prater/ci/smoke.sh [--redist DIR] [--keep]
#
# Env:
#   REDIST=DIR         tree to test (default: build/redist, else build/dist)
#   SMOKE_LANES=...    "auto" (default: both if /dev/ntsync, else server only),
#                      "ntsync", "server", or "ntsync server"
#   SMOKE_TIMEOUT=300  per-run wall clock, seconds
#   KEEP=1             keep the work dir (prefix + logs) on exit
set -uo pipefail

ROOT="$(cd "$(dirname "$(readlink -f "$0")")/../.." && pwd)"
CI_DIR="$ROOT/prater/ci"
KEEP="${KEEP:-0}"
SMOKE_TIMEOUT="${SMOKE_TIMEOUT:-300}"
BOOT_TIMEOUT="${BOOT_TIMEOUT:-180}"

while [ $# -gt 0 ]; do
  case "$1" in
    --redist) REDIST="$2"; shift 2 ;;
    --redist=*) REDIST="${1#*=}"; shift ;;
    --keep) KEEP=1; shift ;;
    -h|--help) sed -n '2,33p' "$0"; exit 0 ;;
    *) echo "smoke: unknown argument: $1" >&2; exit 2 ;;
  esac
done

REDIST="${REDIST:-}"
if [ -z "$REDIST" ]; then
  for d in "$ROOT/build/redist" "$ROOT/build/dist"; do
    [ -d "$d/files" ] && { REDIST="$d"; break; }
  done
fi
if [ -z "$REDIST" ] || [ ! -d "$REDIST/files" ]; then
  echo "smoke: no built tree found (looked for build/redist, build/dist; pass --redist DIR)" >&2
  exit 2
fi
REDIST="$(cd "$REDIST" && pwd)"

fails=0
skips=0
say()  { printf '%s\n' "$*"; }
ok()   { printf '  \033[32mok\033[0m    %s\n' "$*"; }
bad()  { printf '  \033[31mFAIL\033[0m  %s\n' "$*"; fails=$((fails + 1)); }
skip() { printf '  \033[33mSKIP\033[0m  %s\n' "$*"; skips=$((skips + 1)); }

say "== smoke: $REDIST"

##
## 1. Shape of the dist tree
##
say
say "-- [1/4] dist shape"

check_file() { if [ -e "$REDIST/$1" ]; then ok "$1"; else bad "missing: $1"; fi; }
check_file files/bin/wine
check_file files/bin/wineserver
check_file files/lib/wine/x86_64-unix/ntdll.so
check_file files/lib/wine/x86_64-windows/ntdll.dll
check_file files/lib/wine/i386-windows/ntdll.dll
check_file proton
check_file toolmanifest.vdf
check_file version

# new-WoW64: there is NO 32-bit unix side. A .so under i386-unix means someone
# re-enabled the i386 unix build and the two sync backends now disagree about which
# process signals what -- exactly the class of breakage the sync lanes below hunt.
if compgen -G "$REDIST/files/lib/wine/i386-unix/*.so" >/dev/null; then
  bad "files/lib/wine/i386-unix contains unix .so libraries (expected new-WoW64: none)"
else
  ok "no 32-bit unix libraries (new-WoW64 layout)"
fi

# The lsteamclient regression: a steamclient64.dll dropped at the dist root shadowed the
# Steam runtime's own and made SteamAPI_Init assert in EVERY Steam title.
stray=$(find "$REDIST" -maxdepth 2 -iname 'steamclient*.dll' -printf '%P\n' 2>/dev/null)
if [ -n "$stray" ]; then
  bad "steamclient dll(s) at the dist root: $(echo "$stray" | tr '\n' ' ')"
else
  ok "no steamclient*.dll at the dist root"
fi

# lsteamclient itself must still be where wine loads it from.
check_file files/lib/wine/x86_64-windows/lsteamclient.dll
check_file files/lib/wine/i386-windows/lsteamclient.dll

say "   version: $(cat "$REDIST/version" 2>/dev/null)"

WINE="$REDIST/files/bin/wine"
[ -x "$WINE" ] || { say; say "smoke: $WINE is not executable -- cannot run the behavioural lanes"; exit 1; }

WORK="$(mktemp -d "${TMPDIR:-/tmp}/prater-smoke.XXXXXX")"
# shellcheck disable=SC2317  # invoked by the EXIT trap
cleanup() { if [ "$KEEP" = "1" ]; then say "smoke: work dir kept: $WORK"; else rm -rf "$WORK"; fi; }
trap cleanup EXIT

##
## 2. GStreamer elements winegstreamer asks for
##
say
say "-- [2/4] GStreamer elements (prater/ci/gst-elements.txt)"

# env -i and a plugin path of the dist alone: a plugin installed on the runner must not
# stand in for one the dist lacks. No scanner helper is shipped, hence REGISTRY_FORK=no.
GST_LIB="$REDIST/files/lib/x86_64-linux-gnu"
if ! command -v python3 >/dev/null 2>&1; then
  bad "python3 not found -- run this inside the build image (see prater/ci/README.md)"
elif env -i PATH="$PATH" HOME="$WORK" LD_LIBRARY_PATH="$GST_LIB" \
      GST_PLUGIN_SYSTEM_PATH_1_0="$GST_LIB/gstreamer-1.0" GST_REGISTRY_1_0="$WORK/gst-registry.bin" \
      GST_REGISTRY_FORK=no \
      python3 "$CI_DIR/gstcheck.py" "$GST_LIB" >"$WORK/gstcheck.log" 2>&1; then
  ok "$(tail -n 1 "$WORK/gstcheck.log")"
else
  grep -v '^ok ' "$WORK/gstcheck.log" | sed 's/^/        | /'
  bad "GStreamer elements missing from the dist"
fi

##
## 3. Fixtures: build the two PE sync tests, both bitnesses.
##
say
say "-- [3/4] building the sync fixtures (mingw)"

BIN="$WORK/bin"
mkdir -p "$BIN"

CC32="${CC32:-i686-w64-mingw32-gcc}"
CC64="${CC64:-x86_64-w64-mingw32-gcc}"
for cc in "$CC32" "$CC64"; do
  if ! command -v "$cc" >/dev/null 2>&1; then
    bad "$cc not found -- run this inside the build image (see prater/ci/README.md)"
    exit 1
  fi
done

# ANSI main(), so no -municode. -O1 keeps the fixtures honest without a slow build.
CFLAGS=(-O1 -Wall)
for src in synctest synctest2; do
  for bits in 32 64; do
    cc=$CC32; [ "$bits" = 64 ] && cc=$CC64
    if "$cc" "${CFLAGS[@]}" "$CI_DIR/$src.c" -o "$BIN/$src-$bits.exe" -luser32 -lkernel32; then
      ok "$src-$bits.exe"
    else
      bad "compile $src-$bits.exe"
      exit 1
    fi
  done
done

##
## 4. Behavioural lanes
##
say
say "-- [4/4] wineboot + sync fixtures"

have_ntsync=0
[ -c /dev/ntsync ] && have_ntsync=1

LANES="${SMOKE_LANES:-auto}"
if [ "$LANES" = "auto" ]; then
  if [ "$have_ntsync" = "1" ]; then LANES="ntsync server"; else LANES="server"; fi
fi
if [ "$have_ntsync" != "1" ] && [ "${LANES#*ntsync}" != "$LANES" ]; then
  # Not a failure: no device, no verdict. Loud, because a runner silently losing
  # /dev/ntsync would turn the gate that matters into a no-op.
  skip "ntsync lane: /dev/ntsync absent (kernel < 6.14, or the device is not passed into this container)"
  LANES="${LANES//ntsync/}"
fi

# A windows-path form of the peer .exe, for synctest's cross-bitness named-event test.
peer_win() { printf 'Z:%s' "${1//\//\\}"; }

# Run a wine command, capture its output to $1, return its exit code.
#
# Two wine-isms make this fiddlier than a plain redirect:
#   * with std handles on a REGULAR FILE this wine drops the PE process's stdout and
#     stderr entirely (verified with a hello-world: nothing in the file, everything
#     through a pipe; the exit code survives either way) -- so we must capture through
#     a pipe, or the gate goes blind and can never see a HANG/FAIL line;
#   * a plain `... | tee log` would then hang forever exactly when we care most: after
#     `timeout` kills a deadlocked test, its surviving children (the cross-bitness peer,
#     cmd.exe, wineserver) still hold the write end, so tee never sees EOF.
# Hence a FIFO whose reader has its own, longer timeout: the reader always gives up, so
# the gate is bounded even when the thing under test is wedged.
run_wine_capture() {
  local log="$1"; shift
  local fifo="$WORK/capture.fifo" rc reader
  rm -f "$fifo"; mkfifo "$fifo"
  ( timeout $((SMOKE_TIMEOUT + 30)) cat "$fifo" >"$log" ) &
  reader=$!
  "$@" >"$fifo" 2>&1
  rc=$?
  wait "$reader" 2>/dev/null
  rm -f "$fifo"
  return $rc
}

run_lane() {
  local lane="$1"
  local pfx="$WORK/pfx-$lane"
  local log rc
  local -a env_extra=()
  case "$lane" in
    ntsync) env_extra=() ;;                        # default: ntsync ON
    server) env_extra=(PROTON_NO_NTSYNC=1) ;;      # wineserver-backed sync
    *) bad "unknown lane: $lane"; return ;;
  esac

  say
  say "   lane '$lane' (${env_extra[*]:-PROTON_NO_NTSYNC unset})"
  mkdir -p "$pfx"

  # Fresh prefix. WINEDEBUG=-all keeps the log readable; HOME must be writable.
  log="$WORK/$lane-wineboot.log"
  run_wine_capture "$log" \
    env -i PATH="$PATH" HOME="$WORK" WINEPREFIX="$pfx" WINEDEBUG=-all \
        "${env_extra[@]}" \
        timeout "$BOOT_TIMEOUT" "$WINE" wineboot.exe -u
  rc=$?
  if [ $rc -ne 0 ]; then
    bad "wineboot ($lane) exit=$rc$([ $rc -eq 124 ] && echo ' TIMEOUT')"
    sed -n '1,40p' "$log" | sed 's/^/        | /'
    return
  fi
  if [ -d "$pfx/drive_c/windows" ]; then ok "wineboot ($lane)"; else bad "wineboot ($lane): no drive_c/windows"; fi

  local exe
  local -a args
  for exe in synctest-64 synctest-32 synctest2-64 synctest2-32; do
    args=()
    # synctest takes an optional peer of the OTHER bitness for its named-event test
    # (argv[1] is any non-"child" word, argv[2] the peer .exe).
    case "$exe" in
      synctest-64) args=(run "$(peer_win "$BIN/synctest-32.exe")") ;;
      synctest-32) args=(run "$(peer_win "$BIN/synctest-64.exe")") ;;
    esac
    log="$WORK/$lane-$exe.log"
    run_wine_capture "$log" \
      env -i PATH="$PATH" HOME="$WORK" WINEPREFIX="$pfx" WINEDEBUG=-all \
          "${env_extra[@]}" \
          timeout "$SMOKE_TIMEOUT" "$WINE" "$BIN/$exe.exe" "${args[@]}"
    rc=$?
    sed 's/^/        | /' "$log"
    if [ $rc -eq 124 ]; then
      bad "$exe ($lane): TIMEOUT after ${SMOKE_TIMEOUT}s -- deadlock"
    elif [ $rc -ne 0 ] || grep -q 'HANG/FAIL' "$log"; then
      bad "$exe ($lane): exit=$rc"
    else
      ok "$exe ($lane)"
    fi
    # Never leave a wineserver holding the prefix for the next run.
    env WINEPREFIX="$pfx" "$REDIST/files/bin/wineserver" -k >/dev/null 2>&1
  done
}

for lane in $LANES; do run_lane "$lane"; done

say
if [ "$fails" -gt 0 ]; then
  say "== smoke FAILED: $fails failure(s), $skips skipped"
  exit 1
fi
say "== smoke OK ($skips skipped)"
exit 0
