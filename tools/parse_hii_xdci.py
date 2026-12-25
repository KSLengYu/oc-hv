#!/usr/bin/env python3
# Copyright (c) 2026 KSLengYu
# SPDX-License-Identifier: BSD-2-Clause
"""Pure-Python UEFI HII Database parser for locating xDCI / USB Device IFR offsets.

Reads a dump directory produced by OcHvProbe.efi [E] (`hii.bin`, `vars.txt`,
`var_*.bin`) and searches forms/questions/options for matching keywords.
"""

from __future__ import annotations

import argparse
import re
import struct
import sys
from pathlib import Path
from typing import Dict, List, Optional, Tuple

EFI_HII_PACKAGE_FORMS = 0x02
EFI_HII_PACKAGE_STRINGS = 0x04
EFI_HII_PACKAGE_END = 0xDF

EFI_HII_SIBT_END = 0x00
EFI_HII_SIBT_STRING_SCSU = 0x10
EFI_HII_SIBT_STRING_SCSU_FONT = 0x11
EFI_HII_SIBT_STRINGS_SCSU = 0x12
EFI_HII_SIBT_STRINGS_SCSU_FONT = 0x13
EFI_HII_SIBT_STRING_UCS2 = 0x14
EFI_HII_SIBT_STRINGS_UCS2 = 0x15
EFI_HII_SIBT_STRING_UCS2_FONT = 0x16
EFI_HII_SIBT_STRINGS_UCS2_FONT = 0x17
EFI_HII_SIBT_DUPLICATE = 0x20
EFI_HII_SIBT_SKIP2 = 0x21
EFI_HII_SIBT_SKIP1 = 0x22
EFI_HII_SIBT_EXT1 = 0x30
EFI_HII_SIBT_EXT2 = 0x31
EFI_HII_SIBT_EXT4 = 0x32

EFI_IFR_FORM_OP = 0x01
EFI_IFR_ONE_OF_OP = 0x05
EFI_IFR_CHECKBOX_OP = 0x06
EFI_IFR_NUMERIC_OP = 0x07
EFI_IFR_ONE_OF_OPTION_OP = 0x09
EFI_IFR_FORM_SET_OP = 0x0E
EFI_IFR_VARSTORE_OP = 0x24
EFI_IFR_VARSTORE_EFI_OP = 0x26
EFI_IFR_END_OP = 0x29
EFI_IFR_FORM_MAP_OP = 0x5D

DEFAULT_KEYWORDS = [
    "xdci",
    "dual role",
    "drd",
    "otg",
    "usb device",
    "tcss",
    "dwc3",
    "xhci",
    "dbc",
    "dci",
]


def fmt_guid(raw: bytes) -> str:
    d1, d2, d3 = struct.unpack_from("<IHH", raw, 0)
    d4 = raw[8:16]
    return (
        f"{d1:08x}-{d2:04x}-{d3:04x}-"
        f"{d4[0]:02x}{d4[1]:02x}-"
        + "".join(f"{b:02x}" for b in d4[2:])
    )


def read_c_ascii(data: bytes, off: int, limit: int) -> Tuple[str, int]:
    end = data.find(b"\x00", off, limit)
    if end == -1:
        return data[off:limit].decode("ascii", errors="replace"), limit
    return data[off:end].decode("ascii", errors="replace"), end + 1


def read_c_ucs2(data: bytes, off: int, limit: int) -> Tuple[str, int]:
    pos = off
    chars: List[int] = []
    while pos + 2 <= limit:
        code = struct.unpack_from("<H", data, pos)[0]
        pos += 2
        if code == 0:
            break
        chars.append(code)
    try:
        return bytes(
            b for c in chars for b in struct.pack("<H", c)
        ).decode("utf-16-le", errors="replace"), pos
    except Exception:
        return "", pos


