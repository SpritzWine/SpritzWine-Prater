#!/usr/bin/env python3
"""Fail if an extracted SpritzWine-Prater tree ships a codec that is not cleared.

    codec-guard.py EXTRACTED_ROOT

Loads every packaged libavcodec from the tree itself (never the host's) and asks it
which decoders, encoders and parsers it registers; filenames and strings prove
nothing. Also rejects the GStreamer H.264/H.265 parser plugin. Exit 0 only means
this technical inventory passed. It is not a rights review.
"""
import ctypes
import os
import sys
from pathlib import Path

# Matched on the codec ID FFmpeg resolves from these descriptor names, so aliases
# such as h264_v4l2m2m or aac_fixed are caught too.
FORBIDDEN = ("h264", "hevc", "aac", "aac_latm")
FORBIDDEN_FILES = ("libgstvideoparsersbad.so",)


class AVCodec(ctypes.Structure):
    # Leading public fields, stable across FFmpeg majors.
    _fields_ = [("name", ctypes.c_char_p), ("long_name", ctypes.c_char_p),
                ("type", ctypes.c_int), ("id", ctypes.c_int)]


class AVCodecParser(ctypes.Structure):
    _fields_ = [("codec_ids", ctypes.c_int * 7)]


class AVCodecDescriptor(ctypes.Structure):
    _fields_ = [("id", ctypes.c_int)]


def check_libavcodec(path):
    lib_dir = path.parent
    for dep in ("libavutil.so", "libswresample.so"):
        found = sorted(lib_dir.glob(dep + ".*"))
        if found:
            ctypes.CDLL(str(found[0]), mode=ctypes.RTLD_GLOBAL)
    lib = ctypes.CDLL(str(path))

    lib.avcodec_descriptor_get_by_name.restype = ctypes.POINTER(AVCodecDescriptor)
    lib.avcodec_descriptor_get_by_name.argtypes = [ctypes.c_char_p]
    forbidden = {}
    for name in FORBIDDEN:
        desc = lib.avcodec_descriptor_get_by_name(name.encode())
        if not desc:
            raise SystemExit(f"{path}: cannot resolve codec ID for {name}; refusing to guess")
        forbidden[desc.contents.id] = name

    findings = []
    opaque = ctypes.c_void_p()
    lib.av_codec_iterate.restype = ctypes.POINTER(AVCodec)
    lib.av_codec_iterate.argtypes = [ctypes.POINTER(ctypes.c_void_p)]
    lib.av_codec_is_decoder.argtypes = [ctypes.POINTER(AVCodec)]
    lib.av_codec_is_encoder.argtypes = [ctypes.POINTER(AVCodec)]
    count = 0
    while True:
        codec = lib.av_codec_iterate(ctypes.byref(opaque))
        if not codec:
            break
        count += 1
        if codec.contents.id in forbidden:
            role = "decoder" if lib.av_codec_is_decoder(codec) else "encoder"
            findings.append(f"{role} {codec.contents.name.decode()} ({forbidden[codec.contents.id]})")

    opaque = ctypes.c_void_p()
    lib.av_parser_iterate.restype = ctypes.POINTER(AVCodecParser)
    lib.av_parser_iterate.argtypes = [ctypes.POINTER(ctypes.c_void_p)]
    while True:
        parser = lib.av_parser_iterate(ctypes.byref(opaque))
        if not parser:
            break
        for cid in parser.contents.codec_ids:
            if cid in forbidden:
                findings.append(f"parser for {forbidden[cid]}")

    print(f"{path}: {count} codec implementations")
    return findings


def main():
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)
    root = Path(sys.argv[1]).resolve()
    if not root.is_dir():
        raise SystemExit(f"not a directory: {root}")
    # Only the tree's own libraries may satisfy the loads above.
    os.environ.pop("LD_LIBRARY_PATH", None)

    libs = sorted(p for p in root.rglob("libavcodec.so.*") if not p.is_symlink())
    findings = []
    for p in sorted(root.rglob("*")):
        if p.name in FORBIDDEN_FILES:
            findings.append(f"{p.relative_to(root)}: forbidden plugin")
    if not libs:
        print("no libavcodec in the tree")
    for lib in libs:
        findings += [f"{lib.relative_to(root)}: {f}" for f in check_libavcodec(lib)]

    if findings:
        print("CODEC GUARD FAILED:", *findings, sep="\n  ")
        return 1
    print("codec guard passed (technical inventory only, not a rights review)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
