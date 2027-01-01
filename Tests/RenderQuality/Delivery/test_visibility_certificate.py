"""In-memory controls for registered visibility certificates and exact optical replay."""
from copy import deepcopy
import json
import unittest
from unittest.mock import patch

import visibility_certificate as audit


def evidence(room=False, first=501, tick=118, arm=0):
    rows, certs = [], []
    for i in range(3):
        n = 0 if room else 100+i
        physical = dict(shadowRays=n, shadowVisible=n//2, lightEvaluations=n*2, shadowTruncated=0)
        rows.append(dict(frameSequence=first+i, tick=tick+i, requestId=i+1, sourceSceneRevision=3,
            sceneGISamplingFlags=65, sceneGISamples=1, sceneGIRequest="diffuse", physical=physical,
            sceneGI=dict(**physical, materials=8, sampling=dict(flags=65, version=2, samples=1)),
            diffuseGI=dict(frameSequence=first+i, historyFrameSequence=first+i, historySampled=True,
                           historyCommitted=True),
            linear={key:dict(plane=f"{i*10+j+1:064x}", grid=f"{i*10+j+5:064x}")
                    for j, key in enumerate(audit.optical.linear.STAGES)}))
        certs.append(dict(frame=first+i, generation=50+i, structure=2**63+7,
                          instances=8, opaque=6, filtered=2, noncasters=1, tag=audit.GVS2, arm=arm, shadow=n))
    return rows, certs


def lines(rows, certs):
    pre = "[12:01:09] [RENDER] [info] "
    data = []
    for row, cert in zip(rows, certs, strict=True):
        for stage, value in enumerate(row["linear"].values()):
            data.append(pre+f"RVX_LINEAR_RESULT frame={row['frameSequence']} request={row['requestId']} "
                        f"stage={stage} plane={value['plane']} grid={value['grid']}")
        data.append(pre+"RVX_VIS_CERT"+"".join(f" {k}={v}" for k, v in cert.items()))
    return data


def ledger():
    start = "& 'cached python' -B -X utf8 Tests/RenderQuality/Delivery/"
    path = "build/RVXBatch01/vis56-compare-dx12.json"
    dest = "build/RVXBatch01/vis56-proof-dx12.json"
    task = dict(id="vis56-compare-dx12", required=True, expectedArtifact=path, command=start+
                f"pack_equivalence.py --reference vis56a --repeat vis56r --trial vis56b --backend dx12 --output {path}")
    owner = dict(id="vis56-proof-dx12", required=True, expectedArtifact=dest, command=start+
                 f"visibility_certificate.py --backend dx12 --prefix vis56 --output {dest}")
    record = dict(verificationId=task["id"], command=task["command"], artifact=path,
                  artifactSha256="a"*64, result="failed", exitCode=1)
    return dict(features=[dict(id="gfx-24", verification=[task, owner], evidence=[record])])


def report():
    return dict(schema="RVX.GatherScheduleEquivalence.v1", backend="dx12", **audit.labels("vis56"),
                diagnosticOnly=True, performanceQualification=False, visualApproval=False, errors=[],
                evidenceComplete=True, passed=False, shots={k:dict(passed=k != "window") for k in audit.optical.SHOTS},
                archives=dict.fromkeys(audit.optical.ROLES, {}), summary=dict(changedPixels=1),
                isolation={x+"-"+y:dict(passed=True) for x, y in audit.optical.PAIRS})


class CertificateTests(unittest.TestCase):
    def test_registered_failure_requires_exact_command_identity_and_outcome(self):
        summary = report()
        with patch.object(audit, "checked_bytes", side_effect=lambda *args: json.dumps(summary).encode()) as read:
            doc, receipt = audit.registered(ledger(), "vis56", "dx12")
            self.assertFalse(doc["passed"] or receipt["passed"])
            read.assert_called_once_with(audit.scene.ROOT/"build/RVXBatch01/vis56-compare-dx12.json", "a"*64)
            for source, index, field, value in (("verification", 0, "command", "wrong arm"),
                                                ("verification", 1, "command", "wrong owner"),
                                                ("evidence", 0, "exitCode", 0), ("evidence", 0, "result", "passed")):
                data = ledger()
                data["features"][0][source][index][field] = value
                with self.subTest(field=field), self.assertRaises(ValueError):
                    audit.registered(data, "vis56", "dx12")
            with self.assertRaises(ValueError):
                audit.registered(ledger(), "../vis56", "dx12")
            summary["evidenceComplete"] = False
            with self.assertRaises(ValueError):
                audit.registered(ledger(), "vis56", "dx12")

    def test_summary_cannot_replace_replay_or_hide_changed_inputs(self):
        saved = report()
        def rebuild(result):
            result.update(deepcopy(saved))
            result["summary"]["changedPixels"] = 0
        with patch.object(audit, "registered", return_value=(saved, {})), \
             patch.object(audit.optical, "collect", side_effect=rebuild):
            with self.assertRaisesRegex(ValueError, "Optical replay differs: summary"):
                audit.replay({}, "vis56", "dx12")

    def test_all_linear_planes_must_bind_to_each_certificate_once(self):
        rows, certs = evidence()
        data = lines(rows, certs)
        def read(items):
            return audit.packets("\n".join(items).encode(), rows)
        self.assertEqual(read(data), certs)
        self.assertEqual(read(data[::-1]), certs)
        for items in (data[:-1], data+[data[5]], [data[0]]+data, data[1:]):
            with self.assertRaises(ValueError):
                read(items)
        for i, old, new in ((5, "frame=501", "frame=499"), (5, "frame=501", "frame=502"),
                            (5, "shadow=100", "shadow=-1"), (5, "shadow=100", "shadow=4294967296"),
                            (5, "generation=50", "generation=18446744073709551616"),
                            (5, "opaque=6", "opaque=06"), (5, "tag=", "tag=1"), (5, "noncasters", "unknown"),
                            (5, " arm=0", ""), (5, "arm=0", "arm=2"), (5, "arm=0", "arm=-1"),
                            (5, "arm=0", "arm=01"), (2, "stage=2", "stage=3"), (0, "request=1", "request=2"),
                            (1, "grid=", "grid=A"), (3, "frame=501", "frame=502")):
            bad = data.copy()
            bad[i] = bad[i].replace(old, new)
            with self.subTest(index=i, field=old), self.assertRaises(ValueError):
                read(bad)

    def test_actual_shadow_count_and_forced_opaque_eligibility(self):
        rows, certs = evidence()
        def read(**fields):
            return audit.proof(rows[0], dict(certs[0], **fields), False, "reference")
        self.assertTrue(read()["shadowCovered"])
        self.assertTrue(read(opaque=8, filtered=0, noncasters=0)["passed"])
        for update in (dict(structure=0), dict(generation=0), dict(instances=9, filtered=3),
                       dict(filtered=1), dict(noncasters=3), dict(shadow=101), dict(opaque=0, filtered=8)):
            with self.subTest(change=update):
                result = read(**update)
                self.assertFalse(result["shadowCovered"] or result["passed"])
        legacy = read(tag=audit.GAT2, noncasters=5)
        self.assertEqual(legacy["version"], "GAT2")
        self.assertTrue(legacy["checks"]["noncasters"])
        self.assertFalse(legacy["shadowCovered"] or legacy["passed"])
        rows[0]["physical"]["shadowRays"] = 2
        with self.assertRaises(ValueError):
            read()

    def test_room_is_a_zero_shadow_control_not_a_traversal_witness(self):
        rows, certs = evidence(room=True)
        result = audit.proof(rows[0], certs[0], True, "repeat")
        self.assertTrue(result["passed"])
        self.assertFalse(result["shadowCovered"])
        self.assertFalse(audit.proof(rows[0], certs[0], False, "repeat")["passed"])
        self.assertFalse(audit.proof(rows[0], dict(certs[0], tag=audit.GAT2), True, "repeat")["passed"])

    def test_arm_must_match_every_frame_even_for_the_fallback_tag(self):
        for role, expected in (("reference", 0), ("repeat", 0), ("trial", 1)):
            rows, records = evidence(arm=expected)
            for i, tag in enumerate((audit.GVS2, audit.GAT2, audit.GVS2)):
                cert = dict(records[i], tag=tag)
                result = audit.proof(rows[i], cert, False, role)
                native = expected == 1 and tag == audit.GVS2
                self.assertEqual(result["policy"], "native classification allowed" if native else "forced AnyHit")
                self.assertEqual(result["shadowCovered"], tag == audit.GVS2)
                for wrong in (1-expected, 2, True):
                    with self.subTest(role=role, tag=tag, value=wrong), self.assertRaises(ValueError):
                        audit.proof(rows[i], dict(cert, arm=wrong), False, role)

    def test_local_identifiers_are_recorded_and_strict_optical_failure_survives(self):
        rows, certs = evidence()
        x = dict(run="a", frames=[audit.proof(r, c, False, "reference") for r, c in zip(rows, certs, strict=True)])
        y = deepcopy(x)
        y["run"] = "b"
        y["frames"][1].update(generation=305, structure=912, frame=811)
        old = dict(reference="a", trial="b", inputDifferences=[], passed=False, frames=[
            dict(tick=u["tick"], localSequences=[u["frame"], v["frame"]], checks=dict(rgb8=i != 1),
                 passed=i != 1, firstChangedPlane="rgb8" if i == 1 else None, differentPixels=int(i == 1))
            for i, (u, v) in enumerate(zip(x["frames"], y["frames"], strict=True))])
        result = audit.compare(x, y, old)
        self.assertTrue(result["certificatesMatch"])
        self.assertFalse(result["passed"] or result["opticalPassed"])
        self.assertEqual(result["frames"][1]["localDifferences"]["generation"], [51, 305])
        self.assertEqual(result["frames"][1]["differentPixels"], 1)
        y["frames"][1].update(opaque=5, filtered=3)
        self.assertFalse(audit.compare(x, y, old)["certificatesMatch"])
        old["frames"][0]["localSequences"][0] += 1
        with self.assertRaises(ValueError):
            audit.compare(x, y, old)

    def test_five_shots_all_roles_complete_but_failed_rgb8_is_not_accepted(self):
        saved, logs = report(), {}
        for shot, group in saved["shots"].items():
            observations, comparisons = {}, {}
            for role, prefix in audit.labels("vis56").items():
                run = f"{prefix}-{shot}-gather-alpha-dx12"
                rows, certs = evidence(room=shot == "hero-room", tick=898 if shot == "window" else 118,
                                       arm=int(role == "trial"))
                raw = "\n".join(lines(rows, certs)).encode()
                logs[run] = raw
                saved["archives"][role] = dict(shaderFixtureSha256="shader", executableSha256="host", archiveSha256=prefix)
                observations[role] = dict(run=run, command=run, frames=rows, sourceCommit="c", assets={},
                    shaderFixtureSha256="shader", shaderInventorySha256="inventory", studySha256=run,
                    **dict.fromkeys(audit.optical.audit.event.PINS, audit.digest(raw)))
            for x, y in audit.optical.PAIRS:
                good = group["passed"]
                comparisons[x+"-"+y] = dict(reference=observations[x]["run"], trial=observations[y]["run"],
                    inputDifferences=[], passed=good, frames=[dict(tick=r["tick"], localSequences=[r["frameSequence"]]*2,
                        passed=good, checks=dict(rgb8=good), firstChangedPlane=None if good else "rgb8",
                        differentPixels=int(not good)) for r in rows])
            group.update(observations=observations, comparisons=comparisons)
        def read(path, pin=None):
            if pin is None:
                return b"{}"
            raw = logs[path.parent.name]
            self.assertEqual(audit.digest(raw), pin)
            return raw
        result = dict(prefix="vis56", backend="dx12", errors=[], shots={})
        with patch.object(audit, "replay", return_value=(saved, dict(passed=False))), \
             patch.object(audit, "checked_bytes", side_effect=read):
            audit.collect(result)
        self.assertTrue(result["evidenceComplete"] and result["summary"]["coveragePassed"])
        self.assertTrue(result["summary"]["stableCertificates"])
        self.assertEqual(result["shots"]["window"]["comparisons"]["repeat-trial"]["frames"][0]["arms"], [0, 1])
        self.assertFalse(result["passed"])
        self.assertEqual(len(result["shots"]["window"]["comparisons"]), 3)
        for role in result["summary"]["roles"].values():
            self.assertEqual((role["frames"], role["gvs2"], role["zeroShadowControls"], role["shadowCovered"]),
                             (15, 15, 3, 12))
        json.dumps(result, allow_nan=False)


if __name__ == "__main__":
    unittest.main()
