#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "Applications/Synth/UI/Groove/GrooveTypes.h"

namespace groove {

enum class SlotAction : std::uint8_t {
  None,
  Engine,
  Preset,
  SavePreset,
  SavePresetAs,
  SampleFile,
  SampleRecord,
  SamplePreview,
  SoundFont,  // SoundFont: the .sf2 file on the card whose patches the track plays
  VoicePack,  // Vocal: the singer (the voice packs on the card)
};

// A GRID slot on an INSTR page: an engine parameter id, a "keys.*" keyboard setting, or an action.
struct Slot {
  const char* id = nullptr;
  const char* label = nullptr;
  SlotAction action = SlotAction::None;

  constexpr bool Empty() const { return id == nullptr && action == SlotAction::None; }
  constexpr bool IsAction() const { return action != SlotAction::None; }
  constexpr bool IsParameter() const { return id != nullptr && action == SlotAction::None; }
};

enum class PageGraphic : std::uint8_t {
  None,
  Voice,
  Algorithm,
  OperatorLevels,    // DX7: the six operator outputs, carriers vs modulators
  OperatorEnvelope,  // DX7: one operator's rate / level envelope
  Adsr,
  Filter,
  Oscillator,        // Juno DCO scope
  Lfo,               // LFO shape, rate and delay
  Waveform,
  WaveShape,         // WAVE OSC1 / OSC2: the oscillator's cycle at its POS (op: which oscillator)
  ChopFile,          // chop SAMPLE: the whole file and its slices
  ChopSlice,         // chop SLICE: the picked slice, magnified, with its start and end
  PlaitsOsc,         // MACRO OSC: the model, what its three macro controls do and where they stand, OUT / AUX
  PlaitsGate,        // MACRO LPG: the low-pass gate over a note (held open, or struck)
  PlaitsMod,         // MACRO MOD: the internal envelope and how far it moves pitch, TIMBRE and MORPH
  Sing,              // Vocal SING: a slur's glide and the vibrato coming in, as a pitch line
  VocalAmp,          // Vocal AMP: the attack and the release
  Lyric,             // Vocal LYRIC: the lyric on the GRID's 4 x 4 above the pads' word table
  DrumPads,
  FxChain,           // track insert chain and sends
  Chord,             // INSTR CHORD: the chord one key plays, on a keyboard
  Arp,               // INSTR ARP: the order the track's arpeggiator plays a chord in
  Keys,              // SETUP KEYS: the scale on a keyboard
  System,            // SETUP SYSTEM: storage, memory and audio status
  Link,              // SETUP LINK: the devices nearby and the shared beat
};

struct GraphicArea {
  std::uint8_t row = 0;
  std::uint8_t column = 0;
  std::uint8_t rows = 0;
  std::uint8_t columns = 0;
};

struct InstrumentPage {
  const char* name = "";  // short description for the CTRL page map (7 characters fit)
  const char* tab = "";   // short page tab label
  std::array<Slot, kGridCount> slots{};
  PageGraphic graphic = PageGraphic::None;
  GraphicArea area{};
  std::uint8_t op = 0;  // DX7 operator 1..6 for operator pages; WAVE: oscillator 1 / 2, envelope 2
};

struct InstrumentPageList {
  const InstrumentPage* pages = nullptr;
  std::size_t count = 0;
};

// In signal order: VOICE (the preset), the track's MIDI effects CHORD and ARP (not on drums or the chop), the
// engine's parameter pages, then FX. At most 16 pages, so the CTRL page map fits the GRID.
InstrumentPageList InstrumentPagesFor(synth::SynthEngineKind kind);

// The settings pages of the SETUP scene: 0 KEYS, 1 SYSTEM, 2 LINK (scene pages kSetupKeys..).
inline constexpr std::size_t kSettingsPageCount = 3;
static_assert(kSetupKeys + kSettingsPageCount == kSetupPageCount);
const InstrumentPage& SettingsPage(std::size_t page);

}  // namespace groove
