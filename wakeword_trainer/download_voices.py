#!/usr/bin/env python3
"""
Download diverse German & English Piper TTS voices from HuggingFace for training
the custom "Hey, VoCat!" wake word model (including strictly held-out test voices).
"""

import pathlib
import sys
import urllib.request

BASE = "https://huggingface.co/rhasspy/piper-voices/resolve/v1.0.0"

# (name, hf_subpath, split)
# Held-out voices are NEVER used during training -> honest real-world generalization test!
VOICES = [
    # German male & female
    ("de_DE-thorsten-medium",       "de/de_DE/thorsten/medium/de_DE-thorsten-medium",             "train"),
    ("de_DE-thorsten_emotional-medium", "de/de_DE/thorsten_emotional/medium/de_DE-thorsten_emotional-medium", "train"),
    ("de_DE-eva_k-x_low",           "de/de_DE/eva_k/x_low/de_DE-eva_k-x_low",                     "train"),
    ("de_DE-kerstin-low",           "de/de_DE/kerstin/low/de_DE-kerstin-low",                     "train"),
    ("de_DE-ramona-low",            "de/de_DE/ramona/low/de_DE-ramona-low",                       "train"),
    ("de_DE-pavoque-low",           "de/de_DE/pavoque/low/de_DE-pavoque-low",                     "train"),
    ("de_DE-karlsson-low",          "de/de_DE/karlsson/low/de_DE-karlsson-low",                   "test"),
    # English male & female (covers English-style "Hey VoCat" pronunciation too!)
    ("en_US-lessac-medium",         "en/en_US/lessac/medium/en_US-lessac-medium",                 "train"),
    ("en_US-ryan-low",              "en/en_US/ryan/low/en_US-ryan-low",                           "train"),
    ("en_US-joe-medium",            "en/en_US/joe/medium/en_US-joe-medium",                       "train"),
    ("en_GB-alba-medium",           "en/en_GB/alba/medium/en_GB-alba-medium",                     "test"),
]


def download_file(url: str, dst: pathlib.Path) -> None:
    if dst.exists() and dst.stat().st_size > 1000:
        return
    tmp = dst.with_suffix(dst.suffix + ".tmp")
    print(f"  downloading {dst.name} ...", flush=True)
    req = urllib.request.Request(url, headers={"User-Agent": "CustomVoCat-WakeWordTrainer/1.0"})
    with urllib.request.urlopen(req, timeout=60) as r, open(tmp, "wb") as f:
        while True:
            chunk = r.read(1 << 18)
            if not chunk:
                break
            f.write(chunk)
    tmp.replace(dst)


def main() -> int:
    voices_dir = pathlib.Path(__file__).resolve().parent / "voices"
    voices_dir.mkdir(parents=True, exist_ok=True)
    ok = 0
    for name, subpath, split in VOICES:
        onnx_dst = voices_dir / f"{name}.onnx"
        json_dst = voices_dir / f"{name}.onnx.json"
        try:
            download_file(f"{BASE}/{subpath}.onnx", onnx_dst)
            download_file(f"{BASE}/{subpath}.onnx.json", json_dst)
            print(f"[OK] {name} ({split})", flush=True)
            ok += 1
        except Exception as exc:
            print(f"[WARN] Skipping {name}: {exc}", flush=True)
    print(f"\nReady: {ok}/{len(VOICES)} Piper voices in {voices_dir}")
    return 0 if ok >= 6 else 1


if __name__ == "__main__":
    sys.exit(main())
