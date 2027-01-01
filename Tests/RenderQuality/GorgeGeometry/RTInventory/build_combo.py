"""Link the real live cluster and material-hit experiments into a single, opt-in capture host."""
import argparse
from functools import partial
from pathlib import Path
import sys

import build_native as native

HERE = Path(__file__).resolve().parent
LIVE = HERE.parent/"LiveClusters"
sys.path.insert(0,str(LIVE))
import build_live as live


def transform(path,source,*,attachments=True):
    if path == native.ROOT/native.TRANSPORT[0]:
        return native.transport(source)
    output = live.transform(path,source,attachments=attachments)
    if path in {native.ROOT/v[0] for v in native.SOURCES}:
        output = native.transform(path,output)
    return output


def main(tag,profile=False):
    convert=partial(transform,attachments=not profile)
    units,sources,includes=live.assembly(not profile)
    units=(*units,native.TRANSPORT)
    sources.extend([Path(__file__).resolve(),HERE/"build_native.py",HERE/"NativePlan.h",
                    HERE/"PackedDispatch.inl",HERE/"PackedProof.h",HERE/"RetainedPack.h"])
    for spec in units:
        original=native.ROOT/spec[0]
        includes[spec[0]]=(*includes.get(spec[0],()),LIVE,native.ROOT/native.RENDER/"Private")
        convert(original,original.read_text(encoding="utf-8-sig"))
    native.build_host(tag,base=native.HOME,image_stem="GorgeJointTime" if profile else "GorgeJoint",
                      unit_suffix="gijoint",
                      schema="RVX.GorgeGeometry.Host.v1",replacements=units,include_dir=HERE,
                      source_transform=convert,source_files=sources,extra_includes=includes)


if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--profile",action="store_true")
    main(**vars(parser.parse_args()))
