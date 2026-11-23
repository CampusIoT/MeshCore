#!/usr/bin/env python3
"""Measure how much a differential (delta) update would save over the full
compressed image that the fwupdate sender transfers.

Every patch is applied back to the old firmware and must rebuild the new one
byte for byte; a size is only reported when that round trip passes.

Needs detools (BSD-2), whose C library can apply patches on the nRF52. detools
has no prebuilt wheels and needs a C compiler to install: on this machine it
lives in WSL (~/detools-venv).

usage: delta_bench.py NAME=OLD:NEW [NAME=OLD:NEW ...] [--csv OUT.csv]
OLD and NEW are firmware.zip DFU packages or raw firmware.bin files.
"""

import argparse
import csv
import io
import os
import sys
import tempfile
import time

import detools

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import observer_fwupdate  # noqa: E402

# Application region of the RAK4631 build (0x26000-0xED000): what an in-place patch may use.
APP_REGION = 815104
SEGMENT = 4096

VARIANTS = [
    ("sequential, lzma", dict(patch_type="sequential", compression="lzma")),
    ("sequential, heatshrink", dict(patch_type="sequential", compression="heatshrink")),
    ("in-place, lzma", dict(patch_type="in-place", compression="lzma", memory_size=APP_REGION, segment_size=SEGMENT)),
    (
        "in-place, heatshrink",
        dict(patch_type="in-place", compression="heatshrink", memory_size=APP_REGION, segment_size=SEGMENT),
    ),
]


def make_patch(old, new, opts):
    out = io.BytesIO()
    detools.create_patch(io.BytesIO(old), io.BytesIO(new), out, **opts)
    return out.getvalue()


def round_trip(old, new, patch, opts):
    if opts["patch_type"] == "sequential":
        out = io.BytesIO()
        detools.apply_patch(io.BytesIO(old), io.BytesIO(patch), out)
        return out.getvalue() == new
    mem = bytearray(b"\xff" * opts["memory_size"])
    mem[: len(old)] = old
    with tempfile.TemporaryFile() as f:
        f.write(mem)
        f.seek(0)
        detools.apply_patch_in_place(f, io.BytesIO(patch))
        f.seek(0)
        return f.read(len(new)) == new


def bench(name, old_path, new_path):
    old = observer_fwupdate.read_firmware(old_path)
    new = observer_fwupdate.read_firmware(new_path)
    full, _ = observer_fwupdate.compress(new, observer_fwupdate.DEFAULT_DICT, 1, 1, 1)
    rows = [(name, len(old), len(new), "full image (observer_fwupdate)", len(full), 1.0, "", "ok")]
    same = sum(a == b for a, b in zip(old, new))
    print(f"\n{name}: {len(old)} B -> {len(new)} B, {same * 100 / len(new):.1f} % identical at the same offset")
    print(f"  {'full image (observer_fwupdate)':30s} {len(full):8d} B")
    for label, opts in VARIANTS:
        t0 = time.monotonic()
        try:
            patch = make_patch(old, new, opts)
        except Exception as e:  # detools raises plain Errors for impossible layouts
            print(f"  {label:30s}   failed: {e}")
            rows.append((name, len(old), len(new), label, "", "", "", f"create failed: {e}"))
            continue
        dt = time.monotonic() - t0
        ok = round_trip(old, new, patch, opts)
        status = "ok" if ok else "ROUND TRIP FAILED"
        print(f"  {label:30s} {len(patch):8d} B  {len(patch) / len(full):6.3f} x full  {dt:5.1f} s  {status}")
        rows.append((name, len(old), len(new), label, len(patch), round(len(patch) / len(full), 4), round(dt, 1), status))
    return rows


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("pairs", nargs="+", help="NAME=OLD:NEW")
    ap.add_argument("--csv", help="write the results here")
    args = ap.parse_args()
    rows = []
    for spec in args.pairs:
        name, files = spec.split("=", 1)
        old, new = files.rsplit(":", 1)
        rows += bench(name, old, new)
    if args.csv:
        with open(args.csv, "w", newline="") as f:
            w = csv.writer(f)
            w.writerow(["pair", "old_bytes", "new_bytes", "method", "bytes", "ratio_to_full", "create_s", "round_trip"])
            w.writerows(rows)
        print(f"\nwrote {args.csv}")


if __name__ == "__main__":
    main()
