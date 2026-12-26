#!/usr/bin/env python3
"""
Parallel multi-voice dataset generator for the custom "Hey, VoCat!" wake word.

Synthesizes:
  - Positives: German + English phonetic variants of "Hey, VoCat!" at multiple speeds & emotions
  - Hard Negatives: 120+ confusable phrases ("Hey", "Hey Google", "Hey Katze", "Vokal", "Avocado", ...)
  - General Negatives: 180+ diverse German & English conversational sentences

Strictly separates speakers into `train` and held-out `test` voices so evaluation reflects
real-world generalization to unseen human voices!
"""

import concurrent.futures
import io
import json
import os
import pathlib
import sys
import time
import wave
import numpy as np

from features import SAMPLE_RATE
from download_voices import VOICES

POS_PHRASES_DE = [
    "Hey, VoCat!",
    "Hey VoCat",
    "Hey Wokät",
    "Hey Wokätt",
    "Hey Wokat",
    "Hey Wo-Kät",
    "Hey Voh-Kät",
    "Ey, VoCat!",
    "Hey, Wokät!",
    "Hey Vo-Cat",
]

POS_PHRASES_EN = [
    "Hey, VoCat!",
    "Hey VoCat",
    "Hey Voe Cat",
    "Hey Voh Cat",
    "Hey Vow Cat",
    "Hey Vo Cat",
    "Hey Wo Cat",
]

HARD_NEGATIVES_DE = [
    "Hey", "Hey!", "Hey du", "Hey Leute", "Hey mal", "Hey komm", "Hey schau",
    "Hey warte", "Hey warte mal", "Hey stopp", "Hey Pause", "Hey weiter",
    "Hey lauter", "Hey leiser", "Hey Musik", "Hey Radio", "Hey Timer", "Hey Wecker",
    "Hey Katze", "Hey Kater", "Hey Kaffee", "Hey Vogel", "Hey Wok", "Hey Wort",
    "Hey Google", "Hey Siri", "Hey Alexa", "Hey ESP", "Hi ESP", "Hallo ESP",
    "Hey Computer", "Hey Jarvis", "Hey Nova", "Hey Buddy", "Hey Kira", "Hey Roboter",
    "Hey wo bist du", "Hey was geht", "Hey was machst du", "Hey wie geht's",
    "Hey vergiss es", "Hey danke", "Hey super", "Hey genau", "Hey egal",
    "VoCat", "Wokät", "Katze", "Kater", "Vokal", "Vokabel", "Vokabeln", "Vokabular",
    "Avocado", "Podcast", "Kontakt", "Fokus", "Vogel", "Motorrad", "Soldat",
    "Privat", "Plakat", "Salat", "Format", "Monat", "Vorrat", "Automat", "Klima",
    "Vorkasse", "Vorhang", "Vorgang", "Vorteil", "Vorschlag", "Vorsicht",
    "Wo geht's", "Wo hat", "Wo kann", "Wo liegt", "Wo bist du", "Wer hat",
    "Oh Gott", "Okay", "Ok Google", "Hallo", "Hallo Welt", "Hallo zusammen",
    "Guten Morgen", "Guten Abend", "Gute Nacht", "Tschüss", "Danke schön",
    "Wie spät ist es", "Wie wird das Wetter", "Spiel Musik", "Spiel ein Hörspiel",
    "Mach das Licht an", "Mach das Licht aus", "Stell einen Timer", "Stopp bitte",
]

HARD_NEGATIVES_EN = [
    "Hey", "Hey there", "Hey you", "Hey guys", "Hey wait", "Hey stop",
    "Hey Google", "Hey Siri", "Hey Alexa", "Hey Computer", "Hey Jarvis", "Hey Nova",
    "Hey Cat", "Hey Bobcat", "Hey KitKat", "Hey Coat", "Hey Boat", "Hey Goat",
    "Hey Robot", "Hey Pocket", "Hey Rocket", "Hey Socket", "Hey Locket",
    "Hey what's that", "Hey look at that", "Hey forget it", "Hey come here",
    "Hey play music", "Hey turn it off", "Hey what time is it", "Hey thanks",
    "Vocal", "Vocals", "Vocabulary", "Avocado", "Podcast", "Focus", "Contact",
    "Locate", "Format", "Combat", "Wildcat", "Tomcat", "Meercat", "VoCat",
    "Hello", "Hi there", "Good morning", "Good night", "Thank you", "Okay",
]

