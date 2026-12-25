"""Check the known black partition separately from the ordinary lit room."""
import json
import re
from pathlib import Path
import sys
import numpy as np

from analyze import HOME, read_run, sha


def main(report, host, cook, prefix):
    assert all(re.fullmatch(r'[a-z0-9-]+', x) for x in (report,host,cook,prefix))
    results = []
    witness = None
    for i in range(1,4):
        mode = 2 if i == 3 else 1
        data = read_run(HOME / (prefix + str(i)), 2603, int(i != 1), HOME / host, HOME / cook, mode)
        assert np.all(data['words'][:,63] == mode)
        if witness is None:
            witness = data
        else:
            assert np.array_equal(data['matrices'], witness['matrices'])
            assert np.array_equal(data['lookup'][...,:3], witness['lookup'][...,:3])
        first = [int(np.argmax(data['meta'][t-1:,3]))+t for t in [20,40,60,80,100]]
        assert all(t < h < t+18 and data['meta'][h-1,3] for t,h in zip([20,40,60,80,100], first))
        records = []
        for k in range(120):
            m = data['mask'][k]
            x,z,reference,probe = data['lookup'][k,m].T
            old,new,response,composed = data['optical'][k,m].T
            active = data['meta'][k,3] == 1
            lamp = data['lamps'][k,0]
            power = data['lamps'][k,7]
            dark = (x < np.float32(1.07742)) != (lamp < np.float32(1.07742))
            assert np.any(dark) and np.any(~dark) and np.all(reference[dark] == 0)
            if not active:
                assert np.all(probe == -1)
            else:
                assert np.all((probe >= 0) | ((mode == 2) & (probe == -2)))
                if power == 0:
                    assert np.all(probe == 0)
            rejected = probe == -2
            if np.any(rejected):
                assert np.all(np.abs(x[rejected] - 1.07742) <= .007501)
            used = (probe >= 0) & (i != 1)
            delta = np.where(used,probe-reference,0)
            assert np.max(np.abs(new-old-delta)) < 1e-5
            assert np.all(old[~used] == new[~used])
            effective = np.where(used,probe,reference)
            leaked = dark & (effective > 0)
            if i != 2:
                assert not np.any(leaked)
            records.append(dict(tick=k+1, ready=bool(active),dark=int(dark.sum()),used=int(used.sum()),
                                rejected=int(rejected.sum()),leaks=int(leaked.sum()),
                                peak=float(np.max(effective[dark])),covered=len(x)))
        totals = {key:sum(q[key] for q in records if q['ready'])
                  for key in ('covered','dark','used','rejected','leaks')}
        if i == 2:
            assert totals['leaks'] > 0
        if i == 3:
            assert 0 < totals['rejected'] < totals['covered'] * .1
        print(i, first, totals, max(q['peak'] for q in records))
        results.append(dict(mode=i,pins=data['pins'],first=first,totals=totals,rows=records))
    with (HOME / (report+'.json')).open('x',encoding='utf8') as out:
        json.dump(dict(script=sha(Path(__file__)),variants=results),out,indent=2)


if __name__ == "__main__":
    if not __debug__:
        raise RuntimeError("Assertions are mandatory")
    main(*sys.argv[1:])
