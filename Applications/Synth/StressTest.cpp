#include "Applications/Synth/StressTest.h"

#if defined(CARDENZA_STRESS_TEST) && defined(ESP_PLATFORM)

#include "Applications/Synth/GrooveApp.h"
#include "Applications/Synth/Runtime/FirstRunDemo.h"
#include "Applications/Synth/Runtime/ProjectStorage.h"
#include "Applications/Synth/Runtime/Sampler/SamplerWav.h"
#include "Applications/Synth/StressSoundFont.h"
#include "Devices/Device.h"
#include "Library/Memory/Memory.h"
#include "Library/Synth/Audio/SynthAudioRuntime.h"
#include "Library/Synth/Core/Engines/Plaits/PlaitsSynthEngine.h"
#include "Library/Synth/Core/Engines/Wave/WaveParameters.h"
#include "Library/Synth/Audio/SynthVocal.h"
#include "Library/Synth/Core/Engines/Vocal/VocalBuiltinPack.h"
#include "Library/Synth/Core/SynthStorage.h"
#include "OS/Storage/Storage.h"

#include <algorithm>
#include <atomic>
#include <array>
#include <cmath>
#include <cstdarg>
#include <string_view>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include <esp_app_desc.h>
#include <esp_attr.h>
#include <esp_heap_caps.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#if defined(CARDENZA_STRESS_TRACE) && defined(CONFIG_HEAP_TRACING_STANDALONE)
#include <esp_heap_trace.h>
#include <esp_memory_utils.h>
#define CARDENZA_STRESS_HEAP_TRACE 1
#endif

extern "C" const char* cardenza_previous_crash();
extern "C" unsigned cardenza_failed_allocations();

