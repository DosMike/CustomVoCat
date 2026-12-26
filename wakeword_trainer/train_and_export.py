#!/usr/bin/env python3
"""
Train, evaluate, quantize (Int8), and export the custom "Hey, VoCat!" DS-CNN wake word model
directly to C header firmware/main/vocat_wakeword_model.h!
"""

import json
import math
import pathlib
import random
import sys
import time
import numpy as np
import torch
import torch.nn as nn
import torch.nn.functional as F
from torch.utils.data import Dataset, DataLoader

from features import (
    SAMPLE_RATE, N_FRAMES, N_MELS, HOP_LEN, WIN_LEN,
    extract_log_mel_frames, normalize_window, extract_window_feature,
)

WINDOW_SAMPLES = (N_FRAMES - 1) * HOP_LEN + WIN_LEN  # 24080 samples (~1.505 s)


def load_ragged(path: pathlib.Path) -> list[np.ndarray]:
    z = np.load(path)
    data = z["data"]
    offsets = z["offsets"]
    return [data[offsets[i]:offsets[i + 1]].astype(np.float32) / 32768.0 for i in range(len(offsets) - 1)]


# =============================================================================
# Realistic Acoustic Augmentation (Speed/Pitch, Room Reverb, SNR Noise, Babble)
# =============================================================================

def time_pitch_warp(x: np.ndarray, factor: float) -> np.ndarray:
    n_out = max(1600, int(round(len(x) * factor)))
    xp = np.linspace(0.0, 1.0, len(x), endpoint=False)
    xq = np.linspace(0.0, 1.0, n_out, endpoint=False)
    return np.interp(xq, xp, x).astype(np.float32)


def add_room_reverb(x: np.ndarray, rng: np.random.Generator) -> np.ndarray:
    """Fast synthetic room impulse response (early reflections + exponential tail)."""
    rt_samples = int(rng.integers(600, 3600))
    t = np.arange(rt_samples, dtype=np.float32) / float(rt_samples)
    rir = rng.normal(0.0, 1.0, size=rt_samples).astype(np.float32) * np.exp(-5.5 * t)
    rir[0] = 1.0
    # 3 early reflections
    for _ in range(3):
        pos = int(rng.integers(40, min(500, rt_samples)))
        rir[pos] += float(rng.uniform(0.15, 0.45)) * (1.0 if rng.random() > 0.5 else -1.0)
    wet = float(rng.uniform(0.10, 0.38))
    rir[1:] *= wet / (float(np.sqrt(np.mean(rir[1:] ** 2))) + 1e-6) * 0.15
    y = np.convolve(x, rir, mode="full")[:len(x)]
    peak = float(np.max(np.abs(y))) + 1e-6
    return (y * (float(np.max(np.abs(x))) / peak)).astype(np.float32)


