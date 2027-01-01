"""Synthetic refusal cases. No captures, executable launches or repository writes."""
import unittest
from unittest.mock import patch

import gallery_host_pair as pair


def event(frame=30, longest=35, shadow=12, limit=64):
    return (f"[RENDER] [info] Scene GI paths: frame={frame}, limit={limit}, longest={longest}, "
            f"shadowLongest={shadow}, unresolved=0, endpointStops=0")


def bounds():
    return dict(observations=[dict(frame=30, pathMax=35, shadowMax=12), dict(frame=40, pathMax=22, shadowMax=5)])


class PairTests(unittest.TestCase):
    def test_new_publication_requires_the_matching_nonce_and_verification(self):
        target = b"RVXGfx25CandidateCookedShadersVulkan"
        nonce = b"ab"*10
        line = target+b": published 170 shaders, transaction directory E:/new/.Vulkan-"+nonce+b"\r\n"
        header = b"RVX.ShowcaseShaderFixture.v2 Vulkan "+nonce
        proof = target+b": verified\n-- RVX_SHADER_FIXTURE_SHA256="+b"f"*64+b"\n"
        def check(log=line, first=header, verify=proof):
            pair.published_fixture(log,"Vulkan",first,verify,"f"*64)
        check()
        for wrong in (dict(log=line+line),dict(log=line.replace(b"170",b"169")),
                      dict(first=header[:-1]),dict(verify=proof+proof),dict(verify=b""),
                      dict(verify=proof.replace(b"Vulkan",b"DX12")),dict(verify=proof.replace(b"ff",b"00"))):
            with self.assertRaises(ValueError):
                check(**wrong)

    def test_six_capture_roles_on_all_generations(self):
        # Independent full commands. A wrong resolution must fail even if the
        # ledger plan and execution agree with each other on that wrong size.
        cases = {
            "capture-realtime": ("realtime", "2560 -Height 1440", "diffuse -SceneGISamples 1"),
            "capture-cinematic": ("cinematic", "2560 -Height 1440", "lit -SceneGISamples 2"),
            "history": ("cinematic", "2560 -Height 1440", "lit -SceneGISamples 2 -CaptureWindow 8"),
            "uhd-pair": ("cinematic", "3840 -Height 2160", "lit -ReadyTimeoutMs 1200000 -SceneGISamples 2"),
            "uhd-spp1": ("cinematic", "3840 -Height 2160", "lit -ReadyTimeoutMs 1200000 -SceneGISamples 1"),
            "uhd-spp4": ("cinematic", "3840 -Height 2160", "lit -ReadyTimeoutMs 1200000 -SceneGISamples 4"),
        }
        for prefix in (pair.OLD, pair.NEW, pair.BANDED):
            for api in ("dx12", "vulkan"):
                for role,(profile, size, options) in cases.items():
                    with self.subTest(prefix=prefix, api=api, role=role):
                        run = f"{prefix}-{role}-{api}"
                        expected = (f"& ./Samples/RenderVerseSamples/Tools/CaptureRealScenes.ps1 -RunId {run} "
                                    f"-BuildDir build/win_x64_release -Preset win_x64_release -Configuration Release "
                                    f"-Backend {api} -Scenes bistro-showcase,authored-living-room,roadside-station,"
                                    f"rainfall-gorge -ShowcaseProfile {profile} -Pipelines deferred -RenderPath direct "
                                    f"-View hero -CaptureTick 120 -Width {size} -BorderlessWindow -SceneGI {options}")
                        command = pair.capture_command(prefix, role, api)
                        self.assertEqual(command, expected)
                        wrong = "3840 -Height 2160" if size.startswith("2560") else "2560 -Height 1440"
                        path = pair.scene.CAPTURES/run/"study.json"
                        task = dict(id=run, required=True, command=expected.replace(size, wrong),
                                    expectedArtifact=path.relative_to(pair.scene.ROOT).as_posix())
                        proof = dict(verificationId=run, command=task["command"], result="passed", exitCode=0,
                                     artifact=task["expectedArtifact"], artifactSha256="a"*64)
                        ledger = dict(features=[dict(id="gfx-24", verification=[task], evidence=[proof])])
                        with patch.object(pair, "checked_bytes") as read, self.assertRaises(ValueError):
                            pair.read_run(ledger, prefix, role, api, {})
                        read.assert_not_called()
        with self.assertRaises(ValueError):
            pair.capture_command(pair.NEW, "uhd", "dx12")

    def test_only_host_and_containers_may_change(self):
        a = {k:"a" for k in pair.ASSETS}
        a.update({f"shader{i}":"a" for i in range(344)})
        a[pair.HOST] = "a"
        b = {**a, pair.HOST:"b", "shader1":"different metadata"}
        self.assertEqual(len(pair.seal(a,b)), 8)
        for invalid in (a, {**b,pair.ASSETS[0]:"b"}, {**b,"more":"b"}, {k:v for k,v in b.items() if k!="shader0"}):
            with self.assertRaises(ValueError):
                pair.seal(a, invalid)

    def test_runtime_and_abi_drift(self):
        fields = ("asset", "entry", "target", "export", "defines", *pair.programs.shaders.FIELDS, "runtimeIdentity")
        rows = {str(i):dict.fromkeys(fields, str(i)) for i in range(170)}
        self.assertEqual(pair.programs.identical(rows, rows)["unchanged"], 170)
        for field in fields:
            with self.assertRaises(ValueError):
                pair.programs.identical(rows, {**rows, "0":{**rows["0"],field:"changed"}})

    def test_legacy_failure_and_not_a_truncation(self):
        log = (event(19,32,25,32)+"\nGI GPU validation: frame=19, rays=123, invalid=2, hits=101, transmission=11, "
               "categoryMask=32, firstPixel=77595616, instance=0, value=0\n"
               "GI GPU transport failed: frame=19, rays=123, invalid=2")
        self.assertEqual(pair.failure_trace(log)["frame"], 19)
        for old,new in (("limit=32","limit=64"), ("categoryMask=32","categoryMask=1"),
                        ("paths: frame=19","paths: frame=20"), ("unresolved=0","unresolved=1"),
                        ("invalid=2","invalid=0"), ("GI GPU validation:", "unrelated")):
            with self.assertRaises(ValueError):
                pair.failure_trace(log.replace(old,new))

    def test_banded_transition_requires_a_distinct_device_loss_signature(self):
        loss = "Vulkan timeline semaphore wait failed: VK_ERROR_DEVICE_LOST"
        pending = "Vulkan Validation: vkFreeCommandBuffers()"
        watchdog = "Engine shutdown watchdog expired:"
        log = "\n".join((loss, pending, watchdog))
        origin = "[01:29:15] [RHI] [error] "+loss
        echo = "[01:29:53] [CORE] [error] Sample failed: "+loss+" ("+loss+")"
        actual = "\r\n".join((origin,pending,echo,watchdog))
        self.assertEqual(pair.device_loss(actual),pair.device_loss(log))
        for invalid in (actual.replace(origin,""),actual+"\r\n"+origin):
            with self.assertRaises(ValueError):
                pair.device_loss(invalid)
        self.assertEqual(pair.device_loss(log), dict(deviceLost=True, pendingCommandBufferFree=True,
                                                     shutdownWatchdogExpired=True))
        for invalid in (log.replace(loss, "Readiness deadline expired"), log.replace(pending, ""),
                        log.replace(watchdog, ""), "\n".join((pending, loss, watchdog)), log+"\n"+loss):
            with self.assertRaises(ValueError):
                pair.device_loss(invalid)

    def test_banded_host_proof_keeps_legacy_schema_and_original_controls(self):
        legacy = pair.base(False)
        self.assertEqual(legacy["schema"], "RVX.GalleryHostPair.v1")
        self.assertEqual(legacy["prefix"], pair.NEW)
        report = pair.base(True, pair.BANDED)
        self.assertEqual(report["schema"], "RVX.GalleryHostControls.v2")
        self.assertEqual(report["prefix"], pair.BANDED)
        self.assertEqual(report["baseline"], pair.OLD)

    def test_receipt_failure_is_not_a_success(self):
        label = "gallery56-uhd-spp4-dx12"
        task = dict(id=label, command="x", required=True,
                    expectedArtifact=(pair.scene.CAPTURES/label/"study.json").relative_to(pair.scene.ROOT).as_posix())
        path = pair.LAB/(label+".err")
        proof = dict(verificationId=label, command="x", result="failed", exitCode=1, artifactSha256="a"*64,
                     artifact=path.relative_to(pair.scene.ROOT).as_posix())
        ledger = dict(features=[dict(id="gfx-24", verification=[task], evidence=[proof])])
        with patch.object(pair, "checked_bytes", return_value=b"abc") as read:
            pair.receipt(ledger,label,"x",path,failed=True)
            read.assert_called_once_with(path,"a"*64)
            for key,bad in (("result","passed"), ("exitCode",0), ("command","y"), ("artifact",task["expectedArtifact"])):
                with patch.dict(proof,{key:bad}), self.assertRaises(ValueError):
                    pair.receipt(ledger,label,"x",path,failed=True)

    def test_observation_order_not_terminal_max(self):
        result = pair.path_events(event(40,22,5)+"\n"+event(),40,bounds())
        self.assertEqual(result["transportOver32"], [30])
        self.assertEqual(result["hdrRangeEvents"], {})
        self.assertIsNone(pair.path_events("",40,None)["longest"])
        for invalid in ("", event(31), event(30,34), event(30,35,13), event(30,65), event(30,35,12,32),
                        event()+"\n"+event(), event()+"!", event()+"\n"+event(41),
                        event().replace("unresolved=0","unresolved=1")):
            with self.assertRaises(ValueError):
                pair.path_events(invalid,40,bounds())

    def test_only_shadow_exceeds(self):
        result = pair.path_events(event(30,25,33),40,None)
        self.assertEqual(result["over32"], [30])
        self.assertFalse(result["transportOver32"])

    def test_control_pixel_physical_and_hdr_decisions_are_independent(self):
        report = pair.base(True)
        report.update(extended={},pairs=[])
        for api in pair.scene.APIS:
            for name in pair.scene.SCENES:
                report["extended"][name+"-"+api] = dict(events=dict(transportOver32=[3]))
                for role in pair.ROLES:
                    key = f"{role}-{api}-{name}"
                    sources = [dict(runId=k, launchSha256=k, reportSha256=k) for k in (key+"a",key+"b")]
                    frames = [dict(id=key+str(t), rgb8Exact=True, physicalExact=True)
                              for t in range(8 if role=="history" else 1)]
                    report["pairs"].append(dict(id=key, sources=sources, frames=frames, controlsMatched=True))
        a,b = report["pairs"][:2]
        a["frames"][0]["rgb8Exact"] = False
        b["frames"][0]["physicalExact"] = False
        pair.summarize(report)
        self.assertTrue(report["passed"])
        self.assertFalse(report["observedEquivalent"])
        self.assertIsNone(report["hdrExact"])
        self.assertEqual(report["rgb8Failures"],[a["frames"][0]["id"]])
        self.assertEqual(report["physicalFailures"],[b["frames"][0]["id"]])
        a["controlsMatched"] = False
        report["extended"]["bistro-showcase-vulkan"]["events"]["transportOver32"] = []
        pair.summarize(report)
        self.assertTrue(report["evidenceComplete"])
        self.assertFalse(report["passed"])
        self.assertEqual(report["controlFailures"], [a["id"]])
        self.assertEqual(report["bistroFailures"], ["vulkan"])
        report["pairs"].pop()
        with self.assertRaises(ValueError):
            pair.summarize(report)


if __name__ == "__main__":
    unittest.main()
