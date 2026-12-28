# App storage protocol (version 2)

Date: 2026-11-05, the folder moved 2026-11-23. CardenzaSynth keeps everything it stores on the SD
card, under `/Apps/CardenzaSynth` (its folder in CardenzaHAL's card layout, the same for every
firmware), in the layout the 0.1.0 release wrote: settings, projects, presets, samples, the working
state and the log. The SD card is the only persistent store of ours: nothing of ours is kept in
internal flash (the board's own settings, volume, key lights and screen, are CardenzaHAL's: section 5).
Without a card at the start the device runs, says so, and saves nothing until it restarts with one
(section 3). Firmware up to 0.2.2 kept the same files at `/CardenzaSynth`: they move at the start
(section 8).

This reference defines paths, formats, ownership and compatibility. Code: `OS/Storage/` (API),
`OS/System/` (lifecycle, the log), `Devices/Device.h` (`Device::Storage`, the low-level card).

## 1. Layout on the SD card

```text
<card>/Apps/CardenzaSynth/
  Settings/
    system.cfg                 device settings and the storage protocol version (the OS's)
    synth.cfg                  the groovebox's settings (SELECT, rec.gain)
  Projects/
    <name>.ccproj              projects (LOFI RAIN.ccproj: the demo, copied there at the first start)
  Presets/
    DX7/user.ccpreset          the user preset bank of each engine
    Juno/user.ccpreset
    Sampler/user.ccpreset
    Drums/user.ccpreset
    Plaits/user.ccpreset       (MACRO on screen)
    Vocal/user.ccpreset
    Wave/user.ccpreset
    Chop/user.ccpreset
    SoundFont/user.ccpreset
  Samples/
    <name>.wav                 samples, referenced by file name; any app may use them
  SoundFonts/
    <name>.sf2                 SoundFont files of the SoundFont engine, referenced by file name (put there by the user)
  Voices/
    <name>.vocal               the Vocal engine's voice packs: only read, put there by the user
  Session/
    autosave.ccproj            the working state (the autosave), in the project format
    autosave.txt               its generation, name, unsaved mark and the missing files seen
    restoring.txt              starts begun with the autosave and not finished (while one runs)
    take-<track>.wav           a sample recording in progress or not saved yet
  Logs/
    log.txt                    the console log while sys.log is on (log.1.txt: the one before)
  Apps/<Author>/<Name>/        any other app, created when it first needs it
    Settings/app.cfg
    Projects/ Presets/ Session/ and folders of its own
```

