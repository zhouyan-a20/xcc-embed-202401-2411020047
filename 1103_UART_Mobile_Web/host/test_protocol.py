#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
Software-simulation regression tests (NO real hardware).

These tests exercise the host parser, cache semantics and the 0xFF boundary
recovery algorithm against a simulated board.  They are SOFTWARE EVIDENCE
only: power, timing of the real DHT11, USB/CDC behaviour, Wi-Fi/hotspot and
phone-to-PC reachability still need real-board verification (see T1-T10).

Run:  py test_protocol.py
"""

from __future__ import annotations

import argparse
import queue
import sys
import time
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import server  # noqa: E402


def make_hub(offset=0, fail=False):
    args = argparse.Namespace(
        sim=True, sim_offset=offset, sim_error=fail, sim_period=2.0,
        port=None, baud=115200, http=8765, list=False,
    )
    hub = server.Hub(args)
    hub.state.set_connected(True, "software simulation")
    return hub


def make_state():
    st = server.TelemetryState("TEST", "device")
    st.set_connected(True, "test link up")   # a disconnected link is never "normal"
    return st


def drain_bus(q):
    out = []
    while True:
        try:
            out.append(q.get_nowait())
        except queue.Empty:
            return out


class TestLineFraming(unittest.TestCase):
    def test_half_line_stays_in_buffer(self):
        buf = bytearray(b"ENV,1,14.2,58.")
        self.assertEqual(list(server.split_lines(buf)), [])
        self.assertEqual(bytes(buf), b"ENV,1,14.2,58.")

    def test_sticky_packets_and_tail(self):
        buf = bytearray(b"ENV,1,14.2,58.")
        self.assertEqual(list(server.split_lines(buf)), [])
        # The next read completes the half line AND carries three more lines
        # plus an unfinished tail.
        buf.extend(b"0,OK\nERR,DHT11,3\nACK,9\nTIME,OK\npartial")
        lines = list(server.split_lines(buf))
        self.assertEqual(lines, ["ENV,1,14.2,58.0,OK", "ERR,DHT11,3",
                                "ACK,9", "TIME,OK"])
        self.assertEqual(bytes(buf), b"partial")

    def test_bus_kind(self):
        self.assertEqual(server.bus_kind("ACK,17"), ("ACK", "17"))
        self.assertEqual(server.bus_kind("TIME,INVALID"), ("TIME", "INVALID"))
        self.assertIsNone(server.bus_kind("ENV,1,20.0,50.0,OK"))


class TestParsingAndCache(unittest.TestCase):
    def test_env_valid(self):
        st = make_state()
        st.handle_line("ENV,12,14.2,58.0,OK")
        s = st.snapshot()
        self.assertEqual(s["temperature"], 14.2)
        self.assertEqual(s["humidity"], 58.0)
        self.assertEqual(s["seq"], 12)
        self.assertEqual(s["sensor_status"], "ok")
        self.assertFalse(s["stale"])
        self.assertTrue(s["display_ok"])

    def test_bad_env_never_enters_cache(self):
        st = make_state()
        for line in ("ENV,1,nan,50.0,OK", "ENV,2,inf,50.0,OK",
                     "ENV,3,999.0,50.0,OK", "ENV,4,20.0,150.0,OK",
                     "ENV,5,20.0,50.0,BAD", "ENV,x,20.0,50.0,OK",
                     "ENV,6,20.0,OK"):
            st.handle_line(line)
        self.assertIsNone(st.latest)
        kinds = [e["kind"] for e in st.events]
        self.assertIn("rejected", kinds)

    def test_err_keeps_last_value_and_time(self):
        st = make_state()
        st.handle_line("ENV,1,20.1,50.0,OK")
        last, mono = st.latest, st.last_valid_at
        st.handle_line("ERR,DHT11,3")
        self.assertIs(st.latest, last)
        self.assertEqual(st.last_valid_at, mono)
        self.assertEqual(st.sensor_status, "error")
        self.assertEqual(st.snapshot()["last_error"], "ERR,DHT11,3")

    def test_stale_after_7_seconds(self):
        st = make_state()
        st.handle_line("ENV,1,20.0,50.0,OK")
        self.assertFalse(st.snapshot()["stale"])
        st.last_valid_at = time.monotonic() - 8.0
        s = st.snapshot()
        self.assertTrue(s["stale"])
        self.assertFalse(s["display_ok"])

    def test_history_capped_at_180_and_not_persistent(self):
        st = make_state()
        for i in range(250):
            st.handle_line("ENV,%d,20.0,50.0,OK" % i)
        self.assertEqual(len(st.history), 180)
        self.assertEqual(st.snapshot()["history_count"], 180)
        fresh = make_state()          # "server restart" -> empty cache
        self.assertEqual(fresh.snapshot()["history_count"], 0)

    def test_hello_world_and_seq_rollback_clear_sync_hint(self):
        st = make_state()
        st.set_sync("ok", "TIME,OK")
        st.handle_line("Hello World")
        self.assertEqual(st.sync["state"], "idle")
        st.set_sync("ok", "TIME,OK")
        st.handle_line("ENV,9,20.0,50.0,OK")
        st.handle_line("ENV,2,20.0,50.0,OK")
        self.assertEqual(st.sync["state"], "idle")

    def test_disconnected_is_never_normal(self):
        st = make_state()
        st.handle_line("ENV,1,20.0,50.0,OK")
        st.set_connected(True)
        self.assertTrue(st.snapshot()["display_ok"])
        st.set_connected(False)
        s = st.snapshot()
        self.assertEqual(s["sensor_status"], "disconnected")
        self.assertFalse(s["display_ok"])

    def test_event_source_is_recorded(self):
        st = make_state()
        st.handle_line("ENV,1,20.0,50.0,OK", "simulation")
        st.handle_line("ERR,DHT11,3", "device")
        sources = {e["source"] for e in st.events}
        self.assertIn("simulation", sources)
        self.assertIn("device", sources)


class TestFrameAndProbe(unittest.TestCase):
    def test_0xff_illegal_in_every_field(self):
        base = server.pc_time_frame()
        for pos in range(7):
            f = list(base)
            f[pos] = 255
            self.assertFalse(server.frame_is_valid(f), "field %d accepted 0xFF" % pos)

    def test_valid_pc_frame(self):
        self.assertTrue(server.frame_is_valid(server.pc_time_frame()))

    def test_illegal_complete_date_is_rejected(self):
        hub = make_hub(0)
        q = hub.bus.subscribe()
        hub.board.write(bytes([26, 13, 1, 2, 0, 0, 0]))   # month = 13
        times = [i[1] for i in drain_bus(q) if i[0] == "TIME"]
        self.assertEqual(times, ["INVALID"])

    def test_ack_counter_wraps_at_255(self):
        hub = make_hub(0)
        hub.board.ack = 254
        q = hub.bus.subscribe()
        hub.board.write(b"\xff\xff\xff")
        acks = [i[1] for i in drain_bus(q) if i[0] == "ACK"]
        self.assertEqual(acks, ["255", "0", "1"])

    def test_boundary_recovery_for_all_offsets(self):
        """Lecture p.20: all six non-zero offsets plus the zero-offset case."""
        for offset in range(7):
            with self.subTest(offset=offset):
                hub = make_hub(offset)
                r = hub.request_sync()
                self.assertEqual(r["http_status"], 202)
                self.assertTrue(r["queued"])
                hub.run_sync()
                sy = hub.state.sync
                self.assertEqual(sy["state"], "ok", (offset, sy))
                self.assertEqual(sy["probe_n"], 7 - offset, offset)
                self.assertEqual(sy["pad"], (7 - offset) % 7, offset)
                self.assertTrue(server.frame_is_valid(sy["frame"]))
                self.assertEqual(hub.board.rx, [], "receiver not flushed")

    def test_ack_wrap_during_sync(self):
        hub = make_hub(1)
        hub.board.ack = 250          # counter wraps in the middle of a transaction
        hub.request_sync()
        hub.run_sync()
        self.assertEqual(hub.state.sync["state"], "ok")

    def test_stale_time_is_not_this_transaction_result(self):
        hub = make_hub(0)
        hub.feed_line("TIME,OK", "device")   # old TIME before any subscription
        hub.request_sync()
        hub.run_sync()
        self.assertEqual(hub.state.sync["state"], "ok")
        self.assertIsNotNone(hub.state.sync["frame"])   # real frame was sent

    def test_202_is_not_success_and_no_duplicate_queue(self):
        hub = make_hub(0)
        r1 = hub.request_sync()
        self.assertEqual(r1["http_status"], 202)
        self.assertEqual(hub.state.sync["state"], "pending")   # NOT ok
        r2 = hub.request_sync()
        self.assertFalse(r2["queued"])

    def test_sync_refused_when_disconnected(self):
        hub = make_hub(0)
        hub.state.set_connected(False)
        r = hub.request_sync()
        self.assertEqual(r["http_status"], 202)
        self.assertFalse(r["queued"])
        self.assertEqual(hub.state.sync["state"], "error")


class TestSimulatedSensorFailure(unittest.TestCase):
    def test_error_stream_marks_expired(self):
        st = make_state()
        st.handle_line("ENV,1,20.0,50.0,OK")
        for _ in range(3):
            st.handle_line("ERR,DHT11,3", "simulation")
        st.last_valid_at = time.monotonic() - 9.0
        s = st.snapshot()
        self.assertEqual(s["sensor_status"], "error")
        self.assertTrue(s["stale"])
        self.assertEqual(s["temperature"], 20.0)   # old value still visible
        self.assertFalse(s["display_ok"])


if __name__ == "__main__":
    print("=" * 70)
    print("SOFTWARE SIMULATION ONLY - these are not real-board results (T1-T10).")
    print("=" * 70)
    unittest.main(verbosity=2)
