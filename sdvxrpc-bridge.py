#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
sdvxrpc-bridge: forwards SDVX Discord Rich Presence from the game DLL to
Discord.

The in-game hook (sdvxrpc.dll) reads the game state and broadcasts it over
UDP to 127.0.0.1:46650. This bridge listens on that port and pushes the
activity into Discord's native IPC socket. It is required on Linux (game
running under Wine/Proton + native Discord client, where Windows named pipes
do not exist) and also works on Windows.

Usage:
  python3 sdvxrpc-bridge.py            # default UDP port 46650
  python3 sdvxrpc-bridge.py --debug    # verbose output
  python3 sdvxrpc-bridge.py --port 46650
"""

import argparse
import glob
import json
import os
import select
import socket
import struct
import sys
import time

DEFAULT_PORT = 46650


def discord_socket_paths():
    paths = []
    if sys.platform == "win32":
        return [r"\\.\pipe\discord-ipc-0"]
    runtime = os.environ.get("XDG_RUNTIME_DIR", "")
    if runtime:
        paths.append(os.path.join(runtime, "discord-ipc-0"))
        # Flatpak, snap, Vesktop, etc. place the socket one level deeper.
        for p in sorted(glob.glob(os.path.join(runtime, "*", "discord-ipc-0"))):
            if p not in paths:
                paths.append(p)
    paths.append(os.path.join(os.path.expanduser("~"), ".config", "discord-ipc-0"))
    return paths


class DiscordIPC:
    def __init__(self, debug=False):
        self.debug = debug
        self.tx = None
        self.is_socket = False
        self.client_id = None
        self.last_activity = None
        self.sync_pending = False
        self.last_attempt = 0.0

    def log(self, msg):
        if self.debug:
            print("[bridge]", msg, flush=True)

    def disconnect(self):
        if self.tx is not None:
            try:
                self.tx.close()
            except OSError:
                pass
        self.tx = None
        self.is_socket = False
        self.sync_pending = True

    def connect(self):
        if self.tx is not None:
            return True
        if not self.client_id:
            return False
        now = time.monotonic()
        if now - self.last_attempt < 3.0:
            return False
        self.last_attempt = now
        for path in discord_socket_paths():
            try:
                if sys.platform == "win32":
                    tx = open(path, "r+b", buffering=0)  # named pipe
                    is_socket = False
                else:
                    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                    s.connect(path)
                    s.setblocking(False)
                    tx = s
                    is_socket = True
            except OSError:
                continue
            self.tx = tx
            self.is_socket = is_socket
            try:
                self.send_frame(0, {"v": 1, "client_id": self.client_id})
            except OSError:
                self.log("handshake failed: " + path)
                self.disconnect()
                continue
            self.log("connected to Discord IPC: " + path)
            return True
        return False

    def send_frame(self, opcode, obj):
        payload = json.dumps(obj, separators=(",", ":")).encode("utf-8")
        self.tx.write(struct.pack("<ii", opcode, len(payload)))
        self.tx.write(payload)
        return True

    def handle_reads(self):
        if not self.is_socket:
            return
        try:
            r, _, _ = select.select([self.tx], [], [], 0)
        except OSError:
            self.disconnect()
            return
        if not r:
            return
        try:
            data = self.tx.recv(4096)
        except (BlockingIOError, InterruptedError):
            return
        except OSError:
            data = b""
        if not data:
            self.log("Discord closed the IPC connection")
            self.disconnect()

    def push(self, pkt):
        activity = {}
        for k in ("details", "state"):
            v = pkt.get(k)
            if v:
                activity[k] = v
        assets = {}
        for k in ("large_image", "large_text", "small_image", "small_text"):
            v = pkt.get(k)
            if v:
                assets[k] = v
        if assets:
            activity["assets"] = assets
        start = pkt.get("start")
        if isinstance(start, (int, float)) and start > 0:
            activity["timestamps"] = {"start": int(start)}
        if not activity:
            return
        frame = {
            "cmd": "SET_ACTIVITY",
            "args": {"pid": os.getpid(), "activity": activity},
            "nonce": str(time.time()),
        }
        try:
            self.send_frame(1, frame)
            self.log("activity -> " + json.dumps(activity, ensure_ascii=False))
            self.sync_pending = False
        except OSError:
            self.log("send failed, reconnecting...")
            self.disconnect()


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--port", type=int, default=DEFAULT_PORT,
                    help="UDP port the DLL broadcasts on (default: %d)" % DEFAULT_PORT)
    ap.add_argument("--debug", action="store_true",
                    help="print verbose output")
    args = ap.parse_args()

    ipc = DiscordIPC(debug=args.debug)

    udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    udp.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    udp.bind(("127.0.0.1", args.port))
    udp.setblocking(False)

    print("sdvxrpc-bridge: listening on 127.0.0.1:%d - launch this before the game"
          % args.port, flush=True)

    last_sync = 0.0
    while True:
        while True:
            try:
                data, _ = udp.recvfrom(4096)
            except (BlockingIOError, InterruptedError):
                break
            except OSError:
                break
            try:
                pkt = json.loads(data.decode("utf-8"))
            except (ValueError, UnicodeDecodeError):
                continue
            cid = pkt.get("client_id")
            if cid:
                ipc.client_id = cid
            ipc.last_activity = pkt
            ipc.sync_pending = True
            ipc.log("packet: " + data.decode("utf-8", "replace"))

        if ipc.last_activity and ipc.connect():
            now = time.monotonic()
            if ipc.sync_pending or now - last_sync > 15.0:
                ipc.push(ipc.last_activity)
                last_sync = now
            ipc.handle_reads()

        time.sleep(0.2)


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        pass
