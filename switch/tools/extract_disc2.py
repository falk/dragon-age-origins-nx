#!/usr/bin/env python3
"""Extract Dragon Age: Origins Ultimate Edition Disc 2 (or STFS packages / default.xexp).

Extracts:
  - Title Update 6 or 7 -> <out>/title_update/default.xexp
  - DLC packages        -> <out>/userdata/content/454108C0/00000002/<CONTENT_ID>/
                           + <CONTENT_ID>.name (256-byte big-endian UTF-16 display name)

Usage:
    python3 -I switch/tools/extract_disc2.py <disc2.iso | stfs_dir | stfs_file | default.xexp> <out_dir>
"""
from __future__ import annotations

import hashlib
import pathlib
import shutil
import struct
import sys
import tempfile

REPO = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / "scripts"))
sys.path.insert(0, str(REPO))

import stfs  # noqa: E402
import xiso  # noqa: E402
from installer import deps  # noqa: E402

PACKAGE_EXTS = {"", ".bin", ".pkg", ".stfs", ".con", ".live", ".pirs"}
DISPLAY_NAME_BYTES = 256


def file_sha1(path: pathlib.Path) -> str:
    h = hashlib.sha1()
    with open(path, "rb") as f:
        while chunk := f.read(1 << 20):
            h.update(chunk)
    return h.hexdigest().lower()


def is_stfs_file(path: pathlib.Path) -> bool:
    try:
        with open(path, "rb") as f:
            return f.read(4) in stfs.MAGICS
    except OSError:
        return False


def read_stfs_meta(path: pathlib.Path) -> tuple[str, bytes]:
    """Return (40-char uppercase contentId, 256-byte big-endian UTF-16 displayName)."""
    with open(path, "rb") as f:
        h = f.read(0x491)
    content_id = h[0x32C : 0x32C + 20].hex().upper()
    raw_name = h[0x411 : 0x411 + 0x80]
    buf = bytearray(DISPLAY_NAME_BYTES)
    # Copy UTF-16BE characters up to first NUL, leaving at least one NUL terminator.
    for i in range(0, min(len(raw_name), DISPLAY_NAME_BYTES - 2), 2):
        ch = (raw_name[i] << 8) | raw_name[i + 1]
        if ch == 0:
            break
        buf[i] = raw_name[i]
        buf[i + 1] = raw_name[i + 1]
    return content_id, bytes(buf)


def install_stfs_package(pkg_path: pathlib.Path, out_dir: pathlib.Path, state: dict) -> None:
    try:
        with stfs.Package(str(pkg_path)) as pkg:
            if pkg.title_id != deps.GAME_TITLE_ID:
                return
            if pkg.content_type == stfs.CONTENT_INSTALLER:
                if pkg.media_id != deps.GAME_MEDIA_ID:
                    print(f"  skip TU {pkg_path.name}: media ID {pkg.media_id:08X} != {deps.GAME_MEDIA_ID:08X}")
                    return
                with tempfile.TemporaryDirectory(prefix="dao_tu_") as td:
                    tmp = pathlib.Path(td) / "tu"
                    pkg.extract(str(tmp))
                    xexp = tmp / "default.xexp"
                    if not xexp.is_file():
                        return
                    sha = file_sha1(xexp)
                    tu_num = deps.TU_XEXP_SHA1S.get(sha, 0)
                    if not tu_num:
                        print(f"  skip TU {pkg_path.name}: unsupported default.xexp SHA-1 {sha}")
                        return
                    if tu_num <= state["tu_num"]:
                        return
                    dest = out_dir / "title_update"
                    if dest.exists():
                        shutil.rmtree(dest)
                    shutil.copytree(tmp, dest)
                    state["tu_num"] = tu_num
                    print(f"  installed Title Update {tu_num} ({pkg.display_name or pkg_path.name})")
            elif pkg.content_type == stfs.CONTENT_MARKETPLACE:
                content_id, display_be = read_stfs_meta(pkg_path)
                dlc_root = out_dir / "userdata" / "content" / f"{deps.GAME_TITLE_ID:08X}" / f"{stfs.CONTENT_MARKETPLACE:08X}"
                dlc_root.mkdir(parents=True, exist_ok=True)
                target = dlc_root / content_id
                name_file = dlc_root / f"{content_id}.name"
                if target.is_dir() and name_file.is_file():
                    state["dlc"].append((content_id, pkg.display_name or content_id))
                    print(f"  kept DLC: {pkg.display_name or content_id} ({content_id})")
                    return
                if target.exists():
                    shutil.rmtree(target)
                pkg.extract(str(target))
                name_file.write_bytes(display_be)
                state["dlc"].append((content_id, pkg.display_name or content_id))
                print(f"  installed DLC: {pkg.display_name or content_id} ({content_id})")
    except stfs.Error as exc:
        print(f"  skip {pkg_path.name}: {exc}")


