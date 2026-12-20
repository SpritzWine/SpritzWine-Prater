# CI for SpritzWine-Prater

The test and release lanes use the same scripts a human runs.

| workflow | trigger | runner | does |
|---|---|---|---|
| `lint.yml` | push / PR | `prater-local` | shellcheck, python syntax, spritzwine **pin sanity**, build-image stamp. Seconds. |
| `build.yml` | push `prater` / PR | `prater-local` (self-hosted) | `build-prater.sh` -> `package.sh` -> `smoke.sh` |
| `integrate.yml` | nightly + dispatch from SpritzWine | `prater-local` | bump the `spritzwine` pin, build, smoke, **open the bump PR on green** |
| `release.yml` | tag `prater-*` or `v*` | `prater-local` | build in `/cache/prater/release-src` -> smoke -> package -> codec guard on the tarball -> Codeberg release |

## Codec guard

FFmpeg is built without H.264, HEVC and AAC, and the GStreamer H.264/H.265 parsers are
left out; the host's GStreamer supplies those codecs through winegstreamer.
`prater/ci/codec-guard.py` loads the packaged `libavcodec` and fails on any decoder,
encoder or parser for them, and on the GStreamer video parser plugin. `package.sh` runs
it on every package, and `release.yml` runs it again on the extracted tarball before
upload. `release.yml` builds in its own tree, `/cache/prater/release-src`.

Codeberg's hosted runners cap a job at 2/5/10 minutes (`-lazy` only delays the *start*). A
Proton build is hours cold. So everything real runs on the self-hosted runner; the hosted lane
only does what cannot take minutes.

## The trick: the job container *is* the build image

`Makefile.in` gates its real rules on `CONTAINER=1` and otherwise re-enters docker itself. CI
therefore runs **inside** `spritzwine-prater-build:steamrt4` and builds natively — no
docker-in-docker, no docker socket in a job.

That is what `NATIVE=1` in `prater/build-prater.sh` is for (auto-detected: `/opt/cargo` present,
no `docker`). It runs the Rust crate builds directly and configures the tree with
`configure.sh --container-engine=none`, which makes the generated Makefile use the
container-side rules by default. Locally, with docker on your PATH, nothing changes.

## Runner setup

There is **one runner for the whole org** — the box that already builds beisl
(`spritzwine/beisl/ci/runner/`, a Forgejo runner v12 registered from the SpritzWine
**organisation** page). It is not per-repo, and that matters: a runner registered from a *repo*'s
Settings → Actions page only ever accepts jobs from that one repo, so Prater's jobs would sit
queued forever with no error message. Extra labels cannot fix that; only the registration scope
can.

Adding Prater to it is three changes on the runner host:

1. **Labels** — extend `RUNNER_LABELS` in the runner's `.env`:

   ```
   RUNNER_LABELS=beisl-local:docker://docker.io/library/rust:1,\
   spritzwine-local:docker://spritzwine-build:fedora44,\
   prater-local:docker://spritzwine-prater-build:steamrt4
   ```

   `force_pull: false` is already set in `data/config.template.yml`, so a **locally built** image
   tag is used as-is and never pulled from a registry.

2. **`/dev/ntsync` into the job container** — set `CONTAINER_OPTIONS` in the same `.env`
   (the template takes it as a placeholder):

   ```
   CONTAINER_OPTIONS=-v @CACHE_DIR@:/cache --device /dev/ntsync --security-opt label=disable
   ```

   Without the device the smoke gate's ntsync lane *skips* — loudly, without failing, because a
   runner that cannot exercise ntsync cannot answer the question either way. But then the sync
   backend is unguarded, which is precisely the thing this project has already misdiagnosed once.
   **The runner host wants a ≥ 6.14 kernel.**

