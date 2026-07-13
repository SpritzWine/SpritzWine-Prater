# SpritzWine-Prater — architecture

How the repos fit together, what the build actually does, and the traps that have
cost us time. Read this before changing anything structural.

## The four names

| Name | What it is | Where |
| :--- | :--- | :--- |
| **Proton** | Valve's Steam Play compatibility tool: Wine + `lsteamclient` + DXVK + vkd3d-proton + DXVK-NVAPI + the media stack + the steamrt container build. | [ValveSoftware/Proton][valve-proton], branch `proton_11.0` |
| **SpritzWine-Prater** | *This repo.* A fork of Proton whose Wine comes from SpritzWine instead of Valve's `wine` submodule. **This is the thing you install into Steam.** Everything else is upstream of it. | you are here |
| **SpritzWine** | The Wine-plus-Rust superproject: the `rust/` crate workspace, the build/packaging scripts, and its own `wine` submodule. Prater consumes it as a submodule. | [codeberg.org/SpritzWine][spritzwine], branch `rust` |
| **spritzvalve** | The *branch/tag family* in SpritzWine's `wine` repo: Valve's Proton Wine with our Rust tiers stitched on top. It is a Wine branch name, not a repo. | `wine` @ tag `spritzvalve-11.0-1` |
| **soda-\*** | The curated patch *tiers* the spritzvalve branch is stitched from (`soda-build`, `soda-core`, `soda-ntdll`, `soda-glorious`, `soda-branding`, `soda-demo`). Kept separate so they can be rebased onto a new Wine base one tier at a time. | branches in the `wine` repo |

## The pin chain

Prater does **not** use Proton's own top-level `wine` submodule — there isn't one. Wine
arrives one level down, through SpritzWine:

```
SpritzWine-Prater  @ prater-11.0-0.2.0
  └── submodule spritzwine/   -> SpritzWine, branch `rust`      @ 4b8424581
        └── submodule wine/   -> wine, tag `spritzvalve-11.0-1` @ 8c00a2018
```

Verify it yourself:

```bash
git ls-tree HEAD spritzwine                  # -> 4b8424581...
git -C spritzwine ls-tree HEAD wine          # -> 8c00a2018...
git -C spritzwine/wine describe --tags       # -> spritzvalve-11.0-1
```

The redirect is in `Makefile.in`, which points the `wine` build rules at the nested
checkout rather than a top-level `wine/`:

```make
$(eval $(call rules-source,wine,$(SRCDIR)/spritzwine/wine))
```

The Rust workspace lives alongside it at `spritzwine/rust/`, located at build time via
`SPRITZWINE_RUST_DIR` (exported by `prater/build-prater.sh`).

## What the Wine base actually is

`spritzvalve-11.0-1` is **Valve's Proton Wine** (the `proton_11.0` base — Wine 11.0 plus
~1200 Valve commits), not upstream WineHQ. That matters, because Valve-only patchsets are
present and load-bearing:

- the **steamclient jump thunks** in `dlls/ntdll/unix/loader.c`
  (`steamclient_handle_fault` / `steamclient_write_jump_x64`) — see below;
- **`WINE_SIMULATE_WRITECOPY`** (`dlls/ntdll/unix/loader.c`) — Windows write-copy semantics
  for image mappings, a per-game opt-in that anti-tamper (Denuvo/VMProtect) needs;
- FEX / WoW64 / ARM64EC plumbing, the Proton-specific winebus hacks, and so on.

An earlier iteration of this fork sat on *upstream* Wine 11.12 instead. That is no longer
true, and the difference is the reason several anti-tamper titles now work.

On top of the Valve base, the spritzvalve stitch currently carries three soda tiers:

