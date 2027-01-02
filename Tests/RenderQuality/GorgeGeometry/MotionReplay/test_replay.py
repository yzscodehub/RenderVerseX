"""CPU-only rejection tests for the walk receipt, submissions and timing contract."""
import unittest

import replay as r


def sample(mode="stream", fault=False):
    sha = "a"*64
    data = dict(node=74, firstIndex=0, indexCount=384, omittedClusters=1198)
    page = dict(bufferSha256=sha, ranges=[data], size=30352)
    manifest = dict(indexSha256="b"*64, pages=[page, page])
    loaded = dict(page=0, buffer=11, bytes=1536, bufferSha256=sha)
    stream = mode == "stream"
    report = dict(schema="RVX.Gorge.Walk.v1", valid=True, mode=mode, indexSha256=manifest["indexSha256"],
                  meshSlot=2, meshGeneration=3, sourceRevision=1, contentRevision=5, originalBuffer=10,
                  uploadCompletion=7, frames=1, draws=1, reads=int(stream)+int(fault),
                  readBytes=page["size"]*(int(stream)+int(fault)), uploads=int(stream),
                  uploadedBytes=1536*int(stream), peakAllocatedBytes=r.pages.CAP*int(stream), errors=int(fault),
                  rejectedPages=[1] if fault else [], pages=[loaded] if stream else [])
    selected = stream and not fault
    frame = dict(frame=4100, tick=r.pages.STRIDE if fault else 0, completion=4200, qualified=1, requested=int(fault),
                 resident=0 if selected else -1, buffer=11 if selected else 0, draws=1, selected=int(selected))
    draw = dict(frame=4100, tick=frame["tick"], completion=4200, qualified=1, node=74, mesh=211,
                materialSlot=5, meshSlot=2, meshGeneration=3, inputCount=460416,
                submittedCount=384 if selected else 460416, firstIndex=0, originalBuffer=10,
                boundBuffer=11 if selected else 10, decision="selected" if selected else "missing" if fault else "source",
                page=frame["requested"])
    frames = [frame]
    if fault:
        report["frames"] = 2
        frames.insert(0, dict(frame, frame=4099, tick=r.pages.STRIDE-1, completion=4199, requested=0, resident=0, buffer=11, draws=0))
    return frames, [draw], report, manifest, mode, 1 if fault else None


