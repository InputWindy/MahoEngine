"""Deterministic supervisor standby tests, without a pool, worker or real timer."""
from datetime import datetime
import json
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "Pool"))
import goal_watch as watch


class Clock:
    def __init__(self):
        self.elapsed = 0.0
        self.epoch = 1_800_000_000
        self.samples = []
        self.on_sleep = None

    def time(self):
        return self.epoch + self.elapsed

    def monotonic(self):
        return self.elapsed

    def sleep(self, seconds):
        if not 0 < seconds <= 2:
            raise AssertionError(f"Unexpected pause polling delay {seconds}")
        self.samples.append(seconds)
        self.elapsed += seconds
        if self.on_sleep:
            self.on_sleep()


class Standby(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.state = Path(tmp.name)
        self.pool = self.state / "pool"
        self.pause = self.pool / "pause.request"
        self.heartbeat = self.pool / "standby.json"
        self.clock = Clock()
        timer = patch.object(watch, "time", self.clock)
        timer.start()
        self.addCleanup(timer.stop)

    def test_waits_until_second_check_and_cleans_up(self):
        seen, beats = [], []

        def probe():
            seen.append(self.clock.elapsed)
            return len(seen) == 2

        def inspect():
            doc = watch.status(self.state)
            self.assertIsNotNone(doc)
            self.assertEqual(doc["pid"], os.getpid())
            for key in ("updated", "nextCheck", "deadline"):
                self.assertTrue(doc[key].endswith("Z"))
            stamps = {k: datetime.fromisoformat(doc[k]).timestamp() - self.clock.epoch
                      for k in ("updated", "nextCheck", "deadline")}
            self.assertEqual(stamps["deadline"], 175)
            self.assertEqual(stamps["nextCheck"], 120 if seen else 60)
            beats.append(stamps["updated"])

        self.clock.on_sleep = inspect
        self.assertTrue(watch.wait(self.state, 175, probe))
        self.assertEqual(seen, [60, 120])
        self.assertEqual(sorted(set(beats)), list(range(0, 120, 10)))
        self.assertIsNone(watch.status(self.state))
        self.assertEqual(list(self.pool.iterdir()), [])

    def test_timeout_without_last_chance_poll(self):
        probe = Mock(return_value=False)
        self.assertFalse(watch.wait(self.state, 0, probe))
        self.assertFalse(self.pool.exists())
        self.assertFalse(watch.wait(self.state, 4.5, probe, interval=1.5))
        self.assertEqual(self.clock.elapsed, 4.5)
        self.assertEqual(probe.call_count, 2)
        self.assertFalse(self.heartbeat.exists())
        with self.assertRaises(ValueError):
            watch.wait(self.state, 10, probe, interval=0)

    def test_preexisting_pause_and_pause_during_sleep(self):
        self.pause.mkdir(parents=True)
        probe = Mock(return_value=True)
        self.assertFalse(watch.wait(self.state, 600, probe))
        self.assertFalse(self.clock.samples)
        self.pause.rmdir()

        def pause():
            if self.clock.elapsed >= 5:
                self.pause.touch()
                self.assertIsNone(watch.status(self.state))

        self.clock.on_sleep = pause
        self.assertFalse(watch.wait(self.state, 600, probe))
        self.assertLessEqual(self.clock.elapsed, 7)
        probe.assert_not_called()
        self.assertTrue(self.pause.exists())
        self.assertFalse(self.heartbeat.exists())

    def test_pause_or_deadline_wins_over_positive_probe(self):
        def pause():
            self.pause.mkdir()
            return True

        def slow():
            self.clock.elapsed += 8
            return True

        self.assertFalse(watch.wait(self.state, 10, pause, interval=3))
        self.pause.rmdir()
        self.assertFalse(watch.wait(self.state, 10, slow, interval=3))
        self.assertFalse(self.heartbeat.exists())

    def test_probe_error_propagates_and_releases_heartbeat(self):
        def fail():
            self.assertIsNotNone(watch.status(self.state))
            raise RuntimeError("probe aborted")

        with self.assertRaisesRegex(RuntimeError, "probe aborted"):
            watch.wait(self.state, 12, fail, interval=2)
        self.assertFalse(self.heartbeat.exists())

    def test_status_rejects_expired_or_corrupt_heartbeats_without_writing(self):
        self.assertIsNone(watch.status(self.state))
        self.assertFalse(self.pool.exists())
        self.pool.mkdir()
        now = self.clock.time()
        doc = {"pid": os.getpid(), "updated": watch._utc(now), "nextCheck": watch._utc(now + 60),
               "deadline": watch._utc(now + 90)}
        raw = json.dumps(doc).encode()
        self.heartbeat.write_bytes(raw)
        self.assertEqual(watch.status(self.state), doc)
        self.clock.elapsed = 31
        self.assertIsNone(watch.status(self.state))
        self.assertEqual(self.heartbeat.read_bytes(), raw)
        self.clock.elapsed = 0
        for change in ({"pid": True}, {"updated": "bad"}, {"nextCheck": watch._utc(now + 91)},
                       {"updated": watch._utc(now + 1)}, {"nextCheck": doc["updated"], "deadline": doc["updated"]}):
            with self.subTest(change=change):
                self.heartbeat.write_text(json.dumps({**doc, **change}), encoding="utf8")
                self.assertIsNone(watch.status(self.state))
        for broken in (b"{", b"\xff", b"x" * 3000, b'{"pid":1,' + raw[1:]):
            self.heartbeat.write_bytes(broken)
            self.assertIsNone(watch.status(self.state))
            self.assertEqual(self.heartbeat.read_bytes(), broken)

    def test_does_not_delete_a_replacement(self):
        def replace():
            self.heartbeat.write_bytes(b"replacement")
            return True

        self.assertTrue(watch.wait(self.state, 10, replace, interval=2))
        self.assertEqual(self.heartbeat.read_bytes(), b"replacement")


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0]])
