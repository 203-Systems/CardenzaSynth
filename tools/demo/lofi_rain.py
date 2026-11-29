#!/usr/bin/env python3
"""LOFI RAIN: a four-track lo-fi hip hop project for CardenzaSynth (project format 7).

T1 drums (808 kit, crushed and darkened), T2 bass (Juno Synth Bass II), T3 keys (DX7 E.PIANO 1,
strummed rootless 9th chords), T4 vibes (DX7 VIBE1 with dotted-eighth echoes). Every pattern is
four bars (64 sixteenths); each track's first pattern is the main groove, and the SONG arranges them
over 36 bars and loops.

It is the project a new device opens with (the first-run demo, AGENT.md Storage Rules): the firmware
carries its output, Applications/Synth/Demo/lofi-rain.ccproj, which this script writes byte for byte
(the random seed is fixed). Played on the board for 60 s without an underrun (2026-11-04).

usage: lofi_rain.py <out.ccproj>
       python3 tools/demo/lofi_rain.py Applications/Synth/Demo/lofi-rain.ccproj
"""
import random
import sys

random.seed(1979)

BPM = 82
SWING = 62          # 50 straight .. 75
STEPS = 64          # four bars of sixteenths
P16, P8, P4 = 24, 48, 96   # pulses


def note(n):
    """'C4' -> 60 (C4 = 60)."""
    names = {'C': 0, 'D': 2, 'E': 4, 'F': 5, 'G': 7, 'A': 9, 'B': 11}
    pitch = names[n[0]]
    rest = n[1:]
    if rest.startswith('#'):
        pitch += 1
        rest = rest[1:]
    elif rest.startswith('b'):
        pitch -= 1
        rest = rest[1:]
    return pitch + 12 * (int(rest) + 1)


class Pattern:
    def __init__(self, steps=STEPS):
        self.steps = steps
        self.notes = []  # (step, pitch, velocity, length pulses, microstep)

    def add(self, step, pitch, velocity, length, micro=0):
        assert 0 <= step < self.steps and 0 <= micro < 6
        velocity = max(1, min(127, int(velocity)))
        length = max(1, min(int(length), (256 - step) * P16 - micro * 4))
        if isinstance(pitch, str):
            pitch = note(pitch)
        # One note a pitch a step (the device refuses a project with two): the louder stays.
        for index, (s, p, v, l, m) in enumerate(self.notes):
            if s == step and p == pitch:
                if velocity > v:
                    self.notes[index] = (step, pitch, velocity, length, micro)
                return
        self.notes.append((step, pitch, velocity, length, micro))


# --- drums -----------------------------------------------------------------------------------
KICK, SNARE, HAT, OPEN, CLAP, TOM, COWBELL, SHAKER = 36, 38, 42, 46, 39, 43, 56, 70


def hats(p, bars, open_last=True, soft=1.0):
    for bar in range(bars):
        for i in range(0, 16, 2):
            step = bar * 16 + i
            if open_last and bar == bars - 1 and i == 14:
                continue
            accent = 74 if i % 4 == 0 else 54
            p.add(step, HAT, (accent + random.randint(-6, 6)) * soft, P16)
        # a few ghost sixteenths, swung by the sequencer
        for i in (3, 11) if bar % 2 else (7, 15):
            p.add(bar * 16 + i, HAT, (34 + random.randint(-4, 4)) * soft, P16)
    if open_last:
        p.add((bars - 1) * 16 + 14, OPEN, 58 * soft, 2 * P16)


def drums_main(fill=False):
    p = Pattern()
    kicks = [(0, 0, 118), (10, 0, 108)], [(0, 0, 118), (7, 0, 82), (10, 0, 110)], \
            [(0, 0, 118), (3, 0, 78), (10, 0, 108)], [(0, 0, 118), (10, 0, 106), (13, 0, 80)]
    for bar, hits in enumerate(kicks):
        for step, micro, vel in hits:
            p.add(bar * 16 + step, KICK, vel + random.randint(-3, 3), 2 * P16, micro)
    for bar in range(4):
        # backbeat laid back by a microstep (a sixth of a sixteenth)
        p.add(bar * 16 + 4, SNARE, 102 + random.randint(-4, 4), 2 * P16, 1)
        if not (fill and bar == 3):
            p.add(bar * 16 + 12, SNARE, 106 + random.randint(-4, 4), 2 * P16, 1)
    p.add(1 * 16 + 15, SNARE, 38, P16)   # ghost notes
    p.add(2 * 16 + 7, SNARE, 34, P16)
    p.add(3 * 16 + 15, SNARE, 40, P16)
    if fill:
        for step, vel, micro in ((12, 96, 1), (13, 52, 0), (14, 84, 0), (15, 110, 0)):
            p.add(3 * 16 + step, SNARE, vel, P16, micro)
        p.add(3 * 16 + 14, TOM, 70, 2 * P16)
    hats(p, 4, open_last=not fill)
    return p


