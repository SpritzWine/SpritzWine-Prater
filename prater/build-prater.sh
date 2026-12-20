#!/usr/bin/env bash
#
# Build SpritzWine-Prater: Valve Proton 11 + SpritzWine's wine (the nested `spritzwine` submodule).
#
# Pipeline:  submodules -> Rust crates -> configure.sh -> make redist
# Resumable: re-running skips finished steps (cargo and `make` are both incremental).
# Needs:     docker + the build image (prater/build-env.Dockerfile -> spritzwine-prater-build:steamrt4).
#
# Two worlds, one script:
#
#   host  (default)  we are outside the image: the Rust step runs via `docker run`, and
#                    `make` re-enters the image itself (Makefile.in's non-CONTAINER branch).
#   NATIVE=1         we are ALREADY inside the image -- this is how CI runs, with the job
#                    container being the build image itself (no docker-in-docker, no socket).
#                    Then cargo/make run directly, and the build tree is configured with
#                    --container-engine=none, which turns on the container-side make rules.
#
# NATIVE is auto-detected (the image's rustup lives in /opt/cargo, and there is no docker
# in it), so a CI job needs no flag; NATIVE=0/1 forces it either way.
set -euo pipefail
ROOT="$(cd "$(dirname "$(readlink -f "$0")")/.." && pwd)"
cd "$ROOT"

IMAGE="${IMAGE:-spritzwine-prater-build:steamrt4}"
RUST_DIR="$ROOT/spritzwine/rust"                 # under SRCDIR, so mounted at the same path in-container
JOBS="${JOBS:-$(nproc)}"
DOCKER_OPTS="--security-opt label=disable -e SPRITZWINE_RUST_DIR=$RUST_DIR"

if [ -z "${NATIVE:-}" ]; then
  if [ -d /opt/cargo ] && ! command -v docker >/dev/null 2>&1; then NATIVE=1; else NATIVE=0; fi
fi
if [ "$NATIVE" = "1" ]; then
  echo "==> NATIVE build (already inside $IMAGE; no container re-entry)"
  command -v cargo >/dev/null || { echo "error: NATIVE=1 but no cargo on PATH -- this is not the build image." >&2; exit 1; }
  # Mirrors what the docker path passes with -e (the Makefile itself derives the Rust tree
  # from SRCDIR, so this is informational parity, not a requirement).
  export SPRITZWINE_RUST_DIR="$RUST_DIR"
fi

echo "==> [1/4] submodules (spritzwine local-override + the lean component set)"
# clean any half-registered FEX (arm-only; never built for x86_64) so git submodule ops don't choke
git config --remove-section submodule.FEX 2>/dev/null || true
rm -rf FEX .git/modules/FEX 2>/dev/null || true
# An empty dir is how git expects an uninitialised gitlink; without it the tree reads
# as a deleted FEX and every release stamp says -dirty.
mkdir -p FEX
git -c protocol.file.allow=always submodule update --init --force spritzwine
git -C spritzwine -c protocol.file.allow=always submodule update --init --force wine
# Init every real submodule gitlink EXCEPT the heavy media/speech/arm stack our wine doesn't use.
# (Dynamic, so we track Valve's actual paths instead of a brittle hand-list.)
# ffmpeg, gstreamer and gst-orc are IN (winegstreamer supplies the MF decoders); AV1/speech stay out.
SW_SKIP='FEX|gst-plugins-rs|dav1d|openfst|kaldi|vosk-api|piper|graphene|libsoup|spritzwine'
SW_SUBS=$(git config -f .gitmodules --get-regexp '\.path$' | awk '{print $2}' \
          | grep -vE "^($SW_SKIP)$" \
          | while read -r p; do git ls-files --stage -- "$p" 2>/dev/null | grep -q '^160000' && echo "$p"; done)
# shellcheck disable=SC2086  # word splitting is the point: SW_SUBS is a list of paths
echo "    components:" $SW_SUBS
# --force repairs broken-but-"correct"-gitlink checkouts (e.g. a nested subproject dir left empty by
# an interrupted earlier init), which a plain update silently skips.
# GStreamer's only nested submodule is an LFS-backed test asset, not a decoder
# dependency; the RC1 SDK has no git-lfs. Skip it during recursive initialization.
# shellcheck disable=SC2086  # ditto: pass each component as its own argument
git -c protocol.file.allow=always \
  -c submodule.subprojects/gst-integration-testsuites/medias.update=none \
  submodule update --init --force --recursive $SW_SUBS