class ReplayTests(unittest.TestCase):
    def test_valid_trace(self):
        for args in (sample(), sample("source"), sample(fault=True)):
            frames, draws = r.trace(*args)
            self.assertEqual(draws[4100][74]["page"], frames[4100]["requested"])

    def test_repeated_simulation_tick(self):
        frames, draws, report, *args = sample()
        frames.append(dict(frames[0], frame=4101, completion=4201))
        draws.append(dict(draws[0], frame=4101, completion=4201))
        report.update(frames=2, draws=2)
        r.trace(frames, draws, report, *args)
        frames[-1]["completion"] = 4200
        with self.assertRaises(ValueError):
            r.trace(frames, draws, report, *args)

    def test_receipt_and_budget(self):
        for key, value in (("valid",False), ("indexSha256","0"*64), ("readBytes",1), ("reads",0),
                           ("errors",1), ("peakAllocatedBytes",3*r.pages.CAP+1), ("uploads",2),
                           ("uploadedBytes",1537), ("uploadCompletion",4200), ("draws",2)):
            with self.subTest(key=key), self.assertRaises(ValueError):
                args = sample()
                args[2][key] = value
                r.trace(*args)
        for key, value in (("page",1), ("buffer",10), ("bufferSha256","c"*64), ("bytes",1537)):
            with self.subTest(key=key), self.assertRaises(ValueError):
                args = sample()
                args[2]["pages"][0][key] = value
                r.trace(*args)

    def test_corruption_must_be_reported_and_unbound(self):
        for key, value in (("errors",0), ("rejectedPages",[]), ("rejectedPages",[0])):
            with self.subTest(key=key), self.assertRaises(ValueError):
                args = sample(fault=True)
                args[2][key] = value
                r.trace(*args)
        args = sample(fault=True)
        args[0][-1].update(resident=0, buffer=11)
        with self.assertRaises(ValueError):
            r.trace(*args)

    def test_per_draw_rejections(self):
        for key, value in (("node",75), ("tick",1), ("page",1), ("frame",4101), ("completion",4201),
                           ("firstIndex",1), ("inputCount",3), ("submittedCount",3), ("originalBuffer",11),
                           ("meshGeneration",4), ("boundBuffer",10), ("decision","full-range")):
            with self.subTest(key=key), self.assertRaises(ValueError):
                args = sample()
                args[1][0][key] = value
                r.trace(*args)
        args = sample()
        args[1].append(args[1][0])
        with self.assertRaisesRegex(ValueError, "Duplicate"):
            r.trace(*args)

    def test_source_and_fallback_cannot_bind_page(self):
        for args in (sample("source"), sample(fault=True)):
            args[1][0]["boundBuffer"] = 11
            with self.assertRaises(ValueError):
                r.trace(*args)
        args = sample()
        args[0][0]["selected"] = 0
        args[1][0].update(decision="projection-fallback", boundBuffer=10, submittedCount=460416)
        r.trace(*args)

    def test_control_and_empty_page(self):
        args = sample()
        args[0][0]["selected"] = 0
        args[1][0].update(node=75, mesh=212, inputCount=60522, submittedCount=60522, decision="control",
                          originalBuffer=12, boundBuffer=12)
        r.trace(*args)
        args[1][0].update(originalBuffer=11, boundBuffer=11)
        with self.assertRaises(ValueError):
            r.trace(*args)
        args = sample(fault=True)
        empty = r.pages.sha(b"")
        args[3]["pages"][1] = dict(bufferSha256=empty, size=4, ranges=[])
        args[2].update(errors=0, rejectedPages=[], readBytes=30356)
        args[2]["pages"].append(dict(page=1, bytes=0, buffer=0, bufferSha256=empty))
        args[0][-1].update(resident=1)
        args[1][0].update(decision="full-range")
        r.trace(*args[:-1])
        args[0][-1].update(buffer=11)
        with self.assertRaises(ValueError):
            r.trace(*args[:-1])

    def test_tick_is_not_frame_sequence(self):
        frame = sample()[0][0]
        r.bind(frame, 1, 4200)
        for tick, completion in ((0,4200), (4100,4200), (1,4201)):
            with self.assertRaises(ValueError):
                r.bind(frame, tick, completion)
        frame.update(tick=30, requested=0)
        with self.assertRaises(ValueError):
            r.bind(frame, 31, 4200)

    def test_unobserved_publication(self):
        args = sample()
        report = args[2]
        report["pages"].append(dict(report["pages"][0]))
        report.update(uploads=2, uploadedBytes=3072, reads=2, readBytes=60704)
        with self.assertRaisesRegex(ValueError, "Publication order"):
            r.trace(*args)

    def test_unequal_timing_work(self):
        row = dict(fingerprint={}, routeHash="same", measured=dict(timestampFrequency=1000))
        runs = [dict(row, arm=arm, wallStartNs=2*i+1, wallEndNs=2*i+2)
                for i,arm in enumerate(("source","stream","stream","source"))]
        work = [[dict.fromkeys(r.profile.bench.WORK_COUNTERS,1)] for _ in runs]
        work[1][0]["visibleObjects"] = 2
        with self.assertRaisesRegex(ValueError, "workload drift"):
            r.timing_report(dict(runs=runs),work)
        runs[1]["routeHash"] = "drift"
        with self.assertRaisesRegex(ValueError, "route"):
            r.timing_report(dict(runs=runs),work)


if __name__ == "__main__":
    unittest.main()
