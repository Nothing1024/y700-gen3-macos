#!/usr/bin/env python3
"""Mac host client for TB321FU's zero-reboot live diagnostic daemon (:17321 over USB CDC-NCM / Wi-Fi).

Auto-discovers TB321FU over:
  1) Explicit --host (IPv4 or [fe80::...%enX])
  2) USB CDC-NCM interface (`AppleUSBNCMData` / `192.168.73.2` + IPv6 link-local multicast neighbor discovery)
  3) Wi-Fi subnet / mDNS host
Also supports `disarm` (`autoreset=0`), `telemetry`, `exec`, `upload`, `download`, `screenshot`, `metal`.
"""
from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import re
import socket
import subprocess
import sys
import time
import urllib.parse
import urllib.request

PORT = 17321
TOKEN_HEADER = "X-TB321FU-Token"


def discover_usb_ncm_hosts() -> list[str]:
    hosts = ["169.254.73.2", "192.168.73.2"]
    try:
        hw = subprocess.check_output(["networksetup", "-listallhardwareports"], text=True, stderr=subprocess.DEVNULL)
    except Exception:
        hw = ""
    usb_devs = []
    lines = hw.splitlines()
    for i, line in enumerate(lines):
        if any(k in line for k in ("USB", "NCM", "Gadget", "TB321FU", "iPad", "Mac")):
            for j in range(i + 1, min(i + 4, len(lines))):
                m = re.search(r"Device:\s*(en\d+)", lines[j])
                if m:
                    usb_devs.append(m.group(1))
    try:
        ifc = subprocess.check_output(["ifconfig"], text=True)
    except Exception:
        ifc = ""
    cur = None
    for line in ifc.splitlines():
        m = re.match(r"^([a-z0-9]+):\s+flags=", line)
        if m:
            cur = m.group(1)
        elif cur and cur.startswith("en") and cur != "en0":
            if cur not in usb_devs and "status: active" in line:
                usb_devs.append(cur)
    for dev in dict.fromkeys(usb_devs):
        # Ping link-local all-nodes multicast once to populate NDP table without root
        subprocess.run(["ping6", "-c", "1", "-W", "300", f"ff02::1%{dev}"],
                       capture_output=True, text=True)
        ndp = subprocess.run(["ndp", "-an"], capture_output=True, text=True).stdout
        for line in ndp.splitlines():
            m = re.match(rf"^(fe80::[0-9a-f:]+%{re.escape(dev)})\s+", line)
            if m:
                addr = m.group(1)
                # Exclude our own local link-local address
                if f"inet6 {addr.split('%')[0]}%" not in ifc:
                    hosts.append(f"[{addr}]")
    return list(dict.fromkeys(hosts))


def raw_http(
    host: str,
    method: str,
    path: str,
    body: bytes = b"",
    timeout: float = 10.0,
    token: str | None = None,
) -> tuple[int, bytes]:
    if host.startswith("[") and host.endswith("]"):
        v6 = host[1:-1]
        addr_part, _, scope = v6.partition("%")
        scope_id = socket.if_nametoindex(scope) if scope else 0
        sock = socket.socket(socket.AF_INET6, socket.SOCK_STREAM)
        sock.settimeout(timeout)
        sock.connect((addr_part, PORT, 0, scope_id))
    else:
        sock = socket.create_connection((host, PORT), timeout=timeout)
    try:
        headers = [
            f"{method} {path} HTTP/1.1",
            f"Host: {host}:{PORT}",
            f"Content-Length: {len(body)}",
            "Connection: close",
        ]
        if token:
            headers.append(f"{TOKEN_HEADER}: {token}")
        req = ("\r\n".join(headers) + "\r\n\r\n").encode("ascii") + body
        sock.sendall(req)
        chunks = []
        while True:
            data = sock.recv(65536)
            if not data:
                break
            chunks.append(data)
        resp = b"".join(chunks)
    finally:
        sock.close()
    hdr, _, payload = resp.partition(b"\r\n\r\n")
    first = hdr.splitlines()[0].decode("latin1", errors="replace") if hdr else ""
    parts = first.split()
    code = int(parts[1]) if len(parts) >= 2 and parts[1].isdigit() else 500
    return code, payload


def find_live_host(explicit: str | None, wait_sec: float = 0.0, token: str | None = None) -> str:
    t0 = time.time()
    saw_unauth: str | None = None
    while True:
        cands = [explicit] if explicit else discover_usb_ncm_hosts()
        for h in cands:
            if not h:
                continue
            try:
                code, body = raw_http(h, "GET", "/ping", timeout=1.5, token=token)
                if code == 200 and b'"ok"' in body:
                    return h
                if code == 401:
                    saw_unauth = h
            except Exception:
                pass
        if saw_unauth:
            raise SystemExit(
                f"tb321fu-diagd at {saw_unauth}:{PORT} returned HTTP 401 Unauthorized "
                "(pass --token / --token-file or set TB321FU_DIAGD_TOKEN)"
            )
        if time.time() - t0 >= wait_sec:
            raise SystemExit(f"Could not reach tb321fu-diagd on :{PORT} (tried {cands})")
        time.sleep(1.0)


