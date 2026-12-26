"""
Bit-exact 40-bin Log-Mel Spectrogram Feature Extractor for CustomVoCat WakeWord ("Hey, VoCat!").

Every constant and formula here is mirrored 1:1 in firmware/main/vocat_wakeword.c
so Python training and ESP32-S3 C inference match within < 1e-4!
"""

import math
import numpy as np

SAMPLE_RATE = 16000
N_FFT = 512
N_BINS = N_FFT // 2 + 1  # 257
WIN_LEN = 400            # 25 ms @ 16 kHz
HOP_LEN = 320            # 20 ms stride -> 50 fps
N_MELS = 40
N_FRAMES = 75            # 1.50 s window (75 * 20 ms)
F_MIN = 80.0
F_MAX = 7600.0
LOG_EPS = 1e-6


def _hz_to_mel(hz: float) -> float:
    return 2595.0 * math.log10(1.0 + hz / 700.0)


def _mel_to_hz(mel: float) -> float:
    return 700.0 * (10.0 ** (mel / 2595.0) - 1.0)


def build_hann_window() -> np.ndarray:
    i = np.arange(WIN_LEN, dtype=np.float32)
    return (0.5 * (1.0 - np.cos(2.0 * math.pi * i / float(WIN_LEN - 1)))).astype(np.float32)


def build_mel_filterbank() -> np.ndarray:
    """Returns float32 matrix [N_MELS, N_BINS] using exact HTK triangular bins."""
    mel_min = _hz_to_mel(F_MIN)
    mel_max = _hz_to_mel(F_MAX)
    mel_pts = np.linspace(mel_min, mel_max, N_MELS + 2, dtype=np.float64)
    hz_pts = np.array([_mel_to_hz(m) for m in mel_pts], dtype=np.float64)
    bin_pts = np.floor((N_FFT + 1) * hz_pts / SAMPLE_RATE).astype(np.int32)

    fb = np.zeros((N_MELS, N_BINS), dtype=np.float32)
    for m in range(N_MELS):
        left = int(bin_pts[m])
        center = int(bin_pts[m + 1])
        right = int(bin_pts[m + 2])
        if center <= left:
            center = left + 1
        if right <= center:
            right = center + 1
        for k in range(max(0, left), min(N_BINS, center)):
            fb[m, k] = float(k - left) / float(center - left)
        for k in range(max(0, center), min(N_BINS, right)):
            fb[m, k] = float(right - k) / float(right - center)
    return fb


HANN_WIN = build_hann_window()
MEL_FB = build_mel_filterbank()


def extract_log_mel_frames(pcm_f32: np.ndarray) -> np.ndarray:
    """
    Extract unnormalized log-mel frames [T, N_MELS] from float32 mono 16kHz PCM in [-1, 1].
    Each frame t uses samples [t*HOP_LEN : t*HOP_LEN + WIN_LEN] zero-padded to N_FFT.
    """
    if len(pcm_f32) < WIN_LEN:
        pcm_f32 = np.pad(pcm_f32, (0, WIN_LEN - len(pcm_f32)))
    n_frames = 1 + (len(pcm_f32) - WIN_LEN) // HOP_LEN
    # Strided framing
    idx = np.arange(WIN_LEN)[None, :] + np.arange(n_frames)[:, None] * HOP_LEN
    frames = pcm_f32[idx].astype(np.float32) * HANN_WIN[None, :]
    spec = np.fft.rfft(frames, n=N_FFT, axis=1)
    power = (spec.real ** 2 + spec.imag ** 2).astype(np.float32)
    mel = power @ MEL_FB.T
    return np.log(mel + LOG_EPS).astype(np.float32)


def normalize_window(mel_75x40: np.ndarray) -> np.ndarray:
    """Per-window CMVN (invariant to mic gain & distance), clipped to [-4, 4]."""
    mean = float(np.mean(mel_75x40))
    var = float(np.mean((mel_75x40 - mean) ** 2))
    std = math.sqrt(var) + 1e-5
    out = (mel_75x40 - mean) / std
    return np.clip(out, -4.0, 4.0).astype(np.float32)


def extract_window_feature(pcm_f32: np.ndarray) -> np.ndarray:
    """
    Extract normalized [N_FRAMES, N_MELS] (75 x 40) feature from a 1.50s (or arbitrary) clip.
    Pads or center/tail-crops to exact N_FRAMES=75 frames (1.505s = 24080 samples).
    """
    needed_samples = (N_FRAMES - 1) * HOP_LEN + WIN_LEN  # 24080 samples = 1.505 s
    if len(pcm_f32) < needed_samples:
        pcm_f32 = np.pad(pcm_f32, (0, needed_samples - len(pcm_f32)))
    elif len(pcm_f32) > needed_samples:
        pcm_f32 = pcm_f32[:needed_samples]
    mel = extract_log_mel_frames(pcm_f32)
    return normalize_window(mel[:N_FRAMES])