| Tier | Content | In the pin? |
| :--- | :--- | :--- |
| `soda-build` | Rust PE-staticlib build integration (configure / makedep / winegcc) | yes |
| `soda-core` | HID + HidP + comdlg32 portal + avrt + win32u | yes |
| `soda-branding` | winecfg / icon | yes |
| `soda-ntdll` | ntdll Rust (thread pool, unwinder hardening, LZNT1, power thunk) | **not yet stitched** |
| `soda-glorious` | DualSense/controller Rust (winebus rumble, dinput, mmdevapi pairing) | **not yet stitched** |
| `soda-demo` | Rust ping + integration test + docs | **not yet stitched** |

So the Rust actually linked into a Prater build today is: **`comdlg32`** (XDG portal file
chooser), **`avrt`** (MMCSS), **`hidparse.sys`** (the untrusted HID report-descriptor
parser), and **`dlls/hid/hidp.c`** (the whole `HidP_*` engine). The `ntdll` and `winebus`
crates exist in `spritzwine/rust/` and are compiled by the build script, but the Wine-side
hooks that link them live on the tiers above that are not in this pin — grep for `rs_` in
`spritzwine/wine/dlls/ntdll/` and you will find nothing.

## Build

```bash
./prater/build-prater.sh
```

Do not hand-drive `make`. The script is resumable (`FRESH=1` forces a Rust rebuild) and does
four things:

1. **Submodules.** Inits `spritzwine`, then `spritzwine/wine`, then every *other* Proton
   component gitlink except a skip-list of the heavy media/speech/ARM stacks we don't build
   (`gstreamer`, `kaldi`, `vosk-api`, `piper`, `FEX`, …). The list is computed from
   `.gitmodules` rather than hand-maintained. `ffmpeg` stays in — winedmo links it.
2. **Rust crates.** Builds the Unix cdylibs and the i686/x86_64 `*-pc-windows-gnullvm` PE
   staticlibs *before* `make`, because a crate whose `.a` isn't on disk yet will race the
   parallel DLL link and fail with `undefined symbol: rs_*`.
3. **configure.** Out-of-tree in `build/`, `--build-name=SpritzWine-Prater`, with our own
   SDK image (`spritzwine-prater-build:steamrt4`, from `prater/build-env.Dockerfile`) as the
   Proton SDK.
4. **`make redist`** with `MINGW_TYPE=clang`, so Wine's PE side and our gnullvm staticlibs
   both go through lld.

Output lands in `build/redist/`.

### The compat-tool dir is a symlink

```
~/.steam/root/compatibilitytools.d/SpritzWine-Prater -> <repo>/build/redist
```

There is no install step. **Every rebuild is live the moment it finishes** — which is
convenient right up until it surprises you, e.g. a half-finished build is what Steam will
launch.

### Generated Wine files

Valve ships *generators*, not their outputs, so Prater's `Makefile.in` regenerates them and
excludes them from the source rsync (`WINE_SOURCE_ARGS`):

- `configure` (autoconf), `include/config.h.in`
- `include/wine/vulkan.h` + the winevulkan thunks — via `dlls/winevulkan/make_vulkan` + `vk.xml`
- the syscall headers (`dlls/ntdll/ntsyscalls.h`, `dlls/win32u/win32syscalls.h`) — via `tools/make_specfiles syscalls`
- the wineserver protocol (`include/wine/server_protocol.h`, `server/request_*.h`)

Two wrinkles: `make_vulkan` needs a writable `XDG_CACHE_HOME` inside the container (the
Makefile points it at `$(OBJ)/.cache`), and these have to be **file rules hung on the
configure stamps**, not order-only prerequisites — an order-only `.wine-post-source` stamp
never re-fires once it exists, which is exactly how the winevulkan/syscall generation got
silently skipped when the Wine base changed under an already-configured build tree.

## Trap: prefix staleness

Proton skips the builtin-DLL pass in `setup_prefix()` — `update_builtin_libs()`, i.e. every
DLL symlink/copy from the default prefix into the game's prefix — whenever
`<compatdata>/version` and `<compatdata>/config_info` both still look current:

```python
if old_ver != CURRENT_PREFIX_VERSION or old_prefix_info != prefix_info:
    self.update_builtin_libs(builtin_dll_copy)
```