3. **The build image on the host**:

   ```sh
   docker build -t spritzwine-prater-build:steamrt4 -f prater/build-env.Dockerfile prater/
   ```

   Rebuild it whenever `prater/build-env.Dockerfile` or `prater/linux-ntsync.h` changes. If
   you *edited* either file, refresh the stamp FIRST — it is baked into the image as the last
   layer, so it must describe the files being built:

   ```sh
   ./prater/ci/rebuild.sh   # re-stamps FIRST, builds, verifies the baked stamp, prunes
   ```

   With an image registry on the runner, export
   `PRATER_BUILD_IMAGE=<registry>/spritzwine/prater-build:steamrt4` before the rebuild (it
   then pushes after verifying) and set a Forgejo Actions variable of the same name. Without
   the variable the workflows use the local tag.

   One local tag serves every ref, so a PR that changes the image inputs cannot be green in
   `build.yml` at the same time as the base branch: the operator fetches the PR branch on the
   runner host, runs `./prater/ci/rebuild.sh` there, re-runs the PR's build job, and merges
   promptly — pushes to `prater` assert red against the new image until the merge lands the
   new stamp. A red "Assert the build image" step on a Dockerfile PR is expected.

   Staleness is caught at three layers: `lint.yml` (stamp vs Dockerfile in the same commit),
   the build jobs (repo stamp vs the stamp baked into the image they run in — a stale runner
   image fails in seconds with instructions), and `build-prater.sh` itself, which discards
   `build/`'s configure caches when the env stamp changes (CI only — on a dev box it warns
   instead, because `build/redist` is the live compat tool Steam launches from).

### The cache (`CACHE_DIR` on the host, `/cache` in the job)

| path | holds |
|---|---|
| `/cache/prater/src` | the **persistent work tree**. A fresh checkout per job would re-clone wine, dxvk, vkd3d-proton, ffmpeg, icu… and drop `build/` — i.e. every build cold. The jobs `fetch` + `reset --hard` into this tree instead. |
| `/cache/prater/ccache` | `CCACHE_DIR` (the image already has ccache first on `PATH`) |
| `/cache/cargo` | `CARGO_HOME`, shared with beisl |

**Budget ~60 GB** on top of beisl's. Escape hatch when the warm tree is suspect:
`rm -rf /cache/prater/src/build`.

All Prater workflows share `concurrency: prater-build`, so two jobs never build at once.
The release job keeps its own tree under `/cache/prater/release-src` (budget another ~30 GB).

### Secrets (TODO(user))

| secret | used by | scope |
|---|---|---|
| `RELEASE_TOKEN` | `release.yml` | repository write (the automatic Actions token cannot create releases) |
| `PUSH_TOKEN` | `integrate.yml` | repository write + pull-request (push the bump branch, open the PR) |

Without `RELEASE_TOKEN` the release job stops before publishing. Without `PUSH_TOKEN`, `integrate.yml` still builds and
smokes; it just prints how to bump by hand instead of opening the PR.

## Wiring SpritzWine's CI to this (TODO(user) — lands in the *SpritzWine* repo)

SpritzWine is upstream. When a commit lands on `rust` and builds, it should ask Prater "do I
still build and run as Proton?". Add this to SpritzWine's pipeline after its build step
(needs a token with Actions-write on Prater, stored in SpritzWine's secrets):

```sh
curl -sf -X POST \
  "https://codeberg.org/api/v1/repos/<owner>/SpritzWine-Prater/actions/workflows/integrate.yml/dispatches" \
  -H "Authorization: token $PRATER_DISPATCH_TOKEN" \
  -H "Content-Type: application/json" \
  -d "{\"ref\":\"prater\",\"inputs\":{\"sha\":\"$CI_COMMIT_SHA\"}}"
```

`integrate.yml`'s nightly run covers the case where nobody dispatched (and drift like a nested
wine-submodule move). Also note SpritzWine's own `.woodpecker.yml` claims a "~30 min full wine
build" on a Codeberg hosted runner — that cannot fit the caps either, and should move to a
`spritzwine-local` label on the same runner.

## The smoke gate (`prater/ci/smoke.sh`)

A green build has never been evidence in this project: the lsteamclient `SteamAPI_Init` assert
(which broke every Steam title) and the AFOP writecopy crash both compiled fine. So CI gates on
behaviour.

The sync lanes earn their keep from the other direction. We once spent days convinced ntsync
deadlocked 32-bit CEF launchers and shipped a per-game opt-out for it — and were wrong; under
ntsync *every* wait is an ioctl, so the threads we found parked in `/dev/ntsync` were a healthy
process, not a hung one. Running the same fixtures under both sync backends settles that class
of question in minutes, whichever way the truth falls.

1. **shape** — new-WoW64 layout (no 32-bit unix `.so`), both PE arches, no `steamclient*.dll`
   dropped at the dist root (that hack broke every Steam title), `proton`/manifests present.
