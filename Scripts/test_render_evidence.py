"""Synthetic evidence fixtures. No project ledger or archived artifacts required."""
import json
from pathlib import Path
import tempfile
import unittest

from render_evidence import INDEX, SCHEMA, assemble, decode, load_index, read_index


def campaign(key):
    return dict(schema=SCHEMA, schemaVersion=1,
                verification=[dict(id=key, required=True, command="test", expectedArtifact="run.json")],
                evidence=[dict(verificationId=key, command="test", artifact="run.json", exitCode=0,
                               result="passed", artifactSha256="0"*64)])


class RenderEvidenceTests(unittest.TestCase):
    def test_combine_independent_inputs_without_mutating_them(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder).resolve()
            with self.assertRaises(FileNotFoundError):
                load_index(root)
            one, two = root/"a.json", root/"b.json"
            first, second = campaign("a"), campaign("b")
            second["evidence"][0].update(result="failed", exitCode=1)
            for path, doc in [(one, first), (two, second)]:
                path.write_text(json.dumps(doc), encoding="utf8")
            out = root/INDEX
            with self.assertRaises(ValueError):
                assemble([one, one], out)
            self.assertFalse(out.exists())
            assemble([one, two], out)
            raw, merged = read_index(root)
            self.assertEqual(out.read_bytes(), raw)
            for section in ("verification", "evidence"):
                self.assertEqual(merged[section], first[section] + second[section])
            with self.assertRaises(FileExistsError):
                assemble([two], out)
            self.assertEqual(out.read_bytes(), raw)
            self.assertEqual(json.loads(one.read_bytes()), first)

    def test_bad_identity_and_duplicate_records_fail_closed(self):
        for field, value in (("schema", "other"), ("schemaVersion", True),
                             ("evidence", {}), ("verification", [dict(id="")]),
                             ("evidence", [dict(id="not-a-result")])):
            with self.subTest(field=field), self.assertRaises(ValueError):
                decode(json.dumps({**campaign("a"), field:value}).encode())
        for section in ("verification", "evidence"):
            data = campaign("a")
            data[section] *= 2
            with self.subTest(section=section), self.assertRaises(ValueError):
                decode(json.dumps(data).encode())

    def test_noncanonical_json_rejected(self):
        data = json.dumps(campaign("ok"))
        for edit in ('"id": "other", "id": "ok"', '"score": NaN, "id": "ok"',
                     '"score": Infinity, "id": "ok"', '"score": -Infinity, "id": "ok"'):
            with self.subTest(edit=edit), self.assertRaises(ValueError):
                decode(data.replace('"id": "ok"',edit).encode())


if __name__ == "__main__":
    unittest.main()
