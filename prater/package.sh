#!/usr/bin/env bash
#
# Package an already-built SpritzWine-Prater tree into a Steam compatibility tool
# tarball. PRATER_PROFILE=public (the release build) is only packaged after
# prater/ci/codec-guard.py passes on the staged tree; anything else is private.
#
#     dist/SpritzWine-Prater-<version>/           <- extract into ~/.steam/root/compatibilitytools.d/
#     dist/SpritzWine-Prater-<version>.tar.xz
#     dist/SHA256SUMS
#
# Prerequisite: a built tree (prater/build-prater.sh, i.e. `make redist`). This script
# does not build anything -- it stages, stamps and tars, so a local package and a CI
# package are the same artifact produced the same way. (Before this existed the dist/
# tarballs were rolled by hand, which is exactly the kind of step that drifts.)
#
# The build-manifest.txt it drops into the tarball root records what went in: the Prater
# commit, the *spritzwine pin* (the thing our bump commits move) and the wine commit under
# it. A tarball that misbehaves can then be traced back to a wine revision without guessing.
#
# Env: VERSION=... (default: git describe) DIST=... REDIST=... BUILD_NAME=...
#      PRATER_PROFILE=private|public (default private; must match the build)
set -euo pipefail

ROOT="$(cd "$(dirname "$(readlink -f "$0")")/.." && pwd)"
cd "$ROOT"

BUILD_NAME="${BUILD_NAME:-SpritzWine-Prater}"
VERSION="${VERSION:-$(git describe --tags --always 2>/dev/null || echo 0.0.0)}"
DIST="${DIST:-$ROOT/dist}"
PRATER_PROFILE="${PRATER_PROFILE:-private}"
case "$PRATER_PROFILE" in
  public)  CLASSIFICATION=PUBLIC;  REDISTRIBUTION=CODEC-GUARDED ;;
  private) CLASSIFICATION=PRIVATE; REDISTRIBUTION=UNAPPROVED ;;
  *) echo "error: PRATER_PROFILE must be public or private" >&2; exit 1 ;;
esac

# `make redist` (build/redist) is the local packaging tree; build/dist is the same
# content pre-rsync, so accept it as a fallback.
if [ -z "${REDIST:-}" ]; then
  for d in "$ROOT/build/redist" "$ROOT/build/dist"; do
    [ -d "$d/files" ] && { REDIST="$d"; break; }
  done
fi
if [ -z "${REDIST:-}" ] || [ ! -d "$REDIST/files" ]; then
  echo "error: no built tree (build/redist). Run prater/build-prater.sh first." >&2
  exit 1
fi

NAME="$BUILD_NAME-$VERSION"
TREE="$DIST/$NAME"

echo "==> [1/3] staging $REDIST -> $TREE"
rm -rf "$TREE"
mkdir -p "$TREE"
# -H --exclude __pycache__: the protonfixes tree picks up .pyc dirs from local runs; they
# are per-interpreter junk and must not ship.
rsync -a --exclude '__pycache__' --exclude '*.pyc' "$REDIST/" "$TREE/"

echo "==> [2/3] stamping build-manifest.txt (prater + spritzwine pin + wine)"
# NB every one of these must be pinned to a specific repo. A bare `git -C spritzwine ...` on a
# tree whose submodule is not checked out walks UP to the parent repo and cheerfully describes
# Prater as if it were SpritzWine -- a manifest that lies is worse than one that says "unknown".
sw_sha="$(git -C "$ROOT" rev-parse -q --verify HEAD:spritzwine 2>/dev/null || echo unknown)"
sw_desc=unknown
wine_sha=unknown
if [ -e "$ROOT/spritzwine/.git" ]; then
  sw_desc="$(git -C "$ROOT/spritzwine" describe --tags --always 2>/dev/null || echo unknown)"
  wine_sha="$(git -C "$ROOT/spritzwine" rev-parse -q --verify HEAD:wine 2>/dev/null || echo unknown)"
fi
{
  echo "name:                $NAME"
  echo "version:             $VERSION"
  echo "profile:             $PRATER_PROFILE"
  echo "classification:      $CLASSIFICATION"
  echo "redistribution:      $REDISTRIBUTION"
  echo "built:               $(date -u +%Y-%m-%dT%H:%M:%SZ)"
  echo "prater:              $(git -C "$ROOT" rev-parse -q --verify HEAD 2>/dev/null || echo unknown)"
  echo "prater-describe:     $(git -C "$ROOT" describe --tags --always --dirty 2>/dev/null || echo unknown)"
  echo "spritzwine-pin:      $sw_sha"
  echo "spritzwine-describe: $sw_desc"
  echo "wine:                $wine_sha"
  echo "proton-version:      $(cat "$REDIST/version" 2>/dev/null || echo unknown)"
} | tee "$TREE/build-manifest.txt"

if [ "$PRATER_PROFILE" = public ]; then
  echo "==> codec guard (public profile)"
  python3 "$ROOT/prater/ci/codec-guard.py" "$TREE" \
    || { echo "error: the tree ships uncleared codecs; it is not a public package" >&2; rm -rf "$TREE"; exit 1; }
fi

echo "==> [3/3] tarball"
mkdir -p "$DIST"
TARBALL="$DIST/$NAME.tar.xz"
rm -f "$TARBALL"
# Reproducible-ish: sorted entries, no owner/atime noise. XZ_OPT threads: this tree is ~1.5 GB.
XZ_OPT="${XZ_OPT:--T0 -6}" tar -C "$DIST" --owner=0 --group=0 --sort=name -caf "$TARBALL" "$NAME"
( cd "$DIST" && sha256sum "$(basename "$TARBALL")" > SHA256SUMS )

if [ "$PRATER_PROFILE" = public ]; then
  banner="PUBLIC PACKAGE - codec guard passed"
else
  banner="PRIVATE LOCAL PACKAGE - NOT APPROVED FOR REDISTRIBUTION"
fi
cat <<EOF

$banner
Packaged: $TARBALL  ($(du -sh "$TARBALL" | cut -f1))
Local install: tar -C ~/.steam/root/compatibilitytools.d -xf "$TARBALL"   # then restart Steam
EOF
