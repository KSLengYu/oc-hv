#!/usr/bin/env python3
# Copyright (c) 2026 KSLengYu
# SPDX-License-Identifier: BSD-2-Clause
"""Host CLI for OC-HV over USB-NCM/Wi-Fi HTTP and USB 3.x xHCI DbC.

Matches binary framing defined in include/protocol.h.
Requires: brew install libusb && pip3 install pyusb
"""

from __future__ import annotations

import argparse
import os
import struct
import subprocess
import sys
import time
import urllib.request
from typing import Optional, Tuple

OCHV_USB_VID = 0x1D6B
OCHV_USB_PID = 0x0011
OCHV_MAGIC = 0x5648434F  # "OCHV" LE
OCHV_PROTO_VER = 1

OCHV_CMD_PING = 0x01
OCHV_CMD_GET_INFO = 0x02
OCHV_CMD_DUMP_CPUS = 0x03
OCHV_CMD_REBOOT_WARM = 0x10
OCHV_CMD_REBOOT_COLD = 0x11
OCHV_CMD_REBOOT_ACPI = 0x12

OCHV_RSP_ACK = 0x80
OCHV_RSP_PONG = 0x81
OCHV_RSP_INFO = 0x82
OCHV_RSP_DUMP_CPUS = 0x83
OCHV_RSP_ERR = 0xFF

INFO_FLAGS = (
    (1 << 0, "VMX_MISMATCH"),
    (1 << 1, "TXHC_HAS_DBC"),
    (1 << 2, "PCH_HAS_DBC"),
    (1 << 3, "TCO_FOUND"),
    (1 << 4, "TCO_LOCKED"),
    (1 << 5, "ACPI_RESET_OK"),
)

HDR_FMT = "<IBBHI"
HDR_SIZE = struct.calcsize(HDR_FMT)
PONG_FMT = "<BBHIQQ"
INFO_FMT = "<BBBBIQQQQQIIIIQBBH"
ACK_FMT = "<BBH"
DUMP_HDR_FMT = "<BBBBI"
CPU_SNAP_FMT = "<BBBBIQQQQII"

assert HDR_SIZE == 12
assert struct.calcsize(PONG_FMT) == 24
assert struct.calcsize(INFO_FMT) == 76
assert struct.calcsize(ACK_FMT) == 4
assert struct.calcsize(DUMP_HDR_FMT) == 8
assert struct.calcsize(CPU_SNAP_FMT) == 48


def _load_pyusb():
    try:
        import usb.core  # type: ignore
        import usb.util  # type: ignore
        return usb.core, usb.util
    except ImportError:
        print(
            "pyusb is not installed. Run on the MacBook Pro M1 Pro:\n"
            "  brew install libusb && pip3 install pyusb",
            file=sys.stderr,
        )
        raise SystemExit(2)


