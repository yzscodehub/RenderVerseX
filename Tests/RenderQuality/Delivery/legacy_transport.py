"""Replay both default quality profiles after a SceneGI change, preserving the clip04 controls."""
import argparse
from pathlib import Path
import re

import history_parity as history
import matrix
import projection_parity as projection
import scene_transport as scene
from matrix import checked_bytes, digest, expect, parse, require
from scene_outliers import HOME, registered


def collect(prefix):
    require(re.fullmatch(r"[A-Za-z0-9-]+", prefix) and prefix != "clip04", "Expected a new capture prefix")
    ledger = parse(checked_bytes(scene.ROOT / "feature_list.json"))
    baseline, base_pin = history.registered_matrix(HOME / "matrix.json", ledger)
    old, old_pin = registered(HOME / "clip04-parity.json", ledger, "clip04-parity")
    expect(old, schema="RVX.ProjectionParity.v1", prefix="clip04", passed=True, baselineSha256=base_pin,
           sourceCommit=baseline["sourceCommit"], evidenceComplete=True, comparisonCompleted=True)
    program = digest(checked_bytes(scene.EXE)).upper()
    require(old["currentExecutableSha256"] != program, "Expected a rebuilt runtime")
    before = {s["current"]["runId"]: s["current"]["studySha256"] for s in old["studies"]}
    require(len(before) == 4, "Incomplete control set")
    for name, folder in matrix.PACKAGES.items():
        info = baseline["catalogs"][name]
        root = scene.EXE.parent / "Assets" / folder
        expect(info, root=str(root), path=str(root / "catalog.json"), manifest=str(root / "renderverse-samples.json"))
        checked_bytes(Path(info["path"]), info["sha256"])
        checked_bytes(Path(info["manifest"]), info["manifestSha256"])
    pairs, studies = [], []
    shaders = {}
    for api, backend in history.BACKENDS.items():
        folder = scene.BUILD / "Tests/Fixtures/Gfx25CandidateShaders" / backend
        for profile in history.PROFILES:
            _, left, archived = projection.read_study(scene.BUILD, ledger, baseline, "clip04", api, profile,
                                                      old["currentExecutableSha256"], False)
            require(before.pop(archived["runId"]) == archived["studySha256"], "Original capture changed")
            shot, right, new = projection.read_study(scene.BUILD, ledger, baseline, prefix, api, profile, program, False)
            proof = history.check_shaders(shot, folder, dict(inventorySha256=projection.inventory_hash(shot["shaders"])),
                                          legacy=False)
            require(shaders.setdefault(api, proof) == proof, "Mixed shader deployment")
            studies.append(dict(control=archived, candidate=new))
            require(set(left) == set(right) == set(matrix.PACKAGES), "Missing scene")
            for name, control in left.items():
                updated = right[name]
                prior, current = control["frame"], updated["frame"]
                for frame in (prior, current):
                    sample = parse(checked_bytes(Path(frame["report"]), frame["reportSha256"]))
                    d = sample["renderDiagnostics"]
                    require(all(k not in d for k in ("sceneGI", "sceneGIRequest", "sceneGIExecutionReceipt")),
                            "An explicit SceneGI request leaked into the default path")
                    expect(d, diffuseGIRequested=name == "authored-living-room" and profile == "cinematic")
                inputs = ("assets", "camera", "arguments", "profileHash")
                require(all(updated[k] == control[k] for k in inputs), "Unmatched source, view or time")
                difference = {k:[v,updated["draws"][k]] for k,v in control["draws"].items() if updated["draws"][k] != v}
                pairs.append(dict(scene=name, backend=api, profile=profile, oldImage=prior["imageSha256"],
                                  newImage=current["imageSha256"], sameImage=prior["imageSha256"] == current["imageSha256"],
                                  sameHistory=control["history"] == updated["history"],
                                  samePasses=control["passes"] == updated["passes"], drawDifferences=difference))
    require(not before and len(pairs) == 16, "Incomplete controls")
    same = all(x["sameHistory"] and x["samePasses"] and x["sameImage"] and not x["drawDifferences"] for x in pairs)
    return dict(schema="RVX.SceneTransportDefaultReplay.v1", baselineSha256=base_pin, controlSha256=old_pin,
                programSha256=program, shaderFixtureSha256=shaders, prefix=prefix, evidenceComplete=True,
                passed=same, visualApproval=False, studies=studies, pairs=pairs,
                scope="Default Hero at tick 120. The cinematic living room keeps its existing RT route.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix", required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    result = collect(args.prefix)
    matrix.write_output(args.output, result)
    print(sum(x["sameImage"] for x in result["pairs"]), "of 16 images match. All checks", result["passed"])
    if not result["passed"]:
        raise SystemExit(1)