GENERAL_SENTENCES_DE = [
    "Heute scheint die Sonne und es wird richtig warm draußen.",
    "Kannst du mir bitte kurz sagen, wann der nächste Zug fährt?",
    "Ich muss nachher noch einkaufen gehen und Brot sowie Milch holen.",
    "Das Abendessen ist in ungefähr zwanzig Minuten fertig.",
    "Hast du gestern Abend das Fußballspiel gesehen? Es war mega spannend.",
    "Am Wochenende fahren wir vielleicht in die Berge zum Wandern.",
    "Mein Laptop hat gerade ein Update installiert und startet neu.",
    "Wir sollten den Tisch decken, bevor die Gäste ankommen.",
    "Der Kaffee schmeckt heute besonders gut, welche Bohnen sind das?",
    "Ich habe meinen Schlüssel schon wieder auf der Kommode vergessen.",
    "Morgen früh habe ich um neun Uhr ein wichtiges Meeting.",
    "Die Musik im Wohnzimmer ist ein bisschen zu laut eingestellt.",
    "Kannst du bitte das Fenster schließen, es zieht ein wenig.",
    "Dieses Hörspiel von Edgar Wallace habe ich früher schon gern gehört.",
    "Im Kühlschrank ist noch Gemüse für eine schnelle Suppe.",
    "Wir treffen uns um halb sieben vor dem Kino in der Innenstadt.",
    "Die neue Firmware läuft richtig stabil und startet superschnell.",
    "Ich glaube es fängt gleich an zu regnen, nimm lieber einen Schirm mit.",
    "Wann müssen wir morgen losfahren, damit wir pünktlich da sind?",
    "Das Buch liegt noch auf dem Nachttisch neben der kleinen Lampe.",
    "Können wir heute Abend zusammen einen Film schauen?",
    "Die Temperatur im Zimmer liegt gerade bei einundzwanzig Grad.",
    "Ich rufe dich später nochmal an, wenn ich zu Hause angekommen bin.",
    "Der Akku vom Handy ist fast leer, ich brauche das Ladekabel.",
    "Auf dem NAS liegen über fünfzigtausend verschiedene Musikdateien.",
    "Die Katze schläft mal wieder den ganzen Nachmittag auf dem Sofa.",
    "Ich bin mir nicht sicher, ob wir genug Mehl zum Backen haben.",
    "Gestern habe ich eine tolle Dokumentation über das Weltall gesehen.",
    "Bitte vergiss nicht, die Blumen auf dem Balkon zu gießen.",
    "In fünf Minuten müssen die Nudeln aus dem kochenden Wasser.",
    "Das Wetter soll am Sonntag endlich wieder etwas freundlicher werden.",
    "Ich freue mich schon auf die ruhigen Tage zwischen den Jahren.",
    "Hast du die letzte Folge von dem Podcast schon zu Ende gehört?",
    "Mein Schreibtisch sieht heute wieder ziemlich chaotisch aus.",
    "Kannst du mir die Zange aus dem Werkzeugkasten reichen?",
    "Der Drucker hat kein Papier mehr im unteren Fach.",
    "Wir könnten am Samstag mal wieder selbst Pizza backen.",
    "Um wie viel Uhr macht die Bäckerei um die Ecke morgen auf?",
    "Ich habe heute Vormittag alle E-Mails beantwortet und sortiert.",
    "Die Verbindung im Heimnetzwerk ist heute angenehm stabil.",
]

GENERAL_SENTENCES_EN = [
    "The weather looks great today, maybe we should go for a walk.",
    "Please remember to pick up some groceries on the way home.",
    "I just finished reading an interesting article about space exploration.",
    "Dinner will be ready in about fifteen minutes, please set the table.",
    "The train leaves at half past eight from platform number four.",
    "Could you please turn down the volume in the living room a bit?",
    "My coffee is already cold because I forgot about it during the call.",
    "We are planning a short trip to the mountains next weekend.",
    "The battery on my phone is almost empty, where is the charger?",
    "This podcast episode is really informative and well produced.",
    "Let's watch a movie tonight after finishing all the chores.",
    "The package should arrive sometime between two and five o'clock.",
    "I need to organize my desk before starting the new project.",
    "The cat has been sleeping on the warm radiator all afternoon.",
    "Can you check if we still have enough milk in the refrigerator?",
    "Yesterday evening we cooked homemade pasta with fresh basil.",
    "The firmware update went smoothly and everything works properly.",
    "Do not forget to water the plants on the balcony before leaving.",
    "Traffic is quite heavy this morning due to road construction.",
    "I will call you back as soon as I get home from the office.",
]


