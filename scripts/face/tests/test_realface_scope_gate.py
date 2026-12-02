"""Real-face host evaluation requires scope host_realface_evaluation; Stage A host_evaluation alone must not permit it. Uses a dummy file, no model, no face."""
import datetime, json, os, sys, tempfile, unittest
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "validation"))
import yunet_sface_host as H


class T(unittest.TestCase):
    def setUp(self):
        self.td = tempfile.mkdtemp(); self.m = os.path.join(self.td, "m.onnx"); open(self.m, "wb").write(b"dummy")

    def appr(self, scope):
        p = os.path.join(self.td, "a.json")
        json.dump({"approvals": [{"model_name": "m", "sha256": H.sha256_file(self.m), "scope": scope, "approved_by": "TEST ONLY", "reference": "t", "date": datetime.date.today().isoformat()}]}, open(p, "w")); return p

    def test_stage_a_scope_alone_refused_for_real_faces(self):
        with self.assertRaises(H.ApprovalError) as c: H.ModelApprovals(self.appr(["host_evaluation"]), realface=True).require(self.m)
        self.assertIn("host_realface_evaluation", str(c.exception))

    def test_realface_scope_permits(self):
        self.assertTrue(H.ModelApprovals(self.appr(["host_realface_evaluation"]), realface=True).require(self.m)["approved"])

    def test_realface_scope_alone_does_not_permit_non_realface_default(self):
        with self.assertRaises(H.ApprovalError): H.ModelApprovals(self.appr(["host_realface_evaluation"])).require(self.m)

    def test_default_behaviour_unchanged_and_smoke_bypass(self):
        self.assertTrue(H.ModelApprovals(self.appr(["host_evaluation"])).require(self.m)["approved"])
        self.assertFalse(H.ModelApprovals(None, realface=True).require(self.m, smoke_nonface=True)["approved"])

    def test_second_record_with_needed_scope_is_found(self):
        p = os.path.join(self.td, "b.json"); d = datetime.date.today().isoformat(); sh = H.sha256_file(self.m)
        recs = [{"model_name": "m", "sha256": sh, "scope": ["host_evaluation"], "approved_by": "x", "reference": "A", "date": d},
                {"model_name": "m", "sha256": sh, "scope": ["host_realface_evaluation"], "approved_by": "x", "reference": "B", "date": d}]
        json.dump({"approvals": recs}, open(p, "w"))
        self.assertEqual(H.ModelApprovals(p, realface=True).require(self.m)["reference"], "B")
        self.assertEqual(H.ModelApprovals(p).require(self.m)["reference"], "A")


if __name__ == "__main__":
    unittest.main()
