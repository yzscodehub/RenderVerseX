"""Check V1 byte stability and V2 destination and input contracts on the real tool."""
import argparse
import re
import subprocess

from audit_pages import HOME, INPUT, ROOT, SOURCE, digest, gorge, require, save

COOK = ROOT/"build/win_x64_release/Source/Programs/RVXCook/Release/RVXCook.exe"
V1 = "37fd6632fb351f4aa1dea147707ae76079adaf23493d89e540fd9de53f8f09b5"


def main(tag):
    require(ROOT.resolve()==ROOT and HOME.resolve()==HOME and re.fullmatch("[a-z][a-z0-9-]{0,36}",tag),
            "Expected a new local output")
    root = HOME/tag
    root.mkdir()
    calls = []
    pins = {COOK:digest(COOK),gorge.MESH:SOURCE,INPUT/"gorge-128/geometry.rvvg":V1}
    require(all(digest(p)==v for p,v in pins.items()),"Changed original fixtures")

    def run(name, source, destination, limit, expected):
        args = list(map(str,(COOK,name,source,destination,limit)))
        child = subprocess.run(args,cwd=ROOT,capture_output=True,timeout=240)
        log = root/f"run-{len(calls)}.log"
        log.write_bytes(child.stdout+child.stderr)
        calls.append(dict(command=args,exitCode=child.returncode,sha256=digest(log)))
        require(child.returncode==expected,("Unexpected cook status",child.returncode,expected))

    out = root/"legacy"
    run("--virtual-geometry",gorge.MESH,out,128,0)
    require(digest(out/"geometry.rvvg")==V1,"Legacy V1 bytes changed")
    run("--virtual-geometry-pages",gorge.MESH,out,128,2)
    require([p.name for p in out.iterdir()]==["geometry.rvvg"] and digest(out/"geometry.rvvg")==V1,
            "Existing archive directory was changed")
    run("--virtual-geometry-pages",gorge.MESH,root/"unsupported",96,1)
    invalid = root/"invalid.rva"
    invalid.write_bytes(b"RVX_MESH_PREBAKE_V1\nmeshCount=0\n")
    run("--virtual-geometry-pages",invalid,root/"bad",64,2)
    require(not (root/"unsupported").exists() and not (root/"bad").exists(),"Rejected cook created a package")
    require(all(digest(p)==v for p,v in pins.items()),"Input drift")
    save(root/"result.json",dict(passed=True,inputs={str(p):v for p,v in pins.items()},calls=calls,legacySha256=V1))
    print("Confirmed original V1 and three CLI rejection paths")


if __name__ == "__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    main(parser.parse_args().tag)
