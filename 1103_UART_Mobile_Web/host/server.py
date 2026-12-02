#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
PC host for the "USART telemetry + mobile web monitor" lab.

Data path
    DHT11 --PC13--> STM32 --USART1(PA9/PA10)/USB bridge--> this program
          --HTTP 0.0.0.0:8765--> phone browser (or 127.0.0.1 on this PC)

Uplink protocol (board -> PC), one LF-terminated line per message
    Hello World                 boot banner; the host uses it to detect a
                                board reset and clear a stale sync hint
    ENV,<seq>,<temp>,<humi>,OK  one line per VALID DHT11 sample
    ERR,DHT11,<code>            failed sample; the host keeps the last
                                valid reading AND its receive time
    ACK,<n>                     cumulative byte counter, n wraps 255 -> 0
    TIME,OK | TIME,INVALID      result of a complete 7-byte date frame

Downlink protocol (PC -> board) is still 7 raw bytes:
    [year 0..99, month 1..12, day, week 1..7, hour, minute, second]
0xFF is illegal in every field, so a probe can never commit a mixed date.

Boundary recovery (see lecture notes p.13 / p.20)
    If the board still holds k leftover bytes, a 7-byte date frame is
    mis-aligned and TIME,INVALID appears after the (7-k)-th ACK.
    1. send 7 x 0xFF, count ACKs until the first TIME,INVALID -> N
    2. send (N % 7) x 0xFF to flush the partially filled next frame
    3. re-read the PC clock, send the REAL 7-byte date frame
    4. only a TIME,* received after step 3 counts as this transaction
    The whole transaction shares ONE 3-second deadline.

Usage
    py -m pip install -r requirements.txt
    py server.py --list
    py server.py --port COM3 --http 8765
    py server.py --sim --sim-offset 1      # no hardware, software simulation
