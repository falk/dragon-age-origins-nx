"""Shared parsing and utility helpers for Switch post-codegen optimization passes."""
from __future__ import annotations

import json
import pathlib
import re
import struct
from typing import Dict, List, Set, Tuple

FUNC_IMPL_RE = re.compile(r"^PPC_FUNC_IMPL\(__imp__([A-Za-z0-9_]+)\)\s*\{", re.M)
WEAK_DECL_RE = re.compile(r"^__attribute__\(\(alias\(\"__imp__([A-Za-z0-9_]+)\"\)\)\)\s+PPC_WEAK_FUNC\(([A-Za-z0-9_]+)\);", re.M)
LABEL_RE = re.compile(r"^(loc_[0-9A-F]+):\s*$")
GOTO_RE = re.compile(r"\bgoto (loc_[0-9A-F]+);")
CALL_ANY_RE = re.compile(
    r"(?<![\w])(?:__imp__)?sub_[0-9A-F]{8}\(ctx, base\)"
    r"|PPC_CALL_INDIRECT_FUNC\("
    r"|__imp__\w+\(ctx, base\)"
    r"|DAO_INLINE_MEM(?:CPY|SET)\("
    r"|setjmp\("
    r"|longjmp\("
)
DIRECT_CALL_RE = re.compile(r"(?<![\w])(?:__imp__)?(sub_[0-9A-F]{8})\(ctx, base\)")

# Strip C/C++ comments before scanning runtime sources for hooked guest functions.
C_COMMENT_RE = re.compile(r"//[^\n]*|/\*.*?\*/", re.S)
HOOK_MACRO_RE = re.compile(
    r"\b(?:GAME_HOOK|GAME_HOOK_ONE|PPC_FUNC_IMPL)\s*\(([^)]+)\)"
)
SUB_NAME_RE = re.compile(r"\b(?:__imp__)?(sub_[0-9A-F]{8})\b")


def write_if_changed(path: pathlib.Path, text: str) -> bool:
    if path.exists() and path.read_text(encoding="utf-8") == text:
        return False
    path.write_text(text, encoding="utf-8")
    return True


def find_hooked_functions(repo_root: pathlib.Path, prefix: str = "") -> Set[str]:
    """Return all guest sub_XXXXXXXX names hooked or implemented in runtime C/C++ sources.

    When prefix is non-empty (e.g. 'tu6'), matches '<prefix>_sub_XXXXXXXX' hooks and
    returns their unprefixed 'sub_XXXXXXXX' names (post_codegen runs before prefix_symbols.py).
    """
    if prefix:
        sub_re = re.compile(rf"\b(?:__imp__)?{re.escape(prefix)}_(sub_[0-9A-F]{{8}})\b")
    else:
        sub_re = re.compile(r"(?<![A-Za-z0-9_])(?:__imp__)?(sub_[0-9A-F]{8})\b")
    hooked: Set[str] = set()
    for folder in ("DAORecomp", "DAORecompLib", "switch"):
        base = repo_root / folder
        if not base.exists():
            continue
        for path in base.rglob("*"):
            if path.suffix not in (".cpp", ".c", ".h", ".hpp", ".inl") or not path.is_file():
                continue
            # Skip generated probe stubs or backup dirs if any
            if "probe" in path.parts:
                continue
            raw = path.read_text(encoding="utf-8", errors="replace")
            code = C_COMMENT_RE.sub("", raw)
            for m in HOOK_MACRO_RE.finditer(code):
                for name in sub_re.findall(m.group(1)):
                    hooked.add(name)
    return hooked


def split_functions(text: str) -> Tuple[str, List[Tuple[str, str]]]:
    """Split a ppc_recomp.*.cpp file into (header, [(func_name, full_chunk), ...]).

    Each chunk begins at the __attribute__((alias(...))) line (or PPC_FUNC_IMPL line)
    and ends right before the next function's alias/impl line.
    """
    # Find all function starts: prefer the alias line right before PPC_FUNC_IMPL
    matches = list(FUNC_IMPL_RE.finditer(text))
    if not matches:
        return text, []
    starts: List[Tuple[int, str]] = []
    for m in matches:
        pos = m.start()
        # Check if previous line is the __attribute__((alias(...))) declaration
        prev_nl = text.rfind("\n", 0, pos - 1) if pos > 0 else -1
        line_start = prev_nl + 1
        prev_line = text[line_start:pos]
        if prev_line.startswith("__attribute__((alias("):
            starts.append((line_start, m.group(1)))
        else:
            starts.append((pos, m.group(1)))

    header = text[: starts[0][0]]
    chunks: List[Tuple[str, str]] = []
    for i, (pos, name) in enumerate(starts):
        end = starts[i + 1][0] if i + 1 < len(starts) else len(text)
        chunks.append((name, text[pos:end]))
    return header, chunks


class RoImage:
    """Read-only view of decrypted Xbox 360 XEX immutable sections (.rdata, BINKCONS)."""

    def __init__(self, bin_path: pathlib.Path, json_path: pathlib.Path):
        self.data = bin_path.read_bytes()
        meta = json.loads(json_path.read_text(encoding="utf-8"))
        self.base: int = int(meta["base"])
        self.size: int = int(meta["size"])
        self.imports: Set[int] = set(int(a) for a in meta["import_addrs"])
        self.ro_ranges: List[Tuple[int, int]] = []
        for s in meta["sections"]:
            if s["ro"] and s["name"] in (".rdata", "BINKCONS"):
                va = int(s["va"])
                sz = min(int(s["size"]), int(s["raw_size"]))
                self.ro_ranges.append((va, va + sz))

    def is_ro(self, addr: int, nbytes: int) -> bool:
        if nbytes <= 0:
            return False
        end = addr + nbytes
        if not any(lo <= addr and end <= hi for lo, hi in self.ro_ranges):
            return False
        for a in range(addr & ~3, end, 4):
            if a in self.imports:
                return False
        return True

    def read_u8(self, addr: int) -> int:
        return self.data[addr - self.base]

    def read_u16_be(self, addr: int) -> int:
        return struct.unpack_from(">H", self.data, addr - self.base)[0]

    def read_u32_be(self, addr: int) -> int:
        return struct.unpack_from(">I", self.data, addr - self.base)[0]

    def read_u64_be(self, addr: int) -> int:
        return struct.unpack_from(">Q", self.data, addr - self.base)[0]

    def read_f32_be(self, addr: int) -> Tuple[int, float]:
        bits = self.read_u32_be(addr)
        val = struct.unpack(">f", self.data[addr - self.base : addr - self.base + 4])[0]
        return bits, val

    def read_f64_be(self, addr: int) -> Tuple[int, float]:
        bits = self.read_u64_be(addr)
        val = struct.unpack(">d", self.data[addr - self.base : addr - self.base + 8])[0]
        return bits, val