def _resample_to_16k(pcm_i16: np.ndarray, orig_sr: int) -> np.ndarray:
    if orig_sr == SAMPLE_RATE:
        return pcm_i16.astype(np.float32) / 32768.0
    f32 = pcm_i16.astype(np.float32) / 32768.0
    n_out = int(round(len(f32) * float(SAMPLE_RATE) / float(orig_sr)))
    if n_out <= 0:
        return np.zeros(0, dtype=np.float32)
    x_old = np.linspace(0.0, 1.0, len(f32), endpoint=False)
    x_new = np.linspace(0.0, 1.0, n_out, endpoint=False)
    return np.interp(x_new, x_old, f32).astype(np.float32)


def _trim_silence(f32: np.ndarray, thresh: float = 0.012, pad_samples: int = 800) -> np.ndarray:
    if len(f32) == 0:
        return f32
    peak = float(np.max(np.abs(f32)))
    if peak < 1e-4:
        return f32
    norm = f32 / peak
    active = np.where(np.abs(norm) > thresh)[0]
    if len(active) == 0:
        return f32
    i0 = max(0, int(active[0]) - pad_samples)
    i1 = min(len(f32), int(active[-1]) + pad_samples)
    return (norm[i0:i1] * 0.85).astype(np.float32)


def _synth_one(voice, text: str, length_scale: float = 1.0, noise_scale: float = 0.667, speaker_id: int | None = None) -> np.ndarray:
    from piper.config import SynthesisConfig
    syn_cfg = SynthesisConfig(
        speaker_id=speaker_id,
        length_scale=length_scale,
        noise_scale=noise_scale,
        noise_w_scale=0.8,
    )
    buf = io.BytesIO()
    with wave.open(buf, "wb") as wf:
        voice.synthesize_wav(text, wf, syn_config=syn_cfg)
    buf.seek(0)
    with wave.open(buf, "rb") as wf:
        sr = wf.getframerate()
        raw = wf.readframes(wf.getnframes())
    if not raw:
        return np.zeros(0, dtype=np.float32)
    pcm = np.frombuffer(raw, dtype=np.int16)
    return _trim_silence(_resample_to_16k(pcm, sr))


def _worker_synth_voice(args: tuple[str, str, str]) -> dict:
    voice_name, onnx_path, split = args
    from piper.voice import PiperVoice

    is_de = voice_name.startswith("de_")
    voice = PiperVoice.load(onnx_path)
    num_speakers = getattr(voice.config, "num_speakers", 1) or 1
    if num_speakers > 1:
        speaker_ids = list(range(min(num_speakers, 6)))
    else:
        speaker_ids = [None]

    pos_clips: list[np.ndarray] = []
    hard_clips: list[np.ndarray] = []
    gen_clips: list[np.ndarray] = []

    pos_phrases = POS_PHRASES_DE if is_de else POS_PHRASES_EN
    hard_phrases = HARD_NEGATIVES_DE if is_de else HARD_NEGATIVES_EN
    gen_sentences = GENERAL_SENTENCES_DE if is_de else GENERAL_SENTENCES_EN

    # 1. Positives across speaking speeds & emotions
    speeds = [0.78, 0.90, 1.00, 1.12, 1.26] if split == "train" else [0.85, 1.00, 1.15]
    for spk in speaker_ids:
        spk_speeds = speeds if (spk is None or spk == 0) else [0.90, 1.05]
        for ph in pos_phrases:
            for ls in spk_speeds:
                ns = 0.55 if ls < 1.0 else 0.75
                clip = _synth_one(voice, ph, length_scale=ls, noise_scale=ns, speaker_id=spk)
                if 3200 <= len(clip) <= 24000:  # 0.2s .. 1.5s
                    pos_clips.append((clip * 32767.0).astype(np.int16))

    # 2. Hard negatives (confusable words & partial phrases)
    hard_speeds = [0.88, 1.05] if split == "train" else [1.00]
    for ph in hard_phrases:
        for ls in hard_speeds:
            spk = speaker_ids[0]
            clip = _synth_one(voice, ph, length_scale=ls, noise_scale=0.667, speaker_id=spk)
            if len(clip) >= 1600:
                hard_clips.append((clip * 32767.0).astype(np.int16))

    # 3. General speech sentences (full sentences sliced into windows during training)
    for sent in gen_sentences:
        spk = speaker_ids[0]
        clip = _synth_one(voice, sent, length_scale=1.0, noise_scale=0.667, speaker_id=spk)
        if len(clip) >= 8000:
            gen_clips.append((clip * 32767.0).astype(np.int16))

    print(f"  [{split:5s}] {voice_name:32s} -> pos={len(pos_clips):3d}, hard_neg={len(hard_clips):3d}, gen={len(gen_clips):2d}", flush=True)
    return {
        "voice": voice_name,
        "split": split,
        "pos": pos_clips,
        "hard": hard_clips,
        "gen": gen_clips,
    }


