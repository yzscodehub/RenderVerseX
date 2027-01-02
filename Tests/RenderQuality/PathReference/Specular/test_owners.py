"""Exercise the two separate owners using the same ordered physical passes."""
import unittest

from capture import PASSES, validate_owners


def feature(owner, phase, passes):
    return dict(featureId=owner, phase=phase, featureSchemaVersion=1, requirement="required",
                selected=True, readiness=dict(executed=True), fallbackUsed=False,
                contractCompletedWithoutGraphWork=False, graphPassCount=len(passes),
                executedGraphPassCount=len(passes), graphPassNames=passes)


def chain(boundary=2):
    return [feature(13, "lighting", PASSES[:boundary]), feature(9, "reflection", PASSES[boundary:])]


class OwnerTest(unittest.TestCase):
    def test_exact_work(self):
        self.assertEqual(validate_owners(chain()), PASSES)

    def test_identical_flattened_passes_with_the_wrong_owner(self):
        for i in (0, 1, 3, 5, len(PASSES)):
            with self.subTest(i=i), self.assertRaises(RuntimeError):
                validate_owners(chain(i))

    def test_no_missing_duplicate_culled_or_fallback_owners(self):
        for entries in [chain()[:1], chain()[1:], chain() + chain(), list(reversed(chain()))]:
            with self.assertRaises(RuntimeError):
                validate_owners(entries)
        for i in (0, 1):
            for mutation in (dict(executedGraphPassCount=1), dict(contractCompletedWithoutGraphWork=True),
                             dict(readiness=dict(executed=False)), dict(fallbackUsed=True),
                             dict(requirement="optional"), dict(phase="geometry")):
                entries = chain()
                entries[i].update(mutation)
                with self.subTest(i=i, mutation=mutation), self.assertRaises(RuntimeError):
                    validate_owners(entries)


if __name__ == "__main__":
    unittest.main()
