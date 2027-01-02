"""Bind the finite point-light support program to the 160-byte diagnostic host."""
import argparse
from pathlib import Path
import re
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0,str(HERE.parent))
from package_split import HOME, ROOT, check, package_edge, write
import support_shader


def verify(root,built,pins):
    check(pins["raySupport"] and pins["splitBudget"] and not pins["alternateTiles"] and
          not pins["pairedTiles"], "Wrong policy for the support experiment")
    package_edge.verify(root,built,pins)
    build,_ = package_edge.verify_host(built)
    check(str(HERE/"build_support.py") in build["sources"] and
          sha_host(root) == build["imageSHA256"], "Unbound finite support binary")
    for asset in (package_edge.RAY,package_edge.TAA):
        original = (package_edge.SOURCE/asset).read_text(encoding="utf-8-sig")
        expected = support_shader.shader(asset,original).encode("utf-8")
        check((root/"edge-source"/asset).read_bytes()==expected, "Unexpected finite-light shader source")


def sha_host(root):
    return package_edge.sha(root/"baseline"/package_edge.EXE)


def stage(root,built,backend):
    pins = package_edge.stage(root,built,backend,split_budget=True,ray_support=True)
    verify(root,built,pins)
    return pins


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--host",required=True)
    parser.add_argument("--backend",required=True,choices=("dx12","vulkan"))
    args = parser.parse_args()
    check(Path.cwd().resolve()==ROOT and HOME.resolve()==HOME and args.tag!=args.host and
          all(re.fullmatch("[a-z][a-z0-9-]{0,30}",s) for s in (args.tag,args.host)), "Fresh local tags required")
    root = HOME/args.tag
    root.mkdir()
    pins = stage(root, HOME/args.host, args.backend)
    write(root/"package.json",pins)
    print("Verified", args.backend, pins["overrides"])