class DbcClient:
    def __init__(self, vid: int = OCHV_USB_VID, pid: int = OCHV_USB_PID, timeout_ms: int = 2000):
        self.usb_core, self.usb_util = _load_pyusb()
        self.timeout_ms = timeout_ms
        self.dev = self._find_device(vid, pid)
        self.ep_out, self.ep_in = self._claim_endpoints(self.dev)
        self._seq = 1

    def close(self) -> None:
        try:
            self.usb_util.dispose_resources(self.dev)
        except Exception:
            pass

    def _find_device(self, vid: int, pid: int):
        dev = self.usb_core.find(idVendor=vid, idProduct=pid)
        if dev is not None:
            return dev

        # Fallback: locate any USB Diagnostic / xHCI DbC interface (0xDC / 0x02).
        for cand in self.usb_core.find(find_all=True):
            try:
                for cfg in cand:
                    for intf in cfg:
                        if intf.bInterfaceClass == 0xDC and intf.bInterfaceSubClass == 0x02:
                            return cand
            except Exception:
                continue

        raise RuntimeError(
            f"OC-HV DbC USB device not found (VID:PID={vid:04x}:{pid:04x}, class=0xDC/0x02)"
        )

    def _claim_endpoints(self, dev):
        try:
            dev.set_configuration()
        except Exception:
            pass
        cfg = dev.get_active_configuration()
        chosen_intf = None
        for intf in cfg:
            if intf.bInterfaceClass == 0xDC:
                chosen_intf = intf
                break
        if chosen_intf is None:
            chosen_intf = cfg[(0, 0)]

        ep_out = self.usb_util.find_descriptor(
            chosen_intf,
            custom_match=lambda e: (
                self.usb_util.endpoint_direction(e.bEndpointAddress) == self.usb_util.ENDPOINT_OUT
                and self.usb_util.endpoint_type(e.bmAttributes) == self.usb_util.ENDPOINT_TYPE_BULK
            ),
        )
        ep_in = self.usb_util.find_descriptor(
            chosen_intf,
            custom_match=lambda e: (
                self.usb_util.endpoint_direction(e.bEndpointAddress) == self.usb_util.ENDPOINT_IN
                and self.usb_util.endpoint_type(e.bmAttributes) == self.usb_util.ENDPOINT_TYPE_BULK
            ),
        )
        if ep_out is None or ep_in is None:
            raise RuntimeError("DbC interface missing Bulk OUT/IN endpoints")

        try:
            self.usb_util.claim_interface(dev, chosen_intf.bInterfaceNumber)
        except Exception:
            pass
        return ep_out, ep_in

    def transceive(self, cmd: int, payload: bytes = b"") -> Tuple[int, int, bytes]:
        seq = self._seq & 0xFFFF
        self._seq += 1
        pkt = struct.pack(HDR_FMT, OCHV_MAGIC, OCHV_PROTO_VER, cmd, seq, len(payload)) + payload
        self.ep_out.write(pkt, timeout=self.timeout_ms)
        raw = bytes(self.ep_in.read(1024, timeout=self.timeout_ms))
        if len(raw) < HDR_SIZE:
            raise RuntimeError(f"Short DbC response ({len(raw)} bytes)")
        magic, ver, rsp_cmd, rsp_seq, plen = struct.unpack_from(HDR_FMT, raw, 0)
        if magic != OCHV_MAGIC:
            raise RuntimeError(f"Bad response magic 0x{magic:08x}")
        if ver != OCHV_PROTO_VER:
            raise RuntimeError(f"Unexpected protocol version {ver}")
        if rsp_seq != seq:
            raise RuntimeError(f"Sequence mismatch: expected {seq}, got {rsp_seq}")
        body = raw[HDR_SIZE : HDR_SIZE + plen]
        if len(body) != plen:
            raise RuntimeError(f"Truncated payload: expected {plen}, got {len(body)}")
        return rsp_cmd, rsp_seq, body

    def ping(self) -> dict:
        nonce = struct.unpack("<Q", os.urandom(8))[0]
        t0 = time.monotonic()
        rsp_cmd, _seq, body = self.transceive(OCHV_CMD_PING, struct.pack("<Q", nonce))
        rtt_ms = (time.monotonic() - t0) * 1000.0
        if rsp_cmd != OCHV_RSP_PONG or len(body) != struct.calcsize(PONG_FMT):
            raise RuntimeError(f"Unexpected PING response: cmd=0x{rsp_cmd:02x} len={len(body)}")
        mode, dbc_port, cores, flags, tsc, echo = struct.unpack(PONG_FMT, body)
        if echo != nonce:
            raise RuntimeError("PING nonce mismatch")
        return {
            "rtt_ms": rtt_ms,
            "mode": "PROBE" if mode == 1 else ("HYPERVISOR" if mode == 2 else f"UNKNOWN({mode})"),
            "dbc_port": dbc_port,
            "cores": cores,
            "flags": flags,
            "uptime_tsc": tsc,
        }

    def get_info(self) -> dict:
        rsp_cmd, _seq, body = self.transceive(OCHV_CMD_GET_INFO)
        if rsp_cmd != OCHV_RSP_INFO or len(body) != struct.calcsize(INFO_FMT):
            raise RuntimeError(f"Unexpected INFO response: cmd=0x{rsp_cmd:02x} len={len(body)}")
        (
            mode,
            p_cores,
            e_cores,
            total_cores,
            flags,
            feat_ctrl,
            vmx_basic,
            ept_vpid,
            proc2,
            vmx_misc,
            txhc_dbc_off,
            pch_dbc_off,
            tco_base,
            tco1_cnt,
            acpi_addr,
            acpi_space,
            acpi_val,
            _res,
        ) = struct.unpack(INFO_FMT, body)
        decoded_flags = [name for bit, name in INFO_FLAGS if flags & bit]
        return {
            "mode": "PROBE" if mode == 1 else ("HYPERVISOR" if mode == 2 else f"UNKNOWN({mode})"),
            "p_cores": p_cores,
            "e_cores": e_cores,
            "total_cores": total_cores,
            "flags": flags,
            "flags_list": decoded_flags,
            "bsp_feature_control": feat_ctrl,
            "bsp_vmx_basic": vmx_basic,
            "bsp_vmx_ept_vpid": ept_vpid,
            "bsp_vmx_procbased2": proc2,
            "bsp_vmx_misc": vmx_misc,
            "txhc_dbc_offset": txhc_dbc_off,
            "pch_dbc_offset": pch_dbc_off,
            "tco_base": tco_base,
            "tco1_cnt": tco1_cnt,
            "acpi_reset_addr": acpi_addr,
            "acpi_reset_space": acpi_space,
            "acpi_reset_val": acpi_val,
        }

    def dump_cpus(self) -> dict:
        cpus = []
        start = 0
        hdr_info = None
        dump_hdr_sz = struct.calcsize(DUMP_HDR_FMT)
        snap_sz = struct.calcsize(CPU_SNAP_FMT)
        while True:
            rsp_cmd, _seq, body = self.transceive(OCHV_CMD_DUMP_CPUS, struct.pack("<B", start))
            if rsp_cmd != OCHV_RSP_DUMP_CPUS or len(body) < dump_hdr_sz:
                raise RuntimeError(f"Unexpected DUMP_CPUS response: cmd=0x{rsp_cmd:02x} len={len(body)}")
            total_cpus, start_idx, count, mode, flags = struct.unpack_from(DUMP_HDR_FMT, body, 0)
            if hdr_info is None:
                hdr_info = {
                    "total_cpus": total_cpus,
                    "mode": "PROBE" if mode == 1 else ("HYPERVISOR" if mode == 2 else f"UNKNOWN({mode})"),
                    "flags": flags,
                }
            off = dump_hdr_sz
            for _ in range(count):
                if off + snap_sz > len(body):
                    break
                (
                    cpu_id,
                    apic_id,
                    core_type,
                    state_flags,
                    last_exit,
                    rip,
                    rsp,
                    cr3,
                    rflags,
                    preempt_exits,
                    total_exits,
                ) = struct.unpack_from(CPU_SNAP_FMT, body, off)
                off += snap_sz
                ct_label = "P" if core_type == 0x40 else ("E" if core_type == 0x20 else "?")
                cpus.append({
                    "cpu_id": cpu_id,
                    "apic_id": apic_id,
                    "core_type": ct_label,
                    "state_flags": state_flags,
                    "last_exit": last_exit,
                    "rip": rip,
                    "rsp": rsp,
                    "cr3": cr3,
                    "rflags": rflags,
                    "preempt_exits": preempt_exits,
                    "total_exits": total_exits,
                })
            if count == 0 or start_idx + count >= total_cpus:
                break
            start = start_idx + count
        hdr_info = hdr_info or {"total_cpus": 0, "mode": "UNKNOWN", "flags": 0}
        hdr_info["cpus"] = cpus
        return hdr_info

    def reboot(self, mode: str = "warm") -> None:
        cmd_map = {
            "warm": OCHV_CMD_REBOOT_WARM,
            "cold": OCHV_CMD_REBOOT_COLD,
            "acpi": OCHV_CMD_REBOOT_ACPI,
        }
        cmd = cmd_map[mode]
        rsp_cmd, _seq, body = self.transceive(cmd)
        if rsp_cmd != OCHV_RSP_ACK or len(body) != struct.calcsize(ACK_FMT):
            raise RuntimeError(f"Reboot rejected: cmd=0x{rsp_cmd:02x} len={len(body)}")
        ack_cmd, status, _res = struct.unpack(ACK_FMT, body)
        if ack_cmd != cmd or status != 0:
            raise RuntimeError(f"Reboot error: ack_cmd=0x{ack_cmd:02x} status={status}")


