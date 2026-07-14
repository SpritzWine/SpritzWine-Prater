#!/usr/bin/env bash
#
# The build-env stamp: functional Dockerfile content + the vendored ntsync header.
#
# The Dockerfile is hashed with comments and blank lines stripped, so documentation edits
# do not invalidate a 7.7 GB image on every host that carries it. linux-ntsync.h is hashed
# byte-for-byte: it is COPY'd into the image verbatim, so any change to it changes the
# image for real.
#
# This script is the ONLY definition of the stamp: rebuild.sh writes it, lint.yml checks
# it, the Dockerfile bakes its output. Change the rule here and nowhere else.
set -euo pipefail
cd "$(dirname "$0")/../.."
{
    grep -vE '^[[:space:]]*#|^[[:space:]]*$' prater/build-env.Dockerfile
    sha256sum prater/linux-ntsync.h
} | sha256sum | cut -d' ' -f1
