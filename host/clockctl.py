#!/usr/bin/env python3
"""clockctl - host-side CLI for the Clockplate open clock (USB CDC NDJSON).

A background daemon (auto-spawned, or `clockctl serve`) owns the serial port:
opening /dev/ttyACM0 pulses RTS and resets the board, so the port must stay
open. CLI commands and `watch` clients talk to the daemon over a unix socket.
"""
import argparse
import json
import os
import queue
import re
import socket
import subprocess
import sys
import threading
import time
from datetime import datetime

import serial

DEFAULT_PORT = "/dev/ttyACM0"


def sock_path(port):
    return f"/tmp/clockctl-{os.path.basename(port)}.sock"


def log_path(port):
    return f"/tmp/clockctl-{os.path.basename(port)}.log"


def parse_when(spec):
    if spec is None:
        return None
    if re.fullmatch(r"\d{9,}", spec):
        return int(spec)
    m = re.fullmatch(r"\+(\d+)([hms])", spec)
    if m:
        mult = {"h": 3600, "m": 60, "s": 1}[m.group(2)]
        return int(time.time()) + int(m.group(1)) * mult
    dt = datetime.fromisoformat(spec)
    if dt.tzinfo is None:
        dt = dt.astimezone()
    return int(dt.timestamp())


def open_port(port):
    s = serial.Serial()
    s.port = port
    s.baudrate = 115200
    s.timeout = 0.2
    s.dtr = False  # asserting DTR/RTS resets the board
    s.rts = False
    s.open()
    return s


def fmt_ts(epoch):
    if not epoch or epoch < 1700000000:
        return "--"
    return datetime.fromtimestamp(epoch).strftime("%m-%d %H:%M")


def fmt_secs(n):
    if n < 3600:
        return f"{n}s"
    return f"{n // 3600}h{(n // 60) % 60:02d}m"


# ---- daemon ----
def serve(port):
    dev = open_port(port)
    path = sock_path(port)
    try:
        os.unlink(path)
    except FileNotFoundError:
        pass
    srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    srv.bind(path)
    srv.listen(8)
    print(f"clockd on {path}, device {port}", flush=True)

    watchers = []
    wlock = threading.Lock()
    replies = queue.Queue()
    dev_lock = threading.Lock()

    def broadcast(line):
        with wlock:
            dead = []
            for w in watchers:
                try:
                    w.sendall(line + b"\n")
                except OSError:
                    dead.append(w)
            for w in dead:
                watchers.remove(w)

    def reader():
        buf = b""
        while True:
            chunk = dev.read(4096)
            if not chunk:
                continue
            buf += chunk
            while b"\n" in buf:
                line, buf = buf.split(b"\n", 1)
                line = line.strip()
                if not line:
                    continue
                if line.startswith(b"{"):
                    try:
                        msg = json.loads(line)
                    except json.JSONDecodeError:
                        continue
                    if "ok" in msg:
                        replies.put(line)
                    else:
                        broadcast(line)
                else:
                    print(line.decode("utf-8", "replace"), flush=True)

    threading.Thread(target=reader, daemon=True).start()

    def handle(conn):
        f = conn.makefile("rb")
        try:
            for raw in f:
                raw = raw.strip()
                if not raw:
                    continue
                try:
                    cmd = json.loads(raw)
                except json.JSONDecodeError:
                    conn.sendall(b'{"ok":false,"error":"bad json"}\n')
                    continue
                if cmd.get("cmd") == "watch":
                    with wlock:
                        watchers.append(conn)
                    conn.sendall(b'{"ok":true,"watching":true}\n')
                    for _ in f:  # block until client disconnects
                        pass
                    with wlock:
                        if conn in watchers:
                            watchers.remove(conn)
                    return
                with dev_lock:
                    while not replies.empty():  # drop stale replies from timed-out cmds
                        replies.get_nowait()
                    dev.write(raw + b"\n")
                    try:
                        reply = replies.get(timeout=5)
                    except queue.Empty:
                        reply = b'{"ok":false,"error":"device timeout"}'
                    conn.sendall(reply + b"\n")
        except OSError:
            pass
        finally:
            with wlock:
                if conn in watchers:
                    watchers.remove(conn)
            conn.close()

    while True:
        conn, _ = srv.accept()
        threading.Thread(target=handle, args=(conn,), daemon=True).start()


def connect(port):
    path = sock_path(port)
    for attempt in range(2):
        try:
            c = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            c.connect(path)
            return c
        except OSError:
            if attempt:
                raise SystemExit(f"clockctl: daemon not reachable at {path}")
            with open(log_path(port), "ab") as log:
                subprocess.Popen(
                    [sys.executable, os.path.abspath(__file__), "serve", "--port", port],
                    stdout=log, stderr=subprocess.STDOUT, start_new_session=True)
            end = time.time() + 6
            while time.time() < end:
                if os.path.exists(path):
                    break
                time.sleep(0.2)
    raise SystemExit("clockctl: daemon did not start")


