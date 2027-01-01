"""Leave one or two submitted frames without CPU readback and check scope-exit drain."""
import argparse
import os
from pathlib import Path
import re
import subprocess

from verify import HOME, ROOT, digest, read, route_bytes, save, stream, zones


def run(tag, backend, archive):
    zones.require(Path.cwd().resolve() == ROOT and HOME.resolve() == HOME and
                  re.fullmatch("[a-z][a-z0-9-]{0,36}", tag), "Fresh local tag required")
    folder = HOME/tag
    folder.mkdir()
    zones.require(re.fullmatch("[a-z][a-z0-9-]{0,38}",archive) and (HOME/archive).resolve()==HOME/archive,
                  "Expected an existing local zone archive")
    source = HOME/archive
    meta = read(source/"manifest.json")
    route = zones.cameras()
    zones.require(meta["schema"] == "RVX.GridZones.v1" and meta["groups"] == 15360 and
                  set(meta["files"]) == {"pages.bin","hierarchy.bin","route.json"} and
                  read(source/"route.json") == route, "Unexpected camera or zone archive")
    for name, sha in meta["files"].items():
        zones.require(digest(source/name) == sha, "Changed terrain archive")
    path = folder/"cameras.bin"
    with path.open("xb") as f:
        f.write(route_bytes(meta,route,(1,2)))
    here = Path(__file__).resolve()
    files = [here,here.with_name("verify.py"),Path(zones.__file__),Path(stream.__file__),path,stream.EXE,
             *stream.EXE.parent.glob("*.dll"),*here.parents[1].glob("Stream*"),
             source/"manifest.json", *(source/name for name in meta["files"])]
    pins = {str(p):digest(p) for p in files}
    env = {k:v for k,v in os.environ.items() if not k.upper().startswith(("RVX_","GTEST_"))}
    runs = []
    for count,policy in enumerate(("exit-one","exit-two"),1):
        out = folder/policy
        args = [str(stream.EXE),backend,str(source),str(path),str(out),policy]
        log = folder/(policy+".log")
        with log.open("xb") as output:
            subprocess.run(args,check=True,timeout=120,cwd=folder,env=env,stdout=output,stderr=subprocess.STDOUT)
        text = log.read_text(encoding="utf-8",errors="replace")
        device, = re.findall(r"Selected GPU: ([^\r\n]+)",text)
        zones.require(re.findall(r"^RVX_STREAM_EARLY_DRAIN (\d+)$",text,re.M) == [str(count)] and
                      not re.search(r"\[(?:error|critical)\]|RVX_STREAM_DONE",text,re.I) and
                      "[  PASSED  ] 1 test." in text, "Missing early drain or unclean native diagnostics")
        zones.require(not (out/"feedback.bin").stat().st_size and not list(out.glob("*.d32")) and
                      len((out/"flight.csv").read_text().splitlines()) == 1, "Unexpected CPU collection")
        runs.append(dict(command=args,device=device,submittedWithoutCollection=count,log=digest(log)))
    zones.require(runs[0]["device"] == runs[1]["device"] and
                  all(digest(Path(p)) == h for p,h in pins.items()), "Changed device, inputs or programs")
    save(folder/"result.json",dict(schema="RVX.GridEarlyDrain.v1",backend=backend,runs=runs,pins=pins))
    print(backend, runs[0]["device"], "checked automatic drain after 1 and 2 queued submissions")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--backend",choices=("dx12","vulkan"),required=True)
    parser.add_argument("--archive",default="linked-terrain")
    run(**vars(parser.parse_args()))