2. **boot** — `wineboot -u` in a fresh prefix, under a timeout.
3. **sync** — `synctest.c` (app-signaled: events, `WaitForMultipleObjects` any/all, alertable
   waits + APCs, message pump, mutex/semaphore, cross-bitness named events) and `synctest2.c`
   (server-signaled: overlapped pipes, waitable timer, process handles, IOCP), built for **both
   bitnesses** with mingw, each run with `PROTON_NO_NTSYNC` **unset** and **=1**, each under
   `timeout`. Any `HANG/FAIL`, non-zero exit or timeout fails the gate.

Run it yourself against a built tree (from inside the build image):

```sh
docker run --rm --security-opt label=disable --device /dev/ntsync \
  -v "$PWD:$PWD" -w "$PWD" spritzwine-prater-build:steamrt4 \
  ./prater/ci/smoke.sh
```

Knobs: `SMOKE_LANES=ntsync|server` (default: both, ntsync only if `/dev/ntsync` exists),
`SMOKE_TIMEOUT=300`, `KEEP=1` to keep the prefix + logs.

Two wine-isms the script has to work around, in case you touch it: with std handles on a
**regular file** this wine drops the PE process's stdout *and* stderr entirely (verified with a
hello-world; only the exit code survives), so output is captured through a FIFO — and that FIFO's
reader has its own timeout, because after `timeout` kills a deadlocked test its surviving
children still hold the write end and a plain `| tee` would hang the gate exactly when it
matters.

## Opt-in cutscene regression (`prater/ci/test-cutscene.sh`)

This manual lane exercises the Media Session fixture; it is not part of the build or smoke
workflows. It requires Docker, an extracted runner containing `files/bin/wine` and its packaged
FFmpeg/GStreamer files, the `mf-cutscene.c` fixture, and an image with
`x86_64-w64-mingw32-gcc`.

### Fixture contract

Use the local user-supplied Severed Steel file
`ThankYouVeryCool/Content/Movies/SS_scene1_sound.mp4`, not an arbitrary MP4. Its contract is
H.264 1920x1080 at 60 fps plus stereo AAC at 48 kHz, approximately 29.33 s long. Do not copy or
redistribute the MP4 in the repository.

### Reproduction

Replace the quoted path assignments with local paths, then run the same input against all three
runners.

```sh
FIXTURE="/path/to/ThankYouVeryCool/Content/Movies/SS_scene1_sound.mp4"
BASELINE_RUNNER="/path/to/baseline/runner"
KNOWN_GOOD_RUNNER="/path/to/known-good/runner"
CANDIDATE_RUNNER="/path/to/candidate/runner"
IMAGE="spritzwine-prater-build:steamrt4"

IMAGE="$IMAGE" prater/ci/test-cutscene.sh "$BASELINE_RUNNER" "$FIXTURE"
IMAGE="$IMAGE" prater/ci/test-cutscene.sh "$KNOWN_GOOD_RUNNER" "$FIXTURE"
IMAGE="$IMAGE" prater/ci/test-cutscene.sh "$CANDIDATE_RUNNER" "$FIXTURE"
```

`IMAGE` defaults to `spritzwine-prater-build:steamrt4` and can be overridden. `TMPDIR` defaults to
`/tmp`. The input is mounted read-only as `/fixture/scene.mp4`, and the probe receives
`Z:\fixture\scene.mp4`.

### Verified result and acceptance

The whole-clip test is proven. A pass requires successful `MESessionEnded`, >=90% stream duration
and A/V overlap, timeline checks for monotonic timestamps and A/V alignment, plausible frame/PCM
counts, and content checks for non-black/changing video and non-silent/audible PCM. Opening a
decoder alone is not sufficient.

Verified controls: `e95bf14d6` fails topology with `MF_E_NO_MORE_TYPES` (`0xc00d36b9`);
CachyOS 11.0 20261015 SLR passed with 1760 frames and 29333ms overlap.

These checks inspect offline decoded buffers only; they do not demonstrate game render, gameplay,
or campaign playback. The wrapper uses a fresh temporary HOME, Wine prefix, and GStreamer registry,
with runner libraries and plugins and no host GStreamer or replacement media. A successful probe
must exit zero and end with `PASS ...`; timeouts, missing output, and other errors fail. Failed
runs keep their temporary logs; `KEEP=1` also keeps them after success.
