"""Training-only acoustic similarity transfer across different feature widths."""
import math
import re

import torch
from torch.nn import functional as F


def options(config):
    weight = config.get("teacher_feature_weight", 0)
    points = config.get("teacher_feature_points", 64)
    languages = config.get("teacher_feature_languages", [])
    if isinstance(weight, bool) or not isinstance(weight, (int, float)) or not math.isfinite(weight) or not 0 <= weight <= 10:
        raise ValueError("teacher feature weight must be finite and between zero and ten")
    if isinstance(points, bool) or not isinstance(points, int) or not 2 <= points <= 256:
        raise ValueError("teacher feature points must be an integer from two to 256")
    if (not isinstance(languages, list)
            or any(not isinstance(code, str) or not re.fullmatch(r"[a-z]{2,3}", code) or code == "mul" for code in languages)
            or len(languages) != len(set(languages))):
        raise ValueError("teacher feature languages must be distinct explicit codes")
    if weight and not languages:
        raise ValueError("select training languages for acoustic teacher transfer")
    return float(weight), points, set(languages)


def similarity_loss(student, teacher, student_lengths, teacher_lengths, selected, points=64):
    """Compare per-utterance temporal Gram matrices; teacher frames never get gradients.

    Both sequences cover the same checked waveform. Interpolate each valid
    sequence to one common grid. This is an explicit temporal adaptation of
    similarity transfer, not equality of the two encoders' receptive fields.
    """
    if (student.ndim != 3 or teacher.ndim != 3 or student.shape[0] != teacher.shape[0]
            or any(value.shape != student.shape[:1] for value in [student_lengths, teacher_lengths, selected])):
        raise ValueError("acoustic transfer requires batched features and aligned recording identities")
    if selected.dtype != torch.bool or isinstance(points, bool) or not isinstance(points, int) or not 2 <= points <= 256:
        raise ValueError("acoustic transfer needs a boolean selection and bounded temporal grid")
    if student_lengths.dtype not in {torch.int32, torch.int64} or teacher_lengths.dtype not in {torch.int32, torch.int64}:
        raise ValueError("acoustic teacher frame lengths must be integers")
    losses = []
    for index in selected.nonzero(as_tuple=False).flatten().tolist():
        n, m = int(student_lengths[index]), int(teacher_lengths[index])
        if not 1 <= n <= student.shape[1] or not 1 <= m <= teacher.shape[1]:
            raise ValueError("acoustic teacher frame lengths are invalid")
        # A single valid frame has no nontrivial temporal relation to transfer.
        count = min(points, n, m)
        if count < 2:
            continue
        left = student[index, :n].float()
        right = teacher[index, :m].detach().float()
        if not torch.isfinite(left).all() or not torch.isfinite(right).all():
            raise ValueError("acoustic teacher features contain invalid values")
        def gram(values):
            aligned = F.interpolate(values.T[None], size=count, mode="linear", align_corners=False)[0].T
            normalized = F.normalize(aligned, dim=-1)
            return normalized @ normalized.T
        # The diagonal is largely constant after normalization. Measure the
        # off-diagonal relations rather than diluting them with self matches.
        mask = ~torch.eye(count, dtype=torch.bool, device=left.device)
        losses.append(F.mse_loss(gram(left)[mask], gram(right.to(left.device))[mask]))
    return torch.stack(losses).mean() if losses else student.sum() * 0


def collator(base):
    def collate(rows):
        result = base(rows)
        selected = torch.tensor(["teacher_features" in row for row in rows], dtype=torch.bool)
        examples = [row["teacher_features"] for row in rows if "teacher_features" in row]
        if not examples:
            return {**result, "teacher_feature_selected": selected}
        width = examples[0].shape[-1]
        lengths = torch.tensor([len(row["teacher_features"]) if "teacher_features" in row else 0 for row in rows])
        features = torch.zeros(len(rows), int(lengths.max()), width, dtype=torch.float16)
        for index, row in enumerate(rows):
            if "teacher_features" in row:
                value = row["teacher_features"]
                if value.ndim != 2 or value.shape[-1] != width:
                    raise ValueError("acoustic teacher feature widths differ")
                features[index, :len(value)] = value
        return {**result, "teacher_features": features, "teacher_feature_lengths": lengths,
                "teacher_feature_selected": selected}
    return collate
