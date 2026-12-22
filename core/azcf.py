"""Self-contained GRAVITECH3 v6.02 AZCF (.cfgpack / .addpack) lossless reader & writer.

Verified against Graviteam Tactics: Mius-Front binary files (data/paths.cfgpack,
desc.addpack, tabs.flatdata configs). Zero external dependencies.
"""
from __future__ import annotations

import struct
from pathlib import Path
from typing import Any

# Cell type codes (offset +16 of each 32-byte cell)
FMT_TO_CTYPE = {"f": 0, "v": 1, "s": 2, "i": 3, "u": 4, "b": 5, "a": 6}


def grav_hash_str(s: str, cap: int) -> int:
    """Compute Graviteam open-addressed string hash matching GRAVITECH3 engine."""
    h = 0
    a = 0x7E9F
    for ch in s.encode("cp1251", errors="replace"):
        c = ch if ch < 128 else ch - 256
        h = ((a * h + c) & 0xFFFFFFFF) % cap
        a = ((a * 0x6A2F) & 0xFFFFFFFF) % (cap - 1)
    return h


def build_hash_table(keys_and_hashes: list[tuple[int, int]], cap: int) -> bytes:
    """Build Graviteam open-addressed hash table of `cap` 8-byte (u32 tag, u32 idx) buckets."""
    buckets = [(0, 0)] * cap
    for idx, h in keys_and_hashes:
        slot = h % cap
        for _ in range(cap):
            if buckets[slot][0] == 0:
                buckets[slot] = (0x80000000 | h, idx)
                break
            slot = (slot + 1) % cap
        else:
            raise RuntimeError("AZCF hash table overflow")
    out = bytearray()
    for a, b in buckets:
        out += struct.pack("<II", a, b)
    return bytes(out)


def next_pow2(n: int, min_cap: int = 16) -> int:
    c = min_cap
    while c < n * 2:
        c *= 2
    return c


def _read_cstr(data: bytes, off: int) -> str:
    if off <= 0 or off >= len(data):
        return ""
    end = data.find(b"\0", off)
    if end == -1:
        end = len(data)
    return data[off:end].decode("cp1251", errors="replace")


def _decode_cell(data: bytes, off: int, fmt_ch: str) -> Any:
    c = data[off : off + 32]
    v0, v1, v2, v3, ctype = struct.unpack_from("<5I", c, 0)
    if fmt_ch == "s":
        return _read_cstr(data, v1)
    if fmt_ch == "u":
        return v0
    if fmt_ch == "i":
        return struct.unpack("<i", c[0:4])[0]
    if fmt_ch == "b":
        return bool(v0)
    if fmt_ch == "f":
        return struct.unpack("<f", c[0:4])[0]
    if fmt_ch == "v":
        return list(struct.unpack("<4f", c[0:16]))
    if fmt_ch == "a":
        return [v0, v1, v2, v3]
    raise ValueError(f"Unknown AZCF fmt char {fmt_ch!r} (ctype={ctype})")


def parse_azcf(data: bytes) -> dict[str, Any]:
    """Parse a binary GRAVITECH3 AZCF document (.cfgpack / .addpack)."""
    if len(data) < 0x40:
        raise ValueError("File too small to be AZCF")
    magic, nblocks, blk_off, _root_hcap, _root_hoff = struct.unpack_from("<4sIIII", data, 0)
    if magic != b"AZCF":
        raise ValueError(f"Not an AZCF file (magic={magic!r})")
    doc_name = data[32:64].split(b"\0", 1)[0].decode("cp1251", errors="replace")
    blocks: list[dict[str, Any]] = []
    for i in range(nblocks):
        bo = blk_off + i * 0x80
        b = data[bo : bo + 0x80]
        bname = b[:32].split(b"\0", 1)[0].decode("cp1251", errors="replace")
        (
            btype,
            ncols,
            nrows,
            fmt_off,
            rec_off,
            pool_off,
            nsub,
            _kv_hcap,
            _kv_hoff,
            _ch_hcap,
            _ch_hoff,
        ) = struct.unpack_from("<11I", b, 32)
        fmt = _read_cstr(data, fmt_off) if fmt_off else ""
        children = list(struct.unpack_from(f"<{nsub}I", data, pool_off)) if nsub > 0 else []
        blk: dict[str, Any] = {
            "idx": i,
            "name": bname,
            "type": btype,
            "ncols": ncols,
            "nrows": nrows,
            "fmt": fmt,
            "children": children,
        }
        if btype == 1 and nrows > 0:
            kv = []
            for r in range(nrows):
                ro = rec_off + r * 64
                key = data[ro + 32 : ro + 64].split(b"\0", 1)[0].decode("cp1251", errors="replace")
                ch = fmt[r]
                kv.append((key, ch, _decode_cell(data, ro, ch)))
            blk["kv"] = kv
        elif btype == 2 and nrows > 0:
            rows = []
            for r in range(nrows):
                row = []
                for col in range(ncols):
                    co = rec_off + (r * ncols + col) * 32
                    row.append(_decode_cell(data, co, fmt[col]))
                rows.append(row)
            blk["rows"] = rows
        blocks.append(blk)
    return {"name": doc_name, "blocks": blocks}


