"""Audit the paired Vulkan captures while retaining original executable/input identities."""
import argparse
import json
from pathlib import Path
import re

from cooked import require
from stage import HOME, ROOT, digest, save

CASES = {"small": ("smoke", 64, 240), "wide": ("dense", 128, 1), "near": ("dense", 128, 240),
         "near64": ("dense", 64, 240), "turn": ("dense", 128, 315), "cut": ("instances", 128, 331)}


def read(path):
    return json.loads(path.read_bytes())


def check(folder, compact, workload, companion, tick):
    result = read(folder/"result.json")
    launch = read(folder/"launch.json")
    require(result["schema"] == "RVX.VirtualGeometry.Native.v2" and result["compact"] is compact and
            result["tick"] == launch["pose"]["tick"] == tick and result["workload"] == workload and
            result["companion"] == companion and result["backend"] == "vulkan" and
            result["launch"] == digest(folder/"launch.json") and result["log"] == digest(folder/"host.log"),
            "Mixed run identity")
    require(("--compact" in launch["args"]) == compact and
            Path(launch["args"][4]) == folder/"view.bin", "Wrong mode or camera")
    for name, value in launch["pins"].items():
        path = (ROOT/name).resolve(strict=True)
        require(path.is_relative_to(ROOT) and digest(path) == value, "Input drift: "+name)
    log = (folder/"host.log").read_text("utf-8", errors="replace")
    match, = re.findall(r"^RVX_VG_RESULT (.+)$", log, re.MULTILINE)
    fields = ("totalLeaves", "visibleLeaves", "selectedTriangles", "coveredPixels",
              "commandHash", "depthHash", "colorHash")
    require(match.split() == [str(result[field]) for field in fields] and
            "Selected GPU: "+result["adapter"] in log and "[  PASSED  ] 1 test." in log, "Native report drift")
    require(result["commandCount"] == result["visibleLeaves" if compact else "totalLeaves"],
            "Incorrect emitted command count")
    return result


def audit():
    rows = {}
    for case, (scene, limit, tick) in CASES.items():
        workload = "current-"+scene
        companion = workload+"-"+str(limit)
        folders = [HOME/(mode+"-gpu-"+case) for mode in ("fixed", "compact")]
        a, b = [check(path, flag, workload, companion, tick) for path, flag in zip(folders, (False, True))]
        require((folders[0]/"view.bin").read_bytes() == (folders[1]/"view.bin").read_bytes(), "Camera mismatch")
        for key in ("colorHash", "depthHash", "coveredPixels", "adapter", "selectedTriangles",
                    "uniqueSourceTriangles", "expandedTriangles", "totalLeaves", "visibleLeaves"):
            require(a[key] == b[key], "Fixed vs compact differs at "+key)
        route = read(HOME/companion/"result.json")["offline"][tick-1]
        require(route["tick"] == tick and route["leaves"] == b["visibleLeaves"] and
                route["clusterTriangles"] == b["selectedTriangles"] <= route["objectTriangles"],
                "Independent offline frustum comparison failed")
        rows[case] = dict(**route, fixed=a["commandCount"], compact=b["commandCount"],
                          covered=b["coveredPixels"], depth=b["depthHash"], color=b["colorHash"],
                          results=[digest(folder/"result.json") for folder in folders])
    for key in ("depth", "color", "covered"):
        require(rows["near"][key] == rows["near64"][key], "Cluster size affected raster output")
    return dict(schema="RVX.VirtualGeometry.Comparison.v1", rows=rows)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    options = parser.parse_args()
    save(options.output, audit())
    print("Verified six fixed/compact pairs and two cluster sizes", digest(options.output))