def check_ssh(host: str, user: Optional[str], timeout_s: int) -> bool:
    target = f"{user}@{host}" if user else host
    cmd = [
        "ssh",
        "-o",
        "BatchMode=yes",
        "-o",
        f"ConnectTimeout={timeout_s}",
        "-o",
        "StrictHostKeyChecking=accept-new",
        "--",
        target,
        "true",
    ]
    try:
        res = subprocess.run(cmd, capture_output=True, timeout=timeout_s + 2)
        return res.returncode == 0
    except Exception:
        return False


def check_visual_hook() -> bool:
    """Extension hook for camera or HDMI capture stall detection.

    Return False when an external vision/agent check confirms the screen is frozen.
    """
    return True


def cmd_ping(args: argparse.Namespace) -> int:
    client = DbcClient(args.vid, args.pid, args.timeout_ms)
    for i in range(args.count):
        res = client.ping()
        print(
            f"[{i + 1}/{args.count}] PONG mode={res['mode']} port={res['dbc_port']} "
            f"cores={res['cores']} flags=0x{res['flags']:08x} tsc={res['uptime_tsc']} "
            f"rtt={res['rtt_ms']:.2f}ms"
        )
        if i + 1 < args.count:
            time.sleep(0.5)
    return 0


def cmd_info(args: argparse.Namespace) -> int:
    client = DbcClient(args.vid, args.pid, args.timeout_ms)
    info = client.get_info()
    print(f"mode:               {info['mode']}")
    print(f"cores:              total={info['total_cores']} (P={info['p_cores']}, E={info['e_cores']})")
    print(f"flags:              0x{info['flags']:08x} ({', '.join(info['flags_list']) or 'none'})")
    print(f"FEAT_CTRL:          0x{info['bsp_feature_control']:016x}")
    print(f"VMX_BASIC:          0x{info['bsp_vmx_basic']:016x}")
    print(f"VMX_EPT_VPID_CAP:   0x{info['bsp_vmx_ept_vpid']:016x}")
    print(f"VMX_PROCBASED2:     0x{info['bsp_vmx_procbased2']:016x}")
    print(f"VMX_MISC:           0x{info['bsp_vmx_misc']:016x}")
    print(f"TXHC DbC offset:    0x{info['txhc_dbc_offset']:x}")
    print(f"PCH DbC offset:     0x{info['pch_dbc_offset']:x}")
    print(f"TCOBASE / TCO1_CNT: 0x{info['tco_base']:08x} / 0x{info['tco1_cnt']:04x}")
    print(
        f"ACPI ResetReg:      space={info['acpi_reset_space']} "
        f"addr=0x{info['acpi_reset_addr']:016x} val=0x{info['acpi_reset_val']:02x}"
    )
    return 0


