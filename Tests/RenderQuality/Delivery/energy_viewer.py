"""Build the standalone DX12 energy report from hash-bound launch data."""
import argparse
import base64
import json
from pathlib import Path

import numpy as np

from adaptive_capture import BASE, FULL
import filter_compare
import gi_energy
import gi_stages
import gorge_sampling as audit
from matrix import checked_bytes, digest, expect, parse, require
from repeat_viewer import read_report
import scene_transport as scene


GROUPS = (
    ("strata56ref", "原探针", "原方向与原滤波"),
    ("strata56q", "分层方向", "固定探针格，按前缀交换相位低三位"),
    ("filter56w", "扩大滤波", "原方向，第二遍按表面支持成对采样"),
    ("filter56n", "分层与宽滤波", "改变首段方向，并扩大第二遍的采样范围"),
    ("balance56p", "中心权重", "只在中心探针内重分配方向权重"),
    ("balance56b", "邻居门槛", "包含可见度大于 0.4 的邻居，临界点会跳变"),
    ("balance56c", "连续权重", "按超出下限的份额限制每个方向的增量"),
    ("filter56l", "表面连接检查", "首遍检查采样点间的表面，第二遍检查中点和成对远端"),
)
ROOT = scene.ROOT / "build/RVXBatch01"


def shot_data(name, shot, reference):
    full, probe = (shot["observations"][k] for k in (FULL, BASE))
    require(shot["checks"]["inputsAndWork"] and shot["checks"]["observed"] and
            shot["checks"]["attributed"] and shot["checks"]["gatherObserveRawExact"],
            "Invalid arm controls")
    witness = [(row["imageSha256"], row["linear"]) for row in full["frames"]]
    require(reference is None or reference == witness, "Different full-density realization")
    anchor, trial = filter_compare.grids(full, name), filter_compare.grids(probe, name)
    require(witness == [(row["imageSha256"], row["linear"]) for row in full["frames"]],
            "Full-density records differ from log")
    linear, = (m for m in shot["linear"] if m["before"] == FULL and m["after"] == BASE)
    display, = (m for m in shot["display"] if m["reference"] == FULL and m["trial"] == BASE)
    require(linear["paired"], "Unpaired irradiance")
    items = []
    for tick, old, new, x, y, summary, image in zip(range(118, 121), full["frames"], probe["frames"],
            anchor, trial, linear["frames"], display["frames"], strict=True):
        for frame in old, new, summary, image:
            expect(frame, tick=tick)
        actual, _ = audit.errors(audit.read_rgb(full, old), audit.read_rgb(probe, new))
        require(actual["values"] == image["error"]["values"] and actual["gates"] == image["error"]["gates"],
                "Display mismatch")
        planes = []
        for stage in gi_stages.STAGES:
            signals = gi_energy.compare_signal(x[stage], y[stage])
            expected = summary["planes"][stage]
            require(all(expected[k] == v for k, v in signals.items()), "Linear measurements changed")
            # A fixed per-stage global denominator keeps black tiles defined.
            total = float(x[stage].astype(np.float64).sum())
            signed = (y[stage]-x[stage]).astype(np.float64).sum(axis=2)*(3600. / total)
            require(np.isfinite(signed).all() and abs(signed.mean()-signals["relativeSum"]) < 1.e-10,
                    "Inconsistent normalization")
            packed = signed.astype("<f4").tobytes()
            planes.append(dict(net=signals["relativeSum"], absolute=signals["absoluteTileChange"],
                               plane=new["linear"][stage]["plane"], grid=digest(packed),
                               values=base64.b64encode(packed).decode("ascii")))
        items.append(dict(tick=tick, data=planes, rgb=actual["values"], gates=actual["gates"],
                          image=new["imageSha256"], raw=old["linear"]["raw"]["plane"]))
    return dict(frames=items, run=probe["run"], study=probe["studySha256"], passed=shot["passed"],
                seed=probe["deterministicSeed"]), witness


def evidence():
    ledger = parse(checked_bytes(scene.ROOT / "feature_list.json"))
    pins, values, refs = {}, [], {}
    host = None
    for prefix, name, text in GROUPS:
        key = prefix+"-energy-dx12"
        item = read_report(ROOT, ledger, key)
        pins[key] = digest(checked_bytes(ROOT/(key+".json")))
        expect(item, prefix=prefix, backend="dx12", diagnosticOnly=True)
        host = host or item["executableSha256"]
        require(host == item["executableSha256"], "Host changed")
        proof = None
        if prefix != "strata56ref":
            control = prefix+"-compare"
            pair = read_report(ROOT, ledger, control)
            expect(pair, after=prefix, before="strata56q" if prefix == "filter56n" else "strata56ref",
                   comparable=True, backend="dx12", diagnosticOnly=True, rgb8Limits=audit.LIMITS)
            pins[control] = digest(checked_bytes(ROOT/(control+".json")))
            proof = pair["passed"]
        result = dict(prefix=prefix, label=name, note=text, shots={}, pairedPass=proof,
                      archive=item["archiveSha256"], completePass=item["passed"])
        for scene_id in gi_energy.SHOTS:
            result["shots"][scene_id], refs[scene_id] = shot_data(scene_id, item["shots"][scene_id], refs.get(scene_id))
        values.append(result)
    return dict(schema="RVX.EnergyView.v1", groups=values, pins=pins, host=host, limits=audit.LIMITS,
                stages=gi_stages.STAGES, approval=False)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    template = (Path(__file__).with_name("Viewer") / "energy.html.in").read_text(encoding="utf8")
    require(template.count("@@ENERGY_DATA@@") == 1, "Missing data template")
    data = json.dumps(evidence(), ensure_ascii=False, separators=(",", ":"), allow_nan=False)
    body = template.replace("@@ENERGY_DATA@@", data.replace("<", "\\u003c"))
    with args.output.open("x", encoding="utf8", newline="\n") as out:
        out.write(body)
    print(len(body.encode()), digest(checked_bytes(Path.cwd() / args.output)))
