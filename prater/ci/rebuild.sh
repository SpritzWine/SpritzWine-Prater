#!/usr/bin/env bash
#
# Re-stamp, rebuild and verify the Prater build image -- in the one order that works.
#
# The stamp (prater/ci/build-env.sha256, hashing the Dockerfile AND the vendored
# linux-ntsync.h) is baked INTO the image as its last layer, so it has to be regenerated
# BEFORE the build or the image carries a stamp describing the previous inputs and every
# CI job fails its image assert.
#
# Run it on the runner host after pulling, and on a dev box after editing either input:
#     ./prater/ci/rebuild.sh
set -euo pipefail
cd "$(dirname "$0")/../.."

TAG=spritzwine-prater-build:steamrt4
STAMP=prater/ci/build-env.sha256

old=$(cat "$STAMP" 2>/dev/null || echo "(none)")
./prater/ci/stamp.sh > "$STAMP"
new=$(cat "$STAMP")
if [ "$old" != "$new" ]; then
    echo "stamp: $old -> $new"
    echo "NOTE: the image inputs changed relative to the recorded stamp. Commit $STAMP"
    echo "      TOGETHER with the Dockerfile/header change, or lint.yml goes red on the mismatch."
else
    echo "stamp unchanged: $new"
fi

docker build -t "$TAG" -f prater/build-env.Dockerfile prater/

# Trust nothing: read the stamp back out of the image we just built.
baked=$(docker run --rm "$TAG" cat /etc/spritzwine/build-env.sha256)
if [ "$baked" != "$new" ]; then
    echo "BUG: the image carries stamp $baked but the repo says $new -- the bake is broken." >&2
    exit 1
fi
echo "ok: $TAG carries stamp $baked"

# Each rebuild orphans the previous image's unique layers as dangling <none> images; on a
# 7+ GB image a few rebuilds quietly eat the host's disk. Prune ONLY dangling images --
# tagged ones (this tag, the SpritzWine image, unrelated tags) are never touched.
docker image prune -f >/dev/null
echo "pruned dangling layers."