def _align16(n: int) -> int:
    return (n + 15) & ~15


def write_azcf(doc: dict[str, Any]) -> bytes:
    """Serialize a parsed AZCF dict back into exact GRAVITECH3 binary format."""
    blocks = doc["blocks"]
    nblocks = len(blocks)
    blk_off = 0x40

    str_pool = bytearray()
    str_cache: dict[bytes, int] = {}

    def alloc_str(s: str) -> tuple[int, int]:
        b = s.encode("cp1251", errors="replace")
        if b in str_cache:
            return len(b), str_cache[b]
        off = len(str_pool)
        str_pool.extend(b + b"\0")
        str_cache[b] = off
        return len(b), off

    alloc_str("")

    cur = blk_off + nblocks * 0x80
    rec_offs: list[int] = []
    for blk in blocks:
        cur = _align16(cur)
        rec_offs.append(cur)
        btype = blk["type"]
        if btype == 1:
            kv = blk.get("kv", [])
            blk["nrows"] = len(kv)
            blk["ncols"] = 1 if kv else 0
            blk["fmt"] = "".join(ch for _, ch, _ in kv)
            cur += len(kv) * 64
        elif btype == 2:
            rows = blk.get("rows", [])
            blk["nrows"] = len(rows)
            blk["ncols"] = len(blk["fmt"])
            cur += len(rows) * blk["ncols"] * 32

    hash_buf = bytearray()
    hash_base = _align16(cur)

    kv_hash_info: list[tuple[int, int]] = [(0, 0)] * nblocks
    ch_hash_info: list[tuple[int, int]] = [(0, 0)] * nblocks

    for i, blk in enumerate(blocks):
        if blk["type"] == 1 and len(blk.get("kv", [])) >= 4:
            keys = [k for k, _, _ in blk["kv"]]
            cap = next_pow2(len(keys), min_cap=16)
            kh = [(idx, grav_hash_str(k, cap)) for idx, k in enumerate(keys)]
            ht = build_hash_table(kh, cap)
            kv_hash_info[i] = (cap, hash_base + len(hash_buf))
            hash_buf += ht
        children = blk.get("children", [])
        if len(children) >= 4:
            cap = next_pow2(len(children), min_cap=16)
            kh = [(ci, grav_hash_str(blocks[ci]["name"], cap)) for ci in children]
            ht = build_hash_table(kh, cap)
            ch_hash_info[i] = (cap, hash_base + len(hash_buf))
            hash_buf += ht

    children_base = _align16(hash_base + len(hash_buf))
    children_buf = bytearray()
    pool_offs: list[int] = []
    for blk in blocks:
        ch = blk.get("children", [])
        if ch:
            pool_offs.append(children_base + len(children_buf))
            for ci in ch:
                children_buf += struct.pack("<I", ci)
        else:
            pool_offs.append(children_base)

    str_base = _align16(children_base + len(children_buf))
    fmt_rel_offs: list[int] = []
    for blk in blocks:
        _, roff = alloc_str(blk.get("fmt", ""))
        fmt_rel_offs.append(roff)

    def encode_cell(val: Any, ch: str) -> bytes:
        ctype = FMT_TO_CTYPE[ch]
        if ch == "s":
            slen, roff = alloc_str(val or "")
            return struct.pack("<8I", slen, str_base + roff, 0, 0, ctype, 0, 0, 0)
        if ch == "u":
            return struct.pack("<8I", int(val) & 0xFFFFFFFF, 0, 0, 0, ctype, 0, 0, 0)
        if ch == "i":
            return struct.pack("<i7I", int(val), 0, 0, 0, ctype, 0, 0, 0)
        if ch == "b":
            return struct.pack("<8I", 1 if val else 0, 0, 0, 0, ctype, 0, 0, 0)
        if ch == "f":
            return struct.pack("<f7I", float(val), 0, 0, 0, ctype, 0, 0, 0)
        if ch == "v":
            v = list(val) + [0.0] * (4 - len(val))
            return struct.pack("<4f4I", float(v[0]), float(v[1]), float(v[2]), float(v[3]), ctype, 0, 0, 0)
        if ch == "a":
            a = list(val) + [0] * (4 - len(val))
            return struct.pack(
                "<8I",
                int(a[0]) & 0xFFFFFFFF,
                int(a[1]) & 0xFFFFFFFF,
                int(a[2]) & 0xFFFFFFFF,
                int(a[3]) & 0xFFFFFFFF,
                ctype,
                0,
                0,
                0,
            )
        raise ValueError(f"Unsupported AZCF fmt char: {ch!r}")

    rec_blobs: list[bytes] = []
    for blk in blocks:
        btype = blk["type"]
        buf = bytearray()
        if btype == 1:
            for k, ch, val in blk.get("kv", []):
                buf += encode_cell(val, ch)
                buf += k.encode("cp1251", errors="replace")[:31].ljust(32, b"\0")
        elif btype == 2:
            fmt = blk["fmt"]
            for row in blk.get("rows", []):
                for col, ch in enumerate(fmt):
                    buf += encode_cell(row[col], ch)
        rec_blobs.append(bytes(buf))

    out = bytearray()
    root_ch_cap, root_ch_off = ch_hash_info[0]
    hdr = bytearray(0x40)
    hdr[0:4] = b"AZCF"
    struct.pack_into("<4I", hdr, 4, nblocks, blk_off, root_ch_cap, root_ch_off)
    hdr[32:64] = doc["name"].encode("cp1251", errors="replace")[:31].ljust(32, b"\0")
    out += hdr

    for i, blk in enumerate(blocks):
        bh = bytearray(0x80)
        bh[0:32] = blk["name"].encode("cp1251", errors="replace")[:31].ljust(32, b"\0")
        kv_cap, kv_off = kv_hash_info[i]
        ch_cap, ch_off = ch_hash_info[i]
        struct.pack_into(
            "<11I",
            bh,
            32,
            blk["type"],
            blk["ncols"],
            blk["nrows"],
            str_base + fmt_rel_offs[i],
            rec_offs[i],
            pool_offs[i],
            len(blk.get("children", [])),
            kv_cap,
            kv_off,
            ch_cap,
            ch_off,
        )
        out += bh

    for i, blob in enumerate(rec_blobs):
        pad = rec_offs[i] - len(out)
        if pad > 0:
            out += b"\0" * pad
        out += blob

    if hash_base > len(out):
        out += b"\0" * (hash_base - len(out))
    out += hash_buf

    if children_base > len(out):
        out += b"\0" * (children_base - len(out))
    out += children_buf

    if str_base > len(out):
        out += b"\0" * (str_base - len(out))
    out += str_pool

    return bytes(out)


