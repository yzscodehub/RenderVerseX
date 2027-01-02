"""Run the offline control tests in separate Python processes. No device tests."""
import argparse
from pathlib import Path
import re
import subprocess
import sys

from stage import HOME, ROOT, digest, save

TESTS = Path(__file__).resolve().parents[1]
# Explicit list so a future integration or hardware script is never launched
# by discovering filenames. test_archive.py uses a native executable.
CASES = {
    "VirtualGeometry":("cones","controls","d3d_adapter","fixture","grid","hierarchy","rock_cut","rock_raster"),
    "VirtualGeometry/Residency":("working_set",),
    "Velocity":("current_pair","velocity_audit","velocity_run"),
    "GorgeGeometry":("audit_gorge","geometry_projection","index_order","order_capture","profile_gorge",
                     "query_rows","reference"),
    "GorgeGeometry/LOD":("bounds_audit","dop_support","hiz_bounds","lod_audit","lod_generate","walk_bounds"),
    "GorgeGeometry/ClusterReplay":("cluster","measure_clusters"),
    "GorgeGeometry/MotionReplay":("pack","replay","timing"),
    "GorgeGeometry/LiveClusters":("pages","live","pressure"),
    "DynamicGI":("reduced",),
    "DynamicGI/Surface":("evidence",),
    "DynamicGI/Adaptive":("budget",),
    "DynamicGI/EdgeBudget":("edge_shader","edges","schedule"),
    "DynamicGI/EdgeBudget/Coverage":("shader","coverage"),
    "DynamicGI/SplitBudget":("split_shader","split"),
    "DynamicGI/SplitBudget/Analysis":("holdout",),
    "DynamicGI/WorldCache":("grid_shader","host","compare"),
    "DynamicGI/WorldCache/Analysis":("shift",),
}


def main(tag):
    if Path.cwd().resolve()!=ROOT or HOME.resolve()!=HOME or not re.fullmatch("[a-z][a-z0-9-]{0,32}",tag):
        raise ValueError("Expected a new local output")
    directory = HOME/tag
    directory.mkdir()
    files = [TESTS/group/f"test_{stem}.py" for group,stems in CASES.items() for stem in stems]
    if len(set(files))!=len(files):
        raise ValueError("Duplicate invocation")
    pins = {p.relative_to(ROOT).as_posix():digest(p) for p in files}
    results = []
    for i,p in enumerate(files):
        command = [sys.executable,"-B","-X","utf8",str(p)]
        log = directory/f"{i:02d}-{p.stem}.log"
        with log.open("xb") as output:
            trial = subprocess.run(command,cwd=ROOT,stdout=output,stderr=subprocess.STDOUT,timeout=180)
        text = log.read_text(encoding="utf-8",errors="replace")
        ran = re.findall(r"^Ran (\d+) tests? in ",text,re.M)
        count = int(ran[0]) if len(ran)==1 else 0
        # A captured application can flush stdout after unittest writes its
        # summary to stderr. Require one clean report with no skipped tests.
        summary = re.findall(r"^Ran \d+ tests? in [^\n]+\n\n([^\n]+)$",text,re.M)
        passed = trial.returncode==0 and count>0 and summary==["OK"]
        results.append(dict(command=command,exitCode=trial.returncode,count=count,passed=passed,
                            log=log.name,logSha256=digest(log)))
        print(p.relative_to(ROOT),count,passed,flush=True)
    valid = all(r["passed"] for r in results) and all(digest(ROOT/p)==h for p,h in pins.items())
    total = sum(r["count"] for r in results)
    save(directory/"result.json",dict(schema="RVX.OfflineRenderControls.v1",passed=valid,total=total,
                                      driver=digest(Path(__file__)),tests=results,pins=pins))
    print("Offline checks",total,"in",len(results),"processes")
    if not valid:
        raise RuntimeError("Offline controls failed or changed during execution")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    main(parser.parse_args().tag)