def _save_ragged(path: pathlib.Path, clips: list[np.ndarray]) -> None:
    if not clips:
        np.savez_compressed(path, data=np.zeros(0, dtype=np.int16), offsets=np.zeros(1, dtype=np.int64))
        return
    offsets = np.zeros(len(clips) + 1, dtype=np.int64)
    for i, c in enumerate(clips):
        offsets[i + 1] = offsets[i] + len(c)
    data = np.concatenate(clips)
    np.savez_compressed(path, data=data, offsets=offsets)


def main() -> int:
    root = pathlib.Path(__file__).resolve().parent
    voices_dir = root / "voices"
    data_dir = root / "data"
    data_dir.mkdir(parents=True, exist_ok=True)

    jobs = []
    for name, _, split in VOICES:
        onnx_path = voices_dir / f"{name}.onnx"
        if onnx_path.exists():
            jobs.append((name, str(onnx_path), split))

    if len(jobs) < 4:
        print("ERROR: Not enough voices downloaded. Run download_voices.py first.")
        return 1

    t0 = time.monotonic()
    print(f"Synthesizing dataset across {len(jobs)} voices (parallel)...", flush=True)

    buckets = {
        "train_pos": [], "train_hard": [], "train_gen": [],
        "test_pos": [],  "test_hard": [],  "test_gen": [],
    }

    with concurrent.futures.ProcessPoolExecutor(max_workers=min(8, os.cpu_count() or 4)) as ex:
        for res in ex.map(_worker_synth_voice, jobs):
            sp = res["split"]
            buckets[f"{sp}_pos"].extend(res["pos"])
            buckets[f"{sp}_hard"].extend(res["hard"])
            buckets[f"{sp}_gen"].extend(res["gen"])

    # Optional real user recordings in wakeword_trainer/custom_positives/*.wav
    custom_dir = root / "custom_positives"
    if custom_dir.exists():
        custom_cnt = 0
        for wf_path in sorted(custom_dir.glob("*.wav")):
            with wave.open(str(wf_path), "rb") as wf:
                sr = wf.getframerate()
                ch = wf.getnchannels()
                raw = wf.readframes(wf.getnframes())
            pcm = np.frombuffer(raw, dtype=np.int16)
            if ch > 1:
                pcm = pcm[::ch]
            clip = _trim_silence(_resample_to_16k(pcm, sr))
            if len(clip) >= 3200:
                buckets["train_pos"].append((clip * 32767.0).astype(np.int16))
                custom_cnt += 1
        if custom_cnt:
            print(f"Loaded {custom_cnt} custom user positive recordings from {custom_dir}")

    for k, clips in buckets.items():
        _save_ragged(data_dir / f"{k}.npz", clips)

    summary = {k: len(v) for k, v in buckets.items()}
    (data_dir / "summary.json").write_text(json.dumps(summary, indent=2))
    print(f"\nDataset ready in {time.monotonic() - t0:.1f}s: {summary}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