def cmd_dump(args: argparse.Namespace) -> int:
    client = DbcClient(args.vid, args.pid, args.timeout_ms)
    res = client.dump_cpus()
    print(f"mode={res['mode']} total_cpus={res['total_cpus']} flags=0x{res['flags']:08x}")
    print(
        f"{'CPU':>3} {'T':>1} {'FLG':>4} {'EXIT':>4} "
        f"{'RIP':>18} {'RSP':>18} {'CR3':>18} {'PREEMPT':>8} {'TOTAL':>8}"
    )
    for c in res["cpus"]:
        print(
            f"{c['cpu_id']:3d} {c['core_type']:>1} 0x{c['state_flags']:02x} {c['last_exit']:4d} "
            f"0x{c['rip']:016x} 0x{c['rsp']:016x} 0x{c['cr3']:016x} "
            f"{c['preempt_exits']:8d} {c['total_exits']:8d}"
        )
    return 0


def cmd_reboot(args: argparse.Namespace) -> int:
    client = DbcClient(args.vid, args.pid, args.timeout_ms)
    client.reboot(args.mode)
    print(f"REBOOT ACK ({args.mode})")
    return 0


def cmd_watch(args: argparse.Namespace) -> int:
    fails = 0
    client: Optional[DbcClient] = None
    try:
        while True:
            ssh_ok = check_ssh(args.ssh_host, args.ssh_user, args.ssh_timeout)
            vis_ok = check_visual_hook()
            dbc_state = "unknown"
            try:
                if client is None:
                    client = DbcClient(args.vid, args.pid, args.timeout_ms)
                pong = client.ping()
                dbc_state = f"ok({pong['mode']}, {pong['rtt_ms']:.1f}ms)"
            except Exception as exc:
                dbc_state = f"err({exc})"
                if client is not None:
                    client.close()
                    client = None

            healthy = ssh_ok and vis_ok
            if healthy:
                fails = 0
            else:
                fails += 1

            print(
                f"[{time.strftime('%H:%M:%S')}] ssh={'OK' if ssh_ok else 'FAIL'} "
                f"vis={'OK' if vis_ok else 'FAIL'} dbc={dbc_state} "
                f"fails={fails}/{args.fail_threshold}"
            )

            if fails >= args.fail_threshold:
                if args.dry_run:
                    print("[DRY-RUN] Threshold reached; would send DbC reboot.")
                    fails = 0
                else:
                    print(f"Threshold reached; sending DbC {args.reboot_mode} reboot...")
                    if client is None:
                        client = DbcClient(args.vid, args.pid, args.timeout_ms)
                    client.reboot(args.reboot_mode)
                    print("Reboot command acknowledged. Waiting 30s cooldown...")
                    fails = 0
                    time.sleep(30)
                    continue

            time.sleep(args.interval)
    finally:
        if client is not None:
            client.close()


