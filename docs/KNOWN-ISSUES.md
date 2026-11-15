---
Known issues in the SpritzWine-Prater dist
---

# Media Foundation: no H.264 / AAC decoder

**Status: fix in tree, not yet built or runtime-tested.** `SPRITZWINE_SKIP`
no longer excludes the GStreamer decode chain: `gst_orc`, `gstreamer`,
`gst_base` (with GL and graphene, which wine's configure and the 32-bit
WMReader path need), `gst_libav` on the vendored FFmpeg
n4.3.3, plus trimmed `gst_good` (container demuxers, deinterlace, videoflip,
capssetter), `gst_bad` (video parsers, MPEG-TS/PS demuxers, id3mux,
audiobuffersplit) and `gst_ugly` (asfdemux only, LGPL, no GPL options). The
smoke gate checks the dist against `prater/ci/gst-elements.txt`, the list of
elements winegstreamer can request. Wine depends on them again, so `winegstreamer` is built and shipped. This is the second option below; the
FFmpeg bump / GE-style winedmo rework was ruled out as a 122-patch backport.
AV1 (`gst_plugins_rs`, `dav1d`), `libsoup` and the speech stack stay out.
To confirm: run both titles below on a fresh prefix with `PROTON_LOG=1`.
WMV/ASF sources demux through asfdemux and decode with the FFmpeg
wmv1/wmv2/wmv3/vc1 and wmav1/wmav2/wmapro/wmalossless decoders; untested at
runtime. Still without a decoder: WMA Voice (not in `FFMPEG_CONFIGURE_ARGS`).

Everything below describes the dist before the fix.

## Evidence

That Prater had no Media Foundation H.264/AAC decoder is established by code
and dist inspection only: the dist shipped no `winegstreamer`, and winedmo is
demux-only (see Cause). No Prater log shows the failure yet.

The expected failure mode, as logged by a Proton-CachyOS-run prefix (not by
Prater) when its decoders are missing:

```
err:winediag:h264_decoder_create GStreamer doesn't support H.264 decoding, please install appropriate plugins
err:winediag:aac_decoder_create  GStreamer doesn't support AAC decoding, please install appropriate plugins
```

An engine that does not null-check the returned transform would then
dereference it. A UE 4.27 `EXCEPTION_ACCESS_VIOLATION reading address
0xfffffffffffffff8` was seen in this investigation, but no log ties it to
Prater.

## Cause

`SPRITZWINE_SKIP` in `Makefile.in` excludes the whole GStreamer stack for a
lean dist:

```make
SPRITZWINE_SKIP = gst_orc gstreamer gst_base gst_good gst_bad gst_libav \
                  gst_plugins_rs dav1d graphene libsoup openfst kaldi vosk piper
```

The comment above it notes that `ffmpeg` was re-enabled on the spritzvalve
(proton_11.0) base because "winedmo's vendored libavcodec compiles against
it" - i.e. the intent is that winedmo + FFmpeg replaces GStreamer for media.

That covers demuxing, but not the Media Foundation **decoder transforms**.
The dist ships no `winegstreamer` at all:

```
$ find -L build/redist \( -iname 'libgst*' -o -iname 'winegstreamer*' -o -iname 'winedmo*' \)
build/redist/files/lib/wine/x86_64-unix/winedmo.so
build/redist/files/lib/wine/x86_64-windows/winedmo.dll
```

so `mfplat.dll` / `mfreadwrite.dll` are present with nothing behind them for
H.264 or AAC.

The second half of the cause is the vendored FFmpeg. Comparing `winedmo.so`
linkage across dists:

| dist | winedmo -> FFmpeg | swscale/swresample | winegstreamer |
| --- | --- | --- | --- |
| GE-Proton11-1 | `libavcodec.so.62` (8.x) | yes | absent, not needed |
| Proton-CachyOS | `libavcodec.so.61` (7.x) | no | present + `libgstlibav` |
| **SpritzWine-Prater** | `libavcodec.so.58` (**4.3, 2020**) | **no** | **absent** |

GE-Proton11 skips GStreamer too and is fine, because its winedmo links a
current FFmpeg *and* pulls in `libswscale` / `libswresample` - the full
decode + scale + resample path. CachyOS's winedmo is thinner and leans on
`libgstlibav` for the decode.

Prater has neither: a winedmo too old to serve the MF transforms, and no
GStreamer to fall back to. That combination is the bug - dropping GStreamer
on its own is a supportable design, as GE-Proton11 demonstrates.

## Reproducers

Neither is a confirmed Prater reproducer.

The Smurfs 2 - The Prisoner of the Green Stone (GOG 1906012961, UE 4.27,
D3D11) plays four H.264 bumper videos from `SM2/Content/Movies/1080/` at
startup. Heroic runs it with Proton-CachyOS, so its logs say nothing about
Prater. It has not been run under Prater.

Resident Evil 7: Biohazard (Steam 418370, RE Engine, D3D12 via vkd3d-proton).
beisl run `run-1794175625` (2026-11-08) did run Prater: 115 frames, then a
clean exit with status 0, `PROTON_LOG` off, no h264/aac/gstreamer strings in
any log. The exit is unexplained and not confirmed as codec-related. Later
RE7 runs used GE-Proton11-7.

Both prefixes (RE7 `compatdata/418370`, the Smurfs 2 Heroic default prefix)
have a version file reading `CachyOS-11.0-100` and `winegstreamer.dll`
symlinks into Proton-CachyOS, so retest on a fresh prefix with `PROTON_LOG=1`.

## Options

In rough order of preference:

 * **Bump the vendored FFmpeg** to the 7.x/8.x series and make sure winedmo
   links `libswscale` / `libswresample` as well. This keeps the lean
   no-GStreamer design and matches what GE-Proton11 does. Most likely the
   smallest correct fix.
 * Failing that, keep `gst_libav` (plus its `gst_orc` / `gstreamer` /
   `gst_base` dependencies) in the dist and drop only the speech/TTS stack,
   as Proton-CachyOS does.
 * Either way, document it: a lean dist that silently has no video decoder
   turns into a hard crash in engines that do not null-check.
