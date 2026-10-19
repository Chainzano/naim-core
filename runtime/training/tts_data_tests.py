"""Keep the SpeechT5 processor batch axis out of individual training rows."""
import unittest

import numpy as np

from executors.hf_tts import speech_row


class SpeechRowsTests(unittest.TestCase):
    def test_one_record_keeps_all_frames_and_its_conditioning(self):
        tokens = np.array([[1, 7, 2]])
        frames = np.arange(320, dtype=np.float32).reshape(1, 4, 80)
        speaker, waveform = [0.25, 0.75], object()

        def processor(**arguments):
            self.assertIs(arguments["audio_target"], waveform)
            self.assertEqual(arguments["return_tensors"], "np")
            self.assertEqual(arguments["text"], "speech record")
            return {"input_ids": tokens, "labels": frames}

        row = speech_row(processor, "speech record", waveform, speaker, 80)
        self.assertEqual(row["input_ids"], [1, 7, 2])
        np.testing.assert_array_equal(row["labels"], frames[0])
        self.assertEqual(len(row["labels"]), 4)
        self.assertIs(row["speaker_embeddings"], speaker)

    def test_malformed_or_multiple_records_fail_before_collation(self):
        for tokens, labels in [
            (np.zeros((2, 3)), np.zeros((1, 4, 80))),
            (np.zeros((1, 3)), np.zeros((2, 4, 80))),
            (np.zeros((1, 3)), np.zeros((4, 80))),
            (np.zeros((1, 3)), np.zeros((1, 4, 79))),
        ]:
            with self.subTest(tokens=tokens.shape, labels=labels.shape):
                with self.assertRaisesRegex(ValueError, "one mel spectrogram"):
                    speech_row(lambda **_: {"input_ids": tokens, "labels": labels},
                               "record", object(), [], 80)


if __name__ == "__main__":
    unittest.main()
