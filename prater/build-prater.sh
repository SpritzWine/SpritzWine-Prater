#!/usr/bin/env bash
#
# Build SpritzWine-Prater: Valve Proton 11 + SpritzWine's wine (the nested `spritzwine` submodule).
#
# Pipeline:  submodules -> Rust crates -> configure.sh -> make redist
# Resumable: re-running skips finished steps (FRESH=1 forces the Rust rebuild; `make` is incremental).
# Needs:     docker + the build image (prater/build-env.Dockerfile -> spritzwine-prater-build:steamrt4).
#
set -euo pipefail
ROOT="$(cd "$(dirname "$(readlink -f "$0")")/.." && pwd)"
cd "$ROOT"

IMAGE="${IMAGE:-spritzwine-prater-build:steamrt4}"
RUST_DIR="$ROOT/spritzwine/rust"                 # under SRCDIR, so mounted at the same path in-container
JOBS="${JOBS:-$(nproc)}"
DOCKER_OPTS="--security-opt label=disable -e SPRITZWINE_RUST_DIR=$RUST_DIR"

echo "==> [1/4] submodules (spritzwine local-override + the lean component set)"
# clean any half-registered FEX (arm-only; never built for x86_64) so git submodule ops don't choke
git config --remove-section submodule.FEX 2>/dev/null || true
rm -rf FEX .git/modules/FEX 2>/dev/null || true
git -c protocol.file.allow=always submodule update --init spritzwine
git -C spritzwine -c protocol.file.allow=always submodule update --init wine
# Init every real submodule gitlink EXCEPT the heavy media/speech/arm stack our wine doesn't use.
# (Dynamic, so we track Valve's actual paths instead of a brittle hand-list.)
# ffmpeg is IN (winedmo links the vendored n4.3.3); gstreamer/speech stacks stay out.
SW_SKIP='FEX|gstreamer|gst-libav|gst-orc|gst-plugins-rs|dav1d|openfst|kaldi|vosk-api|piper|graphene|libsoup|spritzwine'
SW_SUBS=$(git config -f .gitmodules --get-regexp '\.path$' | awk '{print $2}' \
          | grep -vE "^($SW_SKIP)$" \
          | while read -r p; do git ls-files --stage -- "$p" 2>/dev/null | grep -q '^160000' && echo "$p"; done)
echo "    components:" $SW_SUBS
# --force repairs broken-but-"correct"-gitlink checkouts (e.g. a nested subproject dir left empty by
# an interrupted earlier init), which a plain update silently skips.
git -c protocol.file.allow=always submodule update --init --force --recursive $SW_SUBS

echo "==> [2/4] Rust crates -> spritzwine/rust/target  (Unix .so + i686/x86_64 gnullvm PE .a)"
# PE staticlibs are auto-discovered from both trees: src_dll/*_pe (user DLLs) and
# src_sys/*_pe (kernel drivers). Pre-build them here so every one exists before
# `make redist` links the wine dlls -- otherwise a NEW crate's .a (not yet on
# disk from a prior build) races the -j dll link that references it, and the dll
# fails with "undefined symbol: rs_*". So the gate must fire if ANY discovered
# crate's x86_64 .a is missing, not just a single hard-coded one.
PE_MISSING=0
for c in "$RUST_DIR"/src_dll/*_pe "$RUST_DIR"/src_sys/*_pe; do
  [ -d "$c" ] || continue
  a="$RUST_DIR/target/x86_64-pc-windows-gnullvm/release/libwine_$(basename "$c").a"
  [ -f "$a" ] || PE_MISSING=1
done
if [ "${FRESH:-0}" = "1" ] || [ "$PE_MISSING" = "1" ]; then
  docker run --rm $DOCKER_OPTS -v "$ROOT":"$ROOT" -w "$RUST_DIR" "$IMAGE" bash -c '
    set -e
    cargo build --release -p wine_ntdll
    cargo build --release -p wine_comdlg32
    cargo build --release -p wine_winebus
    for t in i686-pc-windows-gnullvm x86_64-pc-windows-gnullvm; do
      for m in src_dll/*_pe/Cargo.toml src_sys/*_pe/Cargo.toml; do
        cargo build --release --manifest-path "$m" --target-dir target --target "$t"
      done
    done'
else
  echo "    (crates present; FRESH=1 to rebuild)"
fi

echo "==> [3/4] configure (out-of-tree build/, Proton SDK = our rust image, clang PE)"
mkdir -p build
if [ ! -f build/Makefile ]; then
  ( cd build && ../configure.sh \
      --container-engine=docker \
      --proton-sdk-image="$IMAGE" \
      --build-name=SpritzWine-Prater \
      --docker-opts="$DOCKER_OPTS" )
else
  echo "    (build/Makefile exists; skipping configure)"
fi

echo "==> [4/4] make redist  (MINGW_TYPE=clang so Wine's PE + our gnullvm staticlib both use lld)"
make -C build -j"$JOBS" MINGW_TYPE=clang redist

echo
echo "BUILD_OK -> $(ls -d "$ROOT"/build/SpritzWine-Prater* 2>/dev/null | head -1)"