namespace apps {
namespace {

#include "Applications/Synth/StressTestFixtures.inc"

using synth::SynthEngineKind;
using synth::SynthSequencer;

#if defined(CARDENZA_STRESS_START)
constexpr std::int64_t kStartAfterUs = static_cast<std::int64_t>(CARDENZA_STRESS_START) * 1000000;
#else
constexpr std::int64_t kStartAfterUs = 20 * 1000000;
#endif  // the USB console is there by then
constexpr std::size_t kMaxScenarios = 24;
constexpr const char* kPrefix = "ZZ-ST-";
constexpr std::array<std::uint8_t, 8> kKitNotes{{36, 38, 42, 46, 39, 43, 56, 70}};  // the drum machine's lanes

// What survives a reset (RTC slow memory, beside the log ring): where the run is and what it found.
// Plain members without initialisers: with them Persist had a constructor, which ran at every start
// and cleared the results in RTC memory (RTC_NOINIT_ATTR only skips the loader), keeping only the
// header: a run read after a restart showed every scenario "not run". Result{} still zeroes one.
struct Result {
  std::uint8_t state;  // 0 not run, 1 running, 2 done, 3 the device restarted during it
  std::uint8_t ok;
  std::uint16_t avgRenderUs;
  std::uint16_t maxRenderUs;
  std::uint16_t overruns;
  std::uint16_t underruns;
  std::uint16_t faded;
  std::uint16_t shed;
  std::uint16_t lostTails;    // let-go tails faded early
  std::uint16_t lostHeld;     // held notes faded: a note missing
  std::uint16_t lostUnheard;  // notes left out before they sounded: a note missing
  std::uint16_t lostStolen;   // held notes whose voice a newer one took (the track's voices all held)
  std::uint16_t dx7Us, junoUs, drumsUs, waveUs, overheadUs;  // the budget's model at the end
  std::uint16_t macroUs;  // a voice of the dearest MACRO track (0: none)
  std::uint16_t sf2Us;    // a voice of the dearest SoundFont track (0: none)
  std::uint16_t vocalUs;  // a voice of the dearest vocal track (0: none)
  std::uint16_t scalePercent;
  std::uint16_t uiMaxMs;
  std::uint16_t uiDrops;
  std::uint16_t seqLatestUs;
  std::uint16_t seqLate;
  std::uint16_t ramMinKb;
  std::uint16_t psramMinKb;
  std::uint16_t opMaxMs;
  std::uint16_t opUnderruns;
  char note[24];
};
struct Persist {
  std::uint32_t magic;
  std::uint32_t build;
  std::uint32_t next;
  std::uint32_t reboots;
  Result results[kMaxScenarios];
};
static_assert(std::is_trivially_default_constructible_v<Persist>, "a constructor would clear it at every start");
constexpr std::uint32_t kMagic = 0x53545234u;  // "STR4": Result gained the vocal voices' cost
RTC_NOINIT_ATTR Persist g_persist;

enum class Kind : std::uint8_t { Idle, Fixture, Generated, Card, LiveOps, UiStorm, Worst, LinkRests };
enum class Variant : std::uint8_t { None, Dx7Chords, JunoPads, DrumsFast, Arps, Sampler, FxMax, MaxPatterns, Chop, Macro, MacroModels, SoundFont, WaveStacks, Vocal };

struct Scenario {
  std::string name;
  Kind kind = Kind::Idle;
  Variant variant = Variant::None;
  std::string project;  // what it loads
  std::uint32_t seconds = 20;
  // More voices than the device can render, on purpose: held notes the budget fades are polyphony giving
  // way, not a failure; the timing still must hold.
  bool overload = false;
};

std::uint32_t BuildId()
{
  char elf[9] = {};
  esp_app_get_elf_sha256(elf, sizeof(elf));
  return static_cast<std::uint32_t>(std::strtoul(elf, nullptr, 16));
}

std::uint32_t NowMs() { return static_cast<std::uint32_t>(esp_timer_get_time() / 1000); }

std::uint16_t Cap16(std::uint64_t value) { return static_cast<std::uint16_t>(value > 65535u ? 65535u : value); }

// ---------------------------------------------------------------------------------------------------
// Projects

std::string ProjectName(Variant variant)
{
  switch (variant)
  {
    case Variant::Dx7Chords: return std::string(kPrefix) + "DX7";
    case Variant::JunoPads: return std::string(kPrefix) + "JUNO";
    case Variant::DrumsFast: return std::string(kPrefix) + "FAST";
    case Variant::Arps: return std::string(kPrefix) + "ARPS";
    case Variant::Sampler: return std::string(kPrefix) + "SAMPLER";
    case Variant::FxMax: return std::string(kPrefix) + "FXMAX";
    case Variant::MaxPatterns: return std::string(kPrefix) + "MAX";
    case Variant::Chop: return std::string(kPrefix) + "CHOP";
    case Variant::Macro: return std::string(kPrefix) + "MACRO";
    case Variant::MacroModels: return std::string(kPrefix) + "MODELS";
    case Variant::SoundFont: return std::string(kPrefix) + "SF2";
    case Variant::WaveStacks: return std::string(kPrefix) + "WAVE";
    case Variant::Vocal: return std::string(kPrefix) + "VOCAL";
    case Variant::None: break;
  }
  return std::string(kPrefix) + "NONE";
}

constexpr const char* kShortSample = "ZZ-ST-SHORT.wav";  // 1.5 s: read into PSRAM
constexpr const char* kLongSample = "ZZ-ST-LONG.wav";    // 20 s: plays from the card
constexpr const char* kChopSample = "ZZ-ST-CHOP.wav";    // 8 s: plays from the card
constexpr const char* kVoicePack = "ZZ-ST-VOICE.vocal";   // the built-in voice as a file: read into PSRAM

// A voice pack on the card for the vocal scenario (the built-in one's bytes: what a pack file is).
bool WriteVoicePack()
{
  const std::string path = synth::storage::VoiceDirectory() + "/" + kVoicePack;
  if (std::FILE* file = std::fopen(path.c_str(), "rb"))
  {
    std::fclose(file);
    return true;
  }
  (void)synth::storage::EnsureLayout();
  std::FILE* file = std::fopen(path.c_str(), "wb");
  if (file == nullptr) return false;
  const bool written = std::fwrite(synth::vocal::kBuiltinPack.data(), 1, synth::vocal::kBuiltinPack.size(), file) == synth::vocal::kBuiltinPack.size();
  return std::fclose(file) == 0 && written;
}

bool WriteSample(const char* name, std::size_t frames, float frequency)
{
  const std::string path = synth::storage::SampleDirectory() + "/" + name;
  if (std::FILE* file = std::fopen(path.c_str(), "rb"))
  {
    std::fclose(file);
    return true;
  }
  return synth::sampler::WriteMono16WavFrom(path, frames, 44100, [&](std::int16_t* chunk, std::size_t offset, std::size_t count) {
    for (std::size_t index = 0; index < count; ++index)
    {
      const float time = static_cast<float>(offset + index) / 44100.0f;
      const float envelope = 1.0f - 0.7f * std::fmod(time, 2.0f) / 2.0f;
      const float value = 0.45f * std::sin(6.2831853f * frequency * time) + 0.2f * std::sin(6.2831853f * frequency * 2.01f * time);
      chunk[index] = static_cast<std::int16_t>(32767.0f * envelope * value);
    }
    return true;
  });
}

// The stress test's SoundFont (Applications/Synth/StressSoundFont.h), written once.
bool WriteStressFont()
{
  const std::string path = synth::storage::SoundFontDirectory() + "/" + synth::stress::kSoundFontFileName;
  if (std::FILE* file = std::fopen(path.c_str(), "rb"))
  {
    std::fclose(file);
    return true;
  }
  std::FILE* file = std::fopen(path.c_str(), "wb");
  if (file == nullptr) return false;
  const bool written = synth::stress::WriteStressSoundFont(file);
  const bool closed = std::fclose(file) == 0;
  if (!written || !closed) std::remove(path.c_str());
  return written && closed;
}

struct TrackSpec {
  SynthEngineKind kind = SynthEngineKind::Juno;
  const char* preset = "juno.a68";
  const char* sample = "";
  int notesPerStep = 4;     // a chord on the steps that play
  int stepEvery = 1;        // every step, every second one...
  int lengthPulses = 48;
  int baseNote = 48;
  bool drums = false;       // the eight drums of the kit, not a chord
  synth::ArpSettings arp{};
  std::map<std::string, int> values{};  // the engine's own, beside the effects
  int chorus = 1, drive = 0, filter = 64, resonance = 20, crush = 0, delay = 0, reverb = 0;
  int words = 0;            // a vocal track: each step that plays names one of this many words (a word key)
};

synth::ProjectData MakeProject(Variant variant)
{
  synth::ProjectData project;
  project.sequence.reset(new (memory::slow) SynthSequencer::ProjectState);
  std::array<TrackSpec, synth::kSynthTrackCount> tracks{};
  int patterns = 1;
  int steps = 16;
  std::uint16_t bpm = 120;
  auto& fx = project.masterFx;
  using MP = synth::fx::MasterParam;
  const auto master = [&](MP param, int value) { fx[static_cast<std::size_t>(param)] = static_cast<std::uint8_t>(value); };
  switch (variant)
  {
    case Variant::Dx7Chords:
    case Variant::FxMax:
    {
      const char* presets[] = {"dx7.rom1a.01", "dx7.rom1a.11", "dx7.rom1a.04", "dx7.rom1a.20"};
      for (std::size_t track = 0; track < tracks.size(); ++track)
      {
        tracks[track] = TrackSpec{SynthEngineKind::Dx7, presets[track], "", 6, 1, 72, 40 + 7 * static_cast<int>(track)};
        tracks[track].chorus = 2;
        tracks[track].drive = 40;
        tracks[track].reverb = 60;
        tracks[track].delay = 40;
      }
      bpm = 140;
      if (variant == Variant::FxMax)
      {
        for (auto& track : tracks)
        {
          track.drive = 127;
          track.resonance = 127;
          track.filter = 40;
          track.crush = 90;
          track.reverb = 127;
          track.delay = 127;
        }
        master(MP::DelayTime, 11);
        master(MP::DelayFeedback, 120);
        master(MP::DelayLevel, 127);
        // The tracks spread across the stereo field: every track pans on the effects path.
        project.mixer.pan = {{16, 112, 40, 88}};
        master(MP::ReverbSize, 127);
        master(MP::ReverbLevel, 127);
        master(MP::Compressor, 127);
        master(MP::EqLow, 127);
        master(MP::EqHigh, 127);
        master(MP::Tape, 127);
      }
      break;
    }
    case Variant::JunoPads:
    {
      const char* presets[] = {"juno.a68", "juno.a11", "juno.b78", "juno.a51"};
      for (std::size_t track = 0; track < tracks.size(); ++track)
      {
        tracks[track] = TrackSpec{SynthEngineKind::Juno, presets[track], "", 8, 2, 96, 36 + 9 * static_cast<int>(track)};
        tracks[track].chorus = 2;
        tracks[track].reverb = 90;
        tracks[track].delay = 60;
      }
      master(MP::DelayTime, 11);
      master(MP::ReverbSize, 127);
      break;
    }
    case Variant::DrumsFast:
    {
      tracks[0] = TrackSpec{SynthEngineKind::Drums, "drums.808", "", 8, 1, 12, 36, true};
      tracks[1] = TrackSpec{SynthEngineKind::Dx7, "dx7.rom1a.15", "", 1, 1, 12, 36};
      tracks[2] = TrackSpec{SynthEngineKind::Juno, "juno.a68", "", 4, 1, 12, 60};
      tracks[3] = TrackSpec{SynthEngineKind::Drums, "drums.808", "", 8, 1, 12, 36, true};
      bpm = 300;
      break;
    }
    case Variant::Arps:
    {
      const SynthEngineKind kinds[] = {SynthEngineKind::Juno, SynthEngineKind::Dx7, SynthEngineKind::Juno, SynthEngineKind::Dx7};
      const char* presets[] = {"juno.a11", "dx7.rom1a.11", "juno.a68", "dx7.rom1a.01"};
      for (std::size_t track = 0; track < tracks.size(); ++track)
      {
        tracks[track] = TrackSpec{kinds[track], presets[track], "", 4, 16, 384, 48 + 5 * static_cast<int>(track)};
        tracks[track].arp.mode = synth::ArpMode::UpDown;
        tracks[track].arp.rate = 5;  // 1/32
        tracks[track].arp.octaves = 4;
        tracks[track].arp.gate = 90;
      }
      bpm = 160;
      break;
    }
    case Variant::Sampler:
    {
      tracks[0] = TrackSpec{SynthEngineKind::Drums, "drums.808", "", 3, 1, 24, 36, true};
      tracks[1] = TrackSpec{SynthEngineKind::Juno, "juno.a68", "", 4, 2, 96, 48};
      tracks[2] = TrackSpec{SynthEngineKind::Sampler, "sampler.empty", kShortSample, 4, 2, 96, 60};
      tracks[3] = TrackSpec{SynthEngineKind::Sampler, "sampler.empty", kLongSample, 4, 4, 192, 60};
      break;
    }
    case Variant::Chop:
    {
      // Four chops at once, three of them from the card (two tracks on one 20 s file, one on an 8 s
      // file: slice starts all over them, more than the stream cache holds), one in PSRAM. Three
      // voices each, four slices a step, mute groups, a fade and a filtered slice. Saved and loaded
      // through the engine file (<name>.ccx).
      const char* samples[] = {kLongSample, kLongSample, kChopSample, kShortSample};
      for (std::size_t track = 0; track < tracks.size(); ++track)
      {
        tracks[track] = TrackSpec{SynthEngineKind::Chop, "chop.16", samples[track], 4, 1, 12, 36};
        tracks[track].values = {{"chop.voices", 3}, {"slice.02.cutoff", 60}, {"slice.05.fade", 70}, {"slice.03.mute", 1}, {"slice.04.mute", 1}};
        tracks[track].reverb = track == 0 ? 50 : 0;
      }
      bpm = 140;
      break;
    }
    case Variant::Macro:
    {
      // Four MACRO tracks of the dearest models on the host (2-op FM, the harmonic oscillator, particle
      // noise, the filtered analog waves; Library/Synth/Audio/Plaits) in chords that overlap: more voices
      // than the audio core can render. MACRO voices render on that core alone, after AMY's, and only
      // the budget keeps them in time (KeepOwnVoicesWithinBudgetNoLock, shared with the SoundFont
      // tracks): the busiest track fades its own, tails first, never the last, and the timing must hold. `macro` in the result is what a voice of
      // the dearest track cost; held notes lost here are the budget at work (polyphony gives way), the
      // underruns and late pulses must stay 0. Saved and loaded through the engine file (<name>.ccx).
      tracks[0] = TrackSpec{SynthEngineKind::Plaits, "plaits.bell", "", 4, 4, 96, 48};
      tracks[1] = TrackSpec{SynthEngineKind::Plaits, "plaits.organ", "", 3, 2, 48, 55};
      tracks[2] = TrackSpec{SynthEngineKind::Plaits, "plaits.particle", "", 3, 4, 96, 60};
      tracks[3] = TrackSpec{SynthEngineKind::Plaits, "plaits.vcf", "", 2, 1, 12, 36};
      tracks[0].reverb = 70;
      tracks[2].reverb = 50;
      tracks[3].delay = 50;
      tracks[3].drive = 30;
      bpm = 120;
      break;
    }
    case Variant::MacroModels:
    {
      // One MACRO track holding a chord of four for each bar, every model in turn (MacroModelStep):
      // what a voice of each costs on the board (`stress: X` lines), for what goes to IRAM. The other
      // tracks are silent.
      tracks[0] = TrackSpec{SynthEngineKind::Plaits, "plaits.vcf", "", 4, 16, 90, 48};
      tracks[0].chorus = 0;
      for (std::size_t track = 1; track < tracks.size(); ++track) tracks[track].notesPerStep = 0;
      bpm = 120;
      break;
    }
    case Variant::SoundFont:
    {
      // Four SoundFont tracks of the stress font (two regions a note, the pad's filter moving): a chord
      // of four on every step, released before the next, so every voice of every track is busy with
      // new notes and the tails they take over. `sf2` in the result is what a voice of the dearest
      // track cost. Track 1 switches between the font's two patches while it plays (read in the
      // background, the old one playing until the new one is there). Saved and loaded through the
      // engine file (<name>.ccx), the .ccproj holding HERA pads.
      for (std::size_t track = 0; track < tracks.size(); ++track)
      {
        tracks[track] = TrackSpec{SynthEngineKind::SoundFont, track == 0 ? "sf.0.1" : "sf.0.0", synth::stress::kSoundFontFileName, 4, 1, 20,
                                  40 + 6 * static_cast<int>(track)};
        tracks[track].chorus = 0;
        tracks[track].delay = 30;
        tracks[track].reverb = 50;
      }
      break;
    }
    case Variant::WaveStacks:
    {
      // Four WAVE tracks at their dearest: seven unison copies and both oscillators on every voice
      // (wavetables and shapes), six-note chords that ring into the next ones (every voice of a track
      // busy, tails taken by new notes), the filter and the LFO moving, through chorus and both sends.
      // AMY renders them: they are in the voice budget as HERA and FM7 are. `wave` in the result is the
      // cost of a voice. Saved and loaded through the engine file (<name>.ccx).
      const char* presets[] = {"wave.supersaw", "wave.choir", "wave.morph", "wave.fifths"};
      // The second oscillator's WAVE: the wave's number + 1 (0 is OFF).
      const int second[] = {synth::wave::kSaw + 1, synth::wave::kTableBraids + 1, synth::wave::kTableSineSaw + 1, synth::wave::kSaw + 1};
      for (std::size_t track = 0; track < tracks.size(); ++track)
      {
        tracks[track] = TrackSpec{SynthEngineKind::Wave, presets[track], "", 6, 2, 84, 36 + 7 * static_cast<int>(track)};
        tracks[track].values = {{"osc1.unison", 7}, {"osc1.spread", 80}, {"osc2.wave", second[track]}, {"osc.mix", 64},
                                {"pos.lfo", 40}, {"vcf.lfo", 30}, {"lfo.pitch", 10}};
        tracks[track].chorus = 2;
        tracks[track].reverb = 70;
        tracks[track].delay = 40;
      }
      bpm = 130;
      break;
    }
    case Variant::Vocal:
    {
      // Four singers, each a choir: POLY, a chord of four on every step (every voice of every track
      // busy, the oldest taken when the next step comes), each step a word of its own (a word key before
      // its notes), vibrato, through the sends. Two sing the built-in voice, two a pack from the card
      // (one file, shared). Saved and loaded through the engine file (<name>.ccx).
      const char* packs[] = {"", kVoicePack, "", kVoicePack};
      for (std::size_t track = 0; track < tracks.size(); ++track)
      {
        tracks[track] = TrackSpec{SynthEngineKind::Vocal, "vocal.choir", packs[track], 4, 1, 30, 48 + 5 * static_cast<int>(track)};
        tracks[track].values = {{"voice.mode", 1}, {"vib.depth", 40}, {"voice.word", static_cast<int>(track)}};
        tracks[track].words = 13;
        tracks[track].chorus = 0;
        tracks[track].delay = 40;
        tracks[track].reverb = 60;
      }
      bpm = 150;
      break;
    }
    case Variant::MaxPatterns:
    {
      const SynthEngineKind kinds[] = {SynthEngineKind::Dx7, SynthEngineKind::Juno, SynthEngineKind::Dx7, SynthEngineKind::Juno};
      const char* presets[] = {"dx7.rom1a.01", "juno.a68", "dx7.rom1a.11", "juno.a11"};
      for (std::size_t track = 0; track < tracks.size(); ++track)
        tracks[track] = TrackSpec{kinds[track], presets[track], "", 8, 1, 12, 40 + 6 * static_cast<int>(track)};
      patterns = static_cast<int>(synth::kSequencerMaxPatternCount);
      steps = static_cast<int>(synth::kSequencerMaxSteps);
      break;
    }
    case Variant::None: break;
  }

  auto& sequence = *project.sequence;
  sequence.bpm = bpm;
  project.hasPlay = true;
  for (std::size_t track = 0; track < tracks.size(); ++track)
  {
    const TrackSpec& spec = tracks[track];
    project.kinds[track] = spec.kind;
    auto& engine = project.engines[track];
    engine.basePresetId = spec.preset;
    engine.presetId = spec.preset;
    engine.presetName = "STRESS";
    engine.values = {{"fx.chorus", spec.chorus}, {"fx.drive", spec.drive}, {"fx.filter", spec.filter}, {"fx.resonance", spec.resonance},
                     {"fx.crush", spec.crush},   {"fx.delay", spec.delay}, {"fx.reverb", spec.reverb}};
    engine.values.insert(spec.values.begin(), spec.values.end());
    project.samples[track] = spec.sample;
    project.play[track].arp = spec.arp;
    auto& data = sequence.tracks[track];
    data.patternCount = static_cast<std::size_t>(patterns);
    data.activePattern = 0;
    for (int pattern = 0; pattern < patterns; ++pattern)
    {
      data.patternSteps[static_cast<std::size_t>(pattern)] = static_cast<std::uint16_t>(steps);
      auto& store = data.patterns[static_cast<std::size_t>(pattern)].steps;
      for (int step = 0; step < steps; step += spec.stepEvery)
      {
        auto& notes = store.Edit(static_cast<std::size_t>(step)).notes;
        for (int index = 0; index < spec.notesPerStep && index < static_cast<int>(notes.size()); ++index)
        {
          auto& note = notes[static_cast<std::size_t>(index)];
          const int pitch = spec.drums ? kKitNotes[static_cast<std::size_t>(index)]
                                       : spec.baseNote + 3 * index + (step / 4 + pattern) % 5;
          note.note = static_cast<std::uint8_t>(std::clamp(pitch, 0, 127));
          note.velocity = static_cast<std::uint8_t>(90 + (step * 7 + index * 3) % 37);
          note.lengthPulses = static_cast<std::uint16_t>(spec.lengthPulses);
          note.microstep = static_cast<std::uint8_t>(spec.drums ? 0 : (index % 3));
          note.active = true;
        }
        // A vocal track's step names its word with a word key, in the slot after its notes.
        if (spec.words > 0 && spec.notesPerStep < static_cast<int>(notes.size()))
        {
          const int word = (step + static_cast<int>(track) * 3 + pattern) % spec.words;
          notes[static_cast<std::size_t>(spec.notesPerStep)] = SynthSequencer::NoteEvent(
              synth::vocal::KeyNoteOfWord(word), synth::vocal::KeyVelocityOfWord(word), synth::kSequencerPulsesPerMicrostep, 0, true);
        }
      }
    }
  }
  sequence.songLength = static_cast<std::size_t>(patterns);
  for (int row = 0; row < patterns; ++row)
  {
    for (auto& pattern : sequence.song[static_cast<std::size_t>(row)].patterns) pattern = static_cast<std::int8_t>(row);
    sequence.song[static_cast<std::size_t>(row)].repeats = 1;
  }
  return project;
}

bool WriteFixture(const std::string& name, std::string_view text)
{
  return os::storage::WriteFileAtomic(synth::storage::ProjectDirectory() + "/" + name + ".ccproj", text);
}

// ---------------------------------------------------------------------------------------------------
// The run

std::vector<Scenario> BuildScenarios()
{
  std::vector<Scenario> list;
  const auto add = [&](const char* name, Kind kind, Variant variant, std::uint32_t seconds, std::string project = "") {
    if (list.size() >= kMaxScenarios) return;
#if defined(CARDENZA_STRESS_ONLY)
    // `make DEVICE=Cardenza stress STRESS_ONLY=card:DEMO-2,sampler STRESS_SECONDS=60`: those alone.
    const std::string only = "," CARDENZA_STRESS_ONLY ",";
    if (only.find("," + std::string(name) + ",") == std::string::npos) return;
#if defined(CARDENZA_STRESS_SECONDS)
    seconds = CARDENZA_STRESS_SECONDS;
#endif
#endif
    Scenario scenario;
    scenario.name = name;
    scenario.kind = kind;
    scenario.variant = variant;
    scenario.seconds = seconds;
    scenario.project = project.empty() && variant != Variant::None ? ProjectName(variant) : project;
    list.push_back(scenario);
  };
  add("idle-new", Kind::Idle, Variant::None, 10);
  add("old-v1", Kind::Fixture, Variant::None, 8, std::string(kPrefix) + "OLD-V1");
  add("old-0.1.0", Kind::Fixture, Variant::None, 15, std::string(kPrefix) + "OLD-DEMO2");
  // LOFI RAIN, the project a new device opens with (synth::demo), played as PLAY plays it there.
  add("demo", Kind::Fixture, Variant::None, 30, std::string(kPrefix) + "DEMO");
  add("dx7-chords", Kind::Generated, Variant::Dx7Chords, 30);
  add("juno-pads", Kind::Generated, Variant::JunoPads, 30);
  add("drums-300bpm", Kind::Generated, Variant::DrumsFast, 25);
  add("arps-1/32", Kind::Generated, Variant::Arps, 25);
  add("sampler", Kind::Generated, Variant::Sampler, 25);
  add("chop", Kind::Generated, Variant::Chop, 30);
  add("macro", Kind::Generated, Variant::Macro, 30);
  if (!list.empty() && list.back().name == "macro") list.back().overload = true;
  add("macro-models", Kind::Generated, Variant::MacroModels, 38);
  if (!list.empty() && list.back().name == "macro-models") list.back().overload = true;
  // The vocal and SoundFont scenarios are more voices than the audio core renders too (four choirs of
  // four, 16 voices at some 0.36 ms a block on the board; four tracks of eight voices of two layers, at
  // some 0.24 ms), as the macro one: the budget fades the busiest track's voices, the timing must hold.
  add("vocal", Kind::Generated, Variant::Vocal, 30);
  if (!list.empty() && list.back().name == "vocal") list.back().overload = true;
  add("sf2", Kind::Generated, Variant::SoundFont, 30);
  if (!list.empty() && list.back().name == "sf2") list.back().overload = true;
  add("wave-stacks", Kind::Generated, Variant::WaveStacks, 30);
  add("fx-max", Kind::Generated, Variant::FxMax, 25);
  add("max-patterns", Kind::Generated, Variant::MaxPatterns, 25);
  // PLAY and STOP with the link on and nobody near: the radio goes at every PLAY and comes back after every STOP.
  add("link-rests", Kind::LinkRests, Variant::None, 60);
  add("live-ops", Kind::LiveOps, Variant::Dx7Chords, 45);
  add("ui-storm", Kind::UiStorm, Variant::JunoPads, 30);
  add("worst", Kind::Worst, Variant::FxMax, 40);
  for (const std::string& name : synth::ListProjects())
  {
    if (name.rfind(kPrefix, 0) == 0) continue;
    const std::string label = "card:" + name;
    add(label.c_str(), Kind::Card, Variant::None, 10, name);
  }
#if defined(CARDENZA_STRESS_LOOPS)
  // `STRESS_LOOPS=4`: the list that many times over in one run (`worst#2` ...), for what happens only
  // now and then.
  const std::size_t once = list.size();
  for (int loop = 2; loop <= CARDENZA_STRESS_LOOPS; ++loop)
    for (std::size_t index = 0; index < once && list.size() < kMaxScenarios; ++index)
    {
      Scenario again = list[index];
      again.name += "#" + std::to_string(loop);
      list.push_back(again);
    }
#endif
  return list;
}

struct Window {
  Device::Audio::RenderTiming audio;
  std::uint32_t faded = 0;
  std::uint32_t shed = 0;
  synth::audio::GivenUpVoices lost;
  std::uint32_t lastTickMs = 0;
  std::uint32_t uiMaxMs = 0;
  std::uint32_t uiDrops = 0;
  std::uint32_t seqLatest = 0;
  std::uint32_t seqLate = 0;
  std::uint32_t opMaxMs = 0;
  std::uint32_t opUnderruns = 0;
};

struct Runner {
  std::vector<Scenario> scenarios;
  bool started = false;
  bool active = false;      // a scenario is set up and being measured
  std::uint32_t endMs = 0;
  std::uint32_t nextOpMs = 0;
  std::uint32_t linkSinceMs = 0;  // STRESS_LINK: looking for the other board
  std::uint32_t op = 0;
  std::uint32_t random = 0x12345678u;
  std::array<bool, 56> held{};
  Window window;
  std::uint32_t summaryMs = 0;
  std::size_t summaryLine = 0;
  TaskHandle_t watcher = nullptr;
  volatile std::uint32_t frames = 0;
};
Runner g_runner;

std::uint32_t Random()
{
  std::uint32_t x = g_runner.random;
  x ^= x << 13;
  x ^= x >> 17;
  x ^= x << 5;
  return g_runner.random = x;
}

void CopyNote(Result& result, const std::string& text)
{
  std::snprintf(result.note, sizeof(result.note), "%s", text.c_str());
}

// A frozen UI: what every task is doing (the watchdog restarts the device after 5 s, and the next run
// prints its backtrace).
// The other board, as heard while this one is busy: from the watcher, which no scenario holds up.
struct LinkWatch {
  std::atomic<std::uint32_t> members{0};
  std::atomic<std::uint32_t> silentMaxMs{0};
  std::atomic<std::uint32_t> lost{0};
};
LinkWatch g_linkWatch;

void WatchLink()
{
#if defined(CARDENZA_STRESS_LINK)
  const Device::Link::Status link = Device::Link::GetStatus();
  if (link.members < 2 && g_linkWatch.members >= 2) ++g_linkWatch.lost;
  g_linkWatch.members = static_cast<std::uint32_t>(link.members);
  for (std::size_t index = 0; index < link.peerCount; ++index)
    if (link.peers[index].linked && link.peers[index].silentMs > g_linkWatch.silentMaxMs) g_linkWatch.silentMaxMs = link.peers[index].silentMs;
#endif
}

void PrintLink(const char* when)
{
#if defined(CARDENZA_STRESS_LINK)
  std::printf("stress: link %-14s members %u, longest silence %u ms, lost %u times\n", when, static_cast<unsigned>(g_linkWatch.members.load()),
              static_cast<unsigned>(g_linkWatch.silentMaxMs.exchange(0)), static_cast<unsigned>(g_linkWatch.lost.exchange(0)));
#else
  (void)when;
#endif
}

void WatchTask(void*)
{
  std::uint32_t last = 0;
  std::uint32_t still = 0;
  for (;;)
  {
    for (int part = 0; part < 20; ++part)
    {
      WatchLink();
      vTaskDelay(pdMS_TO_TICKS(50));
    }
    const std::uint32_t now = g_runner.frames;
    still = now == last ? still + 1 : 0;
    last = now;
    if (still != 3) continue;
    std::printf("stress: UI stopped for 3 s, internal %u psram %u\n", static_cast<unsigned>(memory::FastFree()), static_cast<unsigned>(memory::SlowFree()));
    EXT_RAM_BSS_ATTR static TaskStatus_t tasks[32];
    const UBaseType_t count = uxTaskGetSystemState(tasks, 32, nullptr);
    for (UBaseType_t index = 0; index < count; ++index)
    {
      std::printf("stress: task %-14s state=%d prio=%u stack_left=%u\n", tasks[index].pcTaskName, static_cast<int>(tasks[index].eCurrentState),
                  static_cast<unsigned>(tasks[index].uxCurrentPriority), static_cast<unsigned>(tasks[index].usStackHighWaterMark));
      vTaskDelay(pdMS_TO_TICKS(30));
    }
  }
}

// Each task's share of the time since the last call (FreeRTOS run-time stats, on in stress builds):
// which task keeps a core busy, and whether its idle task ever runs (the task watchdog checks both).
void PrintTaskLoad(const char* label)
{
#if CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS
  EXT_RAM_BSS_ATTR static TaskStatus_t tasks[32];
  static TaskHandle_t lastHandles[32];
  static configRUN_TIME_COUNTER_TYPE lastCounters[32];
  static UBaseType_t lastCount = 0;
  static configRUN_TIME_COUNTER_TYPE lastTotal = 0;
  configRUN_TIME_COUNTER_TYPE total = 0;
  const UBaseType_t count = uxTaskGetSystemState(tasks, 32, &total);
  const configRUN_TIME_COUNTER_TYPE elapsed = total - lastTotal;
  char line[320];
  int length = std::snprintf(line, sizeof(line), "stress: load %s:", label);
  for (UBaseType_t index = 0; index < count && elapsed != 0; ++index)
  {
    configRUN_TIME_COUNTER_TYPE before = 0;
    for (UBaseType_t old = 0; old < lastCount; ++old)
      if (lastHandles[old] == tasks[index].xHandle) before = lastCounters[old];
    const unsigned percent = static_cast<unsigned>((tasks[index].ulRunTimeCounter - before) * 100u / elapsed);
    if (percent > 0 && length < static_cast<int>(sizeof(line)) - 24)
      length += std::snprintf(line + length, sizeof(line) - static_cast<std::size_t>(length), " %s %u%%", tasks[index].pcTaskName, percent);
  }
  std::printf("%s\n", line);
  for (UBaseType_t index = 0; index < count; ++index)
  {
    lastHandles[index] = tasks[index].xHandle;
    lastCounters[index] = tasks[index].ulRunTimeCounter;
  }
  lastCount = count;
  lastTotal = total;
#else
  (void)label;
#endif
}

// The least each of our tasks has had left of its stack since it started (bytes): one that runs over
// writes into the heap block below it and something else breaks later. Returns the least of them.
std::uint32_t PrintStackLeft(const char* label)
{
  EXT_RAM_BSS_ATTR static TaskStatus_t tasks[32];
  const UBaseType_t count = uxTaskGetSystemState(tasks, 32, nullptr);
  char line[256];
  int length = std::snprintf(line, sizeof(line), "stress: stack left %s:", label);
  std::uint32_t least = UINT32_MAX;
  for (UBaseType_t index = 0; index < count; ++index)
  {
    const char* name = tasks[index].pcTaskName;
    const bool ours = std::strncmp(name, "synth_", 6) == 0 || std::strncmp(name, "sample_", 7) == 0 || std::strcmp(name, "background") == 0 ||
                      std::strcmp(name, "cc_runtime") == 0 || std::strcmp(name, "main") == 0;
    if (!ours) continue;
    if (length < static_cast<int>(sizeof(line)) - 32)
      length += std::snprintf(line + length, sizeof(line) - static_cast<std::size_t>(length), " %s %u", name,
                              static_cast<unsigned>(tasks[index].usStackHighWaterMark));
    least = (std::min)(least, static_cast<std::uint32_t>(tasks[index].usStackHighWaterMark));
  }
  std::printf("%s\n", line);
  return least;
}

bool Load(GrooveApp& app, const std::string& name, std::string& message)
{
  groove::ProjectUiSettings settings;
  if (!app.LoadProject(name, settings, message)) return false;
  app.Ui().Restore(settings, name);
  return true;
}

// A run without a card opens what it made in memory: the scenarios that play only what they generate
// still measure the board (the ones that need files on the card fail with "needs a card").
bool LoadData(GrooveApp& app, const std::string& name, synth::ProjectData& project, std::string& message)
{
  groove::ProjectUiSettings settings;
  if (!app.OpenProjectData(name, project, settings, message)) return false;
  app.Ui().Restore(settings, name);
  return true;
}

// Runs `work` as one operation: its time, and the underruns while it ran.
template <typename Work>
void Operation(Work&& work)
{
  const std::uint32_t underruns = Device::Audio::Timing().underruns;
  const std::uint32_t start = NowMs();
  work();
  const std::uint32_t took = NowMs() - start;
  g_runner.window.opMaxMs = (std::max)(g_runner.window.opMaxMs, took);
  g_runner.window.opUnderruns += Device::Audio::Timing().underruns - underruns;
  g_runner.window.lastTickMs = NowMs();  // the operation's own time is not a dropped frame
}

// Where the audio core's time went in each scenario (synth::audio::TakeRenderProfile), per block in us:
// all of it / stalled on instruction fetches / stalled on data, by stage. Kept for the summary (not across
// a restart).
struct StageProfile {
  std::uint32_t blocks = 0;
  std::array<std::uint16_t, synth::audio::RenderProfile::kStages> micros{};
  std::array<std::uint16_t, synth::audio::RenderProfile::kStages> instructionMicros{};
  std::array<std::uint16_t, synth::audio::RenderProfile::kStages> dataMicros{};
};
EXT_RAM_BSS_ATTR std::array<StageProfile, kMaxScenarios> g_profiles;
constexpr std::uint32_t kCyclesPerMicro = 240;

void TakeProfile(std::size_t index)
{
  const synth::audio::RenderProfile profile = synth::audio::TakeRenderProfile();
  if (index >= g_profiles.size()) return;
  StageProfile& kept = g_profiles[index];
  kept = StageProfile{};
  kept.blocks = profile.blocks;
  if (profile.blocks == 0) return;
  const std::uint64_t per = static_cast<std::uint64_t>(profile.blocks) * kCyclesPerMicro;
  for (std::size_t stage = 0; stage < synth::audio::RenderProfile::kStages; ++stage)
  {
    kept.micros[stage] = Cap16(profile.cycles[stage] / per);
    kept.instructionMicros[stage] = Cap16(profile.instructionStalls[stage] / per);
    kept.dataMicros[stage] = Cap16(profile.dataStalls[stage] / per);
  }
}

// One line: `stress: P <n> <name> blocks <b> | ev 120/30/4 ...`, a stage with nothing left out.
void PrintProfile(std::size_t index)
{
  if (index >= g_profiles.size() || g_profiles[index].blocks == 0) return;
  const StageProfile& kept = g_profiles[index];
  char line[384];
  int length = std::snprintf(line, sizeof(line), "stress: P %2u %-14s blocks %u |", static_cast<unsigned>(index),
                             index < g_runner.scenarios.size() ? g_runner.scenarios[index].name.c_str() : "?", static_cast<unsigned>(kept.blocks));
  unsigned total = 0;
  for (std::size_t stage = 0; stage < synth::audio::RenderProfile::kStages; ++stage)
  {
    total += kept.micros[stage];
    if (kept.micros[stage] == 0 || length >= static_cast<int>(sizeof(line)) - 24) continue;
    length += std::snprintf(line + length, sizeof(line) - static_cast<std::size_t>(length), " %s %u/%u/%u", synth::audio::RenderProfileStageName(stage),
                            static_cast<unsigned>(kept.micros[stage]), static_cast<unsigned>(kept.instructionMicros[stage]),
                            static_cast<unsigned>(kept.dataMicros[stage]));
  }
  std::printf("%s | sum %u\n", line, total);
}

// The macro-models scenario: each model's voice on the board, by the model's index (0: not measured).
struct ModelCost {
  std::uint16_t voiceMicros = 0;   // a voice a block (the budget's measure)
  std::uint16_t ownMicros = 0;     // the MACRO track a block, all of it / stalled on instructions / on data
  std::uint16_t ownInstructionMicros = 0;
  std::uint16_t ownDataMicros = 0;
};
EXT_RAM_BSS_ATTR std::array<ModelCost, synth::kPlaitsModelCount> g_modelCosts;
int g_model = -1;  // the model playing, -1 before the first

void PrintModelCost(std::size_t model)
{
  const ModelCost& cost = g_modelCosts[model];
  std::printf("stress: X %2u %-8s voice %u us | own %u/%u/%u us a block\n", static_cast<unsigned>(model), synth::kPlaitsModelNames[model],
              static_cast<unsigned>(cost.voiceMicros), static_cast<unsigned>(cost.ownMicros), static_cast<unsigned>(cost.ownInstructionMicros),
              static_cast<unsigned>(cost.ownDataMicros));
}

// The model that played is measured, the next one starts (track 1).
void MacroModelStep(GrooveApp& app)
{
  const synth::audio::RenderProfile profile = synth::audio::TakeRenderProfile();
  if (g_model >= 0 && g_model < static_cast<int>(g_modelCosts.size()))
  {
    ModelCost& cost = g_modelCosts[static_cast<std::size_t>(g_model)];
    cost.voiceMicros = Cap16(static_cast<std::uint32_t>(synth::audio::CurrentRenderModel().plaitsMicros));
    // RenderProfile's stage of the tracks the runtime renders itself.
    std::size_t kOwn = 0;
    while (kOwn + 1 < synth::audio::RenderProfile::kStages && std::strcmp(synth::audio::RenderProfileStageName(kOwn), "ow") != 0) ++kOwn;
    if (profile.blocks != 0)
    {
      const std::uint64_t per = static_cast<std::uint64_t>(profile.blocks) * kCyclesPerMicro;
      cost.ownMicros = Cap16(profile.cycles[kOwn] / per);
      cost.ownInstructionMicros = Cap16(profile.instructionStalls[kOwn] / per);
      cost.ownDataMicros = Cap16(profile.dataStalls[kOwn] / per);
    }
    PrintModelCost(static_cast<std::size_t>(g_model));
  }
  ++g_model;
  if (g_model < static_cast<int>(synth::kPlaitsModelCount))
    if (synth::ISynthEngine* engine = app.Engine(0)) (void)engine->SetParameterValue("osc.model", g_model);
}

std::size_t ModelLines()
{
  return g_model > 0 ? (std::min)(static_cast<std::size_t>(g_model), g_modelCosts.size()) : 0;
}

void StartWindow()
{
  PrintTaskLoad("before");  // and the start of this window's
  (void)synth::audio::TakeRenderProfile();
  Window& window = g_runner.window;
  window = Window{};
  window.audio = Device::Audio::Timing();
  window.faded = synth::audio::FadedVoiceCount();
  window.shed = synth::audio::ShedVoiceCount();
  window.lost = synth::audio::GivenUpVoiceCounts();
  window.lastTickMs = NowMs();
  heap_caps_monitor_local_minimum_free_size_start();
}

void PrintResult(std::size_t index)
{
  const Result& r = g_persist.results[index];
  static const char* const kStates[] = {"not run", "running", "done", "RESTARTED"};
  std::printf("stress: %2u %-18s %-9s %s render %u/%u us under %u | notes lost: held %u unheard %u stolen %u (tails %u) | ui max %u ms drops %u | "
              "seq late %u us n %u | ram min %u KB psram %u KB | op %u ms under %u | voice us dx7 %u juno %u drums %u wave %u macro %u sf2 %u vocal %u, other %u, scale %u%% | %s\n",
              static_cast<unsigned>(index), index < g_runner.scenarios.size() ? g_runner.scenarios[index].name.c_str() : "?", kStates[r.state & 3],
              r.state == 2 ? (r.ok ? "ok  " : "FAIL") : "    ", r.avgRenderUs, r.maxRenderUs, r.underruns, r.lostHeld, r.lostUnheard, r.lostStolen,
              r.lostTails, r.uiMaxMs, r.uiDrops, r.seqLatestUs, r.seqLate, r.ramMinKb, r.psramMinKb, r.opMaxMs, r.opUnderruns, r.dx7Us, r.junoUs,
              r.drumsUs, r.waveUs, r.macroUs, r.sf2Us, r.vocalUs, r.overheadUs, r.scalePercent, r.note);
}

// The community presence service (Device::Community): whether the board was online in the community
// during the scenario, and what Wi-Fi took. Wi-Fi stays up while the synth sounds (RealTime) as long as
// the synth's 32 KB of internal RAM stay free beside it, so every scenario runs beside it on a bound board.
void PrintNet(const char* when)
{
  const Device::Community::Status net = Device::Community::GetStatus();
  std::printf("stress: net %-18s planned %d %s%s%s asked %u failed %u joins %u letgo %u wifi %u B ask %u ms\n", when,
              net.planned ? 1 : 0, net.state, net.waiting[0] != 0 ? " for " : "", net.waiting, static_cast<unsigned>(net.asked),
              static_cast<unsigned>(net.failed), static_cast<unsigned>(net.joins), static_cast<unsigned>(net.letGo),
              static_cast<unsigned>(net.wifiBytes), static_cast<unsigned>(net.lastAskMs));
}

// One short line a scenario for the summary repeated at the end: the USB console drops long bursts.
// `make DEVICE=Cardenza stress STRESS_TRACE=worst`: while that scenario plays, ESP-IDF's heap trace
// keeps every allocation not given back yet (records and their map in PSRAM, eight callers each).
// When internal RAM first drops below 10 KB, and at the scenario's end, the internal blocks still
// held are summed by their nearest callers; that report and the internal RAM left each second come
// back with the summary (`stress: H`, `stress: M` lines; decode the addresses with addr2line).
#if CARDENZA_STRESS_HEAP_TRACE
constexpr std::size_t kTraceRecords = 3000;
constexpr std::size_t kTraceLineBytes = 168;
// The report survives a restart (the device has restarted after a run that got low): RTC memory,
// beside the log ring, which is smaller in stress builds for it.
struct TraceKeep {
  std::uint32_t magic;
  std::uint32_t build;
  std::uint32_t length;
  char text[1500];
};
static_assert(std::is_trivially_default_constructible_v<TraceKeep>, "a constructor would clear it at every start");
constexpr std::uint32_t kTraceKeepMagic = 0x54524331u;  // "TRC1"
RTC_NOINIT_ATTR TraceKeep g_traceKeep;
constexpr std::size_t kTraceGroups = 512;
constexpr std::uint32_t kTraceLowBytes = 10 * 1024;
struct TraceGroup {
  std::uint32_t key;
  std::uint32_t bytes;
  std::uint32_t count;
  void* frames[CONFIG_HEAP_TRACING_STACK_DEPTH];
};
struct Trace {
  heap_trace_record_t* records = nullptr;
  TraceGroup* groups = nullptr;
  bool active = false;
  bool lowTaken = false;
  bool done = false;  // a run got low: its report is kept and the test ends there
  std::uint32_t startMs = 0;
  std::uint32_t second = 0;
  std::uint32_t secondMin = 0xFFFFFFFFu;
  std::uint32_t secondLargest = 0;
  std::array<std::uint16_t, 128> minTenths{};  // internal RAM left, the lowest each second, in 100 bytes
  std::array<std::uint8_t, 128> largestKb{};   // the largest internal block then
  std::size_t seconds = 0;
};
Trace g_trace;

bool TraceKept() { return g_traceKeep.magic == kTraceKeepMagic && g_traceKeep.build == g_persist.build && g_traceKeep.length < sizeof(g_traceKeep.text); }

void TraceClear()
{
  g_traceKeep.magic = kTraceKeepMagic;
  g_traceKeep.build = g_persist.build;
  g_traceKeep.length = 0;
}

// One line of the report: printed now and kept.
void TraceLine(const char* format, ...) __attribute__((format(printf, 1, 2)));
void TraceLine(const char* format, ...)
{
  char line[kTraceLineBytes];
  va_list args;
  va_start(args, format);
  const int length = std::vsnprintf(line, sizeof(line), format, args);
  va_end(args);
  std::printf("%s\n", line);
  if (!TraceKept() || length <= 0) return;
  const std::size_t size = (std::min<std::size_t>)(static_cast<std::size_t>(length), sizeof(line) - 1);
  if (g_traceKeep.length + size + 1 >= sizeof(g_traceKeep.text)) return;
  std::memcpy(g_traceKeep.text + g_traceKeep.length, line, size);
  g_traceKeep.length += static_cast<std::uint32_t>(size);
  g_traceKeep.text[g_traceKeep.length++] = '\n';
}

void TraceSummarize(const char* when, std::size_t lines = 8)
{
  (void)heap_trace_stop();
  std::size_t used = 0;
  std::uint32_t internalBytes = 0, internalCount = 0, slowBytes = 0, otherBytes = 0;
  heap_trace_record_t record;
  const std::size_t count = heap_trace_get_count();
  for (std::size_t index = 0; index < count; ++index)
  {
    if (heap_trace_get(index, &record) != ESP_OK || record.address == nullptr) continue;
    if (!esp_ptr_internal(record.address))
    {
      slowBytes += record.size;
      continue;
    }
    internalBytes += record.size;
    ++internalCount;
    std::uint32_t key = 0;
    for (int frame = 1; frame < 5 && frame < CONFIG_HEAP_TRACING_STACK_DEPTH; ++frame)
      key = key * 2654435761u + reinterpret_cast<std::uintptr_t>(record.alloced_by[frame]);
    std::size_t group = 0;
    while (group < used && g_trace.groups[group].key != key) ++group;
    if (group == used)
    {
      if (used == kTraceGroups)
      {
        otherBytes += record.size;
        continue;
      }
      TraceGroup& fresh = g_trace.groups[used++];
      fresh.key = key;
      fresh.bytes = 0;
      fresh.count = 0;
      std::memcpy(fresh.frames, record.alloced_by, sizeof(fresh.frames));
    }
    g_trace.groups[group].bytes += record.size;
    ++g_trace.groups[group].count;
  }
  std::sort(g_trace.groups, g_trace.groups + used, [](const TraceGroup& a, const TraceGroup& b) { return a.bytes > b.bytes; });
  TraceLine("stress: H %s at %u s: internal %u B held in %u blocks (%u B past the groups), PSRAM %u B; records %u of %u; free %u largest %u; failed %u",
            when, static_cast<unsigned>((NowMs() - g_trace.startMs) / 1000), static_cast<unsigned>(internalBytes), static_cast<unsigned>(internalCount),
            static_cast<unsigned>(otherBytes), static_cast<unsigned>(slowBytes), static_cast<unsigned>(count), static_cast<unsigned>(kTraceRecords),
            static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
            static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)), cardenza_failed_allocations());
  for (std::size_t group = 0; group < used && group < lines; ++group)
  {
    if (lines > 8) vTaskDelay(pdMS_TO_TICKS(150));  // the USB console drops long bursts
    const TraceGroup& g = g_trace.groups[group];
    char frames[96];
    int length = 0;
    // Frames 0 and 1 are heap_caps_malloc and operator new / malloc.
    for (int frame = 2; frame < CONFIG_HEAP_TRACING_STACK_DEPTH && length < static_cast<int>(sizeof(frames)) - 12; ++frame)
      length += std::snprintf(frames + length, sizeof(frames) - static_cast<std::size_t>(length), " %08x",
                              static_cast<unsigned>(reinterpret_cast<std::uintptr_t>(g.frames[frame])));
    TraceLine("stress: H %s %u B x%u:%s", when, static_cast<unsigned>(g.bytes), static_cast<unsigned>(g.count), frames);
  }
  (void)heap_trace_resume();
}

