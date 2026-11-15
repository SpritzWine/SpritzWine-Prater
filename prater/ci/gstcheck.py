#!/usr/bin/env python3
"""Check that a dist's GStreamer can supply every element in gst-elements.txt.

Usage: gstcheck.py LIBDIR [LIST]
LIBDIR is the dist's files/lib/x86_64-linux-gnu. The caller points the plugin path at
LIBDIR/gstreamer-1.0 and nowhere else, so a host plugin cannot mask a missing one.
"""
import ctypes
import os
import sys

P = ctypes.c_void_p


class GList(ctypes.Structure):
    pass


GList._fields_ = [("data", P), ("next", ctypes.POINTER(GList)), ("prev", ctypes.POINTER(GList))]
LP = ctypes.POINTER(GList)

# GstElementFactoryListType bits, GstRank and GstPadDirection values (gstelementfactory.h).
DECODER, MUXER, DEMUXER, PARSER, FORMATTER = 1 << 0, 1 << 4, 1 << 5, 1 << 6, 1 << 9
RANK_NONE, RANK_MARGINAL = 0, 64
PAD_SRC, PAD_SINK = 1, 2

# kind -> (factory type, min rank, pad direction), mirroring winegstreamer's lookups.
KINDS = {
    "decoder": (DECODER, RANK_MARGINAL, PAD_SINK),
    "parser": (PARSER, RANK_MARGINAL, PAD_SINK),
    "autoplug": (DECODER | DEMUXER | PARSER, RANK_MARGINAL, PAD_SINK),
    "muxer": (MUXER | FORMATTER, RANK_NONE, PAD_SRC),
}


def main():
    libdir = sys.argv[1]
    here = os.path.dirname(os.path.abspath(__file__))
    listfile = sys.argv[2] if len(sys.argv) > 2 else os.path.join(here, "gst-elements.txt")

    gst = ctypes.CDLL(os.path.join(libdir, "libgstreamer-1.0.so.0"))
    gst.gst_element_factory_find.restype = P
    gst.gst_element_factory_find.argtypes = [ctypes.c_char_p]
    gst.gst_caps_from_string.restype = P
    gst.gst_caps_from_string.argtypes = [ctypes.c_char_p]
    gst.gst_element_factory_list_get_elements.restype = LP
    gst.gst_element_factory_list_get_elements.argtypes = [ctypes.c_uint64, ctypes.c_int]
    gst.gst_element_factory_list_filter.restype = LP
    gst.gst_element_factory_list_filter.argtypes = [LP, P, ctypes.c_int, ctypes.c_int]
    gst.gst_object_get_name.restype = P
    gst.gst_object_get_name.argtypes = [P]
    gst.gst_init(None, None)

    missing = checked = 0
    with open(listfile, encoding="ascii") as f:
        for lineno, raw in enumerate(f, 1):
            line = raw.split("#", 1)[0].strip()
            if not line:
                continue
            try:
                kind, spec = line.split(None, 1)
            except ValueError:
                sys.exit(f"{listfile}:{lineno}: malformed line")
            checked += 1
            found = ""
            if kind == "name":
                if gst.gst_element_factory_find(spec.encode()):
                    found = spec
            elif kind in KINDS:
                ftype, rank, direction = KINDS[kind]
                caps = gst.gst_caps_from_string(spec.encode())
                if not caps:
                    sys.exit(f"{listfile}:{lineno}: bad caps: {spec}")
                factories = gst.gst_element_factory_list_get_elements(ftype, rank)
                hits = gst.gst_element_factory_list_filter(factories, caps, direction, 0)
                if hits:
                    found = ctypes.string_at(gst.gst_object_get_name(hits.contents.data)).decode()
            else:
                sys.exit(f"{listfile}:{lineno}: unknown kind: {kind}")
            if found:
                print(f"ok      {kind} {spec} -> {found}")
            else:
                print(f"MISSING {kind} {spec}")
                missing += 1

    print(f"{checked} checked, {missing} missing")
    return 1 if missing else 0


if __name__ == "__main__":
    sys.exit(main())