def parse_string_package(pkg: bytes) -> Tuple[str, Dict[int, str]]:
    if len(pkg) < 48:
        return "", {}
    _hdr_size, str_info_off = struct.unpack_from("<II", pkg, 4)
    lang, _ = read_c_ascii(pkg, 46, len(pkg))
    strings: Dict[int, str] = {}
    pos = str_info_off
    cur_id = 1
    limit = len(pkg)

    while pos < limit:
        btype = pkg[pos]
        pos += 1
        if btype == EFI_HII_SIBT_END:
            break
        if btype == EFI_HII_SIBT_STRING_UCS2:
            s, pos = read_c_ucs2(pkg, pos, limit)
            strings[cur_id] = s
            cur_id += 1
        elif btype == EFI_HII_SIBT_STRINGS_UCS2:
            if pos + 2 > limit:
                break
            cnt = struct.unpack_from("<H", pkg, pos)[0]
            pos += 2
            for _ in range(cnt):
                s, pos = read_c_ucs2(pkg, pos, limit)
                strings[cur_id] = s
                cur_id += 1
        elif btype == EFI_HII_SIBT_STRING_UCS2_FONT:
            pos += 1
            s, pos = read_c_ucs2(pkg, pos, limit)
            strings[cur_id] = s
            cur_id += 1
        elif btype == EFI_HII_SIBT_STRINGS_UCS2_FONT:
            if pos + 3 > limit:
                break
            pos += 1
            cnt = struct.unpack_from("<H", pkg, pos)[0]
            pos += 2
            for _ in range(cnt):
                s, pos = read_c_ucs2(pkg, pos, limit)
                strings[cur_id] = s
                cur_id += 1
        elif btype == EFI_HII_SIBT_DUPLICATE:
            if pos + 2 > limit:
                break
            src_id = struct.unpack_from("<H", pkg, pos)[0]
            pos += 2
            strings[cur_id] = strings.get(src_id, "")
            cur_id += 1
        elif btype == EFI_HII_SIBT_SKIP1:
            if pos + 1 > limit:
                break
            cur_id += pkg[pos]
            pos += 1
        elif btype == EFI_HII_SIBT_SKIP2:
            if pos + 2 > limit:
                break
            cur_id += struct.unpack_from("<H", pkg, pos)[0]
            pos += 2
        elif btype == EFI_HII_SIBT_STRING_SCSU:
            s, pos = read_c_ascii(pkg, pos, limit)
            strings[cur_id] = s
            cur_id += 1
        elif btype == EFI_HII_SIBT_STRING_SCSU_FONT:
            pos += 1
            s, pos = read_c_ascii(pkg, pos, limit)
            strings[cur_id] = s
            cur_id += 1
        elif btype == EFI_HII_SIBT_STRINGS_SCSU:
            if pos + 2 > limit:
                break
            cnt = struct.unpack_from("<H", pkg, pos)[0]
            pos += 2
            for _ in range(cnt):
                s, pos = read_c_ascii(pkg, pos, limit)
                strings[cur_id] = s
                cur_id += 1
        elif btype == EFI_HII_SIBT_STRINGS_SCSU_FONT:
            if pos + 3 > limit:
                break
            pos += 1
            cnt = struct.unpack_from("<H", pkg, pos)[0]
            pos += 2
            for _ in range(cnt):
                s, pos = read_c_ascii(pkg, pos, limit)
                strings[cur_id] = s
                cur_id += 1
        elif btype == EFI_HII_SIBT_EXT1:
            if pos + 2 > limit:
                break
            length = pkg[pos + 1]
            if length < 3:
                break
            pos += length - 1
        elif btype == EFI_HII_SIBT_EXT2:
            if pos + 3 > limit:
                break
            length = struct.unpack_from("<H", pkg, pos + 1)[0]
            if length < 4:
                break
            pos += length - 1
        elif btype == EFI_HII_SIBT_EXT4:
            if pos + 5 > limit:
                break
            length = struct.unpack_from("<I", pkg, pos + 1)[0]
            if length < 6:
                break
            pos += length - 1
        else:
            break

    return lang, strings


def decode_option_value(op_data: bytes, vtype: int) -> Optional[int]:
    if len(op_data) < 7:
        return None
    if vtype == 0 or vtype == 4:  # U8 or BOOLEAN
        return op_data[6]
    if vtype == 1 and len(op_data) >= 8:
        return struct.unpack_from("<H", op_data, 6)[0]
    if vtype == 2 and len(op_data) >= 10:
        return struct.unpack_from("<I", op_data, 6)[0]
    if vtype == 3 and len(op_data) >= 14:
        return struct.unpack_from("<Q", op_data, 6)[0]
    return None