bool TraceRoom()
{
  if (g_trace.records == nullptr)
  {
    g_trace.records = static_cast<heap_trace_record_t*>(heap_caps_calloc(kTraceRecords, sizeof(heap_trace_record_t), MALLOC_CAP_SPIRAM));
    g_trace.groups = static_cast<TraceGroup*>(heap_caps_calloc(kTraceGroups, sizeof(TraceGroup), MALLOC_CAP_SPIRAM));
    if (g_trace.records == nullptr || g_trace.groups == nullptr ||
        heap_trace_init_standalone(g_trace.records, kTraceRecords) != ESP_OK)
    {
      std::printf("stress: heap trace not started (no PSRAM for it)\n");
      return false;
    }
  }
  return true;
}

// `STRESS_TRACE=boot`: every internal block since the start of app_main still held, by caller: idle, 15 s after
// boot, and 12 s into each scenario (`stress: H` lines). What the internal RAM is spent on.
constexpr std::size_t kBootTraceLines = 48;
bool TracesBoot() { return std::string_view(CARDENZA_STRESS_TRACE) == "boot"; }
void TraceBootReport(const char* when)
{
  if (g_trace.records == nullptr) return;
  TraceClear();
  TraceSummarize(when, kBootTraceLines);
}

void TraceStart()
{
  if (!TraceRoom()) return;
  TraceClear();
  g_trace.lowTaken = false;
  g_trace.seconds = 0;
  g_trace.second = 0;
  g_trace.secondMin = 0xFFFFFFFFu;
  g_trace.startMs = NowMs();
  g_trace.active = heap_trace_start(HEAP_TRACE_LEAKS) == ESP_OK;
  std::printf("stress: heap trace %s\n", g_trace.active ? "on" : "failed to start");
}