def drums_intro():
    p = Pattern()
    hats(p, 4, open_last=True, soft=0.75)
    for bar in range(4):
        p.add(bar * 16 + 12, CLAP, 46, 2 * P16, 1)   # a soft rim-like clap
    for step in range(1, 64, 2):
        if random.random() < 0.5:
            p.add(step, SHAKER, 22 + random.randint(0, 8), P16)
    return p


def drums_outro():
    p = Pattern()
    for bar in range(4):
        p.add(bar * 16 + 0, KICK, 104, 2 * P16)
        p.add(bar * 16 + 12, SNARE, 88, 2 * P16, 1)
        for i in (0, 4, 8, 12):
            p.add(bar * 16 + i + 2, HAT, 44, P16)
    return p


# --- harmony ---------------------------------------------------------------------------------
# Rootless voicings around middle C (the bass has the roots).
CHORDS_A = [['A3', 'C4', 'E4', 'G4'],      # Fmaj9
            ['G3', 'B3', 'D4', 'F#4'],     # Em9
            ['F3', 'A3', 'C4', 'E4'],      # Dm9
            ['E3', 'G3', 'B3', 'D4']]      # Cmaj9
CHORDS_B = [['F3', 'A3', 'C4', 'E4'],      # Dm9
            ['F3', 'A3', 'B3', 'E4'],      # G13
            ['E3', 'G3', 'B3', 'D4'],      # Cmaj9
            ['G3', 'B3', 'C#4', 'F4']]     # A7(b9 b13)
ROOTS_A = ['F2', 'E2', 'D2', 'C2']
ROOTS_B = ['D2', 'G1', 'C2', 'A1']


def keys(chords, restrike=True, soft=1.0):
    p = Pattern()
    for bar, chord in enumerate(chords):
        base = bar * 16
        again = restrike and bar % 2 == 1
        for index, pitch in enumerate(chord):   # strummed upwards, a microstep a note
            vel = (72 + 4 * index + random.randint(-3, 3)) * soft
            # let go before a restrike of the same notes, or its note-off would end the new one
            p.add(base, pitch, vel, (10 if again else 13) * P16, index)
        if again:
            for index, pitch in enumerate(chord[1:]):
                p.add(base + 11, pitch, (56 + random.randint(-3, 3)) * soft, 4 * P16, index)
    return p


def bass(roots, next_roots):
    p = Pattern()
    for bar, root in enumerate(roots):
        base = bar * 16
        r = note(root)
        nxt = note(next_roots[(bar + 1) % 4])
        p.add(base, r, 104, 9 * P16)
        if bar == 3:
            p.add(base + 7, r - 5, 70, 2 * P16, 1)       # the fifth below, lazily
        p.add(base + 10, r, 84, 3 * P16)
        # a pickup into the next root: a step above it, or its octave
        lead_in = nxt + (2 if nxt <= r else -1)
        p.add(base + 14, lead_in, 76, 2 * P16)
    return p


# --- melody ----------------------------------------------------------------------------------
def melody(lines):
    p = Pattern()
    for step, pitch, length, vel in lines:
        micro = 1 if random.random() < 0.3 else 0
        p.add(step, pitch, vel + random.randint(-4, 4), length * P16, micro)
    return p


MELODY_A = [(2, 'E5', 2, 80), (4, 'G5', 3, 86), (8, 'A5', 4, 90), (13, 'G5', 2, 76),
            (16, 'E5', 6, 84), (24, 'D5', 2, 74), (26, 'B4', 4, 78),
            (34, 'A4', 2, 72), (36, 'C5', 2, 80), (38, 'D5', 4, 86), (44, 'E5', 2, 80), (46, 'D5', 2, 72),
            (48, 'C5', 8, 84), (58, 'G4', 2, 70), (60, 'B4', 4, 78)]
MELODY_A2 = [(0, 'C6', 3, 88), (4, 'B5', 2, 80), (6, 'A5', 4, 84), (12, 'G5', 4, 78),
             (16, 'F#5', 2, 76), (18, 'E5', 4, 84), (24, 'B4', 2, 70), (26, 'D5', 6, 80),
             (36, 'F5', 2, 78), (38, 'E5', 2, 76), (40, 'D5', 2, 74), (42, 'C5', 2, 72), (44, 'A4', 4, 76),
             (48, 'B4', 2, 72), (50, 'C5', 2, 76), (52, 'D5', 2, 80), (54, 'E5', 10, 86)]
MELODY_B = [(0, 'A5', 4, 88), (4, 'G5', 2, 78), (6, 'F5', 2, 76), (8, 'E5', 4, 84), (12, 'D5', 4, 78),
            (18, 'B4', 2, 72), (20, 'D5', 2, 78), (22, 'E5', 6, 86), (28, 'F5', 2, 76), (30, 'E5', 2, 72),
            (32, 'D5', 4, 82), (36, 'B4', 2, 74), (38, 'G4', 6, 78), (44, 'A4', 2, 70), (46, 'B4', 2, 74),
            (48, 'C#5', 4, 84), (52, 'E5', 2, 78), (54, 'G5', 4, 86), (58, 'F5', 6, 80)]


