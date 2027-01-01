"""Synthetic switch evidence only. No captures, ledger or graphics device are needed."""
from unittest.mock import patch
import unittest

import numpy as np

import northline_event as audit


def fixture(end):
    rows = []
    for tick in range(end - 15, end + 1):
        on = 390 <= tick < 540
        rows.append(dict(tick=tick, frameSequence=tick+70, sourceSceneRevision=7 + int(tick >= end-11),
                         sceneGI=dict(spotCount=9 if on else 4, directionalCount=1, pointCount=1,
                                      lightContentKey=13 if on else 7),
                         localShadowDraws=196 if on else 0, imageSha256="a"*64,
                         diffuseGI=dict(historySampled=tick not in (390, 540), historyCommitted=True),
                         historySampled=True, historyResetReasons=0))
    on = end == 401
    report = dict(enabledFeatures=["RoadsideStationSwitchReached",
                                   "RoadsideStationInspectionLights" + ("On" if on else "Off")],
                  resourceDiagnostics=["roadside." + text for text in (
                      "entered_office=1", "entered_bay=1", "position_x_mm=3080", "position_z_mm=20",
                      f"walkthrough_tick={end}", "inspection_toggle_count=" + ("1" if on else "2"),
                      "inspection_total_candela=" + ("814.000000" if on else "0.000000"))],
                  renderDiagnostics=dict(pointShadowRequestedCount=0, spotShadowRequestedCount=2 if on else 0,
                                         localShadowRequestCount=2 if on else 0, localShadowAtlasReady=on,
                                         localShadowCasterDrawCount=rows[-1]["localShadowDraws"],
                                         spotLightRequestedCount=9 if on else 4, spotLightAdmittedCount=9 if on else 4,
                                         pointLightAdmittedCount=1, spotLightOverflowCount=0, pointLightOverflowCount=0,
                                         sceneGI=rows[-1]["sceneGI"].copy()))
    return report, end, rows


class NorthlineEvents(unittest.TestCase):
    def test_named_retry_preserves_exact_event_identity(self):
        tag = "scene-north-event-401-dx12"
        selected = audit.select_runs([tag+"-r1"])
        self.assertEqual(len(selected), 4)
        self.assertEqual(selected[tag], tag+"-r1")
        for bad in ([tag], [tag+"-r0"], [tag+"-r1", tag+"-r2"],
                    ["../"+tag+"-r1"], ["scene-north-event-360-dx12-r1"]):
            with self.assertRaises(ValueError):
                audit.select_runs(bad)

    def test_exact_switch_and_recovery_separate_gi_from_taa(self):
        for end in (401, 551):
            report, _, rows = fixture(end)
            state = audit.switch_report(report, end, rows)
            self.assertEqual((state["offKey"], state["onKey"]), (7, 13))
            with patch.object(audit.temporal, "frame_luma", side_effect=lambda root, row:
                              np.array([90 if row["localShadowDraws"] else 50], dtype=np.uint8)):
                result = audit.observe(None, rows, state["eventTick"])
            self.assertEqual(result["firstResampledTick"], end - 10)
            self.assertEqual(result["giResampleDelayTicks"], 1)
            self.assertEqual(result["adjacentDeltaY8"], 40 if end == 401 else -40)
            self.assertTrue(result["frames"][4]["taaHistorySampled"])
            self.assertFalse(result["frames"][4]["giHistorySampled"])

    def test_stale_gi_missing_recovery_and_second_reset(self):
        for i in (0, 3, 4, 5, 10, 15):
            report, end, rows = fixture(551)
            rows[i]["diffuseGI"]["historySampled"] = i == 4
            with self.subTest(index=i), self.assertRaises(ValueError):
                audit.switch_report(report, end, rows)

    def test_missing_misaligned_or_extra_light_changes(self):
        for group, key, value in [(None, "tick", 391), (None, "frameSequence", 99),
                                  (None, "localShadowDraws", 0), ("sceneGI", "spotCount", 4),
                                  ("sceneGI", "lightContentKey", 7), ("sceneGI", "directionalCount", 0)]:
            report, end, rows = fixture(401)
            obj = rows[4][group] if group else rows[4]
            obj[key] = value
            with self.subTest(key=key), self.assertRaises(ValueError):
                audit.switch_report(report, end, rows)
        report, end, rows = fixture(401)
        with self.assertRaises(ValueError):
            audit.switch_report(report, end, rows[:-1])
        for row in rows:
            row["sceneGI"]["lightContentKey"] = 13
        with self.assertRaises(ValueError):
            audit.switch_report(report, end, rows)

    def test_report_must_match_toggle_count_and_final_shadow_work(self):
        for key, value in (("spotShadowRequestedCount", 2), ("localShadowAtlasReady", True),
                           ("localShadowRequestCount", 2), ("localShadowCasterDrawCount", 1)):
            report, end, rows = fixture(551)
            report["renderDiagnostics"][key] = value
            with self.subTest(key=key), self.assertRaises(ValueError):
                audit.switch_report(report, end, rows)
        report, end, rows = fixture(551)
        report["resourceDiagnostics"][-2] = "roadside.inspection_toggle_count=1"
        with self.assertRaises(ValueError):
            audit.switch_report(report, end, rows)
        report["resourceDiagnostics"].append("roadside.inspection_toggle_count=2")
        with self.assertRaises(ValueError):
            audit.switch_report(report, end, rows)

    def test_state_keys_must_agree_in_all_four_windows(self):
        states = {api: {end: audit.switch_report(*fixture(end)) for end in (401, 551)}
                  for api in ("dx12", "vulkan")}
        audit.validate_states(states)
        for key in ("offKey", "onKey"):
            with patch.dict(states["vulkan"][551], {key: 99}), self.assertRaises(ValueError):
                audit.validate_states(states)


if __name__ == "__main__":
    unittest.main()