// Each frame of the traced scenario: the internal RAM left, and the report at the first low.
void TraceTick()
{
  if (!g_trace.active) return;
  const std::uint32_t free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (free < g_trace.secondMin)
  {
    g_trace.secondMin = free;
    g_trace.secondLargest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  }
  const std::uint32_t second = (NowMs() - g_trace.startMs) / 1000;
  if (second != g_trace.second)
  {
    // A frame may span seconds (an engine switch holds the UI): those seconds share its reading.
    while (g_trace.seconds < second && g_trace.seconds < g_trace.minTenths.size())
    {
      g_trace.minTenths[g_trace.seconds] = static_cast<std::uint16_t>((std::min<std::uint32_t>)(g_trace.secondMin / 100, 65535u));
      g_trace.largestKb[g_trace.seconds] = static_cast<std::uint8_t>((std::min<std::uint32_t>)(g_trace.secondLargest / 1024, 255u));
      ++g_trace.seconds;
    }
    g_trace.second = second;
    g_trace.secondMin = 0xFFFFFFFFu;
  }
  if (!g_trace.lowTaken && free < kTraceLowBytes)
  {
    g_trace.lowTaken = true;
    TraceSummarize("low");
  }
}

void TraceFinish()
{
  if (!g_trace.active) return;
  if (!g_trace.lowTaken) TraceClear();  // nothing to see: the next run's report from scratch
  TraceSummarize("end");
  (void)heap_trace_stop();
  g_trace.active = false;
  // Internal RAM left each second (KB, the lowest that second / the largest block then).
  for (std::size_t first = 0; first < g_trace.seconds; first += 10)
  {
    char text[kTraceLineBytes];
    int length = std::snprintf(text, sizeof(text), "stress: M %u:", static_cast<unsigned>(first));
    for (std::size_t index = first; index < g_trace.seconds && index < first + 10; ++index)
      length += std::snprintf(text + length, sizeof(text) - static_cast<std::size_t>(length), " %u.%u/%u", g_trace.minTenths[index] / 10u,
                              g_trace.minTenths[index] % 10u, static_cast<unsigned>(g_trace.largestKb[index]));
    TraceLine("%s", text);
  }
  g_trace.done = g_trace.lowTaken;
}