def read_desc_addpack(path: Path) -> dict[str, Any]:
    """Read human-readable metadata from an addon's desc.addpack file."""
    info: dict[str, Any] = {
        "name": "",
        "authors": "",
        "version": "",
        "path_id": "",
        "is_official": False,
    }
    try:
        doc = parse_azcf(path.read_bytes())
    except Exception:
        return info

    for blk in doc.get("blocks", []):
        bname = blk.get("name", "")
        kv = {k: v for k, _, v in blk.get("kv", [])}
        if bname == "i_updater:updater":
            info["path_id"] = str(kv.get("path", "") or "").strip()
            authors = str(kv.get("authors", "") or "").strip()
            info["authors"] = authors
            if "graviteam" in authors.lower():
                info["is_official"] = True
            ver = kv.get("version")
            if isinstance(ver, int) and ver > 0:
                info["version"] = f"v{ver // 100}.{ver % 100:02d}"
            desc = str(kv.get("desc", "") or "").strip()
            if desc and not info["name"]:
                info["name"] = desc
        elif bname in ("loc_def", "loc_eng"):
            desc = str(kv.get("desc", "") or "").strip()
            if desc:
                info["name"] = desc
        elif bname == "loc_rus" and not info["name"]:
            desc = str(kv.get("desc", "") or "").strip()
            if desc:
                info["name"] = desc
    return info


def get_objman_rows(doc: dict[str, Any]) -> list[list[Any]]:
    """Return the i_objman:objman [path, priority] rows list from a paths.cfgpack doc."""
    for blk in doc.get("blocks", []):
        if blk.get("name") == "i_objman:objman" and blk.get("type") == 2:
            return blk.setdefault("rows", [])
    raise ValueError("paths.cfgpack missing i_objman:objman table block")
