#!/usr/bin/env python3
"""Receives the PS5 title's log over UDP (port/runtime/platform/ps5_log.c) and writes it, line by line and flushed, to
work/scratch/ps5_udp.log (or the path given). The title sends to the address in <data folder>/log_udp, which
ps5/toolchain/ftp_install.sh writes with this Mac's address and port 18194.

    python3 ps5/toolchain/udp_log.py [out.log] [port]
"""
import socket
import sys
import time
from pathlib import Path

out = Path(sys.argv[1] if len(sys.argv) > 1 else Path(__file__).resolve().parents[2] / "work/scratch/ps5_udp.log")
port = int(sys.argv[2]) if len(sys.argv) > 2 else 18194
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 8 << 20)
s.bind(("0.0.0.0", port))
with out.open("ab", buffering=0) as f:
    f.write(f"--- udp_log {time.strftime('%Y-%m-%d %H:%M:%S')} port {port}\n".encode())
    while True:
        data, _ = s.recvfrom(65536)
        f.write(data)
