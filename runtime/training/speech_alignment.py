"""Check training CTC alignment without changing held-out recordings or labels."""
from speech_dataset import identity


def raw_frame_counter(extractor, encoder):
    """Count valid Gemma audio frames from headers, before decoding or training."""
    from torch import nn
    convolutions = [module for module in encoder.modules() if isinstance(module, nn.Conv2d)]
    if not convolutions or any(module.dilation[0] != 1 or
                               2 * module.padding[0] != module.kernel_size[0] - 1
                               for module in convolutions):
        raise ValueError("audio encoder has unsupported frame subsampling")
    strides = [module.stride[0] for module in convolutions]

    def count(row):
        # resample_poly rounds the number of output samples up.
        rate = row["sample_rate"]
        samples = (row["audio_frames"] * extractor.sampling_rate + rate - 1) // rate
        # The frontend prepends half a window. Only windows whose last
        # sample is inside the original signal have a valid mask entry.
        offset = extractor.frame_length - extractor.frame_length // 2
        frames = max(0, (samples - offset - 1) // extractor.hop_length + 1)
        for stride in strides:
            frames = (frames + stride - 1) // stride
        return frames

    return count


def filter_training_alignment(dataset, frame_count, progress=None):
    """Use the same eligibility rule for raw audio and checked cached features."""
    retained, excluded = [], []
    for index, row in enumerate(dataset.rows):
        if progress and index % 1000 == 0 and progress.should_stop():
            raise InterruptedError("training input check stopped")
        frames = frame_count(row)
        labels = dataset.vocabulary.encode(row["text"])
        required = len(labels) + sum(left == right for left, right in zip(labels, labels[1:]))
        if required > frames:
            excluded.append({"id": identity(row), "source": row.get("dataset_source_name", "unknown"),
                             "language": row.get("language"), "frames": frames,
                             "minimum_frames": required, "reason": "ctc_alignment"})
        else:
            retained.append(row)
    report = {"alignment_checked": True, "input_rows": len(dataset.rows),
              "retained_rows": len(retained), "excluded_rows": len(excluded),
              "excluded_records": excluded}
    if progress:
        progress.emit("events", phase="training-data-checked", input_rows=report["input_rows"],
                      retained_rows=len(retained), excluded_rows=len(excluded),
                      message=f"Training input check: {len(retained)} usable recordings; {len(excluded)} excluded.")
    if not retained:
        raise ValueError("no training recordings can align with the selected CTC vocabulary and audio frames")
    dataset.rows = retained
    return report