bool Traced(std::size_t index)
{
  if (g_trace.done || index >= g_runner.scenarios.size()) return false;
  const std::string& name = g_runner.scenarios[index].name;
  const std::string traced = CARDENZA_STRESS_TRACE;
  return name == traced || name.rfind(traced + "#", 0) == 0;
}
#endif

void PrintShortResult(std::size_t index)
{
  const Result& r = g_persist.results[index];
  static const char* const kStates[] = {"-", "running", "done", "RESTARTED"};
  std::printf("stress: S %2u %-14s %s %s avg %u max %u under %u held %u unheard %u stolen %u ui %u late %u ram %u dx7 %u juno %u wave %u macro %u sf2 %u vocal %u\n",
              static_cast<unsigned>(index), index < g_runner.scenarios.size() ? g_runner.scenarios[index].name.c_str() : "?", kStates[r.state & 3],
              r.state == 2 ? (r.ok ? "ok" : "FAIL") : "-", r.avgRenderUs, r.maxRenderUs, r.underruns, r.lostHeld, r.lostUnheard, r.lostStolen,
              r.uiMaxMs, r.seqLatestUs, r.ramMinKb, r.dx7Us, r.junoUs, r.waveUs, r.macroUs, r.sf2Us, r.vocalUs);
}

void FinishWindow(GrooveApp& app, std::size_t index)
{
  Result& result = g_persist.results[index];
  const Window& window = g_runner.window;
  const Device::Audio::RenderTiming audio = Device::Audio::Timing();
  const std::uint32_t blocks = audio.blocks - window.audio.blocks;
  result.avgRenderUs = static_cast<std::uint16_t>(blocks != 0 ? (audio.renderMicros - window.audio.renderMicros) / blocks : 0);
  result.maxRenderUs = Cap16(audio.longestRenderMicros);
  result.overruns = Cap16(audio.overruns - window.audio.overruns);
  result.underruns = Cap16(audio.underruns - window.audio.underruns);
  result.faded = Cap16(synth::audio::FadedVoiceCount() - window.faded);
  result.shed = Cap16(synth::audio::ShedVoiceCount() - window.shed);
  const synth::audio::GivenUpVoices lost = synth::audio::GivenUpVoiceCounts();
  result.lostTails = Cap16(lost.tails - window.lost.tails);
  result.lostHeld = Cap16(lost.held - window.lost.held);
  result.lostUnheard = Cap16(lost.unheard - window.lost.unheard);
  result.lostStolen = Cap16(lost.stolen - window.lost.stolen);
  const synth::audio::RenderModel model = synth::audio::CurrentRenderModel();
  result.dx7Us = Cap16(static_cast<std::uint32_t>(model.dx7Micros));
  result.junoUs = Cap16(static_cast<std::uint32_t>(model.junoMicros));
  result.drumsUs = Cap16(static_cast<std::uint32_t>(model.drumsMicros));
  result.waveUs = Cap16(static_cast<std::uint32_t>(model.waveMicros));
  result.macroUs = Cap16(static_cast<std::uint32_t>(model.plaitsMicros));
  result.sf2Us = Cap16(static_cast<std::uint32_t>(model.soundFontMicros));
  result.vocalUs = Cap16(static_cast<std::uint32_t>(model.vocalMicros));
  result.overheadUs = Cap16(static_cast<std::uint32_t>(model.overheadMicros));
  result.scalePercent = Cap16(static_cast<std::uint32_t>(model.budgetScale * 100.0f));
  result.uiMaxMs = Cap16(window.uiMaxMs);
  result.uiDrops = Cap16(window.uiDrops);
  result.seqLatestUs = Cap16(window.seqLatest);
  result.seqLate = Cap16(window.seqLate);
  result.ramMinKb = static_cast<std::uint16_t>(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) / 1024);
  result.psramMinKb = static_cast<std::uint16_t>(heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM) / 1024);
  heap_caps_monitor_local_minimum_free_size_stop();
  result.opMaxMs = Cap16(window.opMaxMs);
  result.opUnderruns = Cap16(window.opUnderruns);
  // A task within 1 KB of the end of its stack fails whatever played well: the next change takes it
  // over the end (a WAVE engine's set-up did, 2026-11-14: AMY's events are 900 bytes each).
  const std::uint32_t stackLeft = PrintStackLeft(g_runner.scenarios[index].name.c_str());
  if (stackLeft < 1024 && result.note[0] == 0) CopyNote(result, "stack: " + std::to_string(stackLeft) + " bytes left");
  // Passing: nothing a user hears or sees go wrong while it plays.
  // Let-go tails fading early are polyphony giving way, which is allowed; a note that was played and
  // not heard is not (stolen voices are the tracks' voice count, reported apart).
  const bool overload = index < g_runner.scenarios.size() && g_runner.scenarios[index].overload;
  result.ok = result.underruns == 0 && result.seqLate == 0 && result.uiMaxMs < 250 && result.ramMinKb >= 12 && (overload || result.lostHeld == 0) &&
                      result.lostUnheard == 0 && result.note[0] == 0
                  ? 1
                  : 0;
  result.state = 2;
  TakeProfile(index);
  PrintResult(index);
  PrintProfile(index);
  PrintNet(index < g_runner.scenarios.size() ? g_runner.scenarios[index].name.c_str() : "?");
  PrintLink(index < g_runner.scenarios.size() ? g_runner.scenarios[index].name.c_str() : "?");
  PrintTaskLoad(g_runner.scenarios[index].name.c_str());
}

