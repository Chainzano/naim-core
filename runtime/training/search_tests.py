"""Check bounded search, development-only selection and persisted study versions."""
import copy
import unittest
from executors.search import ask, best, tell


class SearchTests(unittest.TestCase):
    def parameters(self):
        return {"space":{"learning_rate":{"type":"float", "low":1e-6, "high":1e-4, "log":True},
                         "batch_size":{"type":"categorical", "choices":[2,4]}},
                "direction":"minimize", "metric":"evaluation.hard_wer", "max_trials":2, "seed":42,
                "constraints":[{"metric":"calibration.eligible", "operator":"eq", "value":True}]}

    def candidate(self, score=.2, **changes):
        return {"split":"validation", "complete":True, "workflow_stage_id":"calibration-1", "workflow_result_id":"saved-1",
                "dataset_id":"development-v1", "evaluation":{"hard_wer":score}, "calibration":{"eligible":True}, **changes}

    def test_restart_reproduces_the_suggestion_and_respects_bounds(self):
        first = ask(self.parameters())
        self.assertEqual(first, ask(self.parameters()))
        self.assertGreaterEqual(first['pending']['parameters']['learning_rate'], 1e-6)
        self.assertLessEqual(first['pending']['parameters']['learning_rate'], 1e-4)
        with self.assertRaisesRegex(ValueError, 'pending'): ask(self.parameters(), first)
        completed = tell(first, self.candidate())
        self.assertIn('pending', first)
        second = ask(self.parameters(), completed)
        finished = tell(second, self.candidate(.21, workflow_stage_id='second'))
        self.assertEqual(best(finished)['source_stage_id'], 'calibration-1')
        with self.assertRaisesRegex(ValueError, 'limit'): ask(self.parameters(), finished)

    def test_no_test_selection_no_partial_scores_and_no_policy_expansion(self):
        trial = ask(self.parameters())
        for candidate in [self.candidate(split='test'), self.candidate(complete=False)]:
            with self.assertRaisesRegex(ValueError, 'development'): tell(trial, candidate)
        changed = self.parameters(); changed['max_trials'] = 3
        with self.assertRaisesRegex(ValueError, 'cannot change'): ask(changed, tell(trial, self.candidate()))
        with self.assertRaisesRegex(ValueError, 'finite'): tell(trial, self.candidate(float('nan')))

    def test_initial_candidate_is_kept_when_trials_do_not_improve_it(self):
        trial = ask(self.parameters())
        finished = tell(trial, self.candidate(.2))
        baseline = self.candidate(.17, workflow_stage_id='initial-reader')
        retained = best(finished, baseline)
        self.assertTrue(retained['baseline'])
        self.assertEqual(retained['source_stage_id'], 'initial-reader')
        with self.assertRaisesRegex(ValueError, 'same development'):
            tell(ask(self.parameters(), finished), self.candidate(dataset_id='different-version'))

    def test_ineligible_candidates_are_never_promoted(self):
        trial = ask(self.parameters())
        finished = tell(trial, self.candidate(.01, calibration={'eligible':False}))
        with self.assertRaisesRegex(ValueError, 'no candidate'): best(finished)


if __name__ == '__main__': unittest.main()