echo "==> [2/4] Rust crates -> spritzwine/rust/target  (Unix .so + i686/x86_64 gnullvm PE .a)"
# PE staticlibs are auto-discovered from both trees: src_dll/*_pe (user DLLs) and
# src_sys/*_pe (kernel drivers). Pre-build them here so every one exists before
# `make redist` links the wine dlls -- otherwise a NEW crate's .a (not yet on
# disk from a prior build) races the -j dll link that references it, and the dll
# fails with "undefined symbol: rs_*".
#
# ALWAYS run cargo; never gate on the .a files existing. An earlier version skipped this
# step whenever every .a was already on disk -- which meant a bumped spritzwine pin, with
# all .a files present from the OLD sources, silently linked stale Rust into the new wine.
# That is the exact blind spot the integrate lane exists to catch. Existence is not
# freshness; cargo is its own incremental system and a no-change run costs seconds.
# The crate builds themselves are identical in both worlds -- only who runs them differs.
# shellcheck disable=SC2016  # $t/$m must expand in the inner shell, not here
RUST_STEP='
    set -e
    cargo build --release -p wine_ntdll
    cargo build --release -p wine_comdlg32
    cargo build --release -p wine_bluetooth
    cargo build --release -p wine_winebus
    # Cargo 1.100 leaves final cdylibs in release/, but the generated Wine link
    # flags search release/deps/. Stable relative links support both layouts.
    mkdir -p target/x86_64-unknown-linux-gnu/release/deps
    for so in libwine_ntdll.so libwine_comdlg32.so libwine_bluetooth.so libwine_winebus.so; do
      ln -sf "../$so" "target/x86_64-unknown-linux-gnu/release/deps/$so"
    done
    for t in i686-pc-windows-gnullvm x86_64-pc-windows-gnullvm; do
      for m in src_dll/*_pe/Cargo.toml src_sys/*_pe/Cargo.toml; do
        cargo build --release --manifest-path "$m" --target-dir target --target "$t"
      done
    done'
if [ "$NATIVE" = "1" ]; then
  ( cd "$RUST_DIR" && bash -c "$RUST_STEP" )
else
  # shellcheck disable=SC2086  # DOCKER_OPTS is a flag list
  docker run --rm $DOCKER_OPTS -v "$ROOT":"$ROOT" -w "$RUST_DIR" "$IMAGE" bash -c "$RUST_STEP"
fi

echo "==> [3/4] configure (out-of-tree build/, Proton SDK = our rust image, clang PE)"
# The build/Makefile gate below catches a missing TREE, not a changed ENVIRONMENT. When the
# build image changes (a package added, the vendored ntsync header bumped), every configure
# cache under build/ -- Proton's own and wine's config.h inside it -- silently keeps
# describing the OLD image, and the build breaks in ways that survive any number of image
# rebuilds. (SpritzWine's winebus/SDL2 link error was exactly this class.) So the
# environment is fingerprinted: the image bakes its stamp at /etc/spritzwine (see
# prater/build-env.Dockerfile), the repo copy is the fallback outside a container.
#
# On mismatch, CI throws build/ away -- its tree is disposable and ccache blunts the cost.
# On a dev box this only WARNS: build/redist is the live compat tool Steam launches from
# (the compatibilitytools.d entry is a symlink into it), and deleting that out from under a
# running Steam because a git pull changed a Dockerfile is not this script's call to make.
ENV_STAMP=""
for f in /etc/spritzwine/build-env.sha256 "$ROOT/prater/ci/build-env.sha256"; do
  if [ -f "$f" ]; then ENV_STAMP=$(cat "$f"); break; fi
done
if [ -n "$ENV_STAMP" ] && [ -d build ] \
   && [ "$(cat build/.build-env-stamp 2>/dev/null || true)" != "$ENV_STAMP" ]; then
  if [ "$NATIVE" = "1" ]; then
    echo "    build environment changed (or build/ is unstamped) -> discarding build/ for a clean configure"
    rm -rf build
  else
    echo "    WARNING: the build environment stamp changed but build/ was configured under the old one."
    echo "             Configure caches (incl. wine's config.h) may be stale. Not deleting build/ on a"
    echo "             dev box -- build/redist is the live compat tool. Force it yourself: rm -rf build"
  fi
fi
mkdir -p build
RAN_CONFIGURE=0
if [ ! -f build/Makefile ]; then
  if [ "$NATIVE" = "1" ]; then
    # --container-engine=none: we ARE the container. configure.sh then skips its
    # `docker run` probe (which cannot work in here) and the generated Makefile turns the
    # container-side rules on by default -- see Makefile.in.
    ( cd build && ../configure.sh \
        --container-engine=none \
        --proton-sdk-image="$IMAGE" \
        --build-name=SpritzWine-Prater )
  else
    ( cd build && ../configure.sh \
        --container-engine=docker \
        --proton-sdk-image="$IMAGE" \
        --build-name=SpritzWine-Prater \
        --docker-opts="$DOCKER_OPTS" )
  fi
  RAN_CONFIGURE=1
else
  echo "    (build/Makefile exists; skipping configure)"
fi
# Record the stamp ONLY when configure actually ran under this environment (set -e: we only
# get here on success). Never on the dev-box warn path -- recording there would mark a
# knowingly-stale build/ as current and silence the warning after one run, which is exactly
# the silent-staleness failure mode this mechanism exists to kill. The warning repeats on
# every run until the developer reconfigures.
if [ -n "$ENV_STAMP" ] && [ "$RAN_CONFIGURE" = "1" ]; then
  printf '%s\n' "$ENV_STAMP" > build/.build-env-stamp
fi

echo "==> [4/4] make redist  (MINGW_TYPE=clang so Wine's PE + our gnullvm staticlib both use lld)"
make -C build -j"$JOBS" MINGW_TYPE=clang redist

echo
echo "BUILD_OK -> $(find "$ROOT/build" -maxdepth 1 -name 'SpritzWine-Prater*' 2>/dev/null | head -1)"