- `<card>` is `/sdcard` on the device, `<working directory>/sdcard` in the simulator (the desktop
  simulator starts in its executable's folder) and `/sdcard` (IndexedDB) in the browser simulator.
- `Apps/CardenzaSynth` is this firmware's folder in CardenzaHAL's card layout (its `docs/SD-CARD.md`,
  `storage/app_dir.h`): every firmware on the HAL keeps its files in `<card>/Apps/<AppName>/`, the 203
  Launcher its own in `<card>/Launcher/`. The name is `CONFIG_CARDENZA_HAL_APP_NAME`
  (`sdkconfig.defaults`); the device facade gives it as `Device::Storage::AppPath()`.
- The built-in groovebox's app id is `Cardenza/Synth`, the primary app: its `AppFolder` is the product
  root itself, with `Settings/synth.cfg` as its settings file. The id is not a disk path.
- Other apps use `Apps/<Author>/<Name>/`; both id parts are 1–24 characters of `A–Z a–z 0–9 _ -`. A
  card with only the groovebox has no `Apps/` folder.
- Ownership: only the OS writes `Settings/system.cfg` and `Logs/`. An app writes its own settings and
  folders, and `Samples/`, which every app shares: renaming or deleting a sample affects every project
  that names it.
- FAT long file names are required (`CardenzaSynth`, `.ccproj`, `.ccpreset`, `.bak` / `.tmp` files).
- Nothing else of ours goes at the card's root.
  File names the user sees stay ASCII.

## 2. File formats

| Content | Format | Compatibility |
|---|---|---|
| `Settings/*.cfg` | ASCII text, `key=value` lines | Unknown keys survive a read / write cycle |
| `Projects/*.ccproj`, `Session/autosave.ccproj` | Text beginning with `CARDENZA_PROJECT 8` | Reads v1–v8; writes v8 (since 0.2.2-beta.1; v7 before) |
| `Projects/*.ccx`, `Session/autosave.ccx` | Text beginning with `CARDENZA_ENGINES 1` (the engine file: tracks of engines past the 0.1.0 four) | Optional; read only beside its `.ccproj` |
| `Session/autosave.txt`, `Session/restoring.txt` | `key=value` lines | Written whole by the groovebox; other keys are not kept |
| `Presets/<engine>/user.ccpreset` | Text beginning with `CARDENZA_PRESETS 1 "<engine-id>"` | Preset format 1 |
| `Samples/*.wav`, `Session/take-*.wav` | Mono PCM16 WAV | File names and project references stay valid |
| `SoundFonts/*.sf2` | SoundFont 2 (`RIFF` / `sfbk`, version 2.x, 16-bit samples; `Library/Synth/Audio/SoundFont/Sf2File.h`) | Read only; the firmware never writes one. A file of any size: a track reads one patch of it into memory |
| `Voices/*.vocal` | Binary, beginning with `NPVOCAL\0`, format 2 (the NullPerator tracker's packs converted from Famicaloid; `Library/Synth/Core/Engines/Vocal/VocalPack.h`) | Only read; up to 128 KB; a file that fails its checks is refused |
| `Logs/log*.txt` | Text, one line per console line | Read by people |

Storage protocol 2 describes the layout and how settings are kept; it does not version the project,
preset or WAV formats. Project format 6 added the keyboard and each track's chord and arpeggiator;
format 7 gives every pattern its own length (up to 256 steps). Version 5 was only written by
unreleased development builds (its `PLAY` line is skipped). Format 8 adds HITS (a note fired 1–4
times in its step): each `T` line gains the track's new-note hits after its new-note length, and every
note line a seventh number, the note's hits. It is written since 0.2.2-beta.1, the one format bump
of the first test build after it (`kProjectWriteVersion`; 0.2.1 and 0.2.2 wrote format 7, without
hits, and already read format 8). Older formats read as one hit per note. The 0.1.0 release reads
formats 1–6, 0.2.0 formats 1–7, 0.2.1 and later formats 1–8: a project saved by this firmware is
format 8.

Within a format the `FX` line grows without a new version: it starts with its count of values, and
every reader since 0.1.0 reads them all and keeps only the ones it knows. Its first 12 values are the
master effects (`fx::MasterParam`); since 2026-12 the four track pans follow them (0 left, 64 centre,
128 right; `kFxLinePanIndex`), so 0.2.1 and 0.2.2 open such a project with every track centred (and
save it without the pans), and a file without them loads centred here. A value added later goes after
the pans.

**The engine file** (`<name>.ccx` beside `<name>.ccproj`, `Session/autosave.ccx` beside the autosave;
2026-12): engines older firmware does not have (engine kinds past 4: 5 MACRO, 6 VOCAL, 7 WAVE, 8 CHOP, 9
SFONT as they come; this firmware has 5 MACRO, the `Plaits` engine, 8 CHOP and 9 SFONT). The `.ccproj` never names such a kind (older readers refuse a project with an
engine they do not know): its `TRACK` line holds a fallback every reader since 0.2.1 opens — a chop's
file on the sampler (`sampler.empty`, the whole file a key a pitch), any other engine a HERA pad
(`juno.a11`: a WAVE or MACRO track's, a SoundFont track's too: its `.sf2` is no sample a sampler could
play, so the `.ccproj` has no file for it) — with the sound's name and no parameters. The engine file holds
the track as it is (a SoundFont track's `<sample>` is its file in `SoundFonts/`, its preset the patch
`sf.<bank>.<program>` with the numbers the file gives it, `sf.none` for none, and its `PARAM` lines what the
track adds to the patch, `tone.cutoff`, `tone.reso`, `env.attack`, `env.release`, `tune.coarse`,
`tune.fine`, `amp.level`, `amp.velocity`, and its effects; nothing of the file is copied, and a file changed
on a computer plays as it is then):

```text
CARDENZA_ENGINES 1
TRACK <track> <kind> "<base preset>" "<preset>" "<name>" "<sample>" <hash>
PARAM <n>
"<id>" <value>
...
END
```

`<hash>` is the FNV-1a of what that track's fallback in the `.ccproj` is: `<track> <kind> "<base preset>"
"<preset>" "<name>" "<sample>"` (quoted as in the file), not its parameters, which older firmware writes
its own way (0.2.2 saves the fallback sampler with all its parameters, in format 7). A reader takes an
entry only while the `.ccproj` still holds that fallback: a project older firmware only opened and saved
keeps its new-engine tracks, one where it put another sound, file or engine on the track keeps that
(a parameter changed on the fallback sound itself is overridden by the engine file), and a project saved as
another name by older firmware has no engine file (its fallbacks play). An entry of an engine the
reader does not know stays the fallback it came with and is written back unchanged while that
track is unchanged. A project without such tracks has no engine file (a stale one is removed when it
is saved); RENAME moves it along. The demo in the image never has one.

A vocal track (kind 6) names its voice pack in its entry's `"<sample>"` field (the file name in
`Voices/`; empty for the built-in voice), never on a `.ccproj` `TRACK` line: its fallback is the HERA pad
with no file, so an older firmware never takes a pack for a sample. Its own word and its lyric are
parameters of the entry (`"voice.word"`, `"lyric.01"`..`"lyric.16"`, -1 an empty place). The word a
step sings is a note of the step in the `.ccproj`'s patterns (a word key: MIDI note 0..2, the word =
note × 127 + velocity − 1); an older firmware plays the patterns on the HERA pad, where note 0 (the
first 127 words of a pack) is no note, and notes 1 and 2 (words past the 127th, packs that big only)
are a pad at 9 Hz. A project whose pack is not in `Voices/` does not load; the autosave does, with the
built-in voice until the card with the pack is back.

### Settings syntax

```text
# Cardenza settings: Cardenza/Synth (storage protocol 2)
# key=value per line; unknown keys are kept
keys.select=1
```

- One `key=value` per line. Lines starting with `#` after optional spaces are comments. Spaces around
  the key and the value are ignored; CRLF line ends are accepted.
- Keys are 1–48 characters of `a–z 0–9 _ .` and start with a letter or digit. Use dotted groups such
  as `keys.scale`, `arp.rate` and `sys.volume`.
- Values are at most 200 printable ASCII characters, without leading or trailing spaces. Numbers are
  decimal integers. Booleans are written as `1` or `0`; reading also accepts `true/false`, `on/off`
  and `yes/no`. Enumeration indices are only ever appended to.
- Malformed lines are skipped. A repeated key keeps its first position and its last value. A value
  that is not a number or is out of range reads as the caller's default. Unknown keys are written back
  unchanged, so a newer and an older firmware can share a card.
- A settings file is at most 16 KB and 256 keys (`kMaxSettingsEntries`: later new keys are ignored).
  A file over 16 KB is not settings this code wrote: it is neither read nor replaced (the changes stay
  in RAM until a restart, the log says so once) and it is no card error. `Settings/system.cfg` holds
  `protocol=2`.

### File replacement

`WriteFileAtomic` writes and closes `<file>.tmp`, moves an existing file to `<file>.bak` (FAT cannot
rename over a file), renames the temporary file into place and removes the backup. Readers use
`<file>.bak` when an interrupted replacement left the file itself missing. Projects, preset banks
and the autosave are replaced the same way. Callers check the result: this keeps a file from being
cut short in place; it cannot save a failing card or a write cut off inside the card.

What each kind of file does after a power cut in the middle of a replacement:

- A project (`.ccproj`) and its engine file (`.ccx`) are written as a pair: both temporary files
  first (`.ccx.tmp`, then `.ccproj.tmp`), then the project moves into place, then the engine file
  (each through its `.bak`), then the backups go. A reader takes the project from `.ccproj`, or from
  `.ccproj.bak` when the file is missing or does not read; it takes each engine track from the first of
  `.ccx`, `.ccx.tmp`, `.ccx.bak` whose entry for that track matches the project's fallback (the hash
  below), so a cut anywhere leaves the old pair or the new one, never a project with another one's
  engine tracks.
- A sample (`Samples/*.wav`): a `.wav.bak` without its file is put back as the file when the sample is
  read or written again; beside its file it is what a finished replacement left, and goes.
- A user preset bank: read entry by entry (the table of the groovebox's files, below); a bank some entries of which were left
  out is kept once as `user.ccpreset.old` beside the new one when a save rewrites it.
- A rename that only changes a project name's case goes through `<new>.ccproj.ren` (FAT ignores case);
  listing the projects puts a `.ren` left by a power cut back under its name. A rename moves the
  engine file too, or puts the project back under its old name.

## 3. The card, and a start without one

The system looks for the card once, as it starts (`os::system::Begin` calls
`os::storage::DecideCardAtStart` before any app is set up).

- **No card at the start**: the whole run makes no card operation, until the device restarts.
  Nothing probes for a card (no `Device::Storage::Mount`), `CardPresent()` and `CardMounted()` are
  false, the file helpers refuse every path on the card, no log is written and nothing is saved; a
  card put in meanwhile changes nothing. Settings start from their defaults and are kept in RAM for
  the run; changing them works as usual. The groovebox opens a notice after its boot animation, `NO
  SD CARD` / `NOTHING WILL BE SAVED`, which ENTER or ESC closes. Saving a project says `NO SD CARD`;
  the project list is empty; the guide does not start (`GE0 card`).
- **A card at the start**: everything below. The card may still go and come back during the run: a
  failed file operation (the file closed) calls `ReportCardIoError`, and when the card no longer
  answers the device counts it as missing (a card that answers, a full one say, stays mounted).
  `CardPresent()` mounts it again on demand; the device probes a missing card at most every five
  seconds, and only when something waits for it (settings or the autosave to write, a sample to load).

## 4. Settings persistence

Settings live in RAM (`os::storage::Settings`): the values read from the card plus the edits made
since. A change marks its store dirty. The system writes dirty settings one second after the last
change, when an app is suspended and on an orderly shutdown; apps leave that to the system.

`Flush()` reads the card file again, applies only this device's edits (removals included) and writes
the result: keys nobody changed here keep what the card has, after a card swap or an edit on a
computer too. When the read fails (no card, an unreadable or oversized file, a folder in its place),
nothing is written, the edits stay dirty and `Flush()` is false; the system tries again five seconds
later. When the card is mounted again after it was out, the stores are refreshed from it
(`RefreshAllSettingsFromCard`, which keeps the edits) and the device settings apply what it holds.
Settings not written are lost when the power goes. `Load()` and `ReloadAllSettings()` discard
pending edits: for tests, not for a card coming back.

## 5. Device settings

`Settings/system.cfg`, owned by the OS:

| Key | Meaning |
|---|---|
| `protocol` | storage protocol version of the card: 2 |
| `sys.log` | `1` writes the console log to `Logs/` (OS/System/Log.h), `0` stops it; default 1 |
| `sys.theme` | the screen's colors: `dark` (light on black, the default), `light` (ink on white paper) or `retro` (a backlit green LCD), in any case; any other value reads as `dark` |
| `sys.output` | what the output carries, on the 3.5 mm jack and in USB recording alike: `stereo` (the default) or `mono` (the mean of the two sides on both, for a mono cable or one earbud), in any case; any other value reads as `stereo` |
| `sys.link` | playing in step with devices nearby (SETUP LINK): `on` or `off` (the default) |
| `sys.link.play` | whose PLAY and STOP are while devices are linked: `shared` (the default, everyone's) or `own` (this device's alone, its start on the shared bar line) |
| `boot.app` | last non-system app; started at boot when it is still registered |

The log and the theme are device settings: the OS reads them at boot (the theme is applied by the
app that draws, from `os::storage::ScreenTheme`, before each frame) and every app changes them only
through `os::storage::SetLogEnabled / SetScreenTheme`. Projects never carry them.

The output volume, the key lights' master level and the screen's backlight are not here: they are
the board's settings (since 2026-11-23), CardenzaHAL's, one value for every firmware on the board,
changed in its HOME menu and over USB (`203cli board settings`) and kept in the board's flash by the
HAL. Since 2026-12-01 the volume is a level, 0–127, of CardenzaHAL's table (each level one step of the
codec: 1 is −78 dB, the quietest heard; 1 dB a level to 31, −48 dB; then 0.5 dB a level to 127, 0 dB;
the default 43 is −42 dB); until then it was 0–100 on a curve, −60 (1 − v/100)^1.5 dB, which the HAL
still writes beside the level for older firmware. The groovebox's volume keys and its MIX master
change that value (`os::storage::SetOutputVolume` →
`Device::Audio::SetOutputVolume`). The `sys.volume`, `sys.volume.rev`, `sys.led` and `sys.screen`
that firmware up to 0.2.2 wrote here are left in the file, unread (an older firmware on the same card
still reads them).

### The log

`Logs/` belongs to the OS. The device keeps everything the firmware prints (its console) in a small
ring that outlives a crash reset (`Device::Log`, RTC memory on the device), including the crash
itself: reason, task and backtrace as `!!!` lines. While `sys.log` is on and the card is mounted, the
system appends what is new to `Logs/log.txt` every five seconds (every second when the ring is half
full), once at boot right after the settings are read, and before an app switch or shutdown; on the
device the append runs on its background task (`Device::Background`), never while a sample plays from
the card (`SetCardStreaming`). Past 512 KB the file becomes `log.1.txt`, replacing the one before. A
line starts with the seconds since boot; every start begins with `==== <app> <version> (elf <hash>)
started`. There is no heap buffer for it, and a failed write loses only that text. Nothing is written while
nothing is printed, and the firmware's periodic reports print only when they have news (otherwise every
five minutes), so an idle device leaves the card alone. A run without a
card writes no log: the ring keeps the newest lines. Users send these two files when something went
wrong.