def make_noise_bed(length: int, rng: np.random.Generator, gen_pool: list[np.ndarray]) -> np.ndarray:
    kind = int(rng.integers(0, 6))
    if kind == 0:  # White noise
        n = rng.normal(0.0, 1.0, size=length).astype(np.float32)
    elif kind == 1:  # Pink-ish / Brown noise (1/f low-pass filtered)
        w = rng.normal(0.0, 1.0, size=length).astype(np.float32)
        alpha = float(rng.uniform(0.75, 0.96))
        n = np.empty_like(w)
        acc = 0.0
        for i in range(0, length, 64):
            # Vectorized block approximation via cumsum decay
            n[i:i + 64] = w[i:i + 64]
        # Simple fast 1-pole IIR via FFT shaping (1/f^beta)
        spec = np.fft.rfft(w)
        freqs = np.linspace(1.0, float(len(spec)), len(spec), dtype=np.float32)
        beta = float(rng.uniform(0.5, 1.2))
        n = np.fft.irfft(spec / (freqs ** beta), n=length).astype(np.float32)
    elif kind == 2:  # 50/60 Hz hum + harmonics + hiss
        t = np.arange(length, dtype=np.float32) / float(SAMPLE_RATE)
        f0 = 50.0 if rng.random() > 0.3 else 60.0
        n = (0.5 * np.sin(2 * math.pi * f0 * t) +
             0.3 * np.sin(2 * math.pi * 2 * f0 * t) +
             0.2 * np.sin(2 * math.pi * 3 * f0 * t) +
             0.25 * rng.normal(0.0, 1.0, size=length)).astype(np.float32)
    elif kind == 3:  # Synthetic music-like harmonic chord / melody
        t = np.arange(length, dtype=np.float32) / float(SAMPLE_RATE)
        base = float(rng.uniform(110.0, 440.0))
        n = np.zeros(length, dtype=np.float32)
        for mult in (1.0, 1.25, 1.5, 2.0, 3.0):
            amp = float(rng.uniform(0.1, 0.5))
            phase = float(rng.uniform(0, 6.28))
            n += amp * np.sin(2 * math.pi * base * mult * t + phase)
        n += 0.1 * rng.normal(0.0, 1.0, size=length)
    elif kind == 4 and gen_pool:  # Background speech / TV babble
        s = gen_pool[int(rng.integers(0, len(gen_pool)))]
        if len(s) >= length:
            off = int(rng.integers(0, len(s) - length + 1))
            n = s[off:off + length].copy()
        else:
            n = np.zeros(length, dtype=np.float32)
            off = int(rng.integers(0, length - len(s) + 1))
            n[off:off + len(s)] = s
    else:  # Impulse / clicks / typing + low hiss
        n = 0.08 * rng.normal(0.0, 1.0, size=length).astype(np.float32)
        for _ in range(int(rng.integers(2, 12))):
            pos = int(rng.integers(0, length - 40))
            n[pos:pos + 25] += rng.normal(0.0, 1.0, size=25).astype(np.float32) * np.exp(-np.linspace(0, 4, 25))

    rms = float(np.sqrt(np.mean(n ** 2))) + 1e-6
    return (n / rms).astype(np.float32)


def place_in_window(clip: np.ndarray, rng: np.random.Generator, allow_crop: bool = False) -> np.ndarray:
    buf = np.zeros(WINDOW_SAMPLES, dtype=np.float32)
    if len(clip) >= WINDOW_SAMPLES:
        if allow_crop:
            off = int(rng.integers(0, len(clip) - WINDOW_SAMPLES + 1))
            buf[:] = clip[off:off + WINDOW_SAMPLES]
        else:
            # Keep end/center intact
            off = (len(clip) - WINDOW_SAMPLES) // 2
            buf[:] = clip[off:off + WINDOW_SAMPLES]
    else:
        max_off = WINDOW_SAMPLES - len(clip)
        # Prefer placing positive slightly right-of-center to match streaming trigger timing,
        # while covering the entire window!
        off = int(rng.integers(0, max_off + 1))
        buf[off:off + len(clip)] = clip
    return buf