def parse_form_package(
    pkg: bytes, strings: Dict[int, str], pkg_guid: str
) -> List[dict]:
    def get_str(sid: int) -> str:
        return strings.get(sid, "").strip()

    pos = 4  # skip EFI_HII_PACKAGE_HEADER
    end = len(pkg)
    varstores: Dict[int, dict] = {}
    scope_stack: List[Tuple[int, Optional[dict]]] = []
    cur_formset = ""
    cur_form = ""
    cur_question: Optional[dict] = None
    questions: List[dict] = []

    while pos + 2 <= end:
        opcode = pkg[pos]
        len_scope = pkg[pos + 1]
        length = len_scope & 0x7F
        has_scope = bool(len_scope & 0x80)
        if length < 2 or pos + length > end:
            break
        op = pkg[pos : pos + length]
        pos += length

        if opcode == EFI_IFR_FORM_SET_OP and length >= 22:
            title_id = struct.unpack_from("<H", op, 18)[0]
            cur_formset = get_str(title_id)
            if has_scope:
                scope_stack.append((opcode, None))
        elif opcode in (EFI_IFR_FORM_OP, EFI_IFR_FORM_MAP_OP) and length >= 6:
            title_id = struct.unpack_from("<H", op, 4)[0]
            cur_form = get_str(title_id)
            if has_scope:
                scope_stack.append((opcode, None))
        elif opcode == EFI_IFR_VARSTORE_OP and length >= 23:
            vguid = fmt_guid(op[2:18])
            vsid, vsize = struct.unpack_from("<HH", op, 18)
            vname, _ = read_c_ascii(op, 22, length)
            varstores[vsid] = {"name": vname, "guid": vguid, "size": vsize}
        elif opcode == EFI_IFR_VARSTORE_EFI_OP and length >= 27:
            vsid = struct.unpack_from("<H", op, 2)[0]
            vguid = fmt_guid(op[4:20])
            _attr, vsize = struct.unpack_from("<IH", op, 20)
            vname, _ = read_c_ascii(op, 26, length)
            varstores[vsid] = {"name": vname, "guid": vguid, "size": vsize}
        elif opcode in (EFI_IFR_ONE_OF_OP, EFI_IFR_CHECKBOX_OP, EFI_IFR_NUMERIC_OP) and length >= 13:
            prompt_id, help_id, _qid, vsid, voff, _flags = struct.unpack_from("<HHHHHB", op, 2)
            width = 1
            if opcode in (EFI_IFR_ONE_OF_OP, EFI_IFR_NUMERIC_OP) and length >= 14:
                width = 1 << (op[13] & 0x03)
            vs = varstores.get(vsid, {"name": f"varstore_{vsid}", "guid": pkg_guid, "size": 0})
            qtype = (
                "OneOf" if opcode == EFI_IFR_ONE_OF_OP
                else ("CheckBox" if opcode == EFI_IFR_CHECKBOX_OP else "Numeric")
            )
            q = {
                "type": qtype,
                "formset": cur_formset,
                "form": cur_form,
                "prompt": get_str(prompt_id),
                "help": get_str(help_id),
                "varstore_name": vs["name"],
                "varstore_guid": vs["guid"],
                "varstore_size": vs["size"],
                "offset": voff,
                "width": width,
                "options": [],
            }
            questions.append(q)
            if has_scope:
                scope_stack.append((opcode, q))
                cur_question = q
        elif opcode == EFI_IFR_ONE_OF_OPTION_OP and length >= 7 and cur_question is not None:
            opt_sid = struct.unpack_from("<H", op, 2)[0]
            vtype = op[5]
            val = decode_option_value(op, vtype)
            cur_question["options"].append((val, get_str(opt_sid)))
            if has_scope:
                scope_stack.append((opcode, None))
        elif opcode == EFI_IFR_END_OP:
            if scope_stack:
                popped_op, _popped_q = scope_stack.pop()
                if popped_op in (EFI_IFR_ONE_OF_OP, EFI_IFR_CHECKBOX_OP, EFI_IFR_NUMERIC_OP):
                    cur_question = None
                    for sop, sq in reversed(scope_stack):
                        if sop in (EFI_IFR_ONE_OF_OP, EFI_IFR_CHECKBOX_OP, EFI_IFR_NUMERIC_OP):
                            cur_question = sq
                            break
        elif has_scope:
            scope_stack.append((opcode, None))

    return questions


