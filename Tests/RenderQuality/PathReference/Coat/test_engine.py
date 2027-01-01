"""Offline shader source contracts, fixture checks and scalar reference tests."""
import json
import math
import struct
import unittest

import cook_engine as engine


def text(asset):
    return "".join((engine.SOURCE/asset).read_text(encoding="utf-8-sig").split())


def strength(tag, *, enabled=True, lit=True, guide=2, lights=False):
    if enabled and lit and not lights and guide == 2 and math.isfinite(tag) and -1 <= tag < 0:
        return -tag
    return 0.


def sample(no, roughness, u, v):
    """Local-space scalar model, wi = 2(wo.h)h-wo. Zero denotes a rejected sample."""
    if not no > 0:
        return 0.
    a2 = max(.001, roughness**2)**2
    nh = math.sqrt((1-u)/(1-u+a2*u))
    oh = no*nh + math.sqrt((1-no**2)*(1-nh**2))*math.cos(2*math.pi*v)
    ni = 2*oh*nh-no
    if not (oh > 0 and nh > 0 and ni > 0):
        return 0.

    def g(c):
        return 2*c/(c+math.sqrt(a2+(1-a2)*c*c))

    return (.04+.96*(1-min(1., oh))**5)*g(ni)*g(no)*oh/(no*nh)


class EngineCoat(unittest.TestCase):
    def test_exact_pair(self):
        spec = json.loads((engine.SOURCE/"Programs.rvxshadercatalog.json").read_bytes())
        for target in ("DX12", "Vulkan"):
            ray, producer = engine.selection(spec, target)["programs"]
            self.assertEqual(producer["defines"], [{"name": engine.EXPORT, "value": "1"}])
            for rows in ([ray], [ray, producer, producer], [producer], [ray, ray, producer]):
                with self.assertRaises(ValueError):
                    engine.selection({"programs": rows}, target)
        for asset in (engine.RAY, engine.DEFERRED):
            source = (engine.SOURCE/asset).read_bytes()
            active = engine.enable(source)
            self.assertEqual(len(source), len(active))
            self.assertEqual([(a, b) for a, b in zip(source, active) if a != b], [(48, 49)])
            for bad in (source+source, active, b"#define RVX_GI_GGX_COAT 0"):
                with self.assertRaises(ValueError):
                    engine.enable(bad)

    def test_real_program_identities_and_abi(self):
        for target in ("DX12", "Vulkan"):
            fixture = engine.TREE/"Tests/Fixtures/Gfx25CandidateShaders"/target
            stock = {}
            for path in (fixture/target).glob("*.rvxshader"):
                program = engine.parts(path, target)
                if engine.ENTRY.encode() in program[0] or (
                        engine.DEFERRED.encode() in program[0] and engine.EXPORT.encode() in program[1]):
                    stock[path.name] = program
            simulated = {k: [key, perm, code+b"x", reflection]
                         for k, (key, perm, code, reflection) in stock.items()}
            roles = engine.verify_programs(stock, stock, simulated)
            self.assertEqual(set(roles), {"primary", "producer"})
            for name in roles.values():
                for i in range(4):
                    bad = simulated[name].copy()
                    bad[i] = stock[name][i] if i == 2 else bad[i]+b"x"
                    with self.assertRaises(ValueError):
                        engine.verify_programs(stock, stock, {**simulated, name: bad})
            with self.assertRaises(ValueError):
                engine.verify_programs(stock, simulated, simulated)

    def test_inseparable_pair(self):
        stock = dict(ray="a", cs="b", other="c")
        delta = dict(ray="d", cs="e")
        complete = {**stock, **delta}
        engine.check_package(stock, complete, delta, "ray", "cs")
        for bad in ({**stock, "ray": "d"}, {**stock, "cs": "e"}, {**complete, "other": "f"}, delta):
            with self.assertRaises(ValueError):
                engine.check_package(stock, bad, delta, "ray", "cs")
        with self.assertRaises(ValueError):
            engine.check_package(stock, {**stock, "ray": "d"}, {"ray": "d"}, "ray", "ray")

    def test_tags_and_fallback(self):
        producer, consumer = text(engine.DEFERRED), text(engine.RAY)
        self.assertIn("ambient.specular.selectedLobe==2u&&material.ShadingModel=="
                      "MATERIAL_SHADING_MODEL_STANDARD_LIT&&clearcoatFactor>0.0?-clearcoatFactor:1.0;", producer)
        self.assertIn("#elseSpecularResponse[pixel]=float4(ambient.specular.selectedResponse,1.0f);", producer)
        self.assertIn("tag=GISpecularResponse.Load(int3(pixel,0)).a;", consumer)
        self.assertIn("coatStrength=GIEnvironmentAndBias.w==1.0&&!pointLightsEnabled&&guide.w==2.0&&"
                      "isfinite(tag)&&tag>=-1.0&&tag<0.0?-tag:0.0;", consumer)
        self.assertIn("coatStrength>0.0?coatStrength*reflected/float(GIExtentSamplesSeed.z):"
                      "response*(weightSum>0.0?reflected/weightSum:0.0)", consumer)
        self.assertIn("#elseresponse*(weightSum>0?reflected/weightSum:0);", consumer)
        self.assertIn("!RVX_GI_SEPARATE_POINT&&!RVX_GI_POINT_BOUNCE_REFERENCE", consumer)
        self.assertIn("elsedirection=RVX_SampleReflectionPrefilter(reflection,roughness,index,seed,weight);", consumer)
        for factor in (0., .25, .5, 1.):
            tag, = struct.unpack("<e", struct.pack("<e", -factor if factor else 1.))
            self.assertEqual(strength(tag), factor)
            for other in (dict(enabled=False), dict(lit=False), dict(guide=1), dict(guide=0), dict(lights=True)):
                self.assertEqual(strength(tag, **other), 0)
        for tag in (0., 1., -1.01, float("nan"), float("inf"), -float("inf")):
            self.assertEqual(strength(tag), 0)

    def test_sampler(self):
        transport = text(engine.TRANSPORT)
        self.assertIn("RVX_SampleClearcoatTransport(", text(engine.RAY))
        self.assertIn("weight=0.0;", transport)
        self.assertIn("if(!(no>0.0))return0.0;", transport)
        self.assertIn("fresnel=0.04+0.96*x*x*x*x*x;", transport)
        self.assertIn("weight=fresnel*RVX_ClearcoatSmithG1(ni,alpha2)*"
                      "RVX_ClearcoatSmithG1(no,alpha2)*oh/(no*nh);", transport)
        for no in (0., -1., float("nan")):
            self.assertEqual(sample(no, .4, .5, .5), 0)
        for roughness in (0., .04, .3872983455657959, 1.):
            self.assertAlmostEqual(sample(1., roughness, 0., 0.), .04)
            self.assertEqual(sample(1., roughness, 1.-1.e-8, .5), 0)
        self.assertGreater(sample(.05, .04, 0., 0.), .75)
        # At normal incidence with alpha=1, only the first half of the NDF
        # proposals survive. Include both samples in the denominator.
        pair = [sample(1., 1., u, .2) for u in (.25, .75)]
        self.assertEqual(pair[1], 0)
        fresnel = .04+.96*(1-math.sqrt(.75))**5
        for factor in (0., .25, .5, 1.):
            self.assertAlmostEqual(strength(-factor)*sum(pair)/2, factor*fresnel/3)


if __name__ == "__main__":
    unittest.main()
