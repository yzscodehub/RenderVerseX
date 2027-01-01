"""Independent before/after inspection-light observations. This is not a static-camera gate."""
import argparse
import json
from pathlib import Path
import re
import statistics

from scene_outliers import HOME, registered
import scene_transport as scene
import analyze_temporal_window as temporal
from matrix import checked_bytes, expect, parse, require, write_output


def checkpoint(report, tick, rows):
    require(tick in (360,480) and len(rows)==8 and [r["tick"] for r in rows]==list(range(tick-7,tick+1)),
            "Interrupted inspection window")
    on = tick==480
    flags = report["enabledFeatures"]
    require(("RoadsideStationInspectionLightsOn" in flags)==on and
            ("RoadsideStationInspectionLightsOff" in flags)!=on and
            "RoadsideStationSwitchReached" in flags, "Incorrect switch state")
    values = {}
    for item in report["resourceDiagnostics"]:
        m = re.fullmatch(r"roadside\.([a-z0-9_]+)=(-?[0-9]+(?:\.[0-9]+)?)",item)
        if m:
            require(m[1] not in values,"Duplicate switch evidence")
            values[m[1]]=float(m[2])
    require(values["walkthrough_tick"]==tick and values["entered_office"]==values["entered_bay"]==1 and
            values["inspection_toggle_count"]==int(on) and values["inspection_total_candela"]==(814 if on else 0),
            "Wrong fixture command or candela")
    pos=[values["position_x_mm"],values["position_z_mm"]]
    require(abs(pos[0]-3080)<=20 and abs(pos[1]-20)<=20, "Camera did not reach the inspection switch")
    diag = report["renderDiagnostics"]
    expect(diag,localShadowAtlasReady=on,spotShadowRequestedCount=2 if on else 0)
    selected=diag["sceneGI"]
    expect(selected,directionalCount=1,pointCount=1,spotCount=9 if on else 4)
    require((diag["localShadowCasterDrawCount"]>0)==on, "Unexpected shadow submission")
    require(all(r["sceneGI"]["lightContentKey"]==selected["lightContentKey"] and
                r["sceneGI"]["spotCount"]==selected["spotCount"] and
                r["sceneGI"]["shadowTruncated"]==0 and r["sceneGI"]["lightEvaluations"]>0 and
                r["diffuseGI"]["historyCommitted"] and r["diffuseGI"]["historyFrameSequence"]==r["frameSequence"] and
                r["diffuseGI"]["invalidSamples"]==r["diffuseGI"]["failureMask"]==0 and
                (r["localShadowDraws"]>0)==on for r in rows),"Inconsistent light, visibility or history in window")
    return dict(positionMm=pos,inspectionCandela=values["inspection_total_candela"], key=selected["lightContentKey"],
                spotLights=selected["spotCount"], localDraws=diag["localShadowCasterDrawCount"],
                selected=selected, historyUses=sum(r["diffuseGI"]["historySampled"] for r in rows),
                frameSequences=[r["frameSequence"] for r in rows],
                sourceSceneRevisions=[r["sourceSceneRevision"] for r in rows])


def validate_states(states):
    off,on = states[360],states[480]
    require(off["key"]!=on["key"] and on["spotLights"]-off["spotLights"]==5,"Changes were not reflected in the light set")
    require(off["positionMm"]==on["positionMm"], "The switch checkpoints must share a position")
    return dict(lightKeyChanged=True, differenceInMeanY8=on["meanY8"]-off["meanY8"])


def collect():
    ledger = parse(checked_bytes(scene.ROOT/"feature_list.json"))
    output = {}
    selected = {}
    hosts = set()
    catalogs = set()
    for api in scene.APIS:
        states = {}
        for tick in (360,480):
            run=f"scene-full-north-tour-{tick}-{api}"
            root=scene.CAPTURES/run
            doc,pin=registered(root/"study.json",ledger,run)
            current,rows=temporal.read_northline_checkpoint(root)
            require(doc==current, "Study changed")
            expect(current,backend=api,captureTick=tick,view="walkthrough",sceneGI="diffuse",sceneGISamples=1)
            item,=current["results"]
            expect(item,scene="roadside-station",pipeline="deferred")
            sample=parse(checked_bytes(root/"roadside-station-deferred.json",item["reportSha256"]))
            state=checkpoint(sample,tick,rows)
            state.update(studySha256=pin,windowSha256=item["windowSha256"], run=run,
                         imageSha256=item["imageSha256"],shaderFixtureSha256=current["shaderFixtureSha256"])
            state["windowMeanY8"]=[float(temporal.frame_luma(root,row).mean()) for row in rows]
            state["meanY8"]=statistics.mean(state["windowMeanY8"])
            require(selected.setdefault(tick,state["key"])==state["key"],"Backends selected different lighting")
            states[tick]=state
            hosts.add(doc["executableSha256"])
            catalogs.add(item["catalogSha256"])
        require(states[360]["shaderFixtureSha256"]==states[480]["shaderFixtureSha256"],"Changed shader generation")
        output[api]=dict(states=states, **validate_states(states))
    require(len(hosts)==len(catalogs)==1, "Changed scene or program")
    return dict(schema="RVX.NorthlineLightCheckpoints.v1",passed=True, camera="walkthrough",
                executableSha256=hosts.pop(),catalogSha256=catalogs.pop(),observations=output,
                scope="Two independent eight-frame endpoints on each API. This evidence does not sample the switch tick "
                      "itself, prove same angle, or attribute the total displayed-light change to one indirect term.")


if __name__ == "__main__":
    parser=argparse.ArgumentParser()
    parser.add_argument("--output",required=True,type=Path)
    args=parser.parse_args()
    result=collect()
    write_output(args.output,result)
    print({k:v["differenceInMeanY8"] for k,v in result["observations"].items()})
