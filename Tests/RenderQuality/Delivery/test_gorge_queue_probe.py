"""Synthetic per-presentation counter-copy and completion controls."""
from copy import deepcopy
import unittest

import gorge_queue_probe as probe


def sample(mode):
    lines = []
    frames = [dict(frameSequence=t+31, tick=t, requestId=t-897) for t in probe.CAPTURE]
    for tick in probe.TICKS:
        frame, serial, slot = tick+31, tick+7000, (tick+1) % 3
        capture = int(tick >= 898)
        queue = 0 if capture or tick == 1 or mode == "copy" else 2
        wait = 2 if capture else int(mode == "wait")
        completed = frame if wait else frame-2
        lines.append(f"[12:34:56] [RENDER] [info] RVX_Q56_COPY tick={tick-1} frame={frame} "
                     f"capture={capture} queue={queue} rhiSlot={slot}")
        if tick > 1:
            lines.append(f"[12:34:56] [RHI] [info] RVX_Q56_VK serial={serial} rhiSlot={slot} graphics=0 "
                         "compute=2 copy=5 batches=45 terminal=44 edges=152 cross=53")
        lines.append(f"[12:34:56] [CORE] [info] RVX_Q56_SUBMIT frame={frame} contextSlot={tick%2} "
                     f"rhiSlot={slot} serial={serial}")
        lines.append(f"[12:34:56] [CORE] [info] RVX_Q56_HOST tick={tick} frame={frame} capture={capture} "
                     f"wait={wait} completed={completed}")
    lines.append("[12:34:57] [CORE] [info] RVX_Q56_SUBMIT frame=933 contextSlot=0 rhiSlot=2 serial=7999")
    header = ("[12:34:55] [RHI] [debug] Command queues created (Graphics family 0, Compute family 2, Copy family 5)\n"
              "[12:34:55] [CORE] [debug] FrameSynchronizer initialized with 2 frames\n")
    return (header+"\n".join(lines)+"\n").encode(), frames


class QueueControls(unittest.TestCase):
    def setUp(self):
        self.log, self.frames = sample("control")
        self.data = probe.records(self.log)

    def check(self, data=None, mode="control"):
        return probe.correlate(self.data if data is None else data, mode, self.frames)

    def test_true_presentation_identity_and_two_slot_domains(self):
        rows = self.check()
        self.assertEqual(len(rows), 900)
        self.assertEqual((rows[0]["frame"], rows[-1]["frame"]), (32, 931))
        self.assertIsNone(rows[0]["plan"])
        self.assertEqual(probe.totals(rows[:-3])["actualQueues"], {"0":1, "2":896})
        self.assertEqual(probe.totals(rows[-3:])["explicitWaits"], 3)
        self.assertEqual((rows[0]["contextSlot"], rows[0]["rhiSlot"]), (1, 2))
        self.assertEqual(rows[1]["plan"]["serial"], 7002)

    def test_two_distinct_factors(self):
        for mode in ("copy", "wait"):
            data = probe.records(sample(mode)[0])
            totals = probe.totals(self.check(data, mode)[:-3])
            self.assertEqual(totals["explicitWaits"], 897 if mode == "wait" else 0)
            self.assertEqual(totals["actualQueues"].get("2", 0), 896 if mode == "wait" else 0)
            with self.assertRaises(ValueError):
                self.check(data, "control")
        mixed = probe.records(sample("wait")[0])
        mixed["COPY"][34]["queue"] = 0
        with self.assertRaises(ValueError):
            self.check(mixed, "wait")

    def test_wrong_ticks_slots_queues_or_wait_can_never_match(self):
        for tag, ix, field, value in (("COPY", 32, "tick", 1), ("COPY", 34, "queue", 0),
                                     ("COPY", 929, "queue", 2), ("SUBMIT", 33, "rhiSlot", 2),
                                     ("SUBMIT", 34, "serial", 7001), ("HOST", 929, "completed", 928),
                                     ("HOST", 32, "completed", 33), ("HOST", 34, "wait", 1),
                                     ("VK", 7002, "terminal", 45), ("VK", 7003, "graphics", 1),
                                     ("VK", 7004, "cross", 153), ("VK", 7002, "rhiSlot", 2)):
            with self.subTest(tag=tag, field=field):
                record = self.data[tag][ix]
                prev = record[field]
                self.assertNotEqual(prev, value)
                record[field] = value
                with self.assertRaises(ValueError):
                    self.check()
                record[field] = prev

    def test_duplicate_malformed_and_unbound_records(self):
        for line in (self.log.splitlines()[2], self.log.splitlines()[3] + b" extra",
                     b"[00:00:00] [CORE] [info] RVX_Q56_OTHER tag=3",
                     self.log.splitlines()[2].replace(b"RENDER", b"CORE")):
            with self.assertRaises(ValueError):
                probe.records(self.log+line)
        for domain, key in (("HOST", 32), ("VK", 7002), ("COPY", 44), ("SUBMIT", 38)):
            data = deepcopy(self.data)
            del data[domain][key]
            with self.assertRaises((ValueError, KeyError)):
                self.check(data)

    def test_cross_stream_order_is_bound_to_each_presentation(self):
        lines = self.log.splitlines()
        for a, b in ((2, 3), (3, 4), (4, 5), (5, 6), (6, 7)):
            changed = lines.copy()
            changed[a], changed[b] = changed[b], changed[a]
            with self.subTest(a=a, b=b), self.assertRaises(ValueError):
                self.check(probe.records(b"\n".join(changed)))

    def test_runtime_device_declarations_must_agree(self):
        for key, replacement in ((b"Copy family 5", b"Copy family 4"), (b"with 2 frames", b"with 3 frames")):
            with self.assertRaises(ValueError):
                self.check(probe.records(self.log.replace(key, replacement)))

    def test_in_range_but_stale_slots_and_nonterminal_graphics_batch(self):
        data = deepcopy(self.data)
        for key in ("COPY", "SUBMIT"):
            data[key][33]["rhiSlot"] = data[key][32]["rhiSlot"]
        data["VK"][7002]["rhiSlot"] = data["COPY"][33]["rhiSlot"]
        with self.assertRaises(ValueError):
            self.check(data)
        data = deepcopy(self.data)
        data["SUBMIT"][33]["contextSlot"] = data["SUBMIT"][32]["contextSlot"]
        with self.assertRaises(ValueError):
            self.check(data)
        data = deepcopy(self.data)
        data["VK"][7002]["terminal"] = 1
        with self.assertRaises(ValueError):
            self.check(data)

    def test_observer_requires_unchanged_non_host_files(self):
        data = {f"file{i}":"b" for i in range(352)}
        data[probe.inventory.HOST] = "original"
        other = dict(data)
        with self.assertRaises(ValueError):
            probe.compare_hosts(data, other)
        other[probe.inventory.HOST] = "observer"
        probe.compare_hosts(data, other)
        other["file17"] = "changed"
        with self.assertRaises(ValueError):
            probe.compare_hosts(data, other)

    def test_arms_are_disjoint_and_ordered(self):
        arms = {mode:dict(builds={"host":dict(start=f"2026-12-29T10:0{2*i}:00Z"),
                                 "r6-window-adaptive-observe-vulkan":dict(end=f"2026-12-29T10:0{2*i+1}:00Z")})
                for i, mode in enumerate(probe.MODES)}
        probe.serial_arms(arms)
        arms["wait"]["builds"]["host"]["start"] = "2026-12-29T10:02:59Z"
        with self.assertRaises(ValueError):
            probe.serial_arms(arms)


if __name__ == "__main__":
    unittest.main()
