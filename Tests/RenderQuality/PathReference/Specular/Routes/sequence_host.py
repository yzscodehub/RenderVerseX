"""Measure the full-frame route populations over an uninterrupted held view."""
import argparse
from pathlib import Path
import sys

HERE=Path(__file__).resolve().parent
sys.path.insert(0,str(HERE.parent))
import host as parent

SCHEMA="RVX.Specular.SequenceHost.v1"
EXE=parent.EXE
SOURCES=[*parent.SOURCES,Path(__file__).resolve(),HERE/"Sequence.h"]
UNITS=parent.UNITS


def transform(path,text):
    if path==parent.ROOT/parent.COMPOSITION[0]:
        return parent.composition(text,"Sequence.h","std::make_shared<CoatStudy::Sequence>(*dependencies.device)")
    return parent.transform(path,text)


def main(tag):
    includes={parent.COMPOSITION[0]:[HERE.parent,parent.RUNTIME,parent.parent.PROOF],
              parent.events.RUNNER:[HERE.parent,parent.ROOT/"Samples/Common/Private"],
              parent.events.SAMPLE:[HERE.parent,parent.ROOT/"Samples/RenderVerseSamples"]}
    parent.build_host(tag,base=parent.HOME,image_stem=Path(EXE).stem,schema=SCHEMA,
                      unit_suffix="sequence",replacements=UNITS,source_transform=transform,include_dir=HERE,
                      source_files=SOURCES,extra_includes=includes)


if __name__=="__main__":
    cli=argparse.ArgumentParser(description=__doc__)
    cli.add_argument("tag")
    main(**vars(cli.parse_args()))