`prefix_info` covers the Proton version, lib/font dirs, the Steam legacycompat DLL mtimes and
a handful of config toggles — but **nothing about what your build actually put in
`files/`**. So after changing which DLLs the tool installs, the prefix keeps the stale (or
missing) ones and you debug a ghost. Fix:

```bash
rm ~/.steam/steam/steamapps/compatdata/<appid>/version \
   ~/.steam/steam/steamapps/compatdata/<appid>/config_info
```

## Trap: no dist-root `steamclient(64).dll`

Deliberate, and matching upstream Proton. `Makefile.in` carries the full explanation; the
short version:

`setup_prefix` copies `$(DST_BASE)/steamclient(64).dll` into the prefix over the *real* Valve
steamclient from `legacycompat`. The fork used to emit one there (a copy of
`lsteamclient.dll`) because vanilla Wine has no way to bridge the real one. On the spritzvalve
(Valve) base that hack is actively harmful: **a PE copied to an arbitrary prefix path is not a
Wine builtin, so it has no unixlib.** `__wine_unix_call` then fails, and lsteamclient's
`STEAMCLIENT_CALL` `assert(!status)` aborts `SteamAPI_Init` with `EXCEPTION_WINE_ASSERTION`
inside `steamclient64!CreateInterface` — for *every* Steam title.

Valve's Wine bridges the real steamclient instead, patching jump thunks from its entry points
into the builtin lsteamclient (`steamclient_handle_fault` / `steamclient_write_jump_x64` in
`dlls/ntdll/unix/loader.c`). lsteamclient stays a proper builtin PE+unixlib pair under
`lib/wine/`, which is all it ever needed.

## Known issue: ntsync deadlocks 32-bit CEF launchers

**Open bug. Not root-caused. ntsync stays on by default.**

Ubisoft Connect (`upc.exe` + `UplayWebCore.exe`, both 32-bit CEF/Chromium) hangs immediately
after `ConnectView: Using CEF with native rendering`, with every thread parked in a
`/dev/ntsync` ioctl. 64-bit titles are unaffected.

Working theory: we build **new-WoW64** — 32-bit PEs run on a single 64-bit Unix side, and our
`files/lib/wine/i386-unix/` contains **zero `.so` files** (only `wine64` and
`wine64-preloader`). Upstream Proton, GE-Proton and CachyOS all ship a *native* 32-bit Unix
side with 36+ `i386-unix` `.so`s. So "ntsync × new-WoW64 × 32-bit" is a combination upstream
never exercises, and we can't rule out our side of it yet.

Workaround: `PROTON_NO_NTSYNC=1`, plumbed as the `nontsync` compat-config string in the
`proton` script (`check_environment("PROTON_NO_NTSYNC", "nontsync")`). wineserver reads the
variable straight from the environment in `server/inproc_sync.c`; the plumbing exists so the
knob is settable per game rather than only globally.

## Per-game fixes

Two mechanisms, and it's worth knowing which is which:

- **`protonfixes/`** (submodule, [umu-protonfixes][protonfixes]) — appid-keyed `.py` files
  under `gamefixes-steam/` etc. Community fixes, plus anything we add.
- **The `proton` script's own appid lists** — Valve's mechanism, hardcoded. This is where the
  Avatar: Frontiers of Pandora (`2840770`) fix lives: it sets `WINE_SIMULATE_WRITECOPY=1`,
  because its Denuvo anti-tamper checksums its own image pages and needs Windows' write-copy
  semantics. Without it, AFOP hangs pre-D3D12 in runaway `RtlVirtualUnwind2` churn.

## Verified working

Avatar: Frontiers of Pandora, Risk of Rain 2, Watch Dogs: Legion.

[valve-proton]: https://github.com/ValveSoftware/Proton
[spritzwine]: https://codeberg.org/SpritzWine
[protonfixes]: https://github.com/Open-Wine-Components/umu-protonfixes