def _resolve_token(args: argparse.Namespace) -> Optional[str]:
    token_file = getattr(args, "token_file", None)
    if token_file:
        with open(token_file, "r", encoding="utf-8") as fh:
            tok = fh.read().strip()
        if not tok:
            raise ValueError(f"Empty token file: {token_file}")
        return tok
    env_tok = os.environ.get("OCHV_TOKEN")
    return env_tok.strip() if env_tok and env_tok.strip() else None


def http_req(host: str, port: int, method: str, path: str, timeout_s: float = 5.0,
             token: Optional[str] = None) -> str:
    host_part = f"[{host}]" if (":" in host and not host.startswith("[")) else host
    url = f"http://{host_part}:{port}{path}"
    headers = {"Authorization": f"Bearer {token}"} if token else {}
    req = urllib.request.Request(url, method=method, headers=headers)
    with urllib.request.urlopen(req, timeout=timeout_s) as resp:
        return resp.read().decode("utf-8", errors="replace").strip()


def cmd_net_status(args: argparse.Namespace) -> int:
    print(http_req(args.host, args.port, "GET", "/status", args.http_timeout, _resolve_token(args)))
    return 0


def cmd_net_lease(args: argparse.Namespace) -> int:
    print(http_req(args.host, args.port, "POST", f"/lease?sec={args.sec}", args.http_timeout, _resolve_token(args)))
    return 0


