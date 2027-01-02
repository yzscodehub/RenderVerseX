import unittest

import northline_lighting as audit


def control():
    work = dict(lightContentKey=15, directionalCount=1, pointCount=1,spotCount=4,
                shadowTruncated=0,lightEvaluations=31)
    sample = dict(enabledFeatures=["RoadsideStationInspectionLightsOff","RoadsideStationSwitchReached"],
                  resourceDiagnostics=["roadside."+s for s in ("entered_office=1","entered_bay=1",
                  "inspection_toggle_count=0","walkthrough_tick=360","position_x_mm=3080",
                  "position_z_mm=20","inspection_total_candela=0.00")],
                  renderDiagnostics=dict(localShadowAtlasReady=False,spotShadowRequestedCount=0,
                                         localShadowCasterDrawCount=0,sceneGI=work))
    rows = [dict(frameSequence=i,tick=i,sceneGI=work.copy(),localShadowDraws=0,sourceSceneRevision=21,
                 diffuseGI=dict(historyCommitted=True, historySampled=True,historyFrameSequence=i,
                                invalidSamples=0,failureMask=0)) for i in range(353,361)]
    return sample,360,rows


class Inspection(unittest.TestCase):
    def test_accept_valid_checkpoint(self):
        self.assertEqual(audit.checkpoint(*control())["historyUses"],8)

    def test_reject_relabelled_states_and_duplicate_evidence(self):
        report,tick,rows=control()
        report["resourceDiagnostics"].append("roadside.inspection_total_candela=814")
        with self.assertRaises(ValueError):
            audit.checkpoint(report,tick,rows)
        report,tick,rows=control()
        report["enabledFeatures"].append("RoadsideStationInspectionLightsOn")
        with self.assertRaises(ValueError):
            audit.checkpoint(report,tick,rows)

    def test_reject_one_stale_or_truncated_frame(self):
        for group,key,val in [("diffuseGI","historyFrameSequence",1),("sceneGI","lightContentKey",1),
                              ("sceneGI","shadowTruncated",1),("sceneGI","spotCount",9)]:
            report,tick,rows=control()
            rows[5][group][key]=val
            with self.assertRaises(ValueError):
                audit.checkpoint(report,tick,rows)

    def test_both_controls_must_change_light_identity(self):
        source=dict(key=21,spotLights=4,positionMm=[3080,20],meanY8=4.0)
        states={360:source,480:dict(source,spotLights=9)}
        with self.assertRaises(ValueError):
            audit.validate_states(states)
        states[480]["key"]=29
        self.assertTrue(audit.validate_states(states)["lightKeyChanged"])


if __name__ == "__main__":
    unittest.main()