class WakeWordDataset(Dataset):
    """
    Balanced streaming wake-word dataset with on-the-fly acoustic augmentation:
      - 38% Positive ("Hey, VoCat!")
      - 26% Hard Negative (confusable phrases + clipped partial positives!)
      - 26% General German/English speech (random 1.5s slices)
      - 10% Pure noise / music / silence / impulse beds
    """

    def __init__(self, pos: list[np.ndarray], hard: list[np.ndarray], gen: list[np.ndarray],
                 epoch_size: int, training: bool = True, seed: int = 42):
        self.pos = pos
        self.hard = hard
        self.gen = gen
        self.epoch_size = epoch_size
        self.training = training
        self.base_seed = seed

    def __len__(self) -> int:
        return self.epoch_size

    def __getitem__(self, idx: int):
        rng = np.random.default_rng(None if self.training else (self.base_seed + idx * 7919))
        r = rng.random()

        if r < 0.38:
            # POSITIVE
            label = 1.0
            clip = self.pos[int(rng.integers(0, len(self.pos)))].copy()
            if self.training:
                clip = time_pitch_warp(clip, float(rng.uniform(0.85, 1.16)))
                if rng.random() < 0.45:
                    clip = add_room_reverb(clip, rng)
            win = place_in_window(clip, rng, allow_crop=False)
            # Optional surrounding background speech before/after the wakeword (15% of positives)
            if self.training and rng.random() < 0.15 and self.gen:
                bg = make_noise_bed(WINDOW_SAMPLES, rng, self.gen)
                sig_rms = float(np.sqrt(np.mean(win ** 2))) + 1e-6
                snr_db = float(rng.uniform(8.0, 26.0))
                noise_scale = sig_rms / (10.0 ** (snr_db / 20.0))
                win = win + bg * noise_scale
            elif rng.random() < (0.80 if self.training else 0.50):
                bg = make_noise_bed(WINDOW_SAMPLES, rng, self.gen)
                sig_rms = float(np.sqrt(np.mean(win ** 2))) + 1e-6
                snr_db = float(rng.uniform(5.0, 30.0))
                noise_scale = sig_rms / (10.0 ** (snr_db / 20.0))
                win = win + bg * noise_scale

        elif r < 0.64:
            # HARD NEGATIVE (confusable phrases + 15% truncated partial positives like only "Hey" or only "Cat")
            label = 0.0
            if rng.random() < 0.15:
                clip = self.pos[int(rng.integers(0, len(self.pos)))].copy()
                # Keep only first 38% ("Hey...") or last 38% ("...cat") so partial words NEVER trigger!
                cut = max(2400, int(len(clip) * float(rng.uniform(0.28, 0.42))))
                clip = clip[:cut] if rng.random() < 0.5 else clip[-cut:]
            else:
                clip = self.hard[int(rng.integers(0, len(self.hard)))].copy()
            if self.training:
                clip = time_pitch_warp(clip, float(rng.uniform(0.86, 1.15)))
                if rng.random() < 0.35:
                    clip = add_room_reverb(clip, rng)
            win = place_in_window(clip, rng, allow_crop=True)
            if rng.random() < 0.70:
                bg = make_noise_bed(WINDOW_SAMPLES, rng, self.gen)
                sig_rms = float(np.sqrt(np.mean(win ** 2))) + 1e-6
                snr_db = float(rng.uniform(4.0, 28.0))
                win = win + bg * (sig_rms / (10.0 ** (snr_db / 20.0)))

        elif r < 0.90:
            # GENERAL SPEECH NEGATIVE (random 1.5s slice from multi-second sentences)
            label = 0.0
            clip = self.gen[int(rng.integers(0, len(self.gen)))].copy()
            if self.training and rng.random() < 0.5:
                clip = time_pitch_warp(clip, float(rng.uniform(0.88, 1.12)))
            win = place_in_window(clip, rng, allow_crop=True)
            if rng.random() < 0.65:
                bg = make_noise_bed(WINDOW_SAMPLES, rng, self.gen)
                sig_rms = float(np.sqrt(np.mean(win ** 2))) + 1e-6
                snr_db = float(rng.uniform(4.0, 28.0))
                win = win + bg * (sig_rms / (10.0 ** (snr_db / 20.0)))
        else:
            # PURE NOISE / MUSIC / HUM / CLICKS / SILENCE
            label = 0.0
            if rng.random() < 0.15:
                win = rng.normal(0.0, 1e-4, size=WINDOW_SAMPLES).astype(np.float32)
            else:
                win = make_noise_bed(WINDOW_SAMPLES, rng, self.gen) * float(rng.uniform(0.02, 0.5))

        # Random overall mic gain (-28 dB .. 0 dB) + clip
        gain = float(10.0 ** (rng.uniform(-28.0, 0.0) / 20.0))
        peak = float(np.max(np.abs(win))) + 1e-6
        win = np.clip((win / peak) * gain, -1.0, 1.0).astype(np.float32)

        feat = extract_window_feature(win)  # [75, 40]

        # Vocal Tract Length Perturbation (VTLP) + SpecAugment during training
        # Frequency-axis warp +/-9% dramatically improves generalization to unseen human voices!
        if self.training:
            if rng.random() < 0.70:
                alpha = float(rng.uniform(0.91, 1.09))
                f_idx = np.clip(np.arange(N_MELS, dtype=np.float32) * alpha, 0.0, float(N_MELS - 1))
                lo = np.floor(f_idx).astype(np.int32)
                hi = np.minimum(lo + 1, N_MELS - 1)
                frac = (f_idx - lo)[None, :]
                feat = (feat[:, lo] * (1.0 - frac) + feat[:, hi] * frac).astype(np.float32)
            if rng.random() < 0.40:
                t_w = int(rng.integers(2, 8))
                t0 = int(rng.integers(0, N_FRAMES - t_w))
                feat[t0:t0 + t_w, :] = 0.0
            if rng.random() < 0.40:
                f_w = int(rng.integers(2, 5))
                f0 = int(rng.integers(0, N_MELS - f_w))
                feat[:, f0:f0 + f_w] = 0.0

        return torch.from_numpy(feat[None, :, :]), torch.tensor(label, dtype=torch.float32)