void ReleaseKeys(GrooveApp& app)
{
  for (std::size_t key = 0; key < g_runner.held.size(); ++key)
    if (g_runner.held[key])
    {
      app.HandleMatrixKeyEvent(key / 14, key % 14, false);
      g_runner.held[key] = false;
    }
}

// A storm of keys: pads held and let go in clusters, the GRID tapped, scenes, tracks and pages changed.
// Never ENTER, ADD, SUB, FN or PLAY: nothing that confirms, edits values or opens menus.
void KeyStorm(GrooveApp& app, std::uint32_t now)
{
  const std::uint32_t roll = Random();
  const std::size_t row = roll % 4;
  const std::size_t column = 1 + (roll >> 4) % 12;  // pads 1-8, GRID 9-12
  const std::size_t key = row * 14 + column;
  if (g_runner.held[key] || (roll >> 12) % 3 == 0)
  {
    if (g_runner.held[key]) app.HandleMatrixKeyEvent(row, column, false);
    g_runner.held[key] = false;
  }
  else if (std::count(g_runner.held.begin(), g_runner.held.end(), true) < 10)
  {
    app.HandleMatrixKeyEvent(row, column, true);
    g_runner.held[key] = true;
  }
  if (now % 700 < 17)
  {
    const std::size_t edge = (now / 700) % 3 == 0 ? 0 : ((now / 700) % 3 == 1 ? 1 : 3);  // ESC, TAB, CTRL
    ReleaseKeys(app);
    app.HandleMatrixKeyEvent(edge, 0, true);
    app.HandleMatrixKeyEvent(edge, 0, false);
  }
}

