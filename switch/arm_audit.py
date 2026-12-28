#!/usr/bin/env python3
"""Cortex-A57 machine-code auditor for Switch guest objects and ELFs.

    switch/arm_audit.py <file.o|file.elf> [--compare <other.o|other.elf>] [--guest-only] [--per-func <out.json>]

Counts AArch64 instruction classes using devkitA64's objdump so every code-rewrite pass,
compiler flag, or LTO/PGO build can be measured objectively on real Cortex-A57 codegen.
"""
import argparse
import collections
import json
import re
import subprocess
import sys

OBJDUMP = "/opt/devkitpro/devkitA64/bin/aarch64-none-elf-objdump"
SIZE = "/opt/devkitpro/devkitA64/bin/aarch64-none-elf-size"

FUNC_HDR = re.compile(r"^[0-9a-f]+ <([^>]+)>:$")
INSN_LINE = re.compile(r"^\s+[0-9a-f]+:\s+[0-9a-f]{8}\s+(\S+)(?:\s+(.*))?$")

LOAD_OPS = {"ldr", "ldp", "ldur", "ldrb", "ldrh", "ldrsb", "ldrsh", "ldrsw", "ldurb", "ldurh", "ldursw", "ld1", "ld2", "ld3", "ld4"}
STORE_OPS = {"str", "stp", "stur", "strb", "strh", "sturb", "sturh", "st1", "st2", "st3", "st4"}


def audit_file(path, guest_only=False):
    proc = subprocess.Popen(
        [OBJDUMP, "-d", "--no-show-raw-insn" if False else "-d", path],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        bufsize=1 << 20,
    )
    totals = collections.Counter()
    per_func = {}
    cur_func = None
    cur_active = not guest_only
    cur_stats = None

    for line in proc.stdout:
        m = FUNC_HDR.match(line)
        if m:
            cur_func = m.group(1)
            if guest_only:
                cur_active = (
                    cur_func.startswith("__imp__sub_")
                    or cur_func.startswith("sub_")
                    or cur_func.startswith("tu6_sub_")
                )
            else:
                cur_active = True
            if cur_active:
                cur_stats = [0, 0, 0, 0]  # [insns, mem, sp_mem, fcvt]
                per_func[cur_func] = cur_stats
            continue
        if not cur_active:
            continue
        im = INSN_LINE.match(line)
        if not im:
            continue
        op = im.group(1).split(".")[0]
        rest = im.group(2) or ""
        totals["insns"] += 1
        cur_stats[0] += 1

        is_sp = "[sp" in rest
        if op in LOAD_OPS:
            totals["loads"] += 1
            cur_stats[1] += 1
            if is_sp:
                totals["sp_loads"] += 1
                cur_stats[2] += 1
        elif op in STORE_OPS:
            totals["stores"] += 1
            cur_stats[1] += 1
            if is_sp:
                totals["sp_stores"] += 1
                cur_stats[2] += 1
            if op == "stp" and "x29, x30" in rest:
                totals["fp_prologues"] += 1
        elif op in ("rev", "rev16", "rev32", "rev64"):
            totals["rev"] += 1
        elif op == "fcvt":
            totals["fcvt"] += 1
            cur_stats[3] += 1
            if re.match(r"s\d+,\s*d\d+", rest):
                totals["fcvt_s_d"] += 1
            elif re.match(r"d\d+,\s*s\d+", rest):
                totals["fcvt_d_s"] += 1
        elif op == "msr" and "fpcr" in rest:
            totals["msr_fpcr"] += 1
        elif op in ("dmb", "dsb"):
            totals["barriers"] += 1
        elif op == "bl":
            totals["bl"] += 1
        elif op == "blr":
            totals["blr"] += 1
        elif op == "tbl":
            totals["tbl"] += 1
        elif op == "ror":
            totals["ror"] += 1
        elif op in ("fmadd", "fmsub", "fnmadd", "fnmsub", "fmla", "fmls"):
            totals["fma"] += 1
        elif op in ("bsl", "bit", "bif"):
            totals["bsl"] += 1
        elif op in ("sdiv", "udiv"):
            totals["div"] += 1
        elif op == "prfm":
            totals["prfm"] += 1

    proc.wait()
    if proc.returncode != 0:
        raise RuntimeError(proc.stderr.read())
    totals["functions"] = len(per_func)
    return totals, per_func


def print_table(name, totals, other_name=None, other=None):
    keys = [
        "functions", "insns", "loads", "stores", "sp_loads", "sp_stores",
        "fcvt", "fcvt_s_d", "fcvt_d_s", "rev", "tbl", "ror", "bl", "blr",
        "fp_prologues", "msr_fpcr", "barriers", "fma", "bsl", "div", "prfm",
    ]
    if other is None:
        print(f"=== {name} ===")
        for k in keys:
            print(f"  {k:16s}: {totals[k]:>12,}")
    else:
        print(f"=== {name} vs {other_name} ===")
        print(f"  {'metric':16s} {'base':>12s} {'new':>12s} {'delta':>12s} {'pct':>8s}")
        for k in keys:
            a, b = totals[k], other[k]
            d = b - a
            pct = (100.0 * d / a) if a else 0.0
            print(f"  {k:16s} {a:>12,} {b:>12,} {d:>+12,} {pct:>+7.2f}%")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("target")
    ap.add_argument("--compare", default="")
    ap.add_argument("--guest-only", action="store_true")
    ap.add_argument("--per-func", default="")
    args = ap.parse_args()

    t1, pf1 = audit_file(args.target, args.guest_only)
    if args.per_func:
        with open(args.per_func, "w") as f:
            json.dump(pf1, f)
    if args.compare:
        t2, _ = audit_file(args.compare, args.guest_only)
        print_table(args.target, t1, args.compare, t2)
    else:
        print_table(args.target, t1)


if __name__ == "__main__":
    main()