## 6. App lifecycle and the working state

- One app runs at a time. `os::system::SwitchApplication(id)` switches between frames: the running
  app's `Suspend()` is called, every settings store is flushed, the app is destroyed (so the next app
  gets the whole heap), then the new app is constructed and `Setup()` runs. Keys held during the
  switch are not delivered to the new app (neither press nor release).
- `Setup()` is the resume point: an app keeps its working state in its `Session/` folder and restores
  it there. There is no warning before a power cut, so an app that wants to survive one writes that
  state as it changes, not only in `Suspend()`.
- Boot starts `boot.app` when it is registered and not a system app, else `Cardenza/Synth`.
- The HOME side button belongs to the running app.
- An app that reads the card in real time (a sample played from its file) says so with
  `SetCardStreaming`: what writes only to keep a record (the log, the autosave) waits meanwhile.

## 7. The groovebox (`Cardenza/Synth`)

| What | Where |
|---|---|
| projects `<name>.ccproj` | `Projects/` |
| user preset banks `user.ccpreset` | `Presets/{DX7,Juno,Sampler,Drums,Plaits,Wave,Chop,SoundFont}/` (a SoundFont user preset keeps the patch's bank and program and the TONE values, not the file). Read entry by entry: a parameter this firmware does not have is left out and a value past its range clamped (a bank a newer firmware wrote), an entry that cannot be used (its base sound gone, a bad name) is left out and the rest read; the first save after that keeps the bank as it was in `user.ccpreset.old` |
| samples (WAV) | `Samples/` |
| SoundFont files (`.sf2`) for SoundFont tracks | `SoundFonts/` (created with the layout, filled by the user; listed and opened with `synth::ListSoundFonts`, `synth::OpenSoundFont`, the folder from `synth::storage::SoundFontDirectory`) |
| app preferences (SELECT, the recording gain `rec.gain`: 0-24 dB, default 12, applied by the device as the microphone is read) | `Settings/synth.cfg` |
| working state (autosave) | `Session/autosave.ccproj` and `autosave.txt` |
| sample take | `Session/take-<track>.wav`: a sample recording in progress or not saved yet; removed when it is saved or discarded |
| volume, key LEDs, screen | `Settings/system.cfg` (device settings) |

App settings keys: `keys.select` (0 ONE, 1 MULTI: the ROLL selection mode), a preference restored at
start and written a second after a change and on suspend. Older firmware also kept the keyboard
(`keys.layout`, `keys.scale`, `keys.root`, `keys.octave`, `keys.lock`, `keys.velocity`) and one
global chord and arpeggiator (`keys.chord`, `keys.voicing`, `arp.*`) here: the keyboard values are
still read at start (they only matter until a session or project brings its own) and nothing writes
them any more; the old chord and arp keys are ignored and kept.

Projects keep the project: engines and sounds, samples and SoundFont files by file name, patterns and song, tempo and
swing, mixer levels / pans / mute / solo, the master effects and the play settings: the keyboard (the UI
line's octave, root, scale and layout, and a `KEYS` line with scale lock and velocity) and each
track's chord and arpeggiator (one `PLAYFX` line per track). Loading a format 6 or 7 project applies
them; older files have none and leave the current ones in place; NEW starts from the defaults. The UI
line's LED brightness, `MASTER` and `SYSTEM` (backlight) are device settings: still written, ignored
when a project loads. Named projects are only written by SAVE.

**Missing files.** A named project whose sample (a sampler's or a chop's) or SoundFont file is not on
the card does not load: the MISSING FILES notice lists each by track, and nothing changes. At the
start the autosave restores everything else and shows the same list after the boot animation; ENTER or
ESC closes it. The start shows a set of missing files once: closing the notice records the set as seen
(`missing.seen=<key>` in `autosave.txt`, a hash of each track and file name; never in the project), and
a start with the same files still missing shows no notice, one with another set shows it again. The
tracks keep the names, so saving (the autosave too) keeps them and each track's sound, until the file
comes back (a card mounted again) or the track gets another file or engine.

**Autosave.** The groovebox keeps its working state on the card, so the power can go at any moment.
There is one autosave: `autosave.ccproj` is the whole project in the project format (sounds keep only
what differs from their preset), `autosave.txt` says its generation, name and whether it was unsaved
(and `missing.seen`, the missing files whose notice was seen). The project is written first, each file
replaced atomically, so a cut between them leaves the new project under the name of the one before.

- When: after a key, once the keys have rested 1.5 s with none held, playing or not; it is written on
  the device's background task, so the music and the screen do not wait for the card. While keys keep
  coming, or a sample plays from the card, it waits 60 s at most from the first change it does not
  have. A key that changed nothing writes nothing (the written state is compared first), and nothing
  is written while nothing changes. A SoundFont patch read in the background that did not load puts
  the track's sound before it back and makes the autosave due again, as a key does. `Suspend()`
  writes it right away; so do the guide before it starts, room for a load or NEW (below), and the
  browser page when it is hidden.
- When it fails: the screen says `AUTOSAVE FAILED: SD CARD ERROR` (or `NO SD CARD` when the card is
  out) once, the card is asked whether it still answers (`ReportCardIoError`), and the write is tried
  again two seconds later, then every 30 seconds after three failures in a row. A failure does not
  start the wait over: the changes are due 60 s after the first of them, however many writes failed.
  A card that went out is looked for while the changes wait, when nothing plays.
- At the start `Setup()` restores it, with its name and unsaved state. `restoring.txt` counts the
  starts begun with it and not finished: at 3 it is not restored and the count goes, so an autosave
  cannot keep crashing the start. An autosave that is not restored (that one, or one that does not
  read) is never lost: it moves to `Projects/RECOVERED <n>.ccproj` (the first free number, with its
  engine file), the start is a clean one and the screen says `AUTOSAVE NOT OPENED`, `KEPT AS
  RECOVERED <n>` (the log `Groove: autosave not restored (...): kept as project RECOVERED <n>`). A
  sample or SoundFont file it names that is not there is kept as a name (MISSING FILES, above) and
  loaded when the card is mounted again. Of a sound a newer firmware wrote, a parameter this one does
  not have is left out and a value past its range is clamped, the rest comes back; a sound this
  firmware cannot take at all starts from the engine's first preset.
- Room: two projects do not always fit in RAM side by side. A load or NEW that does not fit first
  writes the autosave and lets go of the current patterns, and brings them back from it when it still
  fails (patterns that do not come back are kept as `Projects/RECOVERED <n>`, `PATTERNS NOT BACK` on
  the screen, before the next autosave could write over them); without a card (or during a lesson) it
  says `NO MEMORY` instead.
- The guide (a lesson page driving the device, Applications/Synth/GrooveAppGuide.cpp) writes it before it starts,
  writes nothing while its practice project runs, and restores it when it ends. Without a card the
  guide does not start.
- Without a card at the start there is no autosave: nothing is restored and nothing written.

**First start.** A start that finds nothing of the groovebox opens the demo project LOFI RAIN instead
of an empty one (the user, 2026-11-29), so that PLAY plays music on a new device: a run without a card,
or a card whose app folder (after an older firmware's folder moved into it, section 8) holds no file
in `Session/`, no `Settings/synth.cfg`, no file in `Projects/` and none below `Presets/`. It is checked
only when no autosave was restored; `Settings/system.cfg` and `Logs/` do not count (the system writes
them before the app starts), and a card that was there at the start but does not answer is not a first
start. The demo is a format 7 project kept read-only in the firmware image, never in internal flash.
With a card it is first written to `Projects/LOFI RAIN.ccproj` (atomically, and never over a file of
that name), so FILES lists it and the next start is not a first one; then the autosave is written
once the keys rest, as after any change, and every later start restores it. A run without a card
opens it at every start and writes nothing. NEW makes the empty project as always.

The 0.1.0 release wrote `Session/session.ccproj` and `session.cfg` on suspend instead. They are
neither read nor removed.

## 8. Older layouts and formats

The runtime uses only the paths of section 1, which are the 0.1.0 release's moved into
`<card>/Apps/CardenzaSynth`. Firmware up to 0.2.2 (the 0.1.0 release among them) kept them at
`<card>/CardenzaSynth`: at the start, before anything is read (`os::storage::DecideCardAtStart`, and
`EnsureSystemLayout` for a card put in later), that folder moves into the new one
(`Device::Storage::MoveIntoAppPath`, CardenzaHAL's `MigrateAppDir`; the user's decision 2026-11-23):
one rename when only the old folder is there, nothing copied. When both are there (back to an older
firmware, which makes the old folder again, and forward), what the new folder lacks moves in, a folder
both have is merged the same way, and an entry the new folder has already stays in the old one: nothing
is overwritten or deleted. Each step is one rename, so a power cut at any moment loses nothing and the
next start finishes; once moved it costs a stat. An older firmware put back on the device sees a card
without its files (they are in the new folder).

Development builds between 0.1.0 and 0.2.0 used `<card>/Cardenza/{System,Shared/Samples,Apps/Cardenza/Synth}`
(protocol 1) and internal flash (NVS): none of it is read, moved, changed or deleted. The firmware
before 0.1.0 used `<card>/CardenzaSynth/{Project,Preset,Sample}`: those folders move along with the
rest (they are in the same folder) and are not read. Nothing is imported from either automatically: a
migration is discussed with the user before it is written. Format compatibility is
separate from the folders: project formats 1–7, preset format 1 and compatible WAV files are read
wherever this firmware looks.

## 9. API

`OS/Storage/Storage.h` (namespace `os::storage`):

| API | Responsibility |
|---|---|
| `kProtocolVersion` (2), `kPrimaryAppId` | the protocol and the app that owns the product root |
| `Root()` | `<card>/Apps/CardenzaSynth` (`Device::Storage::AppPath()`) |
| `SystemDirectory()`, `SystemSettingsPath()` | `Settings/`, `Settings/system.cfg` |
| `SharedDirectory()`, `SharedSamplesDirectory()` | the root and `Samples/` |
| `AppsDirectory()`, `LogDirectory()` | `Apps/`, `Logs/` |
| `AppFolder(id)` | `Root()`, `SettingsPath()`, `Projects()`, `Presets(group)`, `Session()`, `Folder(name)` of an app; empty for an invalid id |
| `DecideCardAtStart()`, `CardMissingThisRun()` | the start's decision (the system's) and whether this run has no card |
| `CardPresent()`, `CardMounted()` | the card, mounting it on demand / not |
| `ReportCardIoError()` | after a failed file operation: the device looks at the card |
| `SetCardStreaming()`, `CardStreaming()` | a reader in real time; record writers wait |
| `CardCapacityBytes()`, `CardFreeBytes()` | capacity and free space |
| `EnsureSystemLayout()`, `EnsureAppLayout(app, groups)` | create the folders on a writable card |
| `WriteFileAtomic`, `ReadFileWithBackup`, `RemoveFile` | file replacement, the interrupted-write fallback, removal |
| `JoinPath`, `Exists`, `IsDirectory`, `IsFile`, `FileSize`, `CreateDirectories`, `RemoveEmptyDirectory`, `ListDirectory` | portable path and file helpers |
| `HoldsFile(path, depth)` | whether a folder holds a file (or its folders do, `depth` levels down): the groovebox's first-start check |

`OS/Storage/Settings.h`: `Settings` (`Load`, `RefreshFromCard`, `Has`, `GetString` / `GetInt` /
`GetBool` with defaults and ranges, `SetString` / `SetInt` / `SetBool` / `Remove` in RAM, `Dirty`,
`Revision`, `Flush`), `SystemSettings()`, `AppSettings(id)`, `ReleaseAppSettings(id)`,
`FlushAllSettings()`, `SettingsRevision()`, `AnySettingsDirty()`, `RefreshAllSettingsFromCard()`,
`ReloadAllSettings()`, `ParseSettings`, `FormatSettings`.

`OS/Storage/DeviceSettings.h`: `ApplyDeviceSettings()` and the device settings of section 5.
`OS/System/Log.h` (namespace `os::log`): `Service(now)` (the system loop), `Flush()`, `FilePath()`,
`PreviousFilePath()`. `OS/System/System.h` (namespace `os::system`): `Begin`, `RunFrame`,
`ActiveApplication`, `ActiveApplicationId`, `SwitchApplication(id)`, `BootApplicationId()`,
`Shutdown()`, `kSettingsWriteDelayMs` (1000). `Applications/Application.h`: `virtual void Suspend()`
next to `Setup`, `Tick`, `UpdateLeds`, `RenderFrame` and the key handlers; register an app with
`app::RegisterApplication({id, name, author, isSystem, factory})`.

`Devices/Device.h`, the device layer only: `Device::Storage` (`RootPath()`, `Mount()`,
`IsMounted()`, `CheckAfterIoError()`, `CapacityBytes()`, `FreeBytes()`; nothing in internal flash)
and `Device::Log` (`Take`, `Pending`, `Write`, the console ring the OS writes out). Apps never call
`Device::Storage` (ValidateArchitecture refuses it, and any internal-flash API).

## 10. Device and simulators

- FAT long file names are enabled (`CONFIG_FATFS_LFN_HEAP`).
- The device does not initialise, read, write or erase NVS; the partition table is unchanged, so it
  stays compatible with the Launcher (whose own settings live there).
- The desktop simulator's card is `sdcard/` beside its executable; `CardenzaSim::Input::SetCardInserted(false)`
  takes it out (out when the system starts: a run without a card). `CardenzaSimShot --no-card` starts
  without it.
- The browser simulator mounts `/sdcard` as IDBFS with `autoPersist`, so every write reaches
  IndexedDB; the page also flushes settings and the autosave when it is hidden. Its card is always
  present; without IndexedDB the page says "memory only" and nothing survives a reload.

## 11. Writing an app

1. Pick an id `Author/Name` and register a factory.
2. Keep `AppFolder folder("Author/Name")`; call `EnsureAppLayout(folder, {your preset groups})`
   before writing, and write only below `folder` (and `SharedSamplesDirectory()` for audio).
3. Put settings in `AppSettings("Author/Name")` with dotted keys, read them with defaults and ranges,
   and let the system write them.
4. Save documents with `WriteFileAtomic` (or the same tmp / bak scheme) and read them with
   `ReadFileWithBackup`; check every result and report a failed save; call `ReportCardIoError` after a
   failed file operation of your own; version your own formats and keep reading old versions.
5. Keep the working state in `folder.Session()`: write it as it changes and in `Suspend()`, restore it
   in `Setup()`.
6. Check `CardMissingThisRun()`: without a card at the start nothing can be saved, and the user should
   know before working.
7. Change volume, key LEDs and screen only through `os::storage::Set…` so every app agrees on them.