# --- the project -----------------------------------------------------------------------------
def build():
    tracks = [
        # kind 4 drums, 1 DX7, 2 Juno
        dict(kind=4, preset='drums.808', name='808 Kit', level=58,
             params={'kick.level': 124, 'snare.level': 96, 'closed_hat.level': 66, 'open_hat.level': 58, 'clap.level': 70,
                     'tom.level': 78, 'cowbell.level': 40, 'maraca.level': 60, 'master.level': 100,
                     'fx.drive': 22, 'fx.crush': 46, 'fx.filter': 42, 'fx.resonance': 18, 'fx.chorus': 0, 'fx.delay': 0, 'fx.reverb': 14},
             patterns=[drums_main(), drums_main(fill=True), drums_intro(), drums_outro()], active=0),
        dict(kind=2, preset='juno.a55', name='Synth Bass II', level=56,
             params={'fx.drive': 26, 'fx.crush': 0, 'fx.filter': 50, 'fx.resonance': 14, 'fx.chorus': 0, 'fx.delay': 0, 'fx.reverb': 0},
             patterns=[bass(ROOTS_A, ROOTS_A), bass(ROOTS_B, ROOTS_B)], active=0),
        dict(kind=1, preset='dx7.rom1a.11', name='E.PIANO 1', level=44,
             params={'fx.drive': 12, 'fx.crush': 20, 'fx.filter': 52, 'fx.resonance': 16, 'fx.chorus': 1, 'fx.delay': 14, 'fx.reverb': 42},
             patterns=[keys(CHORDS_A), keys(CHORDS_B), keys(CHORDS_A, restrike=False, soft=0.82)], active=0),
        dict(kind=1, preset='dx7.rom1a.21', name='VIBE1', level=46,
             params={'fx.drive': 0, 'fx.crush': 12, 'fx.filter': 58, 'fx.resonance': 16, 'fx.chorus': 0, 'fx.delay': 46, 'fx.reverb': 52},
             patterns=[melody(MELODY_A), melody(MELODY_B), melody(MELODY_A2)], active=0),
    ]
    # SONG: (drums, bass, keys, vibes) patterns, -1 silent; four bars a row.
    song = [(2, -1, 2, -1),   # intro: hats, soft keys
            (0, 0, 0, -1),    # A
            (1, 0, 0, 0),     # A with the melody, a fill at the end
            (0, 1, 1, 1),     # B
            (1, 1, 1, 1),     # B, fill
            (2, -1, 0, 2),    # break: keys and the answering melody
            (0, 0, 0, 0),     # A
            (1, 0, 0, 2),     # A, the answer, fill
            (3, 0, 2, -1)]    # outro
    # master bus: delay 1/8D, warm reverb, glue, darker top, tape
    master_fx = [7, 50, 52, 88, 82, 74, 40, 84, 44, 66, 50, 52]
    return tracks, song, master_fx


def write(path):
    tracks, song, master_fx = build()
    out = []
    out.append('CARDENZA_PROJECT 7')
    out.append('BUILD CardenzaSynth 1')
    out.append('UI 0 0 0 0 0 15')          # T1 shown, octave 0, C major, piano layout, LEDs full
    out.append('MASTER 100')
    for i, t in enumerate(tracks):
        out.append(f'MIX {i} {t["level"]} 0 0')
    out.append('SYSTEM 180')
    out.append('FX 12 ' + ' '.join(str(v) for v in master_fx))
    out.append('KEYS 0 110')
    for i in range(4):
        out.append(f'PLAYFX {i} 0 0 0 3 1 50 0')
    for i, t in enumerate(tracks):
        out.append(f'TRACK {i} {t["kind"]} "{t["preset"]}" "{t["preset"]}" "{t["name"]}" ""')
        out.append(f'PARAM {len(t["params"])}')
        for key in sorted(t['params']):
            out.append(f'"{key}" {t["params"][key]}')
    out.append(f'SEQ {BPM} {SWING}')
    for t in tracks:
        patterns = t['patterns']
        out.append(f'T {len(patterns)} {t["active"]} 100 {P16} 1 0 ' + ' '.join(str(p.steps) for p in patterns))
        lines = []
        for index, p in enumerate(patterns):
            per_step = {}
            for step, pitch, vel, length, micro in sorted(p.notes):
                per_step[step] = per_step.get(step, 0) + 1
                assert per_step[step] <= 8, 'eight notes a step at most'
                lines.append(f'{index} {step} {pitch} {vel} {length} {micro}')
        out.append(f'NOTES {len(lines)}')
        out.extend(lines)
    out.append(f'SONG {len(song)} 1')
    for row in song:
        out.append('R ' + ' '.join(str(p) for p in row) + ' 4')
    out.append('END')
    with open(path, 'w') as f:
        f.write('\n'.join(out) + '\n')
    bars = 4 * len(song)
    print(f'{path}: {bars} bars, {bars * 4 * 60 / BPM:.0f} s at {BPM} BPM, '
          f'{sum(len(p.notes) for t in tracks for p in t["patterns"])} notes')


if __name__ == '__main__':
    write(sys.argv[1])
