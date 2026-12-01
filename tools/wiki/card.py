"""The SD card the manual's screenshots start from (tools/wiki/shots.py): a drum loop to chop, a small
SoundFont to play and a project whose sample is not on the card (the MISSING FILES notice). Everything is
made here, from numbers: no recording or third-party file is used.

  card.prepare(card_dir)    writes <card_dir>/Apps/CardenzaSynth/{Samples,SoundFonts,Projects}/...
"""
import math
import pathlib
import random
import struct

ROOT = pathlib.Path(__file__).resolve().parents[2]
DEMO = ROOT / "Applications" / "Synth" / "Demo" / "lofi-rain.ccproj"
RATE = 44100

SAMPLE = "DRUM LOOP.wav"         # one bar at 120 BPM, 2 s: sixteen slices of a sixteenth each
FONT = "SKETCH.sf2"               # a few patches over two small samples
MISSING_PROJECT = "RAIN TAPE"     # LOFI RAIN with its T4 on a sample the card does not have
MISSING_SAMPLE = "RAIN LOOP.wav"


def _clip(value):
    return max(-32767, min(32767, int(value)))


def drum_loop():
    """Kick, snare and hats on a bar of sixteenths at 120 BPM (5512 frames a step)."""
    rng = random.Random(203)
    step = RATE * 60 // 120 // 4
    out = [0.0] * (step * 16)

    def kick(at, level):
        for n in range(int(0.30 * RATE)):
            t = n / RATE
            phase = 2 * math.pi * (45 * t + 60 * (1 - math.exp(-t * 30)) / 30)
            if at + n < len(out):
                out[at + n] += level * math.sin(phase) * math.exp(-t * 9)

    def snare(at, level):
        for n in range(int(0.22 * RATE)):
            t = n / RATE
            body = math.sin(2 * math.pi * 190 * t) * math.exp(-t * 25)
            if at + n < len(out):
                out[at + n] += level * (0.5 * body + 0.6 * rng.uniform(-1, 1) * math.exp(-t * 14))

    def hat(at, level, length):
        last = 0.0
        for n in range(int(length * RATE)):
            t = n / RATE
            noise = rng.uniform(-1, 1)
            high, last = noise - last, noise
            if at + n < len(out):
                out[at + n] += level * high * math.exp(-t * 45 / length / 10)

    for s in range(16):
        at = s * step
        if s in (0, 7, 10):
            kick(at, 0.9 if s == 0 else 0.75)
        if s in (4, 12):
            snare(at, 0.7)
        if s == 15:
            snare(at, 0.35)
        hat(at, 0.22 if s % 2 == 0 else 0.12, 0.25 if s == 14 else 0.05)
    return [_clip(v * 30000) for v in out]


def wav(frames):
    data = b"".join(struct.pack("<h", v) for v in frames)
    fmt = struct.pack("<HHIIHH", 1, 1, RATE, RATE * 2, 2, 16)
    body = b"WAVE" + b"fmt " + struct.pack("<I", len(fmt)) + fmt + b"data" + struct.pack("<I", len(data)) + data
    return b"RIFF" + struct.pack("<I", len(body)) + body


# SoundFont 2.04 (as tests/sf2_font_builder.h writes one): generator numbers.
INSTRUMENT, SAMPLE_ID, SAMPLE_MODES = 41, 53, 54
FILTER_FC, ATTACK, DECAY, SUSTAIN, RELEASE, ATTENUATION, COARSE = 8, 34, 36, 37, 38, 48, 51


def _chunk(tag, body):
    return tag + struct.pack("<I", len(body)) + body + (b"\0" if len(body) % 2 else b"")


def _list(kind, chunks):
    body = kind + b"".join(chunks)
    return b"LIST" + struct.pack("<I", len(body)) + body


def _name(text, width=20):
    return text.encode("ascii")[:width].ljust(width, b"\0")


def _cents(seconds):
    """A time generator's timecents."""
    return int(round(1200 * math.log2(seconds)))


