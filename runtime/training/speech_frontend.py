"""Gemma audio preprocessing with standard PyTorch operations on the GPU."""
import math

import torch
from torch import nn
from torch.nn import functional as F


class GpuAudioFrontend(nn.Module):
    def __init__(self, extractor, device):
        super().__init__()
        self.extractor = extractor
        self.device = torch.device(device)
        if self.device.type != "cuda":
            raise ValueError("the speech frontend requires a GPU")
        self.register_buffer("window", torch.as_tensor(extractor.window, dtype=torch.float32, device=device))
        self.register_buffer("mel_filters", torch.as_tensor(extractor.mel_filters, dtype=torch.float64, device=device))
        for name in ["per_bin_mean", "per_bin_stddev"]:
            value = getattr(extractor, name)
            self.register_buffer(name, torch.as_tensor(value, dtype=torch.float64, device=device) if value is not None else None)

    def forward(self, recordings):
        config = self.extractor
        lengths = torch.tensor([len(audio) for audio in recordings], device=self.device)
        size = math.ceil(max(map(len, recordings)) / 128) * 128
        waveform = torch.zeros(len(recordings), size, device=self.device, dtype=torch.float32)
        for index, audio in enumerate(recordings):
            waveform[index, :len(audio)] = torch.as_tensor(audio, dtype=torch.float32, device=self.device)
        if config.dither:
            waveform = waveform + config.dither * torch.randn_like(waveform)
        waveform = waveform * config.input_scale_factor
        left = config.frame_length // 2
        waveform = F.pad(waveform, (left, 0))
        frames = waveform.unfold(-1, config.frame_length + 1, config.hop_length)
        if config.preemphasis > 0:
            if config.preemphasis_htk_flavor:
                frames = torch.cat((frames[..., :1] * (1 - config.preemphasis),
                                    frames[..., 1:-1] - config.preemphasis * frames[..., :-2]), dim=-1)
            else:
                frames = frames[..., 1:] - config.preemphasis * frames[..., :-1]
        else:
            frames = frames[..., :-1]
        # The pretrained tower expects magnitude mel features, not power mel features.
        # Keep sample scaling, preemphasis and windowing in the reference input dtype.
        # Higher FFT and mel accumulation precision prevents cancellation errors on quiet clips.
        spectrum = torch.fft.rfft((frames * self.window).to(torch.float64), n=config.fft_length, dim=-1).abs()
        mel = torch.log(spectrum @ self.mel_filters + float(config.mel_floor))
        if self.per_bin_mean is not None:
            mel = mel - self.per_bin_mean
        if self.per_bin_stddev is not None:
            mel = mel / self.per_bin_stddev
        ends = torch.arange(mel.shape[1], device=self.device) * config.hop_length + config.frame_length
        mask = ends[None, :] < (lengths[:, None] + left)
        return {"input_features": mel.to(torch.float32).masked_fill(~mask[..., None], 0), "input_features_mask": mask}