// One live operation while the project plays, in turn: what a user does in the middle of a song.
void LiveOperation(GrooveApp& app)
{
  std::string message;
  // Every engine in turn, round after round: a MACRO track is set up with its four voices (their memory
  // and every model) by the audio thread while the others play; a SoundFont track takes the first font
  // on the card (the stress font, SetUp) and reads its patch; a vocal track starts with the built-in
  // voice and its steps' notes (the track loses its words when it becomes another engine).
  const SynthEngineKind cycle[] = {SynthEngineKind::Juno, SynthEngineKind::Wave, SynthEngineKind::Sampler, SynthEngineKind::Drums,
                                   SynthEngineKind::Dx7, SynthEngineKind::Plaits, SynthEngineKind::Vocal, SynthEngineKind::Chop,
                                   SynthEngineKind::SoundFont};
  switch (g_runner.op++ % 10)
  {
    case 0: case 1: case 2: case 3:
    {
      // The engine switches so far: four of every ten operations (op % the engines alone skips some of
      // them for good when their count divides ten).
      const std::uint32_t switches = (g_runner.op - 1) / 10 * 4 + (g_runner.op - 1) % 10;
      Operation([&] { (void)app.SwitchEngine(3, cycle[switches % (sizeof(cycle) / sizeof(cycle[0]))], message); });
      break;
    }
    case 4:
      Operation([&] {
        if (synth::ISynthEngine* engine = app.Engine(2))
        {
          char id[24];
          std::snprintf(id, sizeof(id), "dx7.rom1a.%02u", static_cast<unsigned>(1 + Random() % 32));
          (void)engine->LoadPreset(id);
        }
      });
      break;
    case 5:
      Operation([&] {
        if (Load(app, ProjectName(Variant::JunoPads), message)) app.SetPlaying(true);
      });
      break;
    case 6:
      Operation([&] {
        groove::ProjectUiSettings settings;
        if (app.NewProject(settings, message)) app.Ui().Restore(settings, "");
        if (Load(app, ProjectName(Variant::Dx7Chords), message)) app.SetPlaying(true);
      });
      break;
    case 7:
      Operation([&] { (void)app.SaveProject(std::string(kPrefix) + "SAVED", true, app.Ui().Settings(), message); });
      break;
    case 8:
      Operation([&] { app.FlushSession(); });
      break;
    default:
      Operation([&] {
        for (std::size_t param = 0; param < synth::fx::kMasterParamCount; ++param)
          app.SetMasterFx(param, static_cast<int>(Random() % (static_cast<std::uint32_t>(synth::fx::kMasterParams[param].maxValue) + 1)));
        for (std::size_t track = 0; track < synth::kSynthTrackCount; ++track)
        {
          app.SetTrackLevel(track, static_cast<std::uint8_t>(40 + Random() % 61));
          app.SetTrackPan(track, static_cast<int>(Random() % 129));
        }
      });
      break;
  }
}

bool SetUp(GrooveApp& app, const Scenario& scenario, Result& result)
{
  std::string message;
  app.Sequencer().Stop();
  switch (scenario.kind)
  {
    case Kind::Idle:
    case Kind::LinkRests:
    {
      groove::ProjectUiSettings settings;
      if (!app.NewProject(settings, message))
      {
        CopyNote(result, "new: " + message);
        return false;
      }
      app.Ui().Restore(settings, "");
      return true;
    }
    case Kind::Fixture:
    case Kind::Card:
    {
      bool loaded = false;
      if (scenario.kind == Kind::Fixture)
      {
        // By the project's name, which a repeated scenario (`old-v1#2`) keeps.
        const std::string& project = scenario.project;
        const std::string_view text = project == std::string(kPrefix) + "OLD-V1" ? std::string_view(kStressFixtureV1)
                                      : project == std::string(kPrefix) + "DEMO" ? synth::demo::ProjectText()
                                                                                 : std::string_view(kStressFixtureRelease);
        if (os::storage::CardMissingThisRun())
        {
          synth::ProjectData data;
          if (synth::LoadProjectText(text, data) == synth::ProjectResult::Ok)
            Operation([&] { loaded = LoadData(app, project, data, message); });
          else
            message = "INVALID PROJECT";
        }
        else
        {
          (void)WriteFixture(project, text);
          Operation([&] { loaded = Load(app, project, message); });
        }
      }
      else
        Operation([&] { loaded = Load(app, scenario.project, message); });
      if (!loaded)
      {
        // Refusing an old file cleanly is a pass for stability, but worth reading.
        std::printf("stress: %s did not load: %s\n", scenario.project.c_str(), message.c_str());
        return true;
      }
      app.SetPlaying(true);
      return true;
    }
    case Kind::Generated:
    case Kind::LiveOps:
    case Kind::UiStorm:
    case Kind::Worst:
    {
      if (scenario.variant == Variant::MacroModels) g_model = -1;
      const bool noCard = os::storage::CardMissingThisRun();
      if (noCard && (scenario.variant == Variant::SoundFont || scenario.variant == Variant::Sampler || scenario.variant == Variant::Chop ||
                     scenario.variant == Variant::Vocal || scenario.kind == Kind::LiveOps || scenario.kind == Kind::Worst))
      {
        CopyNote(result, "needs a card");
        return false;
      }
      // The font for the SoundFont tracks, and for the live operations' switch to a SoundFont track.
      if ((scenario.variant == Variant::SoundFont || scenario.kind == Kind::LiveOps) && !WriteStressFont())
      {
        CopyNote(result, "font write failed");
        return false;
      }
      if (scenario.variant == Variant::Sampler || scenario.variant == Variant::Chop || scenario.kind == Kind::Worst)
      {
        if (!WriteSample(kShortSample, 66150, 220.0f) || !WriteSample(kLongSample, 20 * 44100, 110.0f) ||
            (scenario.variant == Variant::Chop && !WriteSample(kChopSample, 8 * 44100, 165.0f)))
        {
          CopyNote(result, "sample write failed");
          return false;
        }
      }
      if (scenario.variant == Variant::Vocal && !WriteVoicePack())
      {
        CopyNote(result, "voice write failed");
        return false;
      }
      synth::ProjectData project = MakeProject(scenario.variant);
      if (scenario.kind == Kind::Worst)
      {
        // Track 4 as the sampler scenario has it: the sample streamed from the card.
        const synth::ProjectData sampler = MakeProject(Variant::Sampler);
        project.kinds[3] = sampler.kinds[3];
        project.engines[3] = sampler.engines[3];
        project.samples[3] = sampler.samples[3];
        project.play[1].arp.mode = synth::ArpMode::Up;
        project.play[1].arp.rate = 5;
        project.play[1].arp.octaves = 4;
      }
      bool loaded = false;
      if (noCard)
      {
        Operation([&] { loaded = LoadData(app, scenario.project, project, message); });
        if (!loaded)
        {
          CopyNote(result, "load: " + message);
          return false;
        }
        app.SetPlaying(true);
        return true;
      }
      const std::uint32_t start = NowMs();
      const synth::ProjectResult saved = synth::SaveProjectFile(scenario.project, project, true);
      std::printf("stress: %s written: %d in %u ms\n", scenario.project.c_str(), static_cast<int>(saved), static_cast<unsigned>(NowMs() - start));
      if (saved != synth::ProjectResult::Ok)
      {
        CopyNote(result, "save " + std::to_string(static_cast<int>(saved)));
        return false;
      }
      if (scenario.kind == Kind::LiveOps)
      {
        synth::ProjectData pads = MakeProject(Variant::JunoPads);
        (void)synth::SaveProjectFile(ProjectName(Variant::JunoPads), pads, true);
      }
      Operation([&] { loaded = Load(app, scenario.project, message); });
      if (!loaded)
      {
        CopyNote(result, "load: " + message);
        return false;
      }
      app.SetPlaying(true);
      return true;
    }
  }
  return false;
}

void Summary(std::uint32_t now)
{
  if (now < g_runner.summaryMs) return;
  if (g_runner.summaryLine == 0)
  {
    std::printf("stress: ===== summary (build %08x, %u restarts) =====\n", static_cast<unsigned>(g_persist.build), static_cast<unsigned>(g_persist.reboots));
    PrintNet("now");
  }
  if (g_runner.summaryLine < g_runner.scenarios.size())
  {
    PrintShortResult(g_runner.summaryLine);
    PrintProfile(g_runner.summaryLine++);
    g_runner.summaryMs = now + 40;
    return;
  }
  if (g_runner.summaryLine < g_runner.scenarios.size() + ModelLines())
  {
    PrintModelCost(g_runner.summaryLine++ - g_runner.scenarios.size());
    g_runner.summaryMs = now + 40;
    return;
  }
#if CARDENZA_STRESS_HEAP_TRACE
  if (TraceKept())
  {
    // The kept report, a line a tick.
    std::size_t start = 0, line = g_runner.summaryLine - g_runner.scenarios.size() - ModelLines();
    while (line > 0 && start < g_traceKeep.length)
    {
      if (g_traceKeep.text[start++] == '\n') --line;
    }
    if (start < g_traceKeep.length)
    {
      std::size_t end = start;
      while (end < g_traceKeep.length && g_traceKeep.text[end] != '\n') ++end;
      std::printf("%.*s\n", static_cast<int>(end - start), g_traceKeep.text + start);
      ++g_runner.summaryLine;
      g_runner.summaryMs = now + 40;
      return;
    }
  }
#endif
  g_runner.summaryLine = 0;
  g_runner.summaryMs = now + 20000;
}

}  // namespace

