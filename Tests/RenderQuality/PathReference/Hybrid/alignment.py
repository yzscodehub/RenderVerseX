"""Cross-process repeatability only. Never use this for within-frame invariants."""
import numpy as np


def require(ok, reason):
    if not ok:
        raise ValueError(reason)


def controls(original, replay):
    # Same bound as the room history observer (CameraMotion/ages.py).
    work = {"primaryRays","primaryHits"}
    require(set(original)==set(replay) and all(original[k]==replay[k] for k in original.keys()-work),
            "Replay camera, exposure or jitter mismatch")
    drift = {k:abs(replay[k]-original[k])/original[k] for k in work}
    require(max(drift.values())<=.001, "Replay changed GI work")
    return drift


def geometry(a,b):
    require(a["depth"].shape==b["depth"].shape, "Different sensor")
    delta = np.zeros(a["depth"].shape,bool)
    for name in ("depth","guide","tag","eligible"):
        changed = a[name]!=b[name]
        delta |= changed.any(axis=-1) if changed.ndim==3 else changed
    require(delta.mean()<=.001, "Receiver support changed")
    return delta


def signal(a,b):
    # All samples, including outliers. Display Y is not a reliable bound
    # on linear energy. Report both absolute peak and absolute mean in HDR.
    x,y = np.asarray(a,np.float32),np.asarray(b,np.float32)
    require(x.shape==y.shape and x.size>0, "No matching signal")
    delta = np.abs(x-y)
    require(np.isfinite(delta).all() and delta.mean(dtype=np.float64)<=1.e-4,
            "Mean pre-exposed HDR replay difference above 0.0001")
    return dict(changed=int(np.count_nonzero(delta)),total=int(delta.size),
                peak=float(delta.max()),mae=float(delta.mean(dtype=np.float64)))


def paired(a,b):
    # Fixed recipe, including the screen-confidence encoding. This rejects
    # mismatched dispatches and counts *all* changes in receiver class.
    geom = geometry(a,b)
    route = (a["route"]!=b["route"]) | (a["weight"]!=b["weight"])
    require((route|geom).mean()<=.001, "Different SSR route")
    return dict(geometry=int(geom.sum()),routes=int(route.sum()),
                **{k:signal(a[k],b[k]) for k in ("before","baseline","scene")})