def request(c, f, cmd, timeout=6.0):
    c.sendall((json.dumps(cmd, ensure_ascii=False) + "\n").encode())
    end = time.time() + timeout
    while time.time() < end:
        raw = f.readline()
        if not raw:
            break
        line = raw.decode("utf-8", "replace").strip()
        if not line.startswith("{"):
            continue
        try:
            msg = json.loads(line)
        except json.JSONDecodeError:
            continue
        if "ok" in msg:
            return msg
    raise SystemExit(f"clockctl: no reply to {cmd.get('cmd')} within {timeout}s")


# ---- commands ----
def cmd_ping(c, f, args):
    r = request(c, f, {"cmd": "ping"})
    print(f"pong, {r.get('cards', 0)} card(s) on rack")


def cmd_list(c, f, args):
    r = request(c, f, {"cmd": "list"})
    cards = r.get("cards", [])
    if not cards:
        print("rack empty")
        return
    for card in cards:
        state = "WORKING" if card.get("working") else ("DONE" if card.get("done") else "IDLE")
        print(f"{card['id']:8} {card.get('type', '?'):10} {state:8} "
              f"{fmt_secs(card.get('workSecs', 0)):>8}  {card.get('title', '')}")
        for ses in card.get("sessions", []):
            end = fmt_ts(ses["end"]) if ses.get("end") else "running"
            sub = fmt_secs(ses["end"] - ses["start"]) if ses.get("end") else "..."
            print(f"         {fmt_ts(ses['start'])} - {end:11} {sub:>8}")


def cmd_insert(c, f, args):
    if args.json:
        src = sys.stdin if args.json == "-" else open(args.json, encoding="utf-8")
        card = json.load(src)
        if src is not sys.stdin:
            src.close()
    else:
        if not args.id or not args.title:
            raise SystemExit("clockctl: insert needs ID TITLE or --json")
        card = {"id": args.id, "title": args.title}
    if args.type:
        card["type"] = args.type
    if args.done:
        card["done"] = True
    for key, spec in (("createdAt", args.created), ("end", args.end)):
        when = parse_when(spec)
        if when is not None:
            card[key] = when
    r = request(c, f, {"cmd": "insert", "card": card})
    if not r.get("ok"):
        raise SystemExit(f"clockctl: insert failed: {r.get('error')}")
    print(f"inserted {r.get('id')}")


def cmd_remove(c, f, args):
    r = request(c, f, {"cmd": "remove", "id": args.id})
    if not r.get("ok"):
        raise SystemExit(f"clockctl: remove failed: {r.get('error')}")
    print(f"removed {args.id}")


def cmd_clear(c, f, args):
    request(c, f, {"cmd": "clear"})
    print("rack cleared")


def cmd_watch(c, f, args):
    request(c, f, {"cmd": "watch"})
    print("watching events (ctrl-c to stop)", file=sys.stderr)
    try:
        for raw in f:
            line = raw.decode("utf-8", "replace").strip()
            if not line.startswith("{"):
                continue
            try:
                msg = json.loads(line)
            except json.JSONDecodeError:
                continue
            ev = msg.get("event")
            if ev == "hello":
                print(f"[hello] fw={msg.get('fw')}")
            elif ev == "punch":
                at = (datetime.fromtimestamp(msg["at"]).strftime("%H:%M:%S")
                      if msg.get("at", 0) > 1700000000 else "--:--:--")
                print(f"[punch] {at} {msg['id']} {msg['action']} total={fmt_secs(msg.get('workSecs', 0))}")
            else:
                print(line)
    except KeyboardInterrupt:
        pass


def main():
    common = argparse.ArgumentParser(add_help=False)
    common.add_argument("--port", default=argparse.SUPPRESS)
    p = argparse.ArgumentParser(prog="clockctl", description=__doc__, parents=[common])
    sub = p.add_subparsers(dest="cmd", required=True)
    sub.add_parser("serve", help="run the port-owning daemon in foreground", parents=[common])
    sub.add_parser("ping", help="check device alive", parents=[common])
    sub.add_parser("list", help="show rack cards and work sessions", parents=[common])
    pi = sub.add_parser("insert", help="insert or update a card", parents=[common])
    pi.add_argument("id", nargs="?")
    pi.add_argument("title", nargs="?")
    pi.add_argument("--type", choices=["punch", "countdown"], default=None)
    pi.add_argument("--done", action="store_true")
    pi.add_argument("--end", metavar="WHEN", help="epoch | +2h | +30m | ISO8601")
    pi.add_argument("--created", metavar="WHEN")
    pi.add_argument("--json", metavar="FILE", help="card object from file or '-' (stdin)")
    pr = sub.add_parser("remove", help="remove a card", parents=[common])
    pr.add_argument("id")
    sub.add_parser("clear", help="empty the rack", parents=[common])
    sub.add_parser("watch", help="stream device events (punch/hello)", parents=[common])
    args = p.parse_args()
    if not hasattr(args, "port"):
        args.port = DEFAULT_PORT

    if args.cmd == "serve":
        serve(args.port)
        return
    c = connect(args.port)
    f = c.makefile("rb")
    try:
        {"ping": cmd_ping, "list": cmd_list, "insert": cmd_insert,
         "remove": cmd_remove, "clear": cmd_clear, "watch": cmd_watch}[args.cmd](c, f, args)
    finally:
        c.close()


if __name__ == "__main__":
    main()