def cmd_net_reboot(args: argparse.Namespace) -> int:
    print(http_req(args.host, args.port, "POST", f"/force-reboot?mode={args.mode}", args.http_timeout, _resolve_token(args)))
    return 0


def cmd_net_watch(args: argparse.Namespace) -> int:
    token = _resolve_token(args)
    fails = 0
    while True:
        ssh_ok = check_ssh(args.host, args.ssh_user, args.ssh_timeout)
        vis_ok = check_visual_hook()
        healthy = ssh_ok and vis_ok
        lease_state = "skipped"
        if healthy:
            fails = 0
            try:
                http_req(args.host, args.port, "POST", f"/lease?sec={args.lease_sec}", args.http_timeout, token)
                lease_state = "renewed"
            except Exception as exc:
                lease_state = f"err({exc})"
        else:
            fails += 1
            lease_state = "WITHHELD"

        print(
            f"[{time.strftime('%H:%M:%S')}] ssh={'OK' if ssh_ok else 'FAIL'} "
            f"vis={'OK' if vis_ok else 'FAIL'} lease={lease_state} "
            f"fails={fails}/{args.fail_threshold}"
        )

        if fails >= args.fail_threshold:
            if args.dry_run:
                print("[DRY-RUN] Would withhold lease / trigger force-reboot.")
                fails = 0
            else:
                try:
                    resp = http_req(args.host, args.port, "POST",
                                    f"/force-reboot?mode={args.reboot_mode}", args.http_timeout, token)
                    print(f"Force-reboot response: {resp}")
                except Exception:
                    print("Force-reboot HTTP unreachable; Ring -1 dead-man timer will reset target.")
                fails = 0
                time.sleep(30)
                continue

        time.sleep(args.interval)


def parse_int(val: str) -> int:
    return int(val, 0)