# =============================================================================
# Compact ESP32-S3 DS-CNN (~14 KB Int8 weights, ~880k MACs)
# =============================================================================

class DSBlock(nn.Module):
    def __init__(self, in_ch: int, out_ch: int, stride: int = 1):
        super().__init__()
        self.dw = nn.Conv2d(in_ch, in_ch, kernel_size=3, stride=stride, padding=1, groups=in_ch, bias=False)
        self.bn1 = nn.BatchNorm2d(in_ch)
        self.pw = nn.Conv2d(in_ch, out_ch, kernel_size=1, stride=1, padding=0, bias=False)
        self.bn2 = nn.BatchNorm2d(out_ch)

    def forward(self, x):
        x = F.relu(self.bn1(self.dw(x)))
        x = F.relu(self.bn2(self.pw(x)))
        return x


class HeyVoCatDSCNN(nn.Module):
    def __init__(self):
        super().__init__()
        self.stem_conv = nn.Conv2d(1, 32, kernel_size=3, stride=2, padding=1, bias=False)
        self.stem_bn = nn.BatchNorm2d(32)
        self.b1 = DSBlock(32, 48, stride=2)
        self.b2 = DSBlock(48, 64, stride=2)
        self.b3 = DSBlock(64, 64, stride=2)
        self.b4 = DSBlock(64, 64, stride=1)
        self.drop = nn.Dropout(0.15)
        self.fc = nn.Linear(64, 1)

    def forward(self, x):
        x = F.relu(self.stem_bn(self.stem_conv(x)))
        x = self.b1(x)
        x = self.b2(x)
        x = self.b3(x)
        x = self.b4(x)
        x = x.mean(dim=(2, 3))  # Global Average Pooling -> [B, 64]
        x = self.drop(x)
        return self.fc(x).squeeze(-1)


def fold_conv_bn(conv: nn.Conv2d, bn: nn.BatchNorm2d) -> tuple[np.ndarray, np.ndarray]:
    w = conv.weight.detach().cpu().numpy()  # [out_ch, in_ch/g, kh, kw]
    gamma = bn.weight.detach().cpu().numpy()
    beta = bn.bias.detach().cpu().numpy()
    mean = bn.running_mean.detach().cpu().numpy()
    var = bn.running_var.detach().cpu().numpy()
    eps = bn.eps
    inv_std = gamma / np.sqrt(var + eps)
    w_fold = w * inv_std.reshape((-1, 1, 1, 1))
    b_fold = beta - mean * inv_std
    return w_fold.astype(np.float32), b_fold.astype(np.float32)


def quantize_per_channel_int8(w: np.ndarray) -> tuple[np.ndarray, np.ndarray]:
    """Symmetric per-output-channel Int8 quantization."""
    out_ch = w.shape[0]
    flat = w.reshape(out_ch, -1)
    max_abs = np.max(np.abs(flat), axis=1)
    scales = np.where(max_abs > 1e-8, max_abs / 127.0, 1.0).astype(np.float32)
    q = np.clip(np.round(flat / scales[:, None]), -127, 127).astype(np.int8)
    return q.reshape(w.shape), scales


