#!/usr/bin/env python3
"""Merge Switch PGO .stream files (from switch/boot/pgo_switch.cpp) into .gcda files and patch OBJECT_SUMMARY.

    switch/pgo_merge.py <pgo_dir> <stream1.stream> [stream2.stream ...]

1. Runs devkitA64's `aarch64-none-elf-gcov-tool merge-stream` on each stream file.
   Note: the embedded paths inside a .stream are absolute paths under the <pgo_dir> that was passed
   to `-fprofile-generate=<pgo_dir>` when building the instrumented NRO. If you want a fresh merge,
   clear <pgo_dir> first (gcov-tool adds to existing .gcda files).
2. Scans all produced .gcda files to compute the maximum arc counter across all TUs (`sum_max`,
   saturated to uint32 max) and patches every file's OBJECT_SUMMARY (tag 0xA1000000) with
   runs=<num_streams>, sum_max=<max_count>, since GCC's freestanding stream writer leaves them 0
   (without a non-zero OBJECT_SUMMARY, GCC's -fprofile-use hot/cold heuristics stay inactive).
"""
from __future__ import annotations

import argparse
import pathlib
import struct
import subprocess
import sys

GCOV_TOOL = "/opt/devkitpro/devkitA64/bin/aarch64-none-elf-gcov-tool"
TAG_OBJECT_SUMMARY = 0xA1000000
TAG_COUNTER_ARCS = 0x01A10000


def scan_and_patch_gcda(gcda_files: list[pathlib.Path], runs: int) -> tuple[int, int]:
    """Return (max_arc_count, patched_file_count)."""
    global_max = 0
    # Pass 1: find global max arc count across all .gcda files
    for path in gcda_files:
        data = path.read_bytes()
        if len(data) < 16 or data[:4] != b"adcg":  # little-endian 'gcda' = 0x67636461 -> 'adcg'
            continue
        pos = 16  # magic(4), version(4), stamp(4), checksum(4)
        n = len(data)
        while pos + 8 <= n:
            tag, length = struct.unpack_from("<II", data, pos)
            pos += 8
            if tag == 0 and length == 0:
                break
            if pos + length > n:
                break
            if tag == TAG_COUNTER_ARCS and length >= 8 and (length % 8) == 0:
                num_counts = length // 8
                counts = struct.unpack_from(f"<{num_counts}Q", data, pos)
                m = max(counts)
                if m > global_max:
                    global_max = m
            pos += length

    sum_max = min(global_max, 0xFFFFFFFF)
    if sum_max == 0:
        sum_max = 1

    # Pass 2: patch OBJECT_SUMMARY (runs, sum_max) in every .gcda file
    patched = 0
    for path in gcda_files:
        data = bytearray(path.read_bytes())
        if len(data) < 16 or data[:4] != b"adcg":
            continue
        pos = 16
        n = len(data)
        modified = False
        while pos + 8 <= n:
            tag, length = struct.unpack_from("<II", data, pos)
            pos += 8
            if tag == 0 and length == 0:
                break
            if pos + length > n:
                break
            if tag == TAG_OBJECT_SUMMARY and length == 8:
                struct.pack_into("<II", data, pos, runs, sum_max)
                modified = True
            pos += length
        if modified:
            path.write_bytes(data)
            patched += 1
    return global_max, patched


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("pgo_dir", type=pathlib.Path, help="Directory where .gcda files are written (matches -fprofile-generate)")
    ap.add_argument("streams", nargs="+", type=pathlib.Path, help="One or more .stream files from Switch/Ryubing")
    ap.add_argument("--gcov-tool", default=GCOV_TOOL)
    args = ap.parse_args()

    args.pgo_dir.mkdir(parents=True, exist_ok=True)
    for stream in args.streams:
        if not stream.exists():
            sys.exit(f"missing stream: {stream}")
        print(f"Merging {stream} ({stream.stat().st_size / (1024 * 1024):.2f} MB)...")
        subprocess.run([args.gcov_tool, "merge-stream", str(stream)], check=True)

    gcda_files = sorted(args.pgo_dir.rglob("*.gcda"))
    if not gcda_files:
        sys.exit(f"no .gcda files found under {args.pgo_dir} (check -fprofile-generate path!)")

    max_arc, patched = scan_and_patch_gcda(gcda_files, runs=len(args.streams))
    print(f"Merged {len(args.streams)} stream(s) -> {len(gcda_files)} .gcda files, "
          f"patched OBJECT_SUMMARY on {patched} files (runs={len(args.streams)}, max_arc={max_arc:,}, sum_max={min(max_arc, 0xFFFFFFFF):,})")


if __name__ == "__main__":
    main()