def soundfont():
    """Two samples (a looped tone with a few harmonics, a short noise hit) and the patches over them."""
    period = 100  # 441 Hz at 44.1 kHz: its root key is A4 (69)
    tone = [_clip(9000 * (math.sin(2 * math.pi * n / period) + 0.5 * math.sin(4 * math.pi * n / period)
                          + 0.25 * math.sin(6 * math.pi * n / period))) for n in range(2000)]
    rng = random.Random(7)
    hit = [_clip(16000 * rng.uniform(-1, 1) * math.exp(-n / 900)) for n in range(6000)]
    samples = [("tone", tone, 1000, 2000, 69), ("hit", hit, 0, 0, 60)]
    instruments = [
        ("Tone", [[(SAMPLE_MODES, 1), (SAMPLE_ID, 0)]]),
        ("Hit", [[(SAMPLE_ID, 1)]]),
    ]
    # (name, program, bank, preset generators before the instrument)
    presets = [
        ("Piano Sketch", 0, 0, [(DECAY, _cents(1.2)), (SUSTAIN, 600), (RELEASE, _cents(0.4))], 0),
        ("Glass E.Piano", 4, 0, [(DECAY, _cents(2.0)), (SUSTAIN, 300), (COARSE, 12)], 0),
        ("Round Bass", 33, 0, [(COARSE, -24), (FILTER_FC, -2400), (RELEASE, _cents(0.2))], 0),
        ("Slow Strings", 48, 0, [(ATTACK, _cents(0.6)), (RELEASE, _cents(1.2)), (FILTER_FC, -1200)], 0),
        ("Square Lead", 80, 0, [(ATTENUATION, 30)], 0),
        ("Warm Pad", 89, 0, [(ATTACK, _cents(1.5)), (RELEASE, _cents(2.0)), (FILTER_FC, -3000)], 0),
        ("Noise Kit", 0, 128, [], 1),
    ]
    smpl, starts = b"", []
    frame = 0
    for _, frames, _, _, _ in samples:
        starts.append(frame)
        smpl += b"".join(struct.pack("<h", v) for v in frames) + b"\0\0" * 46
        frame += len(frames) + 46
    phdr = pbag = pgen = b""
    bag = gen = 0
    for name, program, bank, gens, instrument in presets:
        phdr += _name(name) + struct.pack("<HHHIII", program, bank, bag, 0, 0, 0)
        pbag += struct.pack("<HH", gen, 0)
        bag += 1
        for op, amount in gens + [(INSTRUMENT, instrument)]:
            pgen += struct.pack("<Hh", op, amount)
            gen += 1
    phdr += _name("EOP") + struct.pack("<HHHIII", 0, 0, bag, 0, 0, 0)
    pbag += struct.pack("<HH", gen, 0)
    pgen += struct.pack("<I", 0)
    inst = ibag = igen = b""
    bag = gen = 0
    for name, zones in instruments:
        inst += _name(name) + struct.pack("<H", bag)
        for zone in zones:
            ibag += struct.pack("<HH", gen, 0)
            bag += 1
            for op, amount in zone:
                igen += struct.pack("<Hh", op, amount)
                gen += 1
    inst += _name("EOI") + struct.pack("<H", bag)
    ibag += struct.pack("<HH", gen, 0)
    igen += struct.pack("<I", 0)
    shdr = b""
    for (name, frames, loop_start, loop_end, pitch), start in zip(samples, starts):
        shdr += _name(name) + struct.pack("<IIIIIBbHH", start, start + len(frames), start + loop_start, start + loop_end,
                                          RATE, pitch, 0, 0, 1)
    shdr += _name("EOS") + struct.pack("<IIIIIBbHH", 0, 0, 0, 0, 0, 0, 0, 0, 0)
    body = b"sfbk"
    body += _list(b"INFO", [_chunk(b"ifil", struct.pack("<HH", 2, 4)), _chunk(b"isng", _name("EMU8000", 8)),
                           _chunk(b"INAM", _name("Sketch", 10))])
    body += _list(b"sdta", [_chunk(b"smpl", smpl)])
    body += _list(b"pdta", [_chunk(b"phdr", phdr), _chunk(b"pbag", pbag), _chunk(b"pmod", b"\0" * 10),
                           _chunk(b"pgen", pgen), _chunk(b"inst", inst), _chunk(b"ibag", ibag),
                           _chunk(b"imod", b"\0" * 10), _chunk(b"igen", igen), _chunk(b"shdr", shdr)])
    return b"RIFF" + struct.pack("<I", len(body)) + body


def missing_project():
    """The first-run demo with its fourth track on a sample of the card's that is not there."""
    lines = DEMO.read_text(encoding="utf-8").splitlines()
    out = []
    for line in lines:
        if line.startswith("TRACK 3 "):
            line = f'TRACK 3 3 "sampler.empty" "sampler.empty" "Rain Loop" "{MISSING_SAMPLE}"'
        out.append(line)
    return "\n".join(out) + "\n"


def prepare(card_dir):
    app = pathlib.Path(card_dir) / "Apps" / "CardenzaSynth"
    for folder in ("Samples", "SoundFonts", "Projects"):
        (app / folder).mkdir(parents=True, exist_ok=True)
    (app / "Samples" / SAMPLE).write_bytes(wav(drum_loop()))
    (app / "SoundFonts" / FONT).write_bytes(soundfont())
    (app / "Projects" / f"{MISSING_PROJECT}.ccproj").write_text(missing_project(), encoding="utf-8")
