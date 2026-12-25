"""Synthetic positive and negative controls for the finite layer audit."""

import json
import unittest

import numpy as np

from layer_witness import CASES, DIRECTIONS, EMPTY, MATERIALS, ORIGINS, check_witnesses


def make_capture(policy):
    metadata = np.zeros((160, 72), dtype="<u4")
    factors = metadata.view("<f4")
    by_material = {}
    next_instance = 5
    for index, (name, material) in enumerate(MATERIALS.items(), start=1):
        entries = slice(next_instance, next_instance + material.instances)
        by_material[name] = next_instance
        next_instance += material.instances
        blended = material.kind in (3, 4)
        flags = 4 | (2 if blended else 0)
        if name in ("lamp_glass", "lamp_housing", "porsche_blend"):
            flags |= 8 | 16
        metadata[entries, 12:15] = [flags, index, 128 + index]
        metadata[entries, 68:71] = [material.texture_flags, 1, 3 if material.kind == 4 else 0]
        factors[entries, :4] = material.color
        factors[entries, 8:10] = [material.metallic, material.roughness]
        factors[entries, 52:56] = 1.
        factors[entries, 56] = material.coat
        factors[entries, 59:61] = [float(material.kind == 4), 1.5]

    witnesses = np.zeros((12, 32), dtype="<u4")
    fp = witnesses.view("<f4")
    witnesses[:, :4] = witnesses[:, 4:8] = EMPTY
    for locus, (_, group, limit, first, second) in enumerate(CASES):
        if policy != "single":
            second = None
        direction = np.array(DIRECTIONS[group])
        direction /= np.linalg.norm(direction)
        fp[locus, 24:28] = [*ORIGINS[group], limit]
        fp[locus, 28:32] = [*direction, .001]
        for slot, found in enumerate((first, second)):
            if found is None:
                continue
            start = 4*slot
            instance = by_material[found.material]
            material = MATERIALS[found.material]
            roughness = material.roughness * (.41 if metadata[instance, 12] & 16 else 1.)
            witnesses[locus, start] = instance | (int(found.front) << 8) | (found.primitive << 9)
            witnesses[locus, start+3] = material.kind
            fp[locus, start+1:start+3] = [found.distance, 0. if material.kind == 2 else roughness]
            witnesses[locus, 20+2*slot:22+2*slot] = metadata[instance, 13:15]
        if first is None:
            fp[locus, 16:19] = 1.
            continue

        selected = MATERIALS[first.material]
        witnesses[locus, 11] = selected.texture_flags
        if selected.kind != 2:
            axis = np.eye(3)[np.argmin(np.abs(direction))]
            transverse = np.cross(direction, axis)
            fp[locus, 8:11] = -.6*direction + .8*transverse/np.linalg.norm(transverse)
        if selected.kind == 4:
            # Independent scalar expectation for cosine .6, n=1.5 and unit
            # specular. The lamp is dielectric and the Porsche is black metal.
            f0 = .04 if first.material == "lamp_glass" else 0.
            roughness = float(fp[locus, 2])
            fp[locus, 12:15] = 1. - f0 - (1.-roughness-f0)*.4**5
        if selected.kind == 3 and policy == "opacity":
            fp[locus, 12:15] = fp[locus, 16:19] = np.float32(1.)-np.float32(.16)
        elif selected.kind == 2:
            witnesses[locus, 19] = 1
        elif selected.kind == 4 and policy == "single" and second is None:
            fp[locus, 16:19] = fp[locus, 12:15]
        elif second is not None and MATERIALS[second.material].kind == 1:
            witnesses[locus, 19] = 1
        else:
            witnesses[locus, 19] = 2
    return (
        np.broadcast_to(witnesses, (120, *witnesses.shape)).copy(),
        np.broadcast_to(metadata, (120, *metadata.shape)).copy(),
    )


class WitnessTests(unittest.TestCase):
    def setUp(self):
        self.witness, self.metadata = make_capture("single")
        self.values = self.witness.view("<f4")

    def test_three_policies(self):
        for policy, counts in (("stop", (4, 1, 7)), ("single", (7, 2, 3)), ("opacity", (5, 1, 6))):
            with self.subTest(policy=policy):
                result = check_witnesses(*make_capture(policy), policy)
                self.assertEqual(tuple(result[key] for key in ("arrived", "blocked", "unsupported")), counts)
                self.assertLess(result["max_fresnel_error"], 1.e-6)
                json.dumps(result, allow_nan=False)

    def test_partial_coverage_is_not_thin_fresnel(self):
        witness, meta = make_capture("opacity")
        witness.view("<f4")[7, 10, 16:19] = .96
        with self.assertRaisesRegex(AssertionError, "wrong visibility"):
            check_witnesses(witness, meta, "opacity")

    def test_continuation_outside_stop_policy(self):
        stop, meta = make_capture("stop")
        stop[119, 2, 4:8] = self.witness[119, 2, 4:8]
        with self.assertRaisesRegex(AssertionError, "lamp front housing second: expected miss"):
            check_witnesses(stop, meta, "stop")

    def test_second_segment_cannot_rehit_first_distance(self):
        self.values[119, 8, 5] = self.values[119, 8, 1]
        with self.assertRaisesRegex(AssertionError, "second: hit outside finite segment"):
            check_witnesses(self.witness, self.metadata, "single")

    def test_second_primitive_and_backface_are_pinned(self):
        for mask, message in ((1 << 9, "wrong PrimitiveIndex"), (1 << 8, "wrong front face")):
            with self.subTest(mask=mask):
                bad = self.witness.copy()
                bad[119, 5, 4] ^= np.uint32(mask)
                with self.assertRaisesRegex(AssertionError, message):
                    check_witnesses(bad, self.metadata, "single")

    def test_uses_full_material_id(self):
        for column in (20, 21, 22, 23):
            with self.subTest(column=column):
                bad = self.witness.copy()
                bad[119, 5, column] += 1
                with self.assertRaisesRegex(AssertionError, "wrong full material ID"):
                    check_witnesses(bad, self.metadata, "single")

    def test_sampled_roughness_changes_expected_fresnel(self):
        self.values[119, 4, 2] += .05
        with self.assertRaisesRegex(AssertionError, "thin Fresnel transport mismatch"):
            check_witnesses(self.witness, self.metadata, "single")

    def test_terminal_applies_transport_once(self):
        self.values[119, 4, 16:19] *= self.values[119, 4, 12:15]
        with self.assertRaisesRegex(AssertionError, "transport not applied exactly once"):
            check_witnesses(self.witness, self.metadata, "single")

    def test_alpha_blend_remains_unsupported(self):
        self.witness[119, 10, 3] = 4
        with self.assertRaisesRegex(AssertionError, "reception blend first: wrong hit class"):
            check_witnesses(self.witness, self.metadata, "single")

    def test_coat_diffuse_is_not_treated_as_transport(self):
        self.values[119, 11, 12] = .02
        with self.assertRaisesRegex(AssertionError, "Porsche coated body: transport"):
            check_witnesses(self.witness, self.metadata, "single")


if __name__ == "__main__":
    unittest.main()
