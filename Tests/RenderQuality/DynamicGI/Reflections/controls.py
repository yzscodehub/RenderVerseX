"""Small native controls outside the four-seed, four-sample two-light study."""
import argparse
from pathlib import Path
import re
import compare as c

CASES = (("off",4),("red",4),("blue",4),("both",1),("jump",2))


def main(tag,backend,with_pair=False):
    c.check(c.ROOT==Path.cwd().resolve() and c.HOME.resolve()==c.HOME and
            re.fullmatch("[a-z][a-z0-9-]{0,32}",tag),"Fresh local tag required")
    root = c.HOME/tag
    root.mkdir()
    records,controls = [],{}
    paths = [Path(__file__).resolve(),Path(c.__file__).resolve()]
    report = dict(backend=backend,evidence=records,controls=controls,passed=False,
                  scripts={str(p):c.sha(p) for p in paths},schema="RVX.LayeredReflection.Controls.v1")
    try:
        pins = c.catalog(root,backend,shared=True)
        report["inputs"] = c.sha(root/"inputs.json")
        c.verify(root,pins)
        for mode,spp in CASES:
            c.capture(root,backend,c.SEEDS[0],mode,"ssr",False,controls,records,spp)
        if with_pair:
            pair = [c.capture(root,backend,c.SEEDS[0],"moved",arm,False,controls,records)
                    for arm in c.ARMS]
            report["movedPair"] = c.compare(*pair)
            c.check(report["movedPair"]["display"]["rgb"]["pixels"]>0,"Missing moved reflection response")
        c.verify(root,pins)
        c.check(len(records)==len(CASES)+2*int(with_pair) and
                all(r["validated"] and bool(r["trace"])==(r["arm"]=="ssr") and len(r["files"])==4 and
                all(c.sha(root/r["directory"]/name)==v for name,v in r["files"].items()) for r in records) and
                c.sha(root/"inputs.json")==report["inputs"] and
                all(c.sha(Path(k))==v for k,v in report["scripts"].items()), "Changed control or incomplete trace")
        report["passed"] = True
    except Exception as error:
        report["error"] = str(error)
        raise
    finally:
        c.write(root/"result.json",report)


if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--backend",choices=("dx12","vulkan"),required=True)
    parser.add_argument("--with-pair",action="store_true")
    main(**vars(parser.parse_args()))