def build_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(description="OC-HV M1 Pro USB 3.0 xHCI DbC control CLI")
    p.add_argument("--vid", type=parse_int, default=OCHV_USB_VID, help="USB Vendor ID (default 0x1D6B)")
    p.add_argument("--pid", type=parse_int, default=OCHV_USB_PID, help="USB Product ID (default 0x0011)")
    p.add_argument("--timeout-ms", type=int, default=2000, help="USB transfer timeout in ms")

    p.add_argument("--token-file", default=None, help="Path to bearer token file (or env OCHV_TOKEN)")

    sub = p.add_subparsers(dest="command", required=True)

    sp_ping = sub.add_parser("ping", help="Send DbC PING and measure RTT")
    sp_ping.add_argument("--count", type=int, default=3, help="Number of pings")
    sp_ping.set_defaults(func=cmd_ping)

    sp_info = sub.add_parser("info", help="Fetch hardware/VMX/DbC/TCO info")
    sp_info.set_defaults(func=cmd_info)

    sp_dump = sub.add_parser("dump", help="Dump live 20-core Ring -1 register & VM-Exit snapshot")
    sp_dump.set_defaults(func=cmd_dump)

    sp_reb = sub.add_parser("reboot", help="Send hard reboot command via DbC")
    sp_reb.add_argument("--mode", choices=("warm", "cold", "acpi"), default="warm")
    sp_reb.set_defaults(func=cmd_reboot)

    sp_watch = sub.add_parser("watch", help="Watch SSH + DbC health and trigger reboot on hang")
    sp_watch.add_argument("--ssh-host", required=True, help="Target hostname or IP")
    sp_watch.add_argument("--ssh-user", default=None, help="Optional SSH username")
    sp_watch.add_argument("--ssh-timeout", type=int, default=5, help="SSH connect timeout in seconds")
    sp_watch.add_argument("--interval", type=float, default=5.0, help="Polling interval in seconds")
    sp_watch.add_argument("--fail-threshold", type=int, default=3, help="Consecutive failures before reboot")
    sp_watch.add_argument("--reboot-mode", choices=("warm", "cold", "acpi"), default="warm")
    sp_watch.add_argument("--dry-run", action="store_true", help="Log only without sending reboot")
    sp_watch.set_defaults(func=cmd_watch)

    # Zero-driver USB-NCM / Wi-Fi HTTP lease commands (works on both Mac & Windows hosts)
    sp_ns = sub.add_parser("net-status", help="Query ochv-agentd /status over USB-NCM or Wi-Fi")
    sp_ns.add_argument("--host", required=True)
    sp_ns.add_argument("--port", type=int, default=17480)
    sp_ns.add_argument("--http-timeout", type=float, default=5.0)
    sp_ns.set_defaults(func=cmd_net_status)

    sp_nl = sub.add_parser("net-lease", help="Renew ochv-agentd Ring -1 lease once")
    sp_nl.add_argument("--host", required=True)
    sp_nl.add_argument("--port", type=int, default=17480)
    sp_nl.add_argument("--sec", type=int, default=25)
    sp_nl.add_argument("--http-timeout", type=float, default=5.0)
    sp_nl.set_defaults(func=cmd_net_lease)

    sp_nr = sub.add_parser("net-reboot", help="Trigger Ring -1 reboot via ochv-agentd")
    sp_nr.add_argument("--host", required=True)
    sp_nr.add_argument("--port", type=int, default=17480)
    sp_nr.add_argument("--mode", choices=("acpi", "warm", "cold"), default="acpi")
    sp_nr.add_argument("--http-timeout", type=float, default=5.0)
    sp_nr.set_defaults(func=cmd_net_reboot)

    sp_nw = sub.add_parser("net-watch", help="Monitor SSH + vision over USB-NCM/Wi-Fi and hold Ring -1 lease")
    sp_nw.add_argument("--host", required=True, help="Target IP (USB-NCM or Wi-Fi)")
    sp_nw.add_argument("--port", type=int, default=17480)
    sp_nw.add_argument("--ssh-user", default=None)
    sp_nw.add_argument("--ssh-timeout", type=int, default=5)
    sp_nw.add_argument("--http-timeout", type=float, default=5.0)
    sp_nw.add_argument("--lease-sec", type=int, default=25)
    sp_nw.add_argument("--interval", type=float, default=5.0)
    sp_nw.add_argument("--fail-threshold", type=int, default=3)
    sp_nw.add_argument("--reboot-mode", choices=("acpi", "warm", "cold"), default="acpi")
    sp_nw.add_argument("--dry-run", action="store_true")
    sp_nw.set_defaults(func=cmd_net_watch)

    return p


def validate_args(args: argparse.Namespace) -> None:
    if hasattr(args, "port") and not (1 <= args.port <= 65535):
        raise ValueError(f"--port must be in 1..65535, got {args.port}")
    if hasattr(args, "fail_threshold") and args.fail_threshold < 1:
        raise ValueError(f"--fail-threshold must be >= 1, got {args.fail_threshold}")
    if hasattr(args, "interval") and args.interval <= 0:
        raise ValueError(f"--interval must be > 0, got {args.interval}")
    if hasattr(args, "sec") and not (5 <= args.sec <= 600):
        raise ValueError(f"--sec must be in 5..600, got {args.sec}")
    if hasattr(args, "lease_sec"):
        if not (5 <= args.lease_sec <= 600):
            raise ValueError(f"--lease-sec must be in 5..600, got {args.lease_sec}")
        if hasattr(args, "interval") and args.lease_sec <= args.interval:
            raise ValueError(
                f"--lease-sec ({args.lease_sec}) must be > --interval ({args.interval})"
            )


def main() -> int:
    parser = build_parser()
    args = parser.parse_args()
    try:
        validate_args(args)
        return args.func(args)
    except KeyboardInterrupt:
        return 130
    except Exception as exc:
        print(f"Error: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