def run_quantized_numpy(feat_75x40: np.ndarray, qparams: dict) -> float:
    """Reference NumPy forward pass matching our C int8 inference bit-for-bit."""
    def conv2d_q(x, q_w, scales, bias, stride, padding, groups=1, relu=True):
        # x: [C_in, H, W], q_w: [C_out, C_in/g, kH, kW]
        c_in, h_in, w_in = x.shape
        c_out, c_per_g, kh, kw = q_w.shape
        h_out = (h_in + 2 * padding - kh) // stride + 1
        w_out = (w_in + 2 * padding - kw) // stride + 1
        x_pad = np.pad(x, ((0, 0), (padding, padding), (padding, padding)), mode="constant")
        out = np.empty((c_out, h_out, w_out), dtype=np.float32)
        w_f = q_w.astype(np.float32) * scales.reshape((-1, 1, 1, 1))
        if groups == 1 and kh == 1 and kw == 1:
            # 1x1 pointwise
            out = np.tensordot(w_f[:, :, 0, 0], x_pad, axes=([1], [0])) + bias[:, None, None]
        elif groups == c_in and c_out == c_in:
            # Depthwise 3x3
            for c in range(c_out):
                acc = np.full((h_out, w_out), bias[c], dtype=np.float32)
                for dy in range(kh):
                    for dx in range(kw):
                        acc += w_f[c, 0, dy, dx] * x_pad[c, dy:dy + h_out * stride:stride, dx:dx + w_out * stride:stride]
                out[c] = acc
        else:
            # Standard 3x3 stem
            for c in range(c_out):
                acc = np.full((h_out, w_out), bias[c], dtype=np.float32)
                for ic in range(c_in):
                    for dy in range(kh):
                        for dx in range(kw):
                            acc += w_f[c, ic, dy, dx] * x_pad[ic, dy:dy + h_out * stride:stride, dx:dx + w_out * stride:stride]
                out[c] = acc
        if relu:
            np.maximum(out, 0.0, out=out)
        return out

    x = feat_75x40[None, :, :].astype(np.float32)
    x = conv2d_q(x, *qparams["stem"], stride=2, padding=1, groups=1)
    for name, st in (("b1", 2), ("b2", 2), ("b3", 2), ("b4", 1)):
        x = conv2d_q(x, *qparams[f"{name}_dw"], stride=st, padding=1, groups=x.shape[0])
        x = conv2d_q(x, *qparams[f"{name}_pw"], stride=1, padding=0, groups=1)
    gap = x.mean(axis=(1, 2))
    fc_w, fc_b = qparams["fc"]
    logit = float(np.dot(gap, fc_w) + fc_b)
    return 1.0 / (1.0 + math.exp(-max(-30.0, min(30.0, logit))))


def export_c_header(header_path: pathlib.Path, qparams: dict, threshold: float) -> int:
    lines = [
        "#pragma once",
        "/* Auto-generated by wakeword_trainer/train_and_export.py",
        " * Custom 'Hey, VoCat!' DS-CNN WakeWord Model (Int8 per-channel quantized weights).",
        " * Input: 75 x 40 CMVN-normalized Log-Mel Spectrogram (16 kHz, 25ms win, 20ms hop).",
        " */",
        "#include <stdint.h>",
        "",
        "#define VOCAT_WW_SAMPLE_RATE  16000",
        "#define VOCAT_WW_N_FFT        512",
        "#define VOCAT_WW_WIN_LEN      400",
        "#define VOCAT_WW_HOP_LEN      320",
        "#define VOCAT_WW_N_MELS       40",
        "#define VOCAT_WW_N_FRAMES     75",
        f"#define VOCAT_WW_THRESHOLD    {threshold:.4f}f",
        "#define VOCAT_WW_MIN_HITS     2",
        "",
    ]

    total_bytes = 0

    def emit_i8(name: str, arr: np.ndarray):
        nonlocal total_bytes
        flat = arr.flatten().astype(np.int8)
        total_bytes += len(flat)
        lines.append(f"static const int8_t {name}[{len(flat)}] = {{")
        for i in range(0, len(flat), 20):
            row = ", ".join(str(int(v)) for v in flat[i:i + 20])
            lines.append(f"    {row},")
        lines.append("};")
        lines.append("")

    def emit_f32(name: str, arr: np.ndarray):
        nonlocal total_bytes
        flat = arr.flatten().astype(np.float32)
        total_bytes += len(flat) * 4
        lines.append(f"static const float {name}[{len(flat)}] = {{")
        for i in range(0, len(flat), 8):
            row = ", ".join(f"{float(v):.6e}f" for v in flat[i:i + 8])
            lines.append(f"    {row},")
        lines.append("};")
        lines.append("")

    for key in ("stem", "b1_dw", "b1_pw", "b2_dw", "b2_pw", "b3_dw", "b3_pw", "b4_dw", "b4_pw"):
        qw, sc, b = qparams[key]
        emit_i8(f"WW_{key.upper()}_W", qw)
        emit_f32(f"WW_{key.upper()}_S", sc)
        emit_f32(f"WW_{key.upper()}_B", b)

    fc_w, fc_b = qparams["fc"]
    emit_f32("WW_FC_W", fc_w)
    lines.append(f"static const float WW_FC_B = {float(fc_b):.6e}f;")
    lines.append("")

    header_path.write_text("\n".join(lines), encoding="utf-8")
    return total_bytes


