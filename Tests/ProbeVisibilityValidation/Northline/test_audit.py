"""Negative controls using copies of the paired records. Never edit a capture."""
import argparse
import numpy as np

from analyze import capture, check_states, check_rays, check_pixels


def rejected(label, check, *args):
    try:
        check(*args)
    except AssertionError:
        print("Rejected",label)
        return
    raise RuntimeError("Unexpected acceptance: " + label)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("prefix")
    args = parser.parse_args()
    if not __debug__:
        raise RuntimeError("Assertions required")
    ref = capture(args.prefix+"reference-2603","reference",2603)
    cache = capture(args.prefix+"cache-2603","cache",2603)
    words,grid,pixels=cache["words"],cache["grid"],cache["pixels"]
    meta=cache["meta"]
    bad=meta.copy()
    bad[64:89,7]=meta[18,7]
    rejected("alias of a rotated field",check_states,bad,words,"cache",grid)
    bad=words.copy()
    bad[2,18]=1
    rejected("partial commit",check_states,meta,bad,"cache",grid)
    bad=words.copy()
    bad[64,28:31]=words[1,28:31]
    rejected("stale lamp after turn",check_states,meta,bad,"cache",grid)
    bad=words.copy()
    bad[-1,32]=1
    rejected("warm retrace",check_rays,bad,128)
    bad=ref["words"].copy()
    bad[10,101]=0
    rejected("missing car occluder",check_pixels,bad,ref["grid"],ref["pixels"])
    bad=pixels.copy()
    receiver=np.flatnonzero(bad[20,:,3])[0]
    bad[20,receiver,12]=1e-4
    rejected("nonzero dark lamp",check_pixels,words,grid,bad)
    bad=grid.copy()
    bad[-1,:,:,2]*=2
    rejected("blue channel gain",check_pixels,words,bad,pixels)
    bad=grid.copy()
    bad[-1,:,:,:]=bad[88,:,:,:]
    rejected("stale field on return",check_states,meta,words,"cache",bad)


if __name__=="__main__":
    main()
