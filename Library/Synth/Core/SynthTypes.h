#pragma once

#include <cstddef>
#include <cstdint>

namespace synth {

// Project files store these numbers: a kind keeps its number for good. 1-4 are the 0.1.0 release's (the
// screen calls them FM7, HERA, SAMPLE and DRUMS) and every firmware since knows them. The later engines
// were numbered by the user on 2026-11-23 in the engine picker's order (5 Plaits, MACRO on screen; 6
// Vocal; 7 Wave; 8 Chop; 9 SoundFont); they reach a project file only in its engine file (<name>.ccx,
// ProjectStorage.h), never on a .ccproj's TRACK line, which older firmware would refuse.
enum class SynthEngineKind {
  None,
  Dx7,
  Juno,
  Sampler,
  Drums = 4,
  // The Plaits macro oscillator (Library/third_party/eurorack), MACRO on screen: rendered by the runtime
  // itself (Library/Synth/Audio/Plaits/PlaitsTrack.h), like the sampler.
  Plaits = 5,
  // A singer: pronunciations of a voice pack, a word a step (Library/Synth/Audio/SynthVocal.h), rendered
  // by the runtime itself (Library/Synth/Core/Engines/Vocal/VocalTrack.h).
  Vocal = 6,
  // Two oscillators over AMY's wavetables or the classic shapes, rendered by AMY (WaveSynthEngine).
  Wave = 7,
  // One sample cut into slices: a pad plays a part of the file, never a pitch (ChopSynthEngine).
  Chop = 8,
  // One patch of a SoundFont (.sf2) file on the card, rendered by the runtime itself
  // (SoundFontSynthEngine, Library/Synth/Audio/SoundFont, docs/sf2-engine-design.md).
  SoundFont = 9,
};
// One more than the highest kind: tables indexed by kind.
inline constexpr std::size_t kSynthEngineKindCount = 10;
// The kinds every firmware since 0.1.0 knows.
constexpr bool IsLegacyEngineKind(SynthEngineKind kind)
{
  return kind == SynthEngineKind::Dx7 || kind == SynthEngineKind::Juno || kind == SynthEngineKind::Sampler || kind == SynthEngineKind::Drums;
}
// The kinds this firmware builds.
constexpr bool IsKnownEngineKind(SynthEngineKind kind)
{
  return IsLegacyEngineKind(kind) || kind == SynthEngineKind::Plaits || kind == SynthEngineKind::Vocal || kind == SynthEngineKind::Wave ||
         kind == SynthEngineKind::Chop || kind == SynthEngineKind::SoundFont;
}
// Engines whose track plays a file of the card (Samples/): the sampler and the chop.
constexpr bool EnginePlaysSample(SynthEngineKind kind)
{
  return kind == SynthEngineKind::Sampler || kind == SynthEngineKind::Chop;
}
// Engines whose track names a file of the card by file name (ProjectData::samples): a sample, the
// SoundFont engine's .sf2 (in SoundFonts/, never a sample: no sampler plays it), or a vocal track's voice
// pack (in Voices/; none is the built-in voice).
constexpr bool EngineNamesFile(SynthEngineKind kind)
{
  return EnginePlaysSample(kind) || kind == SynthEngineKind::SoundFont || kind == SynthEngineKind::Vocal;
}

enum class OverlayPage {
  None,
  Tone,
  Parameter,
  Layout,
  Other,
};

enum class UiMode {
  Home,
  ContextMenu,
};

enum class UiModifier {
  None,
  Sound,
  Parameter,
  Layout,
  Other,
};

constexpr std::size_t kSynthTrackCount = 4;
// The track a fresh start, a new project and a loaded one open on: T1, the drum machine.
constexpr std::size_t kDefaultActiveTrack = 0;
constexpr std::size_t kKeyboardMatrixRows = 4;
constexpr std::size_t kKeyboardMatrixColumns = 14;
constexpr std::size_t kHomeLeftBarColumn = 0;
constexpr std::size_t kHomeRightBarColumn = kKeyboardMatrixColumns - 1;
constexpr std::size_t kHomePerformanceFirstColumn = kHomeLeftBarColumn + 1;
constexpr std::size_t kHomePerformanceColumnCount = 8;
constexpr std::size_t kHomePerformanceLastColumn = kHomePerformanceFirstColumn + kHomePerformanceColumnCount - 1;
constexpr std::size_t kSequencerStepFirstColumn = kHomePerformanceLastColumn + 1;
constexpr std::size_t kSequencerStepColumnCount = 4;
constexpr std::size_t kSequencerStepLastColumn = kSequencerStepFirstColumn + kSequencerStepColumnCount - 1;
// Steps on the GRID: one page of a pattern, and the default pattern length.
constexpr std::size_t kSequencerStepCount = kKeyboardMatrixRows * kSequencerStepColumnCount;
// A pattern is up to this long, shown and stored one page at a time.
constexpr std::size_t kSequencerMaxSteps = 256;
constexpr std::size_t kSequencerMaxStepPages = kSequencerMaxSteps / kSequencerStepCount;
constexpr std::size_t kSequencerMaxPatternCount = 16;
constexpr std::uint16_t kSequencerPulsesPerQuarter = 96;
constexpr std::uint16_t kSequencerPulsesPerStep = 24;
constexpr std::uint8_t kSequencerMicrostepCount = 6;
constexpr std::uint16_t kSequencerPulsesPerMicrostep = kSequencerPulsesPerStep / kSequencerMicrostepCount;
constexpr std::uint8_t kHomePerformanceBaseMidiNote = 48;
constexpr std::size_t kContextMenuRows = 4;
constexpr std::size_t kContextMenuColumns = 2;
constexpr std::size_t kContextMenuCellCount = kContextMenuRows * kContextMenuColumns;
constexpr std::size_t kContextMenuFirstColumn = kKeyboardMatrixColumns - kContextMenuColumns;
constexpr std::size_t kParamMatrixRows = 3;
constexpr std::size_t kParamMatrixColumns = 4;
constexpr std::size_t kParamMatrixCellCount = kParamMatrixRows * kParamMatrixColumns;

static_assert(kHomePerformanceColumnCount == 8, "Home performance zone should expose an 8-column keyboard.");
static_assert(kSequencerStepFirstColumn == 9, "Home sequencer should start at keyboard column 9.");
static_assert(kSequencerStepLastColumn == 12, "Home sequencer should end before the right bar.");
static_assert(kSequencerMaxPatternCount >= 1, "Sequencer needs at least one pattern.");
static_assert(kSequencerPulsesPerStep % kSequencerMicrostepCount == 0, "Microsteps must map to whole sequencer pulses.");

constexpr std::size_t HomePerformanceOctaveIndex(std::size_t row)
{
  return (kKeyboardMatrixRows - 1) - row;
}

constexpr std::uint8_t HomePerformanceMidiNote(std::size_t row, std::size_t col)
{
  return static_cast<std::uint8_t>(kHomePerformanceBaseMidiNote +
                                   HomePerformanceOctaveIndex(row) * kHomePerformanceColumnCount +
                                   (col - kHomePerformanceFirstColumn));
}

constexpr bool IsSequencerStepKey(std::size_t row, std::size_t col)
{
  return row < kKeyboardMatrixRows && col >= kSequencerStepFirstColumn && col <= kSequencerStepLastColumn;
}

constexpr std::size_t SequencerStepIndex(std::size_t row, std::size_t col)
{
  return row * kSequencerStepColumnCount + (col - kSequencerStepFirstColumn);
}

constexpr std::size_t SequencerStepRow(std::size_t stepIndex)
{
  return stepIndex / kSequencerStepColumnCount;
}

constexpr std::size_t SequencerStepColumn(std::size_t stepIndex)
{
  return kSequencerStepFirstColumn + (stepIndex % kSequencerStepColumnCount);
}

}  // namespace synth
