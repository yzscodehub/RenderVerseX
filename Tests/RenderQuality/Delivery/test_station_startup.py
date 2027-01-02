"""Validate startup evidence independently of the rendering comparisons."""
import unittest

import station_startup as startup


class StartupTests(unittest.TestCase):
    def setUp(self):
        self.ids = ["sky"] + [f"model{i}" for i in range(9)]
        self.events = []

        def event(name, at, thread=1, duration=0, **fields):
            self.events.append(dict(name=name, completed=True, threadId=thread, timestampNs=at, durationNs=duration,
                                    attributes=fields))

        event("SetupReturned", 1, success=True)
        for i, name in enumerate(self.ids):
            path = f"cooked://cooked/{name}/scene.rva"
            event("ResourcePrepare", 2+i, 2+(i%2), 5, result="prepared", requestedPath=path)
            event("CPUPublishCommitted", 20+i, requestedPath=path)
            event("UploadQueued", 32+i, assetId=i+1, sourceRevision=i+20, kind=1, bytes=8, requestSequence=i+50)
        event("FirstModelFramePresented", 10**7+1, frameSequence=55)
        self.trace = dict(schemaId="RVX.SampleStartupTimeline", schemaVersion=1, name="sample-startup",
                          metadata=dict(sample="roadside-station", backend="dx12", requestedBackend="dx12"),
                          events=self.events)

    def read(self):
        return startup.timeline(self.trace, "dx12", self.ids)

    def test_worker_overlap_and_first_ready_exclude_process_setup(self):
        result = self.read()
        self.assertTrue(result["ordered"])
        self.assertEqual(result["setupToReadyMs"], 10)
        self.assertGreater(result["workerOverlapMs"], 0)
        self.assertTrue(result["lastModelPreparedBeforeFirstModelPublished"])
        for item in self.events:
            if item["name"] == "ResourcePrepare":
                item["threadId"] = 2
        self.assertEqual(self.read()["workerOverlapMs"], 0)
        self.events[5]["timestampNs"] = 7
        with self.assertRaises(ValueError):
            self.read()

    def test_upload_demand_distinguishes_identity_from_publication_sequence(self):
        baseline = self.read()
        self.events[3]["attributes"]["sourceRevision"] += 100
        result = self.read()
        self.assertNotEqual(result["uploadRevisionsSha256"], baseline["uploadRevisionsSha256"])
        self.assertEqual(result["uploadDemandSha256"], baseline["uploadDemandSha256"])
        self.events[3]["attributes"]["bytes"] += 1
        self.assertNotEqual(self.read()["uploadDemandSha256"], baseline["uploadDemandSha256"])

    def test_duplicate_or_missing_asset_and_wrong_owner_are_rejected(self):
        self.events[2]["threadId"] += 1
        with self.assertRaises(ValueError):
            self.read()
        self.events[2]["threadId"] -= 1
        self.events[2]["attributes"] = self.events[5]["attributes"]
        with self.assertRaises(ValueError):
            self.read()
        self.events.pop(2)
        with self.assertRaises(ValueError):
            self.read()


if __name__ == "__main__":
    unittest.main()
