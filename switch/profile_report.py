#!/usr/bin/env python3
"""Report of a DAO_PROFILE sample file (switch/boot/sampler.cpp).

    switch/profile_report.py <profile.bin> <dao-boot.elf> [--threads NAME,...] [--top N]

Per thread: how many samples were busy (not waiting in a system call), the functions they were
in (self), and the functions on their stack (inclusive: pc, lr and the frame chain, each function
counted once per sample). Symbols come from the ELF through devkitA64's nm.
"""
import argparse
import bisect
import collections
import struct
import subprocess

NM = "/opt/devkitpro/devkitA64/bin/aarch64-none-elf-nm"
FRAMES = 6
SAMPLE = struct.Struct("<BBHIQQ" + "Q" * FRAMES)


def load_symbols(elf):
    out = subprocess.run([NM, "-C", "--defined-only", "-n", elf], capture_output=True, text=True,
                         check=True).stdout
    addrs, names = [], []
    for line in out.splitlines():
        parts = line.split(" ", 2)
        if len(parts) == 3 and parts[1] in "tTwW":
            addrs.append(int(parts[0], 16))
            names.append(parts[2])
    return addrs, names


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("profile")
    parser.add_argument("elf")
    parser.add_argument("--threads", default="")
    parser.add_argument("--top", type=int, default=25)
    parser.add_argument("--callers", default="", help="also list who called this function (its samples' lr)")
    parser.add_argument("--waits", action="store_true",
                        help="also list where each thread waits in a system call (lr and the caller above it)")
    args = parser.parse_args()

    data = open(args.profile, "rb").read()
    if data[:8] != b"DAOPROF1":
        raise SystemExit("not a DAO_PROFILE file")
    threads, count = struct.unpack_from("<II", data, 8)
    pos = 16
    names = []
    for _ in range(threads):
        names.append(data[pos:pos + 32].split(b"\0")[0].decode(errors="replace"))
        pos += 32
    addrs, symbols = load_symbols(args.elf)

    def function(offset):
        i = bisect.bisect_right(addrs, offset) - 1
        return symbols[i] if i >= 0 and offset - addrs[i] < 0x100000 else f"?{offset:x}"

    total = collections.Counter()
    busy = collections.Counter()
    self_time = collections.defaultdict(collections.Counter)
    inclusive = collections.defaultdict(collections.Counter)
    callers = collections.defaultdict(collections.Counter)
    waits = collections.defaultdict(collections.Counter)
    for k in range(count):
        thread, in_svc, _, _, pc, lr, *frames = SAMPLE.unpack_from(data, pos + k * SAMPLE.size)
        total[thread] += 1
        # Waiting in the kernel: after an SVC on the console; under Ryubing the pc sits in libnx's
        # svc* stub itself.
        if in_svc or function(pc).startswith("svc"):
            # The wrapper that made the call (lr) and the first frame above it: which lock, event or sleep.
            above = [function(f) for f in frames if f]
            waits[thread][function(lr) + "  <-  " + " <- ".join(above[:2])] += 1
            continue
        busy[thread] += 1
        self_time[thread][function(pc)] += 1
        if args.callers and function(pc).startswith(args.callers):
            # A leaf keeps its caller in lr; the frame chain's first entry is the caller's caller.
            callers[thread][function(lr) + "  <-  " + (function(frames[0]) if frames[0] else "?")] += 1
        on_stack = {function(pc), function(lr)}
        on_stack.update(function(f) for f in frames if f)
        for name in on_stack:
            inclusive[thread][name] += 1

    wanted = [t for t in args.threads.split(",") if t]
    print(f"{count} samples, {threads} threads")
    for thread in sorted(total, key=lambda t: -busy[t]):
        name = names[thread] if thread < len(names) else f"#{thread}"
        if wanted and not any(w.lower() in name.lower() for w in wanted):
            continue
        if busy[thread] == 0 and not (args.waits and waits[thread]):
            continue
        print(f"\n== {name} (#{thread}): {busy[thread]} busy of {total[thread]} samples "
              f"({100.0 * busy[thread] / total[thread]:.0f}%)")
        if args.waits and waits[thread]:
            idle = total[thread] - busy[thread]
            print(f"  waiting ({idle} samples, % of them):")
            for fn, n in waits[thread].most_common(args.top):
                print(f"    {100.0 * n / idle:5.1f}%  {fn}")
        print("  self:")
        for fn, n in self_time[thread].most_common(args.top):
            print(f"    {100.0 * n / busy[thread]:5.1f}%  {fn}")
        if args.callers and callers[thread]:
            print(f"  callers of {args.callers}:")
            for fn, n in callers[thread].most_common(args.top):
                print(f"    {100.0 * n / busy[thread]:5.1f}%  {fn}")
        print("  inclusive:")
        for fn, n in inclusive[thread].most_common(args.top):
            print(f"    {100.0 * n / busy[thread]:5.1f}%  {fn}")


if __name__ == "__main__":
    main()
