"""Build the room probe and glass observer over the same optional Render components."""
import argparse
import importlib.util
from pathlib import Path

import probe
import transparency

HERE = Path(__file__).resolve().parent
ROUTES = HERE.parent/"Routes"
spec = importlib.util.spec_from_file_location("material_routes", ROUTES/"host.py")
routes = importlib.util.module_from_spec(spec)
spec.loader.exec_module(routes)
base = routes.parent
ROOT, HOME, EXE = routes.ROOT, routes.HOME, routes.EXE
SCHEMA = "RVX.Specular.MaterialHost.v1"
UNITS = (*routes.UNITS, *transparency.UNITS)
SOURCES = list(dict.fromkeys([Path(__file__).resolve(), *routes.SOURCES, *probe.SOURCES, *transparency.SOURCES]))


def transform(path, text):
    if path in {ROOT/u[0] for u in transparency.UNITS}:
        return transparency.transform(path,text)
    changed = routes.transform(path,text)
    if path == ROOT/base.events.SAMPLE:
        return probe.transform(changed)
    if path in (ROOT/routes.SSR[0], ROOT/routes.COAT[0]):
        # Both translation units must agree on the compact readback layout.
        changed = "#define RVX_ROUTE_WEIGHTS_ONLY 1\n"+changed
    if path == ROOT/transparency.COAT:
        return transparency.transform(path,changed)
    return changed


def main(tag):
    includes = {u[0]:[HERE.parent, ROUTES, routes.RUNTIME] for u in UNITS}
    includes[base.COMPOSITION[0]].append(base.parent.PROOF)
    includes[base.events.RUNNER].append(ROOT/"Samples/Common/Private")
    includes[base.events.SAMPLE].append(ROOT/"Samples/RenderVerseSamples")
    base.build_host(tag,base=HOME,image_stem=Path(EXE).stem,schema=SCHEMA,unit_suffix="materials",
                    replacements=UNITS,source_transform=transform,include_dir=HERE,source_files=SOURCES,
                    extra_includes=includes)


if __name__=="__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("tag")
    main(**vars(cli.parse_args()))