def collect_packages_from_iso(iso_path: pathlib.Path, scratch: pathlib.Path) -> list[pathlib.Path]:
    with open(iso_path, "rb") as f:
        base, entries = xiso.read_entries(f)
        candidates = []
        for rel, is_dir, sector, size in entries:
            if is_dir or size < 0x1800:
                continue
            ext = pathlib.Path(rel).suffix.lower()
            if ext not in PACKAGE_EXTS:
                continue
            f.seek(base + sector * xiso.SECTOR)
            if f.read(4) in stfs.MAGICS:
                candidates.append(rel)
    if not candidates:
        return []
    print(f"Found {len(candidates)} STFS package(s) in {iso_path.name}")
    iso_out = scratch / "iso_pkgs"
    xiso.extract(str(iso_path), str(iso_out), set(candidates))
    return [iso_out / pathlib.Path(*rel.split("/")) for rel in sorted(candidates)]


def main() -> int:
    if len(sys.argv) != 3:
        print("usage: extract_disc2.py <disc2.iso | stfs_dir | stfs_file | default.xexp> <out_dir>", file=sys.stderr)
        return 2

    src = pathlib.Path(sys.argv[1]).resolve()
    out_dir = pathlib.Path(sys.argv[2]).resolve()
    out_dir.mkdir(parents=True, exist_ok=True)

    existing_xexp = out_dir / "title_update" / "default.xexp"
    existing_tu = deps.TU_XEXP_SHA1S.get(file_sha1(existing_xexp), 0) if existing_xexp.is_file() else 0
    state = {"tu_num": existing_tu, "dlc": []}

    # Direct raw default.xexp
    if src.is_file() and src.suffix.lower() == ".xexp":
        sha = file_sha1(src)
        tu_num = deps.TU_XEXP_SHA1S.get(sha, 0)
        if not tu_num:
            print(f"Warning: {src.name} SHA-1 {sha} is not recognized TU6/TU7.", file=sys.stderr)
        dest = out_dir / "title_update"
        dest.mkdir(parents=True, exist_ok=True)
        shutil.copy2(src, dest / "default.xexp")
        print(f"Copied Title Update {tu_num or '?'} -> {dest / 'default.xexp'}")
        return 0

    with tempfile.TemporaryDirectory(prefix="dao_disc2_") as td:
        scratch = pathlib.Path(td)
        pkgs: list[pathlib.Path] = []
        if src.is_file():
            if src.suffix.lower() == ".iso":
                pkgs = collect_packages_from_iso(src, scratch)
            elif is_stfs_file(src):
                pkgs = [src]
            else:
                print(f"Unsupported Disc 2 / title update input: {src}", file=sys.stderr)
                return 1
        elif src.is_dir():
            for p in sorted(src.rglob("*")):
                if p.is_file() and p.suffix.lower() == ".xexp" and p.name.lower() == "default.xexp":
                    dest = out_dir / "title_update"
                    dest.mkdir(parents=True, exist_ok=True)
                    shutil.copy2(p, dest / "default.xexp")
                    state["tu_num"] = deps.TU_XEXP_SHA1S.get(file_sha1(p), 6)
                    print(f"  copied Title Update {state['tu_num']} from {p}")
                elif p.is_file() and p.suffix.lower() in PACKAGE_EXTS and is_stfs_file(p):
                    pkgs.append(p)
        else:
            print(f"Input not found: {src}", file=sys.stderr)
            return 1

        for pkg in pkgs:
            install_stfs_package(pkg, out_dir, state)

    print(f"Disc 2 summary: TU={state['tu_num'] or 'none'}, DLC={len(state['dlc'])}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
