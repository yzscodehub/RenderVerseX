"""In-memory checks of the fixed-work Gather comparison and separate density witness."""
from copy import deepcopy
import struct
import unittest
from unittest.mock import patch

import balance_compare as balance


PROGRAM = "Tests/Fixtures/Gfx25CandidateShaders/DX12/DX12/e639831dae4e872b.rvxshader"


def header(abi=17):
    data = bytearray(204)
    struct.pack_into("<6I", data, 8, 2, 0x01020304, 200, 3, 32, 0)
    struct.pack_into("<QQ", data, 40, abi, 0xe639831dae4e872b)
    for i in range(4):
        struct.pack_into("<QQ", data, 72+16*i, 200+i, 1)
    return data


def inventory(side):
    items = {str(i): dict(runtimeIdentity=i, asset="other") for i in range(169)}
    items[PROGRAM] = dict(asset=balance.strata.RESOLVE, entry="CSMain", export="CSMain", target="cs_6_0",
                          defines=[], containerSha256=side, runtimeIdentity=side, keySha256="key",
                          codeSha256=side, permutationSha256="permutation", reflectionSha256="reflection")
    return dict(prefix=side), {}, items


def sample(error=1., delta=2.):
    plane = dict(sumRGB=[10., 10., 0.], deltaRGB=[delta, 0., 0.], absoluteTileChange=error)
    return dict(matched=True, displayWithinLimits=False, frames=[
        dict(tick=i, planes={k: deepcopy(plane) for k in balance.stages.STAGES},
             rgb8=dict(values=dict.fromkeys(balance.audit.LIMITS, error))) for i in (118, 119, 120)])


def primary(arm):
    work = dict(probeRays=7, fallbackRays=9, physicalHits=11, shadowRays=3, transmissionSegments=4,
                physicalRays=16, transportRays=13, lightEvaluations=5, shadowVisible=2, directions=10)
    frame = dict(before=work, after=work.copy(), checks={"allStages": True} if arm == balance.FULL else {"plan": True},
                 rawSha256=["a", "a"], rgb8Sha256=["b", "b"])
    return dict(arms={arm: dict(frames=[frame], passed=True)}, passed=True, improved=True, comparable=True), frame


class BalanceTests(unittest.TestCase):
    def test_gather_cs_only(self):
        old, new = inventory("a"), inventory("b")
        with patch.object(balance, "checked_bytes", return_value=header()):
            self.assertTrue(balance.program_delta(old, new)["passed"])
            self.assertFalse(balance.program_delta(old, old)["passed"])
            for key in ("keySha256", "reflectionSha256", "permutationSha256"):
                altered = deepcopy(new)
                altered[2][PROGRAM][key] = "different"
                self.assertFalse(balance.program_delta(old, altered)["passed"])
            new[2]["30"]["runtimeIdentity"] = "unrelated"
            self.assertFalse(balance.program_delta(old, new)["passed"])
        with patch.object(balance, "checked_bytes", side_effect=[header(), header(16)]):
            with self.assertRaises(ValueError):
                balance.program_delta(old, new)

    def test_every_tracing_counter_matters(self):
        for key in primary(balance.BASE)[1]["before"]:
            report, frame = primary(balance.BASE)
            frame["after"][key] += 1
            balance.fixed_work(report)
            self.assertEqual(frame["workDifferences"], [key])
            self.assertFalse(report["passed"] or report["comparable"])
            self.assertIsNone(report["improved"])

    def test_only_probe_arms_may_change_raw_and_display(self):
        for arm in balance.strata.ARMS:
            report, frame = primary(arm)
            frame["rawSha256"][1] = "trial"
            frame["rgb8Sha256"][1] = "changed"
            balance.fixed_work(report)
            self.assertEqual(report["comparable"], arm != balance.FULL)
        report, frame = primary(balance.BASE)
        frame["checks"]["plan"] = False
        balance.fixed_work(report)
        self.assertFalse(report["comparable"])

    def test_signed_ratio_uses_pooled_denominator(self):
        frames = sample()["frames"]
        frames[-1]["planes"]["temporal"].update(sumRGB=[60., 0., 0.], deltaRGB=[-3., 0., 0.])
        item = balance.summary(frames)["planes"]["temporal"]
        self.assertAlmostEqual(item["relativeSum"], .01)
        self.assertEqual(item["relativeRGB"], [1/80, 0., None])
        self.assertEqual(item["meanAbsoluteTileChange"], 1.)
        with self.assertRaises(ValueError):
            balance.summary(frames[:2])

    def test_cancellation_and_error_reduction_are_independent(self):
        old, new = sample(1., 2.), sample(1.1, -.1)
        result = balance.trends(old, new, True)
        self.assertTrue(result["biasReduced"])
        self.assertFalse(result["improved"])
        result = balance.trends(new, old, True)
        self.assertTrue(result["improved"])
        self.assertFalse(result["biasReduced"])
        self.assertIsNone(balance.trends(old, new, False)["biasReduced"])

    def test_high_density_is_not_a_quality_gate(self):
        state = dict(run="x", studySha256="s", logSha256="l", shaderFixtureSha256="f",
                     shaderInventorySha256="i", deterministicSeed=1)
        peers = dict(observations={balance.FULL: state, balance.BASE: state})
        for equivalent in (True, False):
            pairs = [dict(matched=equivalent), dict(matched=True), sample(2.), sample(1.)]
            with patch.object(balance.density, "density_run", return_value=(state, [])) as read, \
                 patch.object(balance.repeat, "independent"), patch.object(balance.filtering, "grids"), \
                 patch.object(balance.density, "compare", side_effect=pairs) as compare:
                result = balance.sensitivity("d", "x", {}, {}, peers, peers, True)
                self.assertEqual([c.args[2] for c in read.call_args_list], [1, 8])
                self.assertTrue(all(c.kwargs["equivalent"] for c in compare.call_args_list[:2]))
                self.assertFalse(result["after"]["displayWithinLimits"])
                self.assertEqual(result["comparable"], equivalent)
                self.assertIs(result["trend"]["improved"], True if equivalent else None)


if __name__ == "__main__":
    unittest.main()