def parse_hii_blob(data: bytes) -> List[dict]:
    pos = 0
    total = len(data)
    all_questions: List[dict] = []

    while pos + 20 <= total:
        pkg_list_guid = fmt_guid(data[pos : pos + 16])
        pkg_list_len = struct.unpack_from("<I", data, pos + 16)[0]
        if pkg_list_len < 20 or pos + pkg_list_len > total:
            break
        plist = data[pos : pos + pkg_list_len]
        pos += pkg_list_len

        chosen_lang = ""
        chosen_strings: Dict[int, str] = {}
        form_pkgs: List[bytes] = []

        p = 20
        while p + 4 <= len(plist):
            len_type = struct.unpack_from("<I", plist, p)[0]
            plen = len_type & 0x00FFFFFF
            ptype = (len_type >> 24) & 0xFF
            if plen < 4 or p + plen > len(plist):
                break
            pkg = plist[p : p + plen]
            p += plen
            if ptype == EFI_HII_PACKAGE_END:
                break
            if ptype == EFI_HII_PACKAGE_STRINGS:
                lang, stab = parse_string_package(pkg)
                if not chosen_strings or lang.lower().startswith("en"):
                    chosen_lang = lang
                    chosen_strings = stab
            elif ptype == EFI_HII_PACKAGE_FORMS:
                form_pkgs.append(pkg)

        _ = chosen_lang
        for fpkg in form_pkgs:
            all_questions.extend(parse_form_package(fpkg, chosen_strings, pkg_list_guid))

    return all_questions


def sanitize_var_name(name: str) -> str:
    return re.sub(r"[^A-Za-z0-9_-]", "_", name)


def load_var_blobs(dump_dir: Path) -> Dict[str, bytes]:
    blobs: Dict[str, bytes] = {}
    for p in dump_dir.glob("var_*.bin"):
        key = p.name[4:-4].lower()
        blobs[key] = p.read_bytes()
    return blobs


def read_current_value(blobs: Dict[str, bytes], var_name: str, offset: int, width: int) -> Optional[int]:
    blob = blobs.get(sanitize_var_name(var_name).lower())
    if blob is None or offset + width > len(blob):
        return None
    if width == 1:
        return blob[offset]
    if width == 2:
        return struct.unpack_from("<H", blob, offset)[0]
    if width == 4:
        return struct.unpack_from("<I", blob, offset)[0]
    if width == 8:
        return struct.unpack_from("<Q", blob, offset)[0]
    return None


def search_questions(
    dump_dir: Path, keywords: List[str]
) -> List[dict]:
    hii_path = dump_dir / "hii.bin"
    if not hii_path.is_file():
        raise FileNotFoundError(f"Missing {hii_path}")
    blobs = load_var_blobs(dump_dir)
    questions = parse_hii_blob(hii_path.read_bytes())
    kws = [k.lower() for k in keywords]
    matches: List[dict] = []
    for q in questions:
        hay = " ".join([q["formset"], q["form"], q["prompt"], q["help"], q["varstore_name"]]).lower()
        if any(k in hay for k in kws):
            q = dict(q)
            q["current_value"] = read_current_value(blobs, q["varstore_name"], q["offset"], q["width"])
            matches.append(q)
    return matches


def main() -> int:
    ap = argparse.ArgumentParser(description="Search UEFI HII dump for xDCI / USB Device IFR offsets")
    ap.add_argument("dump_dir", help="Path to ochv_dump directory (e.g. /Volumes/1401/ochv_dump)")
    ap.add_argument(
        "--keyword",
        action="append",
        dest="keywords",
        help="Keyword to match (repeatable; defaults to xdci/dual role/drd/otg/usb device/tcss/dwc3/xhci/dbc/dci)",
    )
    args = ap.parse_args()

    dump_dir = Path(args.dump_dir)
    kws = args.keywords if args.keywords else DEFAULT_KEYWORDS
    matches = search_questions(dump_dir, kws)

    print(f"Found {len(matches)} matching IFR questions in {dump_dir / 'hii.bin'}:")
    for q in matches:
        cur = q["current_value"]
        cur_str = f"0x{cur:x} ({cur})" if cur is not None else "n/a"
        print(
            f"\n[{q['type']}] {q['prompt']!r}  "
            f"(FormSet={q['formset']!r} / Form={q['form']!r})"
        )
        if q["help"]:
            print(f"  Help:     {q['help']}")
        print(
            f"  VarStore: {q['varstore_name']}  GUID={q['varstore_guid']}  "
            f"Offset=0x{q['offset']:x}  Width={q['width']}B  Current={cur_str}"
        )
        if q["options"]:
            opts = ", ".join(
                f"{('0x%x' % v) if v is not None else '?'}={lbl!r}" for v, lbl in q["options"]
            )
            print(f"  Options:  {opts}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
