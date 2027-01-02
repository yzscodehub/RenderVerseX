"""Synthetic display-study regressions. Does not launch the sample or load production captures."""
from copy import deepcopy
import math
from pathlib import Path
import struct
import unittest
from unittest.mock import patch

import numpy as np

import display_response as reader


NONCE = 0x7FC00011FFE00001


def metadata(mode="reference", nick="room", identity=NONCE):
    auto = mode == "auto"
    manual = 1. if mode == "physical" else reader.MANUAL[nick]
    target = 3. if auto else manual
    ev = manual+(target-manual)*(1-math.exp(-1/60)) if auto else manual
    scale = 2.**(-ev)/1.2
    pre = 2.**(-manual)/1.2
    data = struct.pack("<5fQIQII", scale, pre, pre, ev, target, identity, 0,
                       reader.settings_hash(manual, auto), int(auto), 1)
    m = dict(schema="RVX.DisplayReadback.v1", frameSequence=401, requestId=1, width=2560, height=1440,
             mode=mode, exposureIdentity=identity, exposureWords=list(struct.unpack("<12I", data)),
             operator="neutral" if mode == "neutral" else "aces", gamma=float(np.float32(2.2)),
             outputFormat="bgra8-unorm", hdrSha256="a"*64, toneSha256="b"*64,
             exposureMode="histogram-auto" if auto else "manual-ev100", manualEV100=float(np.float32(manual)),
             coneGains=[float(np.float32(v)) for v in reader.CONE] if mode == "white" else [0.,0.,0.],
             localStrength=int(mode=="local"))
    if mode == "physical":
        m["physical"] = dict(fNumber=2., shutterSeconds=float(np.float32(1/60)), isoSpeed=12000.)
    return m


def synthetic_state(prefix, mode, identity=NONCE):
    draws = dict.fromkeys(("activeCameraIdentity","renderSceneObjectCount","visibleObjectCount","opaqueExecutedDrawCount",
                          "directionalShadowDrawCount","localShadowCasterDrawCount","transparentOrderHash",
                          *reader.history.STAGED,*reader.history.EXECUTED), 5)
    m = metadata(mode,identity=identity)
    return dict(runId=prefix+"-room-"+mode+"-dx12", frame=401, scene=reader.NAMES["room"], mode=mode, backend="dx12",
                camera="hero", view={"role":"main"}, profileHash=81, assets={}, fixedTime={}, draws=draws, graph={},
                jitter=dict(currentJitterPixels=[-.4375, .388889], previousJitterPixels=[.375, .0555556]),
                finalOutputFormat="bgra8-unorm", metadata=m, materials=dict(orderedContentSha256="e"*64,contentRevisions=[1]),
                work=dict(diffuseGIRays=12000, diffuseGIHits=11111), sampled=dict(passed=True),
                exposure=reader.validate_metadata(m,"room",mode,401,identity), tone=dict(any255=10), final=dict(any255=11))


