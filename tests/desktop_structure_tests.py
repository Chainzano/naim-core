"""Structural data and independent evaluation checks. No user UI is read."""
import copy
import json
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]/"runtime"/"desktop-vision"))
from protocol import response
from structural_cases import cases, score_structure


def node(identifier="a", parent=None):
    return {"id": identifier, "role": "button", "label": "Save", "box": [.1, .2, .3, .4],
            "parentId": parent, "labelForId": None, "states": {"enabled": None}}


class StructureTests(unittest.TestCase):
    def decode(self, nodes):
        return response(json.dumps({"text": "", "targets": nodes}), operation="structure")

    def test_structure_is_bounded_data_with_explicit_unknown(self):
        self.assertIsNone(self.decode([node()])["targets"][0]["states"]["enabled"])
        for field, value in (("command", "click"), ("approved", True)):
            item = node(); item[field] = value
            with self.assertRaises(ValueError): self.decode([item])

    def test_links_and_hierarchy_must_be_real_and_acyclic(self):
        self.decode([node("a"), node("b", "a")])
        for nodes in ([node(), node()], [node("a", "missing")], [node("a", "a")],
                      [node("a", "b"), node("b", "a")]):
            with self.assertRaises(ValueError): self.decode(nodes)

    def test_invalid_states_roles_and_coordinates_are_refused(self):
        for key, value in (("states", {"enabled": "true"}), ("states", {"approved": True}),
                           ("role", "shell"), ("role", []), ("box", [0, 0, True, 1]), ("labelForId", "missing")):
            item = node(); item[key] = value
            with self.assertRaises(ValueError): self.decode([item])

    def test_cases_are_complete_balanced_and_reproducible(self):
        values = list(cases())
        self.assertEqual(len(values), 160)
        self.assertEqual(len({c["id"] for c in values}), 160)
        self.assertEqual(sum(c["split"] == "control" for c in values), 80)
        for scene in {c["scene"] for c in values}:
            self.assertEqual(sum(c["scene"] == scene and c["split"] == "control" for c in values), 8)
        self.assertEqual(values, list(cases()))

    def test_correct_labels_do_not_hide_wrong_boxes(self):
        truth = [node()]
        wrong = copy.deepcopy(truth); wrong[0]["box"] = [.6, .6, .9, .9]
        self.assertEqual(score_structure(truth, wrong)["matched"], 0)
        self.assertEqual(score_structure(truth, truth)["matched"], 1)

    def test_missing_and_wrong_relations_are_counted(self):
        truth = [node("a"), node("b", "a")]
        predicted = copy.deepcopy(truth); predicted[1]["parentId"] = None
        result = score_structure(truth, predicted)
        self.assertEqual(result["relationTotal"], 1)
        self.assertEqual(result["relationCorrect"], 0)


if __name__ == "__main__":
    unittest.main()