#if CARDENZA_STRESS_HEAP_TRACE
}  // namespace apps
extern "C" void cardenza_stress_trace_boot()
{
  if (apps::TracesBoot() && apps::TraceRoom()) (void)heap_trace_start(HEAP_TRACE_LEAKS);
}
namespace apps {
#endif

void StressTestTick(GrooveApp& app)
{
  Runner& runner = g_runner;
  runner.frames = runner.frames + 1;  // volatile: no ++ (deprecated)
#if CARDENZA_STRESS_HEAP_TRACE
  if (TracesBoot())
  {
    static bool idleTaken = false;
    static std::size_t takenIn = SIZE_MAX;
    if (!idleTaken && NowMs() > 15000)
    {
      idleTaken = true;
      TraceBootReport("idle");
    }
    const std::size_t index = g_persist.next;
    if (runner.active && index != takenIn && index < runner.scenarios.size() &&
        NowMs() + (runner.scenarios[index].seconds - 12) * 1000 > runner.endMs)
    {
      takenIn = index;
      TraceBootReport(runner.scenarios[index].name.c_str());
    }
  }
#endif
  // The USB console starts after the boot banner: how this start came about, where it can be read.
  static bool bootReported = false;
  if (!bootReported && esp_timer_get_time() > 3000000)
  {
    bootReported = true;
    const char* crash = cardenza_previous_crash();
    std::printf("stress: this start: reset reason %d, %u restarts in this run; the previous crash: %s\n", static_cast<int>(esp_reset_reason()),
                static_cast<unsigned>(g_persist.magic == kMagic ? g_persist.reboots : 0u), crash != nullptr && crash[0] != 0 ? crash : "(none recorded)\n");
#if CARDENZA_STRESS_HEAP_TRACE
    if (g_persist.magic == kMagic && g_traceKeep.magic == kTraceKeepMagic && g_traceKeep.build == g_persist.build && g_traceKeep.length != 0)
    {
      char first[112] = {};
      if (crash != nullptr)
        for (std::size_t index = 0; index + 1 < sizeof(first) && crash[index] != 0; ++index) first[index] = crash[index] == '\n' ? ' ' : crash[index];
      TraceLine("stress: H restarted after it: reset reason %d; %s", static_cast<int>(esp_reset_reason()), first[0] != 0 ? first : "no crash recorded");
    }
#endif
  }
  // The cores' load while the device starts (where the task watchdog has struck), then per scenario.
  static std::int64_t nextLoadUs = 2000000;
  if (!runner.started && esp_timer_get_time() > nextLoadUs && nextLoadUs <= 16000000)
  {
    char label[16];
    std::snprintf(label, sizeof(label), "at %u s", static_cast<unsigned>(nextLoadUs / 1000000));
    PrintTaskLoad(label);
    nextLoadUs += 2000000;
  }
  if (esp_timer_get_time() < kStartAfterUs) return;
  const std::uint32_t now = NowMs();
  if (!runner.started)
  {
    runner.started = true;
    runner.scenarios = BuildScenarios();
    const std::uint32_t build = BuildId();
    if (g_persist.magic != kMagic || g_persist.build != build)
    {
      std::memset(&g_persist, 0, sizeof(g_persist));
      g_persist.magic = kMagic;
      g_persist.build = build;
    }
    else if (g_persist.next < kMaxScenarios && g_persist.results[g_persist.next].state == 1)
    {
      // The device restarted during this one: a crash or the watchdog.
      g_persist.results[g_persist.next].state = 3;
      ++g_persist.reboots;
      const char* crash = cardenza_previous_crash();
      std::printf("stress: restarted during %u; the crash: %s\n", static_cast<unsigned>(g_persist.next), crash != nullptr && crash[0] != 0 ? crash : "(none recorded)\n");
#if !defined(CARDENZA_STRESS_REPEAT)
      ++g_persist.next;
#endif
    }
    xTaskCreatePinnedToCore(WatchTask, "stress_watch", 4096, nullptr, 22, &runner.watcher, 1);
    std::printf("stress: begin, build %08x, %u scenarios, at %u\n", static_cast<unsigned>(build), static_cast<unsigned>(runner.scenarios.size()),
                static_cast<unsigned>(g_persist.next));
    synth::storage::EnsureLayout();
  }
  const std::size_t index = g_persist.next;
  if (index >= runner.scenarios.size())
  {
    if (app.Sequencer().Playing()) app.Sequencer().Stop();
#if defined(CARDENZA_STRESS_LINK)
    // The board's own settings again, as they ship: the next firmware on it finds the link on, PLAY shared.
    if (!app.LinkOn()) app.SetLink(true);
    if (app.LinkPlayMode() != os::storage::LinkPlay::Shared) app.SetLinkPlay(os::storage::LinkPlay::Shared);
#endif
    Summary(now);
    return;
  }
  const Scenario& scenario = runner.scenarios[index];
  Result& result = g_persist.results[index];
#if defined(CARDENZA_STRESS_LINK)
  // The other board looks for this one while this one plays: yes at once.
  if (const std::uint32_t offer = runner.active && app.LinkOn() ? app.QueryLink().status.offer : 0; offer != 0) app.AnswerLink(offer, true);
#endif
  if (!runner.active)
  {
#if defined(CARDENZA_STRESS_LINK)
    // With STRESS_LOOPS the second list (`worst#2`) and every other one after it run with the link off: what being
    // linked costs, on the same board.
    const std::size_t loop = scenario.name.find('#');
    const bool alone = loop != std::string::npos && std::atoi(scenario.name.c_str() + loop + 1) % 2 == 0;
    if (alone && app.LinkOn()) app.SetLink(false);
    // Linked first, and again when it was lost; with nobody near, on after a while with the radio up all the same
    // (GrooveApp::LinkAlone). Each board plays its own scenario.
    const Device::Link::Status link = app.QueryLink().status;
    if (!alone && link.members < 2 && now - runner.linkSinceMs < (link.running ? 12000u : 60000u))
    {
      if (runner.linkSinceMs == 0) runner.linkSinceMs = now;
      app.SetLinkPlay(os::storage::LinkPlay::Own);
      if (!app.LinkOn()) app.SetLink(true);
      if (app.Sequencer().Playing()) app.Sequencer().Stop();
      if (link.offer != 0) app.AnswerLink(link.offer, true);
      else if (link.waiting == 0 && link.peerCount != 0) app.AnswerLink(link.peers[0].id, true);
      return;
    }
    runner.linkSinceMs = now;
#endif
    std::printf("stress: --- %u %s (%u s)\n", static_cast<unsigned>(index), scenario.name.c_str(), static_cast<unsigned>(scenario.seconds));
    result = Result{};
    result.state = 1;  // a restart from here on is this scenario's
    StartWindow();
    if (!SetUp(app, scenario, result))
    {
      FinishWindow(app, index);
      ++g_persist.next;
      return;
    }
    (void)app.Sequencer().TakeClockLateness();
    runner.active = true;
#if CARDENZA_STRESS_HEAP_TRACE
    if (Traced(index)) TraceStart();
#endif
    runner.endMs = NowMs() + scenario.seconds * 1000;
    runner.nextOpMs = NowMs() + 1500;
    runner.op = 0;
    runner.window.lastTickMs = NowMs();
    return;
  }

#if CARDENZA_STRESS_HEAP_TRACE
  TraceTick();
#endif
  // Measuring: the frame time first (what came before this tick).
  const std::uint32_t frame = now - runner.window.lastTickMs;
  runner.window.uiMaxMs = (std::max)(runner.window.uiMaxMs, frame);
  if (frame > 34) ++runner.window.uiDrops;
  runner.window.lastTickMs = now;
  // Late clock pulses as they come, to be read next to what the log says happened then.
  const auto clock = app.Sequencer().TakeClockLateness();
  runner.window.seqLatest = (std::max)(runner.window.seqLatest, clock.latestMicros);
  runner.window.seqLate += clock.latePulses;
  if (clock.latePulses != 0)
    std::printf("stress: clock %u pulses late, the latest by %u us\n", static_cast<unsigned>(clock.latePulses), static_cast<unsigned>(clock.latestMicros));

  if (scenario.kind == Kind::LinkRests && now >= runner.nextOpMs)
  {
    const bool play = (runner.op++ & 1) == 0;
    if (play) std::printf("stress: link-rests: radio %s, internal RAM %u free, largest %u\n", app.QueryLink().status.running ? "on" : "off",
                          static_cast<unsigned>(memory::FastFree()), static_cast<unsigned>(memory::FastLargest()));
    app.SetPlaying(play);
    runner.nextOpMs = NowMs() + 2500;
  }
  if (scenario.kind == Kind::LiveOps && now >= runner.nextOpMs)
  {
    LiveOperation(app);
    runner.nextOpMs = NowMs() + 1500;
  }
  if (scenario.kind == Kind::UiStorm || scenario.kind == Kind::Worst) KeyStorm(app, now);
  if (scenario.kind == Kind::Worst && now >= runner.nextOpMs)
  {
    // A lighter set of operations on top: engine switches and autosaves.
    std::string message;
    if ((runner.op++ & 1) == 0) Operation([&] { (void)app.SwitchEngine(2, (runner.op & 2) ? SynthEngineKind::Juno : SynthEngineKind::Dx7, message); });
    else Operation([&] { app.FlushSession(); });
    runner.nextOpMs = NowMs() + 3000;
  }
  if (scenario.variant == Variant::SoundFont && now >= runner.nextOpMs)
  {
    // Track 1 between the font's two patches: the next one read in the background while all play.
    Operation([&] {
      if (synth::ISynthEngine* engine = app.Engine(0)) (void)engine->LoadPreset((runner.op++ & 1) == 0 ? "sf.0.0" : "sf.0.1");
    });
    runner.nextOpMs = NowMs() + 2000;
  }
  if (scenario.variant == Variant::MacroModels && now >= runner.nextOpMs)
  {
    MacroModelStep(app);
    runner.nextOpMs = now + 1500;
  }
  if (scenario.variant == Variant::MaxPatterns && now >= runner.nextOpMs)
  {
    for (std::size_t track = 0; track < synth::kSynthTrackCount; ++track)
      (void)app.Sequencer().QueuePattern(track, Random() % synth::kSequencerMaxPatternCount);
    runner.nextOpMs = now + 2000;
  }
  if (now < runner.endMs) return;

  ReleaseKeys(app);
#if CARDENZA_STRESS_HEAP_TRACE
  if (Traced(index)) TraceFinish();
#endif
  FinishWindow(app, index);
  runner.active = false;
  ++g_persist.next;
#if CARDENZA_STRESS_HEAP_TRACE
  if (g_trace.done) g_persist.next = static_cast<std::uint32_t>(runner.scenarios.size());
#endif
}

}  // namespace apps

#else

namespace apps {
void StressTestTick(GrooveApp&) {}
}  // namespace apps

#endif