class DisplayResponse(unittest.TestCase):
    def test_exact_layout_role_and_no_other_diagnostic(self):
        keys = set()
        for prefix,nick,mode,api in reader.TRIALS:
            key, fields, cmd = reader.task(prefix,nick,mode,api)
            keys.add(key)
            self.assertIn(" --scene "+nick+" --mode "+mode+" --backend "+api+" ",cmd)
            self.assertEqual(fields[-1],"build/RVXBatch01/"+key+".json")
            args = reader.arguments(Path("capture"),nick,mode,api)
            for k,v in (("--display-study",mode),("--scene-gi","diffuse"),("--scene-gi-samples","1"),
                        ("--frames","120"),("--view","hero"),("--width","2560"),("--height","1440"),
                        ("--pipeline","deferred"),("--render-path","direct"),("--quality","high")):
                self.assertEqual(args.count(k),1)
                self.assertEqual(args[args.index(k)+1],v)
            self.assertFalse(set(args).intersection({"--geometry-surfaces","--local-shadow-study",
                             "--virtual-geometry","--render-budget-mib","--pixel-probe","--capture-window"}))
        self.assertEqual(len(keys),56)
        self.assertEqual(reader.task(reader.B)[1][2:4],["--compare","display82a"])
        for bad in ((reader.A,"room","physical","dx12"), (reader.B,"gorge","local","metal"),
                    ("other","bistro","neutral","vulkan"), (reader.A,None,None,None)):
            with self.assertRaises(ValueError):
                reader.task(*bad)

    def test_48_bytes_and_float32_parameters(self):
        for nick in reader.NAMES:
            for mode in reader.MODES:
                m = metadata(mode,nick)
                exp = reader.validate_metadata(m,nick,mode,401,NONCE)
                self.assertEqual(exp["identity"],NONCE)
                self.assertEqual(exp["mode"],int(mode=="auto"))
                self.assertGreater(exp["ratio"],0)
                if mode == "auto":
                    self.assertLess(exp["ratio"],1.)
                else:
                    self.assertEqual(exp["ratio"],1.)
        for slot in range(12):
            bad = metadata()
            bad["exposureWords"][slot] = 0 if bad["exposureWords"][slot] else 1
            with self.subTest(slot=slot), self.assertRaises(ValueError):
                reader.validate_metadata(bad,"room","reference",401,NONCE)
        for words in ([0]*11, [True]*12, [1<<32]*12):
            with self.assertRaises(ValueError):
                reader.decode_exposure(words,1.,False,NONCE)

    def test_jitter_is_observed_at_the_hero_phase(self):
        valid = dict(currentJitterPixels=[-.4375, .388889], previousJitterPixels=[.375, .0555556])
        def capture(post, other):
            return reader.presented_jitter(post, {"postProcessActualExecution": other})
        self.assertEqual(capture(valid, deepcopy(valid)), valid)
        swapped = dict(currentJitterPixels=valid["previousJitterPixels"],
                       previousJitterPixels=valid["currentJitterPixels"])
        for wrong in ({}, swapped, dict(valid, currentJitterPixels=[0., 0.]),
                      dict(valid, previousJitterPixels=[.375, float("nan")])):
            with self.assertRaises(ValueError):
                capture(wrong, deepcopy(wrong))
            with self.assertRaises(ValueError):
                capture(valid, wrong)

    def test_auto_rejects_impossible_prior_exposure(self):
        for prior in (1.e6, 1.e-9, 2.**(-10.)/1.2):
            auto = metadata("auto")
            auto["exposureWords"][2] = struct.unpack("<I", struct.pack("<f", prior))[0]
            with self.assertRaisesRegex(ValueError, "Previous pre-exposure"):
                reader.validate_metadata(auto, "room", "auto", 401, NONCE)

    def test_wrong_identity_and_display_controls(self):
        for key,value in (("requestId",2),("width",3840),("height",2160),("mode","physical"),
                          ("frameSequence",400),("exposureIdentity",NONCE+1),("localStrength",True),
                          ("coneGains",[1.,1.,1.]),("operator","neutral"),("gamma",1.),
                          ("outputFormat","rgba16f"),("hdrSha256","A"*64),("toneSha256","0"*63),
                          ("manualEV100",1.15),("physical",{})):
            with self.subTest(field=key), self.assertRaises(ValueError):
                reader.validate_metadata(dict(metadata(), **{key:value}),"room","reference",401,NONCE)
        lens = metadata("physical")
        lens["physical"]["isoSpeed"] = 100
        with self.assertRaises(ValueError):
            reader.validate_metadata(lens,"room","physical",401,NONCE)
        auto = metadata("auto")
        auto["exposureWords"][4] = struct.unpack("<I",struct.pack("<f",5.))[0]
        with self.assertRaises(ValueError):
            reader.validate_metadata(auto,"room","auto",401,NONCE)

    def test_immediate_bytes_hash_format_alpha_and_shape(self):
        hdr = np.zeros((4,4,4),"<f2")
        tone = np.full((4,4,4),[21,17,99,255],np.uint8)
        def read(meta, one, two):
            with patch.object(reader,"WIDTH",4),patch.object(reader,"HEIGHT",4), \
                 patch.object(reader,"checked_bytes",side_effect=[one,two]) as source:
                result = reader.raw_buffers(Path("case"),"rainfall-gorge-deferred",meta)
                self.assertEqual([c.args[1] for c in source.call_args_list],["a"*64,"b"*64])
                return result
        self.assertEqual(read(metadata(),hdr.tobytes(),tone.tobytes())[1][0,0].tolist(),[99,17,21])
        self.assertEqual(read(dict(metadata(),outputFormat="rgba8-unorm"),hdr.tobytes(),tone.tobytes())[1][0,0].tolist(),
                         [21,17,99])
        for raw in (tone.tobytes()[:-1], tone.tobytes()+b"x", bytes(64)):
            with self.assertRaises(ValueError):
                read(metadata(),hdr.tobytes(),raw)
        hdr[2,2,0] = np.nan
        with self.assertRaises(ValueError):
            read(metadata(),hdr.tobytes(),tone.tobytes())

    def test_physical_ratio_aces_gamma_and_neutral(self):
        hdr = np.full((8,8,4),.5,dtype=np.float16)
        q = np.array([4])
        actual, _ = reader.render_points(hdr,q,q,metadata(),.5)
        aces = lambda x: x*(2.51*x+.03)/(x*(2.43*x+.59)+.14)
        expected = round(255*aces(.25)**(1/2.2))
        self.assertEqual(actual.tolist(),[[expected]*3])
        self.assertNotEqual(expected,round(255*aces(.5)**(1/2.2)))
        neutral = lambda x: (x*(.2*x+.24*.29)+.272*.02)/(x*(.2*x+.29)+.272*.3)-.02/.3
        encoded = round(255*(neutral(.25)/neutral(5.3))**(1/2.2))
        other,_ = reader.render_points(hdr,q,q,metadata("neutral"),.5)
        self.assertEqual(other.tolist(),[[encoded]*3])
        observed = np.full((8,8,3),expected,np.uint8)
        observed[4,4,0] += 1
        self.assertTrue(reader.audit_points(hdr,observed,metadata(),dict(ratio=.5))["passed"])
        observed[4,4,0] += 1
        self.assertFalse(reader.audit_points(hdr,observed,metadata(),dict(ratio=.5))["passed"])

    def test_bradford_and_local_neighborhood(self):
        hdr = np.full((40,40,4),.125,np.float16)
        q = np.array([1,20,38])
        white,_ = reader.render_points(hdr,q,q,metadata("white"),1.)
        self.assertGreater(white[0,2],white[0,0])
        _, base = reader.render_points(hdr,q,q,metadata("local"),1.)
        np.testing.assert_allclose(base,-.25*math.log2(.125/.18),atol=1.e-6)
        hdr[20,36,:3] = 1.
        _, adjusted = reader.render_points(hdr,q,q,metadata("local"),1.)
        self.assertLess(adjusted[1],base[1])
        self.assertEqual(adjusted[0],base[0])
        hdr[:,:,:3] = 0
        _, dark = reader.render_points(hdr,q,q,metadata("local"),1.)
        self.assertTrue((dark==1.5).all())

    def test_reference_pair_requires_raw_inputs_not_frame_nonce(self):
        first = synthetic_state(reader.A,"reference")
        second = synthetic_state(reader.B,"reference",NONCE+1)
        rgb = np.zeros((4,4,3),np.uint8)
        with patch.object(reader,"images",return_value=(rgb,rgb)):
            item = reader.pair(first,second)
            self.assertTrue(item["passed"])
            self.assertFalse(item["inputs"]["exposureIdentityExact"])
            for mutate in (lambda s:s["jitter"]["previousJitterPixels"].__setitem__(0, 0.),
                           lambda s:s["metadata"].update(hdrSha256="c"*64),
                           lambda s:s["work"].update(diffuseGIRays=12001),
                           lambda s:s["metadata"]["exposureWords"].__setitem__(1,1),
                           lambda s:s["materials"].update(orderedContentSha256="d"*64)):
                bad = deepcopy(second)
                mutate(bad)
                self.assertFalse(reader.pair(first,bad)["passed"])
        different = rgb.copy()
        different[0,0,0] = 1
        for pair in ((rgb,different),(different,rgb)):
            with patch.object(reader,"images",side_effect=[(rgb,rgb),pair]):
                self.assertFalse(reader.pair(first,second)["passed"])

    def test_response_delta_does_not_get_credit_from_other_inputs(self):
        a = synthetic_state(reader.B,"reference")
        b = synthetic_state(reader.B,"white")
        b["metadata"]["hdrSha256"] = "d"*64
        low = np.zeros((4,4,3),np.uint8)
        high = np.full_like(low,255)
        with patch.object(reader,"images",side_effect=[(low,low),(high,high)]):
            result = reader.pair(a,b)
        self.assertFalse(result["sameInputCredit"])
        self.assertFalse(result["referenceGate"])
        self.assertEqual(result["presentedRGB8"]["differentPixels"],16)
        self.assertEqual(result["immediateRGB8"]["signedRGB"],[255.,255.,255.])
        self.assertEqual(result["presentedRGB8"]["meanMaxChannelByRegion4x4"],[[255.]*4]*4)


if __name__ == "__main__":
    unittest.main()
