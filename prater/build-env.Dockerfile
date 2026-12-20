# SpritzWine-Prater build environment.
#
# Base = Valve Proton's steamrt4 SDK (the container Proton's own build runs in). It already ships
# clang, x86_64-w64-mingw32-gcc, llvm-dlltool and a system Rust -- but that Rust is 1.68 (2023) with
# no cross targets, and ld.lld isn't on PATH. SpritzWine's wine links Rust crates: the Unix-side
# cdylibs (wine_ntdll / wine_comdlg32 -> .so, host x86_64) and a real-PE staticlib
# (wine_ntdll_pe -> i686/x86_64-pc-windows-gnullvm, linked with lld-link). So we overlay a modern
# rustup toolchain with those two PE targets, plus lld.
#
# (We do NOT change the default `cc`; Proton derives MINGW_TYPE from it. We force the clang/lld PE
# toolchain at build time with `make MINGW_TYPE=clang`, which is what our PE-side Rust flags expect.)
FROM registry.gitlab.steamos.cloud/proton/steamrt4/sdk/x86_64:4.0.20260331.220802-0

ENV DEBIAN_FRONTEND=noninteractive

# lld for the PE-side link (clang -fuse-ld=lld / lld-link). The SDK has clang + llvm-dlltool already.
RUN apt-get update \
 && apt-get install -y --no-install-recommends lld libbluetooth-dev patchelf \
 && rm -rf /var/lib/apt/lists/*

# Modern Rust (overrides the SDK's system 1.68) + the gnullvm PE targets the real-PE staticlib needs.
# The Unix cdylibs use the host x86_64-unknown-linux-gnu default that rustup installs.
# 1.99.1 matches spritzwine/rust/rust-toolchain.toml: cargo 1.100 stopped writing
# cdylibs to release/deps, where wine links them from.
ENV RUSTUP_HOME=/opt/rustup CARGO_HOME=/opt/cargo PATH=/opt/cargo/bin:$PATH
RUN curl --proto '=https' --tlsv1.2 -sSf https://sh.rustup.rs \
      | sh -s -- -y --default-toolchain 1.99.1 --profile minimal \
 && rustup target add i686-pc-windows-gnullvm x86_64-pc-windows-gnullvm \
 && rustc --version && rustup target list --installed

# Full ntsync UAPI header (vendored from kernel >= 6.14). The SDK ships a 6.10-era STUB
# (only NTSYNC_IOC_CREATE_SEM/SEM_POST), so wine's configure sets HAVE_LINUX_NTSYNC_H=1
# but sync.c / server/inproc_sync.c compile-gate on NTSYNC_IOC_EVENT_READ and silently
# drop the whole ntsync fast path. Overwriting the stub compiles ntsync IN; at runtime
# wine still falls back to server sync when /dev/ntsync is absent.
COPY linux-ntsync.h /usr/include/linux/ntsync.h

# The image's own fingerprint (prater/ci/stamp.sh: this Dockerfile with comments stripped,
# plus the vendored linux-ntsync.h hashed byte-for-byte since it is COPY'd in verbatim).
# Baking it in lets a CI job compare the image it is RUNNING IN
# against the commit it is building -- force_pull is off and the tag is local, so nothing
# else can tell a stale image from a fresh one. The workflows assert it, and
# build-prater.sh discards build/'s configure caches when it changes (CI only).
# Keep this the LAST layer (the stamp changes on every edit; everything above stays cached).
# ./prater/ci/rebuild.sh does the stamp+build+verify dance in the right order.
COPY ci/build-env.sha256 /etc/spritzwine/build-env.sha256
