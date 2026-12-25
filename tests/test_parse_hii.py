#!/usr/bin/env python3
# Copyright (c) 2026 KSLengYu
# SPDX-License-Identifier: BSD-2-Clause
"""Unit test for tools/parse_hii_xdci.py using a synthetic UEFI HII package list."""

from __future__ import annotations

import struct
import sys
import tempfile
import uuid
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))

import parse_hii_xdci as parser  # noqa: E402


def pack_guid(text: str) -> bytes:
    u = uuid.UUID(text)
    return u.bytes_le


def build_string_pkg(lang: str, strings: list[str]) -> bytes:
    hdr_size = 46 + len(lang) + 1
    body = bytearray()
    for s in strings:
        body.append(0x14)  # EFI_HII_SIBT_STRING_UCS2
        body.extend((s + "\x00").encode("utf-16-le"))
    body.append(0x00)  # EFI_HII_SIBT_END

    lang_b = lang.encode("ascii") + b"\x00"
    hdr = struct.pack("<II", hdr_size, hdr_size) + (b"\x00" * 32) + struct.pack("<H", 1) + lang_b
    pkg_body = hdr + bytes(body)
    total_len = 4 + len(pkg_body)
    return struct.pack("<I", (0x04 << 24) | total_len) + pkg_body


def build_form_pkg(varstore_guid: str) -> bytes:
    ops = bytearray()

    # FORM_SET (0x0E, scope=1)
    fs = struct.pack("<BB16sHH", 0x0E, 0x80 | 22, pack_guid("11111111-2222-3333-4444-555555555555"), 1, 0)
    ops.extend(fs)

    # VARSTORE (0x24) "PchSetup", id=1, size=0x100
    vname = b"PchSetup\x00"
    vs = struct.pack("<BB16sHH", 0x24, 22 + len(vname), pack_guid(varstore_guid), 1, 0x100) + vname
    ops.extend(vs)

    # FORM (0x01, scope=1)
    ops.extend(struct.pack("<BBHH", 0x01, 0x80 | 6, 1, 2))

    # ONE_OF (0x05, scope=1): Prompt=3 ("xDCI Support"), Help=4, QID=1, VSID=1, Offset=0x42, Flags=0, QFlags=0 (1B)
    ops.extend(struct.pack("<BBHHHHHBB", 0x05, 0x80 | 14, 3, 4, 1, 1, 0x42, 0, 0))

    # ONE_OF_OPTION (0x09): 0="Disabled", 1="Enabled"
    ops.extend(struct.pack("<BBHBBB", 0x09, 7, 5, 0, 0, 0))
    ops.extend(struct.pack("<BBHBBB", 0x09, 7, 6, 0, 0, 1))

    # END ONE_OF, END FORM, END FORM_SET
    ops.extend(struct.pack("<BB", 0x29, 2))
    ops.extend(struct.pack("<BB", 0x29, 2))
    ops.extend(struct.pack("<BB", 0x29, 2))

    total_len = 4 + len(ops)
    return struct.pack("<I", (0x02 << 24) | total_len) + bytes(ops)


def run_test() -> None:
    vs_guid = "4570b7f1-ade8-4943-8dc3-406472842384"
    str_pkg = build_string_pkg(
        "en-US",
        [
            "PCH-IO Configuration",
            "USB Configuration",
            "xDCI Support",
            "Enable USB xDCI (Device Mode) controller",
            "Disabled",
            "Enabled",
        ],
    )
    form_pkg = build_form_pkg(vs_guid)
    end_pkg = struct.pack("<I", (0xDF << 24) | 4)

    plist_body = str_pkg + form_pkg + end_pkg
    plist_hdr = struct.pack("<16sI", pack_guid("aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee"), 20 + len(plist_body))
    hii_blob = plist_hdr + plist_body

    with tempfile.TemporaryDirectory(prefix="hii_test_") as td:
        d = Path(td)
        (d / "hii.bin").write_bytes(hii_blob)
        pch_var = bytearray(0x100)
        pch_var[0x42] = 0
        (d / "var_PchSetup.bin").write_bytes(pch_var)

        matches = parser.search_questions(d, ["xdci"])
        assert len(matches) == 1, f"expected 1 match, got {len(matches)}"
        q = matches[0]
        assert q["varstore_name"] == "PchSetup", q
        assert q["varstore_guid"] == vs_guid, q
        assert q["offset"] == 0x42, q
        assert q["width"] == 1, q
        assert q["current_value"] == 0, q
        assert q["options"] == [(0, "Disabled"), (1, "Enabled")], q
        assert q["form"] == "USB Configuration", q

    print("ALL parse_hii_xdci TESTS PASSED")


if __name__ == "__main__":
    run_test()
