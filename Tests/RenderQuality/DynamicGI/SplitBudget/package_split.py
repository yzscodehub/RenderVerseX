"""Build the three policy arms against one immutable executable and shader directory."""
import argparse
from pathlib import Path
import re
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0,str(HERE.parent/"EdgeBudget"))
import package_edge
from package_edge import HOME, ROOT, check, inventory, read, write


def verify(root,built,pins):
    check(pins["splitBudget"] and not pins["alternateTiles"] and not pins["pairedTiles"] and
          not pins.get("raySupport", False),
          "Foreign environment sampling policy")
    package_edge.verify(root,built,pins)


def stage(root,built,backend):
    pins = package_edge.stage(root,built,backend,split_budget=True)
    verify(root,built,pins)
    return pins


if __name__=="__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--host",required=True)
    parser.add_argument("--backend",choices=("dx12","vulkan"),required=True)
    args = parser.parse_args()
    check(Path.cwd().resolve()==ROOT and HOME.resolve()==HOME and args.tag!=args.host and
          all(re.fullmatch("[a-z][a-z0-9-]{0,30}",s) for s in (args.tag,args.host)), "Fresh local tags required")
    root = HOME/args.tag
    root.mkdir()
    pins = stage(root,HOME/args.host,args.backend)
    write(root/"package.json",pins)
    print("Verified",args.backend,pins["overrides"])