"""

from __future__ import annotations

import argparse
import calendar
import json
import math
import queue
import socket
import sys
import threading
import time
from collections import deque
from datetime import datetime
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import urlparse

try:
    import serial
    from serial.tools import list_ports
except ImportError:                                   # --list still works
    serial = None
    list_ports = None

DEFAULT_BAUD = 115200
DEFAULT_HTTP = 8765
STALE_SECONDS = 7.0          # requirement 5 / T8
HISTORY_MAX = 180            # requirement 5, in-memory only
SYNC_TIMEOUT = 3.0          # requirement 6, ONE deadline for all phases
FRAME_LEN = 7
PROBE = b"\xff"
STATIC_DIR = Path(__file__).resolve().parent / "static"


def stamp() -> str:
    return datetime.now().strftime("%Y-%m-%d %H:%M:%S")


def clamp_float(text: str):
    """Return a finite float, or None. Rejects nan/inf and junk strings."""
    try:
        v = float(text)
    except (ValueError, TypeError):
        return None
    return v if math.isfinite(v) else None


def frame_is_valid(f) -> bool:
    """Mirror of the firmware check (2000..2099 calendar)."""
    if len(f) != FRAME_LEN:
        return False
    y, mo, d, w, h, mi, s = f
    if not (0 <= y <= 99 and 1 <= mo <= 12 and 1 <= w <= 7):
        return False
    if not (0 <= h <= 23 and 0 <= mi <= 59 and 0 <= s <= 59):
        return False
    try:
        dim = calendar.monthrange(2000 + y, mo)[1]
    except (ValueError, calendar.IllegalMonthError):
        return False
    return 1 <= d <= dim


def pc_time_frame():
    """Real computer local date/time as the 7 raw bytes."""
    n = datetime.now()
    return [n.year % 100, n.month, n.day, n.isoweekday(),
            n.hour, n.minute, n.second]


# ---------------------------------------------------------------------------
# Fan-out of ACK / TIME lines to the ONE active sync transaction.
# A transaction subscribes at its start, so a stale TIME from an earlier
# operation can never be mistaken for the result of this one.
# ---------------------------------------------------------------------------
class LineBus:
    def __init__(self):
        self._lock = threading.Lock()
        self._subscriber = None

    def subscribe(self):
        q = queue.Queue()
        with self._lock:
            self._subscriber = q
        return q

    def unsubscribe(self, q):
        with self._lock:
            if self._subscriber is q:
                self._subscriber = None

    def publish(self, kind, value):
        with self._lock:
            sub = self._subscriber
        if sub is not None:
            sub.put((kind, value, time.monotonic()))

    @staticmethod
    def drain(q):
        while True:
            try:
                q.get_nowait()
            except queue.Empty:
                return


def split_lines(buf):
    """Yield every complete LF-terminated line; leave the remainder in buf.

    A single serial read may contain half a line or several lines, so the
    unfinished tail must stay in the buffer until its LF arrives.
    """
    while True:
        idx = buf.find(b"\n")
        if idx < 0:
            return
        yield bytes(buf[:idx]).decode("ascii", "replace")
        del buf[:idx + 1]


def bus_kind(line):
    p = line.split(",")
    if not p:
        return None
    head = p[0].strip().upper()
    if head == "ACK" and len(p) >= 2:
        return ("ACK", p[1].strip())
    if head == "TIME" and len(p) >= 2:
        return ("TIME", p[1].strip().upper())
    return None


# ---------------------------------------------------------------------------
# Cache + status + event log.  Kept in memory: a server restart clears it.
# ---------------------------------------------------------------------------
class TelemetryState:
    def __init__(self, com_label, source):
        self.lock = threading.RLock()
        self.com_label = com_label
        self.source = source                 # "device" | "simulation"
        self.connected = False
        self.latest = None                   # last VALID sample
        self.last_valid_at = None            # monotonic seconds
        self.history = deque(maxlen=HISTORY_MAX)
        self.sensor_status = "none"          # none | ok | error
        self.last_error = None
        self.last_seq = None
        self.events = deque(maxlen=200)
        self.line_count = 0
        self.ack_seen = 0
        self.time_seen = 0
        self.sync = {
            "state": "idle",                # idle|pending|ok|invalid|timeout|error
            "detail": "no sync request yet",
            "at": None,
            "probe_n": None,
            "pad": None,
            "frame": None,
            "http_status": None,            # 202 only means "queued"
        }
        self.event("server", "host started; cache is empty (restart does not persist)")

    def event(self, kind, detail, source=None):
        with self.lock:
            self.events.append({
                "t": stamp(),
                "kind": kind,
                "detail": detail,
                "source": source or self.source,
            })

    def set_connected(self, value, detail=""):
        with self.lock:
            changed = self.connected != value
            self.connected = value
            if changed:
                self.event("connected" if value else "disconnected", detail)

    def set_sync(self, state, detail, **extra):
        with self.lock:
            self.sync.update({"state": state, "detail": detail, "at": stamp()})
            self.sync.update(extra)
            self.event("sync:" + state, detail)

    def on_board_reset(self, why):
        """Boot banner or seq rollback: clear an old 'time synced' hint."""
        with self.lock:
            self.sync["state"] = "idle"
            self.sync["detail"] = "board reset (%s): previous sync hint cleared" % why
            self.sync["at"] = stamp()
            self.sync["http_status"] = None
            self.last_seq = None
            self.event("reset", "board reset detected: " + why)

    # -- one parsed line --------------------------------------------------
    def handle_line(self, raw, source=None):
        line = raw.strip()
        if not line:
            return
        src = source or self.source
        with self.lock:
            self.line_count += 1

            # Boot banner: never treat it as a temperature.
            if "HELLO" in line.upper():
                self.on_board_reset("Hello World")
                return

            parts = line.split(",")
            head = parts[0].strip().upper()

            if head == "ENV":
                self._handle_env(parts, line, src)
            elif head == "ERR":
                # Keep the last valid reading AND its receive time untouched.
                self.sensor_status = "error"
                self.last_error = line
                self.event("sensor_error", line, src)
            elif head == "ACK":
                self.ack_seen += 1
            elif head == "TIME":
                self.time_seen += 1
                self.event("time", line, src)
            else:
                self.event("unparsed", line[:80], src)

    def _handle_env(self, parts, line, src):
        # Strict field + value checking: no nan / no impossible reading.
        if len(parts) != 5 or parts[4].strip().upper() != "OK":
            self.event("rejected", "bad ENV shape: " + line[:80], src)
            return
        try:
            seq = int(parts[1].strip())
        except (ValueError, TypeError):
            self.event("rejected", "bad ENV seq: " + line[:80], src)
            return
        temp = clamp_float(parts[2].strip())
        humi = clamp_float(parts[3].strip())
        if temp is None or humi is None:
            self.event("rejected", "non-finite ENV value: " + line[:80], src)
            return
        # DHT11 operating range; anything outside is rejected, not displayed.
        if not (0.0 <= temp <= 60.0 and 0.0 <= humi <= 100.0):
            self.event("rejected", "out-of-range ENV: " + line[:80], src)
            return

        if self.last_seq is not None and seq < self.last_seq:
            self.on_board_reset("seq rollback %d -> %d" % (self.last_seq, seq))
        self.last_seq = seq

        now_m = time.monotonic()
        sample = {
            "seq": seq,
            "temp": temp,
            "humi": humi,
            "t": stamp(),                      # PC receive time
            "source": src,
        }
        self.latest = sample
        self.history.append(sample)
        self.last_valid_at = now_m           # ONLY a valid sample refreshes this
        self.sensor_status = "ok"
        self.last_error = None
        self.event("sample", "ENV,%d,%.1f,%.1f,OK" % (seq, temp, humi), src)

    # -- GET /api/data ----------------------------------------------------
    def snapshot(self):
        with self.lock:
            now_m = time.monotonic()
            age = None if self.last_valid_at is None else round(now_m - self.last_valid_at, 2)
            stale = (self.last_valid_at is None) or (age > STALE_SECONDS)
            # A disconnected device must NEVER be reported as "normal".
            sensor = self.sensor_status if self.connected else "disconnected"
            ok = bool(self.connected and not stale and sensor == "ok")
            return {
                "server_time": stamp(),
                "com": self.com_label,
                "source": self.source,
                "connected": self.connected,
                "sensor_status": sensor,
                "stale": stale,
                "stale_after_s": STALE_SECONDS,
                "age_s": age,
                "display_ok": ok,
                "temperature": None if self.latest is None else self.latest["temp"],
                "humidity": None if self.latest is None else self.latest["humi"],
                "seq": None if self.latest is None else self.latest["seq"],
                "recv_at": None if self.latest is None else self.latest["t"],
                "last_valid_at": None if self.last_valid_at is None else self.latest["t"],
                "last_error": self.last_error,
                "history": [
                    {"t": h["t"], "temp": h["temp"], "humi": h["humi"], "source": h["source"]}
                    for h in self.history
                ],
                "history_max": HISTORY_MAX,
                "history_count": len(self.history),
                "lines": self.line_count,
                "sync": dict(self.sync),
                "events": list(self.events)[-30:],
                "note": "PC receive time is NOT the board clock. HTTP 202 only queues a sync.",
            }


# ---------------------------------------------------------------------------
# Serial link, shared by the reader thread and the sync worker.
# ---------------------------------------------------------------------------
class SerialLink:
    def __init__(self):
        self._lock = threading.Lock()
        self._ser = None

    def set(self, ser):
        with self._lock:
            self._ser = ser

    def write(self, data):
        with self._lock:
            if self._ser is None:
                raise IOError("serial port is not open")
            self._ser.write(data)
            try:
                self._ser.flush()
            except Exception:
                pass


def list_serial_ports():
    if list_ports is None:
        print("pyserial is not installed. Run: py -m pip install -r requirements.txt")
        return []
    return [(p.device, p.description) for p in list_ports.comports()]


def open_serial(port, baud):
    if serial is None:
        raise RuntimeError("pyserial is not installed")
    return serial.Serial(port=port, baudrate=baud, bytesize=8,
                         parity="N", stopbits=1, timeout=0.2,
                         write_timeout=1.0)


def local_ipv4s():
    ips = set()
    try:
        for info in socket.getaddrinfo(socket.gethostname(), None, socket.AF_INET):
            ips.add(info[4][0])
    except Exception:
        pass
    try:
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.connect(("8.8.8.8", 80))
        ips.add(s.getsockname()[0])
        s.close()
    except Exception:
        pass
    return sorted(i for i in ips if not i.startswith("127."))


# ---------------------------------------------------------------------------
# Software simulation of the board protocol (NO hardware required).
# --sim-offset N leaves N leftover bytes in the receiver, reproducing the
# 7-byte mis-alignment case from lecture p.20.
# ---------------------------------------------------------------------------
class SimulatedBoard:
    def __init__(self, hub, offset=0, fail=False, period=2.0):
        self.hub = hub
        self.fail = fail
        self.period = period
        self.rx = [0xFF] * max(0, min(6, offset))   # leftover bytes
        self.ack = 0
        self.seq = 0
        self.lock = threading.Lock()

    def write(self, data):
        """Called by the sync worker, exactly like a real serial write."""
        with self.lock:
            for b in data:
                self.ack = (self.ack + 1) % 256
                self.hub.feed_line("ACK,%d" % self.ack, "simulation")
                self.rx.append(b)
                if len(self.rx) == FRAME_LEN:
                    f = list(self.rx)
                    self.rx = []
                    self.hub.feed_line(
                        "TIME,OK" if frame_is_valid(f) else "TIME,INVALID",
                        "simulation")

    def run(self):
        self.hub.feed_line("Hello World", "simulation")
        while not self.hub.stop.is_set():
            self.hub.stop.wait(self.period)
            if self.hub.stop.is_set():
                return
            if self.fail:
                self.hub.feed_line("ERR,DHT11,3", "simulation")
            else:
                self.hub.feed_line(
                    "ENV,%d,14.2,58.0,OK" % self.seq, "simulation")
                self.seq += 1


# ---------------------------------------------------------------------------
# Hub: reader thread + sync worker + HTTP server.
# ---------------------------------------------------------------------------
class Hub:
    def __init__(self, args):
        self.args = args
        self.stop = threading.Event()
        source = "simulation" if args.sim else "device"
        label = "SIM" if args.sim else args.port
        self.state = TelemetryState(label, source)
        self.bus = LineBus()
        self.link = SerialLink()
        if args.sim:
            self.board = SimulatedBoard(self, args.sim_offset,
                                        args.sim_error, args.sim_period)
            self.link.set(self.board)              # write() is polymorphic
        else:
            self.board = None
        self.sync_queue = queue.Queue()
        self.httpd = None

    # every inbound line goes through here (serial reader OR simulation)
    def feed_line(self, line, source=None):
        self.state.handle_line(line, source)
        k = bus_kind(line)
        if k is not None:
            self.bus.publish(k[0], k[1])

    # -- serial reader ----------------------------------------------------
    def reader_loop(self):
        if self.args.sim:
            self.state.set_connected(True, "software simulation board")
            self.board.run()
            return

        buf = bytearray()
        ser = None
        while not self.stop.is_set():
            if ser is None:
                try:
                    ser = open_serial(self.args.port, self.args.baud)
                    self.link.set(ser)
                    buf.clear()
                    self.state.set_connected(True, "%s @ %d" % (self.args.port, self.args.baud))
                    print("[serial] opened %s" % self.args.port)
                except Exception as exc:
                    self.link.set(None)
                    self.state.set_connected(False, str(exc))
                    self.stop.wait(1.0)         # retry the SAME port (T9)
                    continue
            try:
                chunk = ser.read(512)
            except Exception as exc:
                try:
                    ser.close()
                except Exception:
                    pass
                ser = None
                self.link.set(None)
                self.state.set_connected(False, "USB/serial lost: %s" % exc)
                print("[serial] lost, will retry: %s" % exc)
                self.stop.wait(1.0)
                continue

            if not chunk:
                continue                        # read timeout, keep polling
            buf.extend(chunk)
            # LF is the ONLY message boundary; a read may hold half a line
            # or several lines, so unfinished bytes stay in the buffer.
            for raw in split_lines(buf):
                self.feed_line(raw, "device")
            if len(buf) > 4096:                 # defensive: never grow forever
                buf.clear()

        if ser is not None:
            try:
                ser.close()
            except Exception:
                pass

    # -- sync transaction -------------------------------------------------
    def request_sync(self):
        """POST /api/sync: ONLY queue, return 202 immediately."""
        with self.state.lock:
            current = self.state.sync["state"]
        if not self.state.connected:
            self.state.set_sync("error", "device disconnected: sync not executed",
                                http_status=202)
            return {"accepted": True, "queued": False,
                    "reason": "device disconnected", "http_status": 202}
        if current == "pending":
            return {"accepted": True, "queued": False,
                    "reason": "a sync transaction is already running", "http_status": 202}
        self.sync_queue.put(time.monotonic())
        self.state.set_sync("pending", "request queued (HTTP 202)", http_status=202)
        return {"accepted": True, "queued": True,
                "note": "202 = queued only; wait for TIME,OK", "http_status": 202}

    def sync_worker(self):
        while not self.stop.is_set():
            try:
                _ = self.sync_queue.get(timeout=0.3)
            except queue.Empty:
                continue
            try:
                self.run_sync()
            except Exception as exc:
                self.state.set_sync("error", "sync exception: %s" % exc)

    @staticmethod
    def _wait(q, deadline):
        left = deadline - time.monotonic()
        if left <= 0:
            return None
        try:
            return q.get(timeout=left)
        except queue.Empty:
            return None

    def run_sync(self):
        q = self.bus.subscribe()
        deadline = time.monotonic() + SYNC_TIMEOUT   # ONE deadline, shared
        try:
            self.state.set_sync("pending", "sync transaction started",
                                probe_n=None, pad=None, frame=None)
            LineBus.drain(q)
            # ---- Phase 1: 7 x 0xFF probe --------------------------------
            self.state.set_sync("pending", "probe: sending 7 x 0xFF")
            try:
                self.link.write(PROBE * FRAME_LEN)
            except Exception as exc:
                self.state.set_sync("error", "probe write failed: %s" % exc)
                return

            probe_acks = 0
            n = None
            while True:
                item = self._wait(q, deadline)
                if item is None:
                    self.state.set_sync("timeout", "no TIME,INVALID during probe (3 s)")
                    return
                kind, value, _ = item
                if kind == "ACK":
                    probe_acks += 1
                elif kind == "TIME" and value == "INVALID":
                    n = probe_acks
                    break
                elif kind == "TIME" and value == "OK":
                    self.state.set_sync("error", "unexpected TIME,OK during probe")
                    return
            if not (1 <= n <= FRAME_LEN):
                self.state.set_sync("invalid", "probe N out of range: %d" % n)
                return
            self.state.set_sync("pending", "probe: TIME,INVALID after ACK #%d" % n,
                                probe_n=n)

            # ---- Phase 2: flush the partially filled next frame ----------
            pad = n % FRAME_LEN
            LineBus.drain(q)
            if pad:
                self.link.write(PROBE * pad)
                self.state.set_sync("pending", "padding %d x 0xFF" % pad, pad=pad)
                while True:
                    item = self._wait(q, deadline)
                    if item is None:
                        self.state.set_sync("timeout", "no boundary-clear TIME (3 s)")
                        return
                    if item[0] == "TIME" and item[1] == "INVALID":
                        break
                    if item[0] == "TIME" and item[1] == "OK":
                        self.state.set_sync("error", "unexpected TIME,OK while padding")
                        return
            else:
                self.state.set_sync("pending", "boundary already aligned (N=7)", pad=0)

            # ---- Phase 3: REAL date frame, fresh PC clock ---------------
            LineBus.drain(q)        # discard any trailing probe/pad lines
            frame = pc_time_frame()
            self.link.write(bytes(frame))
            self.state.set_sync("pending",
                                "real date sent %s, waiting for TIME,OK" % frame,
                                frame=frame)
            while True:
                item = self._wait(q, deadline)
                if item is None:
                    self.state.set_sync("timeout", "no TIME for real date (3 s)")
                    return
                if item[0] != "TIME":
                    continue
                if item[1] == "OK":
                    self.state.set_sync("ok", "TIME,OK received for the real date frame")
                else:
                    self.state.set_sync("invalid",
                                        "TIME,%s for the real date frame" % item[1])
                return
        finally:
            self.bus.unsubscribe(q)

    # -- HTTP -------------------------------------------------------------
    def start_http(self):
        hub = self

        class Handler(BaseHTTPRequestHandler):
            server_version = "LabHost/1.0"

            def log_message(self, fmt, *a):
                pass                              # keep the console readable

            def _send(self, code, body, ctype):
                data = body if isinstance(body, bytes) else body.encode("utf-8")
                self.send_response(code)
                self.send_header("Content-Type", ctype)
                self.send_header("Content-Length", str(len(data)))
                self.send_header("Cache-Control", "no-store")
                self.send_header("Access-Control-Allow-Origin", "*")
                self.end_headers()
                try:
                    self.wfile.write(data)
                except (BrokenPipeError, ConnectionResetError):
                    pass

            def do_GET(self):
                path = urlparse(self.path).path
                if path in ("/", "/index.html"):
                    f = STATIC_DIR / "index.html"
                    if not f.is_file():
                        self._send(500, "static/index.html missing", "text/plain; charset=utf-8")
                        return
                    self._send(200, f.read_bytes(), "text/html; charset=utf-8")
                elif path == "/api/data":
                    self._send(200,
                               json.dumps(hub.state.snapshot(), ensure_ascii=False),
                               "application/json; charset=utf-8")
                else:
                    self._send(404, "not found", "text/plain; charset=utf-8")

            def do_POST(self):
                path = urlparse(self.path).path
                if path != "/api/sync":
                    self._send(404, "not found", "text/plain; charset=utf-8")
                    return
                length = int(self.headers.get("Content-Length", "0") or 0)
                if length:
                    self.rfile.read(length)
                result = hub.request_sync()
                self._send(202,
                           json.dumps(result, ensure_ascii=False),
                           "application/json; charset=utf-8")

            def do_OPTIONS(self):
                self.send_response(204)
                self.send_header("Access-Control-Allow-Origin", "*")
                self.send_header("Access-Control-Allow-Methods", "GET, POST, OPTIONS")
                self.send_header("Access-Control-Allow-Headers", "Content-Type")
                self.end_headers()

        class Server(ThreadingHTTPServer):
            address_family = socket.AF_INET      # IPv4 only, 0.0.0.0
            allow_reuse_address = True
            daemon_threads = True

        self.httpd = Server(("0.0.0.0", self.args.http), Handler)
        self.httpd.hub = self
        t = threading.Thread(target=self.httpd.serve_forever, name="http", daemon=True)
        t.start()

    def run(self):
        self.start_http()
        threading.Thread(target=self.reader_loop, name="serial", daemon=True).start()
        threading.Thread(target=self.sync_worker, name="sync", daemon=True).start()

        print("=" * 66)
        print("  Lab host ready  |  source=%s  com=%s  baud=%d" %
              (self.state.source, self.state.com_label, self.args.baud))
        print("  This PC : http://127.0.0.1:%d/" % self.args.http)
        for ip in local_ipv4s():
            print("  Phone   : http://%s:%d/   (same LAN / hotspot)" % (ip, self.args.http))
        print("  0.0.0.0 is the LISTEN address, not a browser URL.")
        print("  Close any serial assistant first: only ONE program owns the COM port.")
        print("  Ctrl+C to stop.")
        print("=" * 66)

        try:
            while not self.stop.is_set():
                time.sleep(0.5)
        except KeyboardInterrupt:
            print("\n[stop] shutting down")
        finally:
            self.stop.set()
            if self.httpd:
                self.httpd.shutdown()


def main(argv=None):
    ap = argparse.ArgumentParser(description="USART telemetry + mobile web monitor host")
    ap.add_argument("--list", action="store_true", help="list COM ports and exit")
    ap.add_argument("--port", help="serial port, e.g. COM3 (Windows) or /dev/ttyUSB0")
    ap.add_argument("--baud", type=int, default=DEFAULT_BAUD)
    ap.add_argument("--http", type=int, default=DEFAULT_HTTP)
    ap.add_argument("--sim", action="store_true",
                    help="run a software-simulated board instead of real hardware")
    ap.add_argument("--sim-offset", type=int, default=0,
                    help="simulate N leftover bytes in the board receiver (0..6)")
    ap.add_argument("--sim-error", action="store_true",
                    help="simulate a sensor failure (ERR,DHT11,3 only)")
    ap.add_argument("--sim-period", type=float, default=2.0)
    args = ap.parse_args(argv)

    if args.list:
        ports = list_serial_ports()
        if not ports:
            print("No serial port found (or pyserial missing).")
        for dev, desc in ports:
            print("%-12s %s" % (dev, desc))
        print("\nThen: py server.py --port <COM> --http 8765")
        return 0

    if not args.sim and not args.port:
        print("Specify --port COM3 (see --list) or --sim for a software board.")
        print("Example: py server.py --port COM3 --http 8765")
        return 2

    if not STATIC_DIR.is_dir():
        print("WARNING: static/ directory is missing; GET / will return 500.")

    Hub(args).run()
    return 0


if __name__ == "__main__":
    sys.exit(main())