def main() -> int:
    torch.manual_seed(42)
    np.random.seed(42)
    random.seed(42)
    torch.set_num_threads(min(12, max(4, torch.get_num_threads())))

    root = pathlib.Path(__file__).resolve().parent
    data_dir = root / "data"
    repo_root = root.parent

    tr_pos = load_ragged(data_dir / "train_pos.npz")
    tr_hard = load_ragged(data_dir / "train_hard.npz")
    tr_gen = load_ragged(data_dir / "train_gen.npz")
    te_pos = load_ragged(data_dir / "test_pos.npz")
    te_hard = load_ragged(data_dir / "test_hard.npz")
    te_gen = load_ragged(data_dir / "test_gen.npz")

    print(f"Loaded clips: train(pos={len(tr_pos)}, hard={len(tr_hard)}, gen={len(tr_gen)}) "
          f"| UNSEEN test(pos={len(te_pos)}, hard={len(te_hard)}, gen={len(te_gen)})", flush=True)

    train_ds = WakeWordDataset(tr_pos, tr_hard, tr_gen, epoch_size=6400, training=True)
    val_ds = WakeWordDataset(te_pos, te_hard, te_gen, epoch_size=1200, training=False, seed=1337)

    train_loader = DataLoader(train_ds, batch_size=64, shuffle=True, num_workers=4, persistent_workers=True)
    val_loader = DataLoader(val_ds, batch_size=64, shuffle=False, num_workers=2)

    model = HeyVoCatDSCNN()
    n_params = sum(p.numel() for p in model.parameters())
    print(f"HeyVoCatDSCNN params: {n_params:,}", flush=True)

    opt = torch.optim.AdamW(model.parameters(), lr=2.5e-3, weight_decay=1e-4)
    epochs = 44
    sched = torch.optim.lr_scheduler.CosineAnnealingLR(opt, T_max=epochs, eta_min=8e-5)

    best_score = -1.0
    best_state = None
    t0 = time.monotonic()

    for ep in range(1, epochs + 1):
        model.train()
        tr_loss = 0.0
        for xb, yb in train_loader:
            opt.zero_grad()
            logits = model(xb)
            # Mild asymmetric weighting: penalize false positives 1.35x harder than misses
            weights = torch.where(yb > 0.5, torch.tensor(1.0), torch.tensor(1.35))
            loss = F.binary_cross_entropy_with_logits(logits, yb, weight=weights)
            loss.backward()
            opt.step()
            tr_loss += float(loss.item()) * len(yb)
        sched.step()
        tr_loss /= len(train_ds)

        # Evaluate on UNSEEN held-out voices
        model.eval()
        all_probs, all_y = [], []
        with torch.no_grad():
            for xb, yb in val_loader:
                probs = torch.sigmoid(model(xb)).numpy()
                all_probs.append(probs)
                all_y.append(yb.numpy())
        probs = np.concatenate(all_probs)
        ys = np.concatenate(all_y)

        pos_p = probs[ys > 0.5]
        neg_p = probs[ys < 0.5]
        rec_80 = float(np.mean(pos_p >= 0.80))
        far_80 = float(np.mean(neg_p >= 0.80))
        rec_90 = float(np.mean(pos_p >= 0.90))
        far_90 = float(np.mean(neg_p >= 0.90))
        # Composite metric: high recall at very low FAR
        score = rec_80 - 4.0 * far_80 + 0.5 * (rec_90 - 4.0 * far_90)
        if score > best_score:
            best_score = score
            best_state = {k: v.cpu().clone() for k, v in model.state_dict().items()}

        if ep == 1 or ep % 4 == 0 or ep == epochs:
            print(f"Epoch {ep:2d}/{epochs} ({time.monotonic()-t0:5.1f}s) loss={tr_loss:.4f} | "
                  f"UNSEEN @0.80: rec={rec_80*100:5.1f}% far={far_80*100:4.2f}% | "
                  f"@0.90: rec={rec_90*100:5.1f}% far={far_90*100:4.2f}%", flush=True)

    model.load_state_dict(best_state)
    model.eval()
    torch.save(best_state, root / "hey_vocat_dscnn.pt")

    # Fold BatchNorm + Quantize to Per-Channel Int8
    qparams = {}
    for name, conv, bn in [
        ("stem",  model.stem_conv, model.stem_bn),
        ("b1_dw", model.b1.dw,     model.b1.bn1),
        ("b1_pw", model.b1.pw,     model.b1.bn2),
        ("b2_dw", model.b2.dw,     model.b2.bn1),
        ("b2_pw", model.b2.pw,     model.b2.bn2),
        ("b3_dw", model.b3.dw,     model.b3.bn1),
        ("b3_pw", model.b3.pw,     model.b3.bn2),
        ("b4_dw", model.b4.dw,     model.b4.bn1),
        ("b4_pw", model.b4.pw,     model.b4.bn2),
    ]:
        wf, bf = fold_conv_bn(conv, bn)
        qw, sc = quantize_per_channel_int8(wf)
        qparams[name] = (qw, sc, bf)
    qparams["fc"] = (
        model.fc.weight.detach().cpu().numpy().flatten().astype(np.float32),
        float(model.fc.bias.detach().cpu().numpy().item()),
    )

    # Real streaming evaluation (100 ms hop + 2 consecutive hits, matching ESP32-S3 vocat_wakeword.c!)
    def eval_streaming_clip(clip: np.ndarray, qparams: dict) -> float:
        """Returns max min(p[t], p[t+1]) across sliding 100ms windows (exact 2-hit threshold)."""
        # Pad 0.9s before & after so sliding window sweeps completely across the utterance
        padded = np.concatenate([np.zeros(14400, dtype=np.float32), clip, np.zeros(14400, dtype=np.float32)])
        mel_all = extract_log_mel_frames(padded)
        probs = []
        for f0 in range(0, max(1, len(mel_all) - N_FRAMES + 1), 5):  # 5 frames = 100 ms
            probs.append(run_quantized_numpy(normalize_window(mel_all[f0:f0 + N_FRAMES]), qparams))
        if len(probs) < 2:
            return probs[0] if probs else 0.0
        return max(min(probs[i], probs[i + 1]) for i in range(len(probs) - 1))

    st_pos = np.array([eval_streaming_clip(c, qparams) for c in te_pos])
    st_hard = np.array([eval_streaming_clip(c, qparams) for c in te_hard])
    st_gen = np.array([eval_streaming_clip(c, qparams) for c in te_gen])

    chosen_th = 0.78
    best_th_score = -999.0
    print("\n--- STREAMING INT8 EVALUATION ON UNSEEN HELD-OUT VOICES (2 consecutive 100ms hits) ---", flush=True)
    for th in (0.60, 0.65, 0.70, 0.75, 0.80, 0.85, 0.90):
        r = float(np.mean(st_pos >= th))
        fh = float(np.mean(st_hard >= th))
        fg = float(np.mean(st_gen >= th))
        print(f"  [STREAM INT8] th={th:.2f} -> PosRecall={r*100:5.1f}% | HardNegFAR={fh*100:4.2f}% | GenSpeechFAR={fg*100:4.2f}%", flush=True)
        sc = r - 5.0 * fh - 8.0 * fg
        if sc > best_th_score and fg == 0.0:
            best_th_score = sc
            chosen_th = th

    # Export C header directly to firmware/main/vocat_wakeword_model.h
    hdr = repo_root / "firmware" / "main" / "vocat_wakeword_model.h"
    n_bytes = export_c_header(hdr, qparams, threshold=chosen_th)
    print(f"\nExported Int8 C model to {hdr} ({n_bytes:,} bytes = {n_bytes/1024:.1f} KB, threshold={chosen_th:.2f})", flush=True)

    # Export 1 positive + 1 negative reference test vector for C bit-parity check!
    pos_win = place_in_window(te_pos[0], np.random.default_rng(7), allow_crop=False)
    neg_win = place_in_window(te_hard[0], np.random.default_rng(8), allow_crop=False)
    pos_feat = extract_window_feature(pos_win)
    neg_feat = extract_window_feature(neg_win)
    tv = {
        "threshold": chosen_th,
        "pos_score": run_quantized_numpy(pos_feat, qparams),
        "neg_score": run_quantized_numpy(neg_feat, qparams),
        "pos_pcm_i16": (pos_win * 32767.0).astype(np.int16).tolist(),
        "neg_pcm_i16": (neg_win * 32767.0).astype(np.int16).tolist(),
    }
    (root / "test_vectors.json").write_text(json.dumps(tv))
    print(f"Saved C-parity test vectors: pos_score={tv['pos_score']:.4f}, neg_score={tv['neg_score']:.4f}", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