def resolve_token(args: argparse.Namespace) -> str | None:
    if args.token:
        return args.token.strip()
    if args.token_file:
        return args.token_file.read_text(encoding="utf-8").strip()
    env_tok = os.environ.get("TB321FU_DIAGD_TOKEN", "").strip()
    return env_tok or None


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host", help="Explicit IPv4 or [fe80::...%%enX]")
    parser.add_argument("--wait", type=float, default=0.0, help="Wait up to N seconds for diagd to come online")
    parser.add_argument("--token", help="Shared X-TB321FU-Token (or set TB321FU_DIAGD_TOKEN)")
    parser.add_argument("--token-file", type=Path, help="Read shared X-TB321FU-Token from a 0600 file")
    sub = parser.add_subparsers(dest="sub", required=True)
    sub.add_parser("ping")
    sub.add_parser("telemetry")
    sub.add_parser("disarm")
    sub.add_parser("metal")
    sub.add_parser("cpu")
    sub.add_parser("video")
    sub.add_parser("audio")
    sub.add_parser("audio-play")
    p_ctl = sub.add_parser("control")
    p_ctl.add_argument("cmd")
    p_ex = sub.add_parser("exec")
    p_ex.add_argument("cmd")
    p_ex.add_argument("--uid", type=int, default=0)
    p_ex.add_argument("--timeout", type=float, default=30.0)
    p_up = sub.add_parser("upload")
    p_up.add_argument("local", type=Path)
    p_up.add_argument("remote")
    p_up.add_argument("--mode", default="0755")
    p_dn = sub.add_parser("download")
    p_dn.add_argument("remote")
    p_dn.add_argument("local", type=Path)
    p_sc = sub.add_parser("screenshot")
    p_sc.add_argument("local", type=Path)

    args = parser.parse_args()
    token = resolve_token(args)
    host = find_live_host(args.host, wait_sec=args.wait, token=token)
    if args.sub == "ping":
        code, b = raw_http(host, "GET", "/ping", token=token)
    elif args.sub == "telemetry":
        code, b = raw_http(host, "GET", "/telemetry", timeout=20.0, token=token)
    elif args.sub == "disarm":
        code, b = raw_http(host, "POST", "/control", json.dumps({"cmd": "autoreset=0"}).encode(), token=token)
    elif args.sub == "control":
        code, b = raw_http(host, "POST", "/control", json.dumps({"cmd": args.cmd}).encode(), token=token)
    elif args.sub == "metal":
        code, b = raw_http(host, "GET", "/test/metal", timeout=30.0, token=token)
    elif args.sub == "cpu":
        code, b = raw_http(host, "GET", "/test/cpu", timeout=45.0, token=token)
    elif args.sub == "video":
        code, b = raw_http(host, "GET", "/test/video", timeout=60.0, token=token)
    elif args.sub == "audio":
        code, b = raw_http(host, "GET", "/test/audio", timeout=15.0, token=token)
    elif args.sub == "audio-play":
        code, b = raw_http(host, "GET", "/test/audio_play", timeout=20.0, token=token)
    elif args.sub == "exec":
        payload = json.dumps({"cmd": args.cmd, "uid": args.uid, "timeout": args.timeout}).encode()
        code, b = raw_http(host, "POST", "/exec", payload, timeout=args.timeout + 5.0, token=token)
    elif args.sub == "upload":
        q = urllib.parse.urlencode({"path": args.remote, "mode": args.mode})
        code, b = raw_http(host, "POST", f"/upload?{q}", args.local.read_bytes(), timeout=60.0, token=token)
    elif args.sub == "download":
        q = urllib.parse.urlencode({"path": args.remote})
        code, b = raw_http(host, "GET", f"/download?{q}", timeout=60.0, token=token)
        if code != 200:
            sys.stderr.buffer.write(b)
            raise SystemExit(1)
        args.local.parent.mkdir(parents=True, exist_ok=True)
        args.local.write_bytes(b)
        print(f"Downloaded {len(b)} bytes -> {args.local}")
        return
    elif args.sub == "screenshot":
        code, b = raw_http(host, "GET", "/screenshot", timeout=20.0, token=token)
        if code != 200:
            sys.stderr.buffer.write(b)
            raise SystemExit(1)
        args.local.parent.mkdir(parents=True, exist_ok=True)
        args.local.write_bytes(b)
        print(f"Saved screenshot ({len(b)} bytes) -> {args.local}")
        return
    else:
        raise SystemExit(f"Unsupported command: {args.sub}")

    if code >= 400:
        sys.stderr.buffer.write(b)
        raise SystemExit(1)
    sys.stdout.buffer.write(b)


if __name__ == "__main__":
    main()
