#include <cassert>
#include <cstdlib>
#include <cstdio>
#include <cmath>
#include <chrono>
#include <complex>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <new>
#include <numeric>
#include <thread>
#include <vector>
#if defined(_MSC_VER)
#include <crtdbg.h>
#endif

#include "Devices/DeviceAudio.h"
#include "Library/Synth/Core/Engines/Dx7/Dx7SynthEngine.h"
#include "Library/Synth/Audio/RenderLoad.h"
#include "Library/Synth/Audio/Fx/SynthFxDsp.h"
#include "Library/Synth/Core/Engines/Juno/JunoSynthEngine.h"
#include "Library/Synth/Core/Engines/Chop/ChopSynthEngine.h"
#include "Library/Synth/Core/Engines/SoundFont/SoundFontSynthEngine.h"
#include "Library/Synth/Core/Engines/Plaits/PlaitsSynthEngine.h"
#include "Library/Synth/Core/Engines/Wave/WaveSynthEngine.h"
#include "Library/Synth/Core/Engines/Vocal/VocalBuiltinPack.h"
#include "Library/Synth/Core/Engines/Vocal/VocalSynthEngine.h"
#include "Library/Synth/Core/SynthStorage.h"
#include "tests/sf2_font_builder.h"
#include "Applications/Synth/StressSoundFont.h"
// Include the runtime once to check both rendered PCM and mapping state against AMY.
#include "Library/Synth/Audio/Amy/SynthAudioRuntimeAmy.cpp"

namespace amy_embed { extern "C" {
extern std::uint16_t* voice_to_base_osc;
extern std::uint16_t* osc_to_voice;
} }

namespace { std::filesystem::path storageRoot; }

// Lets the effects tests run the render thread out of memory: while set, nothrow allocations of
// at least this many bytes fail (4096: delay and reverb memory; 1024: track buses and choruses too).
namespace { std::size_t failAllocationsFrom = 0; }
void* operator new(std::size_t size, const std::nothrow_t&) noexcept
{
  if (failAllocationsFrom != 0 && size >= failAllocationsFrom) return nullptr;
  try { return ::operator new(size); } catch (...) { return nullptr; }
}
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept
{
  if (failAllocationsFrom != 0 && size >= failAllocationsFrom) return nullptr;
  try { return ::operator new[](size); } catch (...) { return nullptr; }
}
namespace synth::storage {
std::string PresetDirectory(std::string_view instrument) { return (storageRoot / std::string(instrument)).string(); }
bool EnsureLayout()
{
  for (const char* engine : {"DX7", "Juno", "Sampler", "Drums", "Plaits", "Vocal", "Wave", "Chop"}) std::filesystem::create_directories(storageRoot / engine);
  return true;
}
}
namespace device {
void SetSynthAudioRenderProvider(SynthAudioRenderProvider) {}
SynthAudioPipelineBinding ConnectSynthAudioPipeline(std::size_t index) { return {index, true, false, "regression"}; }
}

namespace {

using namespace synth;
using namespace synth::audio;

// Loudest 0.3 s of a held middle C, and the highest sample: what PresetLevels.inc evens out. Over `notes`
// notes in a row, their loudness averaged as power and their peaks as amplitude. The AMY presets take four
// (PrintPresetLevels): one with a chorus (most HERA patches) sounds louder or softer by where the chorus's
// sweep is when the note starts, and the sweep goes on from note to note. One note of juno.a11 measured
// anywhere from -18.0 to -14.9 dB (-14.7 on every note without its chorus), and the table had kept
// whichever note the generator's search ended on (2026-12-01). A sound that is the same every time
// measures as one note does.
void MeasurePresetNote(std::size_t track, double& peak, double& loudness, std::size_t notes = 1)
{
  constexpr std::size_t kBlock = 256, kWindowBlocks = 50, kWindows = 4;
  const double kNotes = static_cast<double>(notes);
  std::array<std::int16_t, kBlock> block{};
  double peaks = 0.0, power = 0.0;
  for (std::size_t note = 0; note < notes; ++note)
  {
    double peakSample = 0.0, loudest = 0.0;
    NoteOn(track, 60, 110);
    for (std::size_t window = 0; window < kWindows; ++window)
    {
      double sum = 0.0;
      for (std::size_t index = 0; index < kWindowBlocks; ++index)
      {
        RenderFrames(block.data(), block.size());
        for (const std::int16_t sample : block)
        {
          peakSample = (std::max)(peakSample, std::abs(static_cast<double>(sample)));
          sum += static_cast<double>(sample) * sample;
        }
      }
      loudest = (std::max)(loudest, sum / (kWindowBlocks * kBlock));
    }
    NoteOff(track, 60);
    for (std::size_t index = 0; index < 40; ++index) RenderFrames(block.data(), block.size());
    peaks += peakSample / kNotes;
    power += loudest / kNotes;
  }
  const auto decibels = [](double value) { return 20.0 * std::log10((std::max)(value, 1.0) / 32767.0); };
  peak = decibels(peaks);
  loudness = decibels(std::sqrt(power));
}

// The notes PresetLevels.inc measures each AMY preset with (MeasurePresetNote).
constexpr std::size_t kPresetLevelNotes = 4;


// Prints the contents of Library/Synth/Audio/Amy/PresetLevels.inc, then ends the program.
[[noreturn]] void PrintPresetLevels()
{
  constexpr double kTargetLoudness = -18.0, kHighestPeak = -6.0, kSilent = -70.0;
  std::array<std::int16_t, 256> block{};
  std::printf("// Generated: PRINT_PRESET_LEVELS=1 SynthRegression > this file.\n");
  for (std::size_t patch = 0; patch < 256; ++patch)
  {
    const bool juno = patch < 128;
    const std::size_t index = juno ? patch : patch - 128;
    const std::size_t track = juno ? 1 : 2;
    char id[32];
    if (juno) std::snprintf(id, sizeof(id), "juno.%c%zu%zu", index < 64 ? 'a' : 'b', (index % 64) / 8 + 1, index % 8 + 1);
    else std::snprintf(id, sizeof(id), "dx7.rom%zu%c.%02zu", index / 64 + 1, index % 64 < 32 ? 'a' : 'b', index % 32 + 1);
    double level = 0.0;
    for (int pass = 0; pass < 4; ++pass)
    {
      // Every pass on a fresh track, as a new track or a loaded project plays the preset: the same four
      // notes each time. On an engine that has played, a DX7's operators go on where they were and its
      // notes peak another way (dx7.rom1b.11's first notes peak 6 dB above its ninth to twelfth; the
      // passes measured those one after the other, and the search went wrong).
      EnsureEngine(track, SynthEngineKind::None);
      RenderFrames(block.data(), block.size());
      EnsureEngine(track, juno ? SynthEngineKind::Juno : SynthEngineKind::Dx7);
      SetEnginePreset(track, id);
      RenderFrames(block.data(), block.size());
      assert(g_engines[track].patchNumber == static_cast<int>(patch));
      g_engines[track].presetGain = static_cast<float>(std::pow(10.0, level / 20.0));
      for (std::size_t settle = 0; settle < 6; ++settle) RenderFrames(block.data(), block.size());
      double peak = 0.0, loudness = 0.0;
      MeasurePresetNote(track, peak, loudness, kPresetLevelNotes);
      if (loudness < kSilent)
      {
        std::fprintf(stderr, "silent: %s\n", id);
        break;
      }
      const double change = (std::min)(kTargetLoudness - loudness, kHighestPeak - peak);
      // TRACE_LEVELS=1: the search, pass by pass, on stderr.
      if (std::getenv("TRACE_LEVELS") != nullptr)
        std::fprintf(stderr, "%s pass %d level %.1f loudness %.1f peak %.1f change %.1f\n", id, pass, level, loudness, peak, change);
      if (std::abs(change) < 1.0) break;
      level = std::clamp(level + change, -30.0, 30.0);
    }
    std::printf("%d,%s", static_cast<int>(std::lround(level)), patch % 16 == 15 ? "\n" : " ");
  }
  std::fflush(stdout);
  _Exit(0);
}

// What a preset sounds like, to compare two builds (an AMY update, a change to an engine): a held
// middle C (0.8 s, then 0.6 s of release) or a drum hit, at the level the device plays it
// (PresetLevels.inc applied). One CSV line each: id, loudness (loudest 0.3 s, dBFS), peak (dBFS),
// the spectrum of the held part in third-octave bands (dB against its total) and the envelope in
// 50 ms frames (dBFS). tools/audio/compare_preset_profiles.py compares two such files.
// PRESET_WAV_DIR=<dir> also writes each one as a WAV file there, to listen to.
void WriteWav(const std::filesystem::path& path, const std::vector<std::int16_t>& audio, std::uint16_t channels = 1)
{
  std::FILE* file = std::fopen(path.string().c_str(), "wb");
  if (file == nullptr) return;
  const auto u32 = [&](std::uint32_t value) { std::fwrite(&value, 4, 1, file); };
  const auto u16 = [&](std::uint16_t value) { std::fwrite(&value, 2, 1, file); };
  const auto bytes = static_cast<std::uint32_t>(audio.size() * 2);
  std::fwrite("RIFF", 1, 4, file); u32(36 + bytes); std::fwrite("WAVEfmt ", 1, 8, file);
  u32(16); u16(1); u16(channels); u32(kSampleRate); u32(kSampleRate * 2 * channels); u16(static_cast<std::uint16_t>(2 * channels)); u16(16);
  std::fwrite("data", 1, 4, file); u32(bytes);
  std::fwrite(audio.data(), 2, audio.size(), file);
  std::fclose(file);
}

void Fft(std::vector<std::complex<double>>& values)
{
  const std::size_t count = values.size();
  for (std::size_t i = 1, j = 0; i < count; ++i)
  {
    std::size_t bit = count >> 1;
    for (; j & bit; bit >>= 1) j ^= bit;
    j ^= bit;
    if (i < j) std::swap(values[i], values[j]);
  }
  for (std::size_t length = 2; length <= count; length <<= 1)
  {
    const std::complex<double> step = std::polar(1.0, -2.0 * 3.14159265358979323846 / static_cast<double>(length));
    for (std::size_t start = 0; start < count; start += length)
    {
      std::complex<double> w(1.0, 0.0);
      for (std::size_t k = 0; k < length / 2; ++k, w *= step)
      {
        const std::complex<double> even = values[start + k], odd = values[start + k + length / 2] * w;
        values[start + k] = even + odd;
        values[start + k + length / 2] = even - odd;
      }
    }
  }
}

void PrintProfile(const char* id, const std::vector<std::int16_t>& audio, std::size_t heldFrames)
{
  const auto decibels = [](double power) { return 10.0 * std::log10((std::max)(power, 1e-12)); };
  double peak = 0.0, loudest = 0.0;
  for (const std::int16_t sample : audio) peak = (std::max)(peak, std::abs(static_cast<double>(sample)) / 32767.0);
  const std::size_t window = kSampleRate * 3 / 10;
  for (std::size_t start = 0; start + window <= heldFrames; start += window / 4)
  {
    double sum = 0.0;
    for (std::size_t i = start; i < start + window; ++i) sum += std::pow(audio[i] / 32767.0, 2);
    loudest = (std::max)(loudest, sum / static_cast<double>(window));
  }
  // Third-octave bands from 40 Hz to 16 kHz, averaged over the held part (Hann, 4096 points).
  constexpr std::size_t kFft = 4096;
  std::vector<double> power(kFft / 2, 0.0);
  std::size_t frames = 0;
  for (std::size_t start = 0; start + kFft <= heldFrames; start += kFft / 2, ++frames)
  {
    std::vector<std::complex<double>> values(kFft);
    for (std::size_t i = 0; i < kFft; ++i)
      values[i] = audio[start + i] / 32767.0 * (0.5 - 0.5 * std::cos(2.0 * 3.14159265358979323846 * static_cast<double>(i) / kFft));
    Fft(values);
    for (std::size_t bin = 0; bin < kFft / 2; ++bin) power[bin] += std::norm(values[bin]);
  }
  std::vector<double> bands;
  double total = 0.0;
  for (double low = 40.0; low < 16000.0; low *= std::pow(2.0, 1.0 / 3.0))
  {
    const double high = low * std::pow(2.0, 1.0 / 3.0);
    double sum = 0.0;
    for (std::size_t bin = 1; bin < kFft / 2; ++bin)
    {
      const double frequency = static_cast<double>(bin) * kSampleRate / kFft;
      if (frequency >= low && frequency < high) sum += power[bin];
    }
    bands.push_back(sum);
    total += sum;
  }
  std::printf("%s,%.2f,%.2f", id, decibels(loudest), 20.0 * std::log10((std::max)(peak, 1e-6)));
  for (const double band : bands) std::printf(",%.2f", decibels(band) - decibels(total));
  const std::size_t frame = kSampleRate / 20;
  for (std::size_t start = 0; start + frame <= audio.size(); start += frame)
  {
    double sum = 0.0;
    for (std::size_t i = start; i < start + frame; ++i) sum += std::pow(audio[i] / 32767.0, 2);
    std::printf(",%.2f", decibels(sum / static_cast<double>(frame)));
  }
  std::printf("\n");
}

[[noreturn]] void PrintPresetProfiles()
{
  const char* wavDirectory = std::getenv("PRESET_WAV_DIR");
  std::array<std::int16_t, 256> block{};
  const auto render = [&](std::vector<std::int16_t>& audio, std::size_t frames) {
    for (std::size_t done = 0; done < frames; done += block.size())
    {
      RenderFrames(block.data(), block.size());
      audio.insert(audio.end(), block.begin(), block.end());
    }
  };
  const auto finish = [&](const char* id, const std::vector<std::int16_t>& audio, std::size_t held) {
    PrintProfile(id, audio, held);
    if (wavDirectory != nullptr) WriteWav(std::filesystem::path(wavDirectory) / (std::string(id) + ".wav"), audio);
  };
  // PRESET_FROM=<patch> starts there and PRESET_COUNT=<n> profiles only that many (no drums): one
  // preset in a fresh process, since AMY's noise goes on from wherever the presets before it left it.
  // PRESET_RAW=1 leaves out PresetLevels.inc: what the engine gives before the table evens it out.
  const char* from = std::getenv("PRESET_FROM");
  const char* countText = std::getenv("PRESET_COUNT");
  const bool raw = std::getenv("PRESET_RAW") != nullptr;
  const std::size_t first = from != nullptr ? std::strtoul(from, nullptr, 10) : 0;
  const std::size_t last = countText != nullptr ? (std::min)(first + std::strtoul(countText, nullptr, 10), std::size_t{256}) : 256;
  for (std::size_t patch = first; patch < last; ++patch)
  {
    const bool juno = patch < 128;
    const std::size_t index = juno ? patch : patch - 128;
    const std::size_t track = juno ? 1 : 2;
    char id[32];
    if (juno) std::snprintf(id, sizeof(id), "juno.%c%zu%zu", index < 64 ? 'a' : 'b', (index % 64) / 8 + 1, index % 8 + 1);
    else std::snprintf(id, sizeof(id), "dx7.rom%zu%c.%02zu", index / 64 + 1, index % 64 < 32 ? 'a' : 'b', index % 32 + 1);
    EnsureEngine(track, juno ? SynthEngineKind::Juno : SynthEngineKind::Dx7);
    SetEnginePreset(track, id);
    // The preset is loaded by the first block (calls are queued), which also sets its level.
    RenderFrames(block.data(), block.size());
    if (raw) g_engines[track].presetGain = 1.0f;
    for (std::size_t settle = 0; settle < 8; ++settle) RenderFrames(block.data(), block.size());
    assert(g_engines[track].patchNumber == static_cast<int>(patch) && (!raw || g_engines[track].presetGain == 1.0f));
    std::vector<std::int16_t> audio;
    NoteOn(track, 60, 110);
    render(audio, kSampleRate * 8 / 10);
    const std::size_t held = audio.size();
    NoteOff(track, 60);
    render(audio, kSampleRate * 6 / 10);
    finish(id, audio, held);
    for (std::size_t index2 = 0; index2 < 40; ++index2) RenderFrames(block.data(), block.size());
  }
  if (countText != nullptr)
  {
    std::fflush(stdout);
    _Exit(0);
  }
  EnsureEngine(0, SynthEngineKind::Drums);
  SetEnginePreset(0, "drums.808");
  for (std::size_t settle = 0; settle < 8; ++settle) RenderFrames(block.data(), block.size());
  for (const std::uint8_t note : kDrumNotes)
  {
    char id[32];
    std::snprintf(id, sizeof(id), "drums.808.%u", static_cast<unsigned>(note));
    std::vector<std::int16_t> audio;
    NoteOn(0, note, 110);
    render(audio, kSampleRate * 7 / 10);
    NoteOff(0, note);
    finish(id, audio, audio.size());
    for (std::size_t index2 = 0; index2 < 40; ++index2) RenderFrames(block.data(), block.size());
  }
  std::fflush(stdout);
  _Exit(0);
}

// What a rendered stretch holds: its loudness (RMS, dBFS) and how bright it is (the RMS of the
// difference between neighbouring samples against the RMS: a sine's is its frequency, 0.037 at middle
// C, and every harmonic adds to it, a saw's is seven times that).
struct Sound {
  double loudness = -120.0;
  double brightness = 0.0;
};

Sound Listen(std::size_t blocks)
{
  std::array<std::int16_t, 256> block{};
  double sum = 0.0, change = 0.0;
  std::int16_t last = 0;
  for (std::size_t index = 0; index < blocks; ++index)
  {
    RenderFrames(block.data(), block.size());
    for (const std::int16_t sample : block)
    {
      sum += static_cast<double>(sample) * sample;
      change += (static_cast<double>(sample) - last) * (static_cast<double>(sample) - last);
      last = sample;
    }
  }
  Sound sound;
  sound.loudness = 20.0 * std::log10((std::max)(std::sqrt(sum / static_cast<double>(blocks * block.size())), 1.0) / 32767.0);
  sound.brightness = sum > 0.0 ? std::sqrt(change / sum) : 0.0;
  return sound;
}

// A held note of the Wave engine on `track`, after it has settled; then let go until it has rung out.
Sound WaveNote(std::size_t track, std::uint8_t note = 60)
{
  NoteOn(track, note, 110);
  (void)Listen(20);
  const Sound sound = Listen(40);
  NoteOff(track, note);
  (void)Listen(60);
  return sound;
}

// The level a preset is evened out to, as PresetLevels.inc does for the Juno and the DX7: a held middle C
// at -18 dBFS (loudest 0.3 s) unless its peak would pass -6 dBFS.
constexpr double kPresetTargetLoudness = -18.0, kPresetHighestPeak = -6.0;

// Prints each Wave factory preset's level for WaveParameters.h (levelDb), then ends the program.
// WAVE_WAV_DIR=<dir> also writes each preset there as a WAV file to listen to, at the level the table
// has now: a low note, a chord, a high note, two notes left to ring.
[[noreturn]] void PrintWaveLevels()
{
  constexpr double kSilent = -70.0;
  const char* wavDirectory = std::getenv("WAVE_WAV_DIR");
  if (wavDirectory != nullptr) std::filesystem::create_directories(wavDirectory);
  std::array<std::int16_t, 256> block{};
  EnsureEngine(1, SynthEngineKind::Wave);
  for (const wave::FactoryPreset& preset : wave::kFactoryPresets)
  {
    SetEnginePreset(1, preset.id);
    RenderFrames(block.data(), block.size());
    double level = 0.0;
    for (int pass = 0; pass < 4; ++pass)
    {
      g_engines[1].presetGain = static_cast<float>(std::pow(10.0, level / 20.0));
      for (std::size_t settle = 0; settle < 6; ++settle) RenderFrames(block.data(), block.size());
      double peak = 0.0, loudness = 0.0;
      MeasurePresetNote(1, peak, loudness);
      if (loudness < kSilent)
      {
        std::fprintf(stderr, "silent: %s\n", preset.id);
        break;
      }
      const double change = (std::min)(kPresetTargetLoudness - loudness, kPresetHighestPeak - peak);
      if (std::abs(change) < 1.0) break;
      level = std::clamp(level + change, -30.0, 30.0);
    }
    std::printf("%-14s %3d\n", preset.id, static_cast<int>(std::lround(level)));
    if (wavDirectory != nullptr)
    {
      g_engines[1].presetGain = static_cast<float>(std::pow(10.0, preset.levelDb / 20.0));
      for (std::size_t settle = 0; settle < 6; ++settle) RenderFrames(block.data(), block.size());
      std::vector<std::int16_t> audio;
      const auto play = [&](std::initializer_list<int> notes, std::size_t held, std::size_t after) {
        for (const int note : notes) NoteOn(1, static_cast<std::uint8_t>(note), 105);
        for (std::size_t index = 0; index < held + after; ++index)
        {
          if (index == held)
            for (const int note : notes) NoteOff(1, static_cast<std::uint8_t>(note));
          RenderFrames(block.data(), block.size());
          audio.insert(audio.end(), block.begin(), block.end());
        }
      };
      play({36}, 170, 80);
      play({48, 55, 60, 64}, 340, 140);
      play({72}, 130, 70);
      play({60, 67}, 260, 260);
      WriteWav(std::filesystem::path(wavDirectory) / (std::string(preset.name) + ".wav"), audio);
    }
  }
  std::fflush(stdout);
  _Exit(0);
}

// The Wave engine: its voice is the four oscillators its parameters name, every factory preset sounds
// at the evened-out level and stops, and the parameters reach the sound (filter, second oscillator,
// octave, wavetable position, unison, envelopes); the DC blocker leaves no offset, and the track's pan
// places it while its voices stay centred.
void TestWaveEngine()
{
  constexpr std::size_t track = 2;
  // The Wave track alone: the tests before leave tails on other tracks.
  for (std::size_t other = 0; other < kSynthTrackCount; ++other)
  {
    AllNotesOff(other);
    EnsureEngine(other, SynthEngineKind::None);
    SetTrackPan(other, kTrackPanCenter);
    SetTrackGain(other, 1.0f);
    SetTrackMuted(other, false);
  }
  (void)Listen(400);
  const std::uint32_t orphansBefore = ReleasedOrphanVoiceCount();
  EnsureEngine(track, SynthEngineKind::Wave);
  SetEnginePreset(track, wave::kDefaultPreset);
  (void)Listen(4);
  assert(g_engines[track].kind == SynthEngineKind::Wave && UsesAmy(SynthEngineKind::Wave));
  const int synthId = g_engines[track].synthId;
  assert(amy_embed::instrument_get_oscs_per_voice(synthId) == 4);
  std::array<std::uint16_t, MAX_VOICES_PER_INSTRUMENT> voices{};
  assert(amy_embed::instrument_get_num_voices(synthId, voices.data()) == VoiceCountFor(SynthEngineKind::Wave));
  assert(VoiceCountFor(SynthEngineKind::Wave) == 6);
  // The oscillators of a voice: as AMY holds them after the events of the parameters.
  const auto osc = [&](int index) {
    const std::uint16_t base = amy_embed::voice_to_base_osc[voices[0]];
    assert(amy_embed::synth[base + index] != nullptr);
    return amy_embed::synth[base + index];
  };
  const std::uint16_t base = amy_embed::voice_to_base_osc[voices[0]];
  // PPG Sweep: a control oscillator (the filter, both envelopes) over two wavetables, the LFO beside.
  assert(osc(0)->wave == SILENT && osc(0)->chained_osc == base + 2 && osc(2)->chained_osc == base + 3);
  assert(osc(0)->mod_source[0] == base + 1 && osc(2)->mod_source[0] == base + 1 && osc(3)->mod_source[0] == base + 1);
  assert(osc(0)->filter_type == FILTER_LPF24 && osc(2)->wave == WAVETABLE && osc(3)->wave == WAVETABLE);
  assert(osc(2)->preset == amy_embed::pcm_wavetable_base + wave::kTablePpg && osc(3)->preset == amy_embed::pcm_wavetable_base + wave::kTablePpg);
  assert(osc(2)->unison_count == 1);
  // No pan of its own: AMY's centre on every oscillator, the track's pan places the voice.
  for (const int index : {0, 2, 3})
    assert(osc(index)->pan_coefs[amy_embed::COEF_CONST] == 0.5f && osc(index)->pan_coefs[amy_embed::COEF_MOD] == 0.0f);
  // Every parameter of the table reaches its oscillator.
  SetEngineParameter(track, "osc1.wave", wave::kPulse);
  SetEngineParameter(track, "osc1.unison", 5);
  SetEngineParameter(track, "osc2.wave", 0);
  SetEngineParameter(track, "vcf.type", 3);
  SetEngineParameter(track, "lfo.wave", 1);
  (void)Listen(1);
  assert(osc(2)->wave == PULSE && osc(2)->unison_count == 5 && osc(3)->amp_coefs[amy_embed::COEF_CONST] == 0.0f);
  assert(osc(0)->filter_type == FILTER_HPF && osc(1)->wave == SINE);
  SetEngineParameter(track, "osc1.wave", wave::kTableSineSaw);
  SetEngineParameter(track, "osc1.unison", 1);
  SetEngineParameter(track, "vcf.type", 2);
  (void)Listen(1);
  assert(osc(2)->wave == WAVETABLE && osc(2)->preset == amy_embed::pcm_wavetable_base + wave::kTableSineSaw && osc(0)->filter_type == FILTER_BPF);
  // A value past its range is held to it.
  SetEngineParameter(track, "osc1.unison", 99);
  (void)Listen(1);
  assert(g_engines[track].wave[wave::kOsc1Unison] == wave::kMaxUnison && osc(2)->unison_count == wave::kMaxUnison);
  // A preset brings its own values back, edits and all gone.
  SetEnginePreset(track, wave::kDefaultPreset);
  (void)Listen(1);
  assert(g_engines[track].wave == wave::FindFactoryPreset(wave::kDefaultPreset)->values && osc(2)->unison_count <= 1);
  assert(g_engines[track].presetGain == static_cast<float>(std::pow(10.0f, wave::FindFactoryPreset(wave::kDefaultPreset)->levelDb / 20.0f)));

  for (const wave::FactoryPreset& preset : wave::kFactoryPresets)
  {
    SetEnginePreset(track, preset.id);
    (void)Listen(4);
    // Evened out (WaveParameters.h's levelDb, PRINT_WAVE_LEVELS=1): at the target, or held below it by
    // its peak.
    double peak = 0.0, loudness = 0.0;
    MeasurePresetNote(track, peak, loudness);
    const bool even = std::abs(loudness - kPresetTargetLoudness) <= 2.0 || (loudness < kPresetTargetLoudness && peak > kPresetHighestPeak - 2.0);
    if (!even || peak > kPresetHighestPeak + 2.0) std::fprintf(stderr, "wave preset %s: %.1f dB, peak %.1f dB\n", preset.id, loudness, peak);
    assert(even && peak <= kPresetHighestPeak + 2.0);
    // Its first 0.35 s: a pluck has gone by the time a pad has arrived.
    NoteOn(track, 60, 110);
    const Sound start = Listen(60);
    NoteOff(track, 60);
    assert(start.loudness > -40.0);
    // Let go, every preset is silent within three seconds: no voice left sounding, no note held.
    (void)Listen(500);
    assert(Listen(20).loudness < -80.0);
    const NoteSet notes = HeldNotes(track);
    assert(std::all_of(notes.begin(), notes.end(), [](std::uint32_t word) { return word == 0; }));
  }

  // A plain saw: the lowpass closes on it, the highpass takes its body away.
  SetEnginePreset(track, "wave.init");
  SetEngineParameter(track, "vcf.keyboard", 0);
  const Sound open = WaveNote(track);
  SetEngineParameter(track, "vcf.cutoff", 40);
  const Sound closed = WaveNote(track);
  assert(closed.brightness < open.brightness * 0.5 && closed.loudness < open.loudness - 3.0);
  SetEngineParameter(track, "vcf.type", 3);
  SetEngineParameter(track, "vcf.cutoff", 110);
  const Sound high = WaveNote(track);
  assert(high.brightness > open.brightness && high.loudness < open.loudness - 6.0);
  SetEngineParameter(track, "vcf.type", 0);
  // Envelope 2 opens a closed filter while it lasts.
  SetEngineParameter(track, "vcf.cutoff", 40);
  SetEngineParameter(track, "env2.sustain", 127);
  SetEngineParameter(track, "vcf.env", 40);
  assert(WaveNote(track).brightness > closed.brightness * 1.5);
  SetEngineParameter(track, "vcf.env", 0);
  SetEngineParameter(track, "env2.sustain", 0);
  // The LFO on the filter moves it: the level of a closed resonant saw wavers.
  SetEngineParameter(track, "vcf.lfo", 127);
  SetEngineParameter(track, "lfo.rate", 60);
  {
    NoteOn(track, 60, 110);
    (void)Listen(10);
    double quietest = 0.0, loudest = -200.0;
    for (int window = 0; window < 12; ++window)
    {
      const double level = Listen(8).loudness;
      quietest = window == 0 ? level : (std::min)(quietest, level);
      loudest = (std::max)(loudest, level);
    }
    NoteOff(track, 60);
    (void)Listen(60);
    assert(loudest - quietest > 3.0);
  }
  SetEngineParameter(track, "vcf.lfo", 0);
  SetEngineParameter(track, "vcf.cutoff", 100);

  // An octave up is brighter; the level follows LEVEL and silence follows zero.
  SetEngineParameter(track, "osc1.octave", 1);
  assert(WaveNote(track).brightness > open.brightness * 1.25);
  SetEngineParameter(track, "osc1.octave", 0);
  SetEngineParameter(track, "amp.level", 50);
  assert(WaveNote(track).loudness < open.loudness - 4.0);
  SetEngineParameter(track, "amp.level", 0);
  assert(WaveNote(track).loudness < -80.0);
  SetEngineParameter(track, "amp.level", 100);

  // The second oscillator: OFF it is not there (MIX does nothing); on, MIX crosses to it, and an
  // octave above it makes the sound brighter.
  SetEngineParameter(track, "osc.mix", 127);
  assert(std::abs(WaveNote(track).loudness - open.loudness) < 1.0);
  SetEngineParameter(track, "osc2.wave", wave::kSine + 1);
  const Sound sine = WaveNote(track);
  assert(sine.brightness < open.brightness * 0.5);  // the saw behind its lowpass has a third of its highs left
  SetEngineParameter(track, "osc2.tune", 12);
  assert(WaveNote(track).brightness > sine.brightness * 1.7);
  SetEngineParameter(track, "osc.mix", 0);
  assert(std::abs(WaveNote(track).brightness - open.brightness) < open.brightness * 0.15);
  SetEngineParameter(track, "osc2.wave", 0);
  SetEngineParameter(track, "osc2.tune", 0);
  SetEngineParameter(track, "osc.mix", 64);

  // A wavetable: POSITION changes the wave (PPG runs from a sine to ever more harmonics).
  SetEngineParameter(track, "osc1.wave", wave::kTablePpg);
  SetEngineParameter(track, "osc1.position", 0);
  const Sound start = WaveNote(track);
  SetEngineParameter(track, "osc1.position", 127);
  const Sound end = WaveNote(track);
  assert(start.loudness > -40.0 && end.brightness > start.brightness * 2.0);
  // ... and envelope 2 moves it: from the sine end, a full POS ENV holds it at the other.
  SetEngineParameter(track, "osc1.position", 0);
  SetEngineParameter(track, "env2.sustain", 127);
  SetEngineParameter(track, "pos.env", 63);
  assert(WaveNote(track).brightness > start.brightness * 2.0);
  SetEngineParameter(track, "pos.env", 0);
  SetEngineParameter(track, "env2.sustain", 0);
  // The last cycle of SIN-SAW is nearly all offset: the voice's DC blocker leaves none of it in a
  // held note.
  SetEngineParameter(track, "osc1.wave", wave::kTableSineSaw);
  SetEngineParameter(track, "osc1.position", 127);
  {
    NoteOn(track, 60, 110);
    (void)Listen(60);
    std::array<std::int16_t, 256> block{};
    double sum = 0.0, power = 0.0;
    for (int index = 0; index < 40; ++index)
    {
      RenderFrames(block.data(), block.size());
      for (const std::int16_t sample : block)
      {
        sum += sample;
        power += static_cast<double>(sample) * sample;
      }
    }
    NoteOff(track, 60);
    (void)Listen(60);
    const double count = 40.0 * block.size();
    assert(power / count > 100.0 && std::abs(sum / count) < 0.05 * std::sqrt(power / count));
    // Rung out, the blocker is back at rest for the voice's next note.
    assert(std::all_of(g_waveDc.begin(), g_waveDc.end(), [](const WaveDcState& state) { return state.in == 0 && state.out == 0; }));
  }
  SetEngineParameter(track, "osc1.position", 0);
  SetEngineParameter(track, "osc1.wave", wave::kSaw);

  // Unison keeps the level of one copy (AMY normalises its power), and spreads the copies.
  SetEngineParameter(track, "osc1.unison", 7);
  SetEngineParameter(track, "osc1.spread", 90);
  assert(std::abs(WaveNote(track).loudness - open.loudness) < 3.0);
  SetEngineParameter(track, "osc1.unison", 1);
  SetEngineParameter(track, "vcf.keyboard", 64);

  // A slow attack: the note starts quieter than it becomes.
  SetEngineParameter(track, "env.attack", 127);
  NoteOn(track, 60, 110);
  const Sound early = Listen(10);
  (void)Listen(160);
  const Sound late = Listen(20);
  NoteOff(track, 60);
  (void)Listen(60);
  assert(early.loudness < late.loudness - 10.0);
  SetEngineParameter(track, "env.attack", 2);

  // A chord on all six voices and a seventh note on top: a voice is taken, nothing stays held.
  for (const std::uint8_t note : {48, 52, 55, 59, 62, 65, 69}) NoteOn(track, note, 100);
  (void)Listen(20);
  for (const std::uint8_t note : {48, 52, 55, 59, 62, 65, 69}) NoteOff(track, note);
  (void)Listen(200);
  assert(Listen(20).loudness < -80.0 && ReleasedOrphanVoiceCount() == orphansBefore);

  // The track's pan places it (AMY's law, as every AMY track): hard right leaves the left side silent.
  SetTrackPan(track, kTrackPanRight);
  {
    NoteOn(track, 60, 110);
    std::array<std::int16_t, 2 * 2048> stereo{};
    for (int pass = 0; pass < 3; ++pass) (void)RenderStereoFrames(stereo.data(), 2048);
    double sides[2]{};
    for (std::size_t index = 0; index < stereo.size(); ++index) sides[index % 2] = (std::max)(sides[index % 2], std::abs(double(stereo[index])));
    NoteOff(track, 60);
    (void)Listen(60);
    assert(sides[1] > 1000.0 && sides[0] <= 2.0);
  }
  SetTrackPan(track, kTrackPanCenter);

  // The engine itself: its presets are the table's, a preset's values are the table's, and an edit
  // shows as one.
  WaveSynthEngine engine;
  assert(engine.CurrentPresetId() == wave::kDefaultPreset && !engine.HasEdits());
  SynthParameterInfo info;
  assert(engine.GetParameterInfo("osc1.wave", info) && info.value == wave::kTablePpg && info.kind == SynthParameterKind::Choice);
  assert(engine.DescribeParameterValue("osc1.wave") == "PPG" && engine.DescribeParameterValue("osc2.wave") == "PPG");
  assert(engine.LoadPreset("wave.init") && engine.DescribeParameterValue("osc2.wave") == "OFF");
  assert(engine.SetParameterValue("osc2.tune", 7) && engine.DescribeParameterValue("osc2.tune") == "+7" && engine.HasEdits());
  assert(engine.ListPresets({0, 64}).totalCount == wave::kFactoryPresets.size());
  assert(engine.ListParameters({0, 64}).totalCount == wave::kParams.size() + 7);
  for (const wave::ParamInfo& parameter : wave::kParams)
    assert(std::string_view(parameter.id).size() <= 15 && std::string_view(parameter.label).size() <= 15 && parameter.minimum < parameter.maximum &&
           parameter.defaultValue >= parameter.minimum && parameter.defaultValue <= parameter.maximum);
  for (const wave::FactoryPreset& preset : wave::kFactoryPresets)
    for (std::size_t index = 0; index < wave::kParams.size(); ++index)
      assert(preset.values[index] >= wave::kParams[index].minimum && preset.values[index] <= wave::kParams[index].maximum);

  // The screen's picture of a wave: a saw falls, SIN-SAW starts as a sine, a pulse thins with POS.
  std::array<std::int8_t, 64> cycle{};
  WaveCycle(wave::kSaw, 0.0f, cycle.data(), cycle.size());
  assert(cycle.front() > 100 && cycle.back() < -100);
  WaveCycle(wave::kTableSineSaw, 0.0f, cycle.data(), cycle.size());
  assert(*std::max_element(cycle.begin(), cycle.end()) > 60 && *std::min_element(cycle.begin(), cycle.end()) < -60);
  WaveCycle(wave::kPulse, 1.0f, cycle.data(), cycle.size());
  assert(std::count(cycle.begin(), cycle.end(), std::int8_t{127}) > 56);

  EnsureEngine(track, SynthEngineKind::None);
  (void)Listen(8);
}

// RENDER_PRESET_AB=<folder> RENDER_PRESET_AB_TAG=<before|after> RENDER_PRESET_AB_IDS=<id,id,...>: each
// preset as the device plays it with the PresetLevels.inc this build has, for comparing two tables by
// ear: <id>-<tag>.wav (stereo 16-bit 44.1 kHz through the output stage, RenderStereoFrames) with a held
// C4 of 2 s and its release, then C4 E4 G4 C5 a quarter of a second each, and the tail; one line a preset
// on stdout: id, its table entry, loudness and peak (MeasurePresetNote, four notes). Ends the program.
[[noreturn]] void RenderPresetAb()
{
  const std::filesystem::path folder = std::getenv("RENDER_PRESET_AB");
  const char* tagText = std::getenv("RENDER_PRESET_AB_TAG");
  const char* idsText = std::getenv("RENDER_PRESET_AB_IDS");
  const std::string tag = tagText != nullptr ? tagText : "render";
  std::filesystem::create_directories(folder);
  std::array<std::int16_t, 2 * 256> block{};
  std::string ids = idsText != nullptr ? idsText : "juno.a11,dx7.rom1a.11";
  for (std::size_t start = 0; start < ids.size();)
  {
    const std::size_t comma = ids.find(',', start);
    const std::string id = ids.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
    start = comma == std::string::npos ? ids.size() : comma + 1;
    if (id.empty()) continue;
    const bool juno = id.rfind("juno.", 0) == 0;
    const std::size_t track = juno ? 1 : 2;
    for (std::size_t other = 0; other < kSynthTrackCount; ++other) EnsureEngine(other, SynthEngineKind::None);
    for (int index = 0; index < 40; ++index) RenderStereoFrames(block.data(), 256);
    const auto fresh = [&]() {
      EnsureEngine(track, SynthEngineKind::None);
      RenderStereoFrames(block.data(), 256);
      EnsureEngine(track, juno ? SynthEngineKind::Juno : SynthEngineKind::Dx7);
      SetEnginePreset(track, id);
      for (int index = 0; index < 20; ++index) RenderStereoFrames(block.data(), 256);
    };
    fresh();
    std::vector<std::int16_t> audio;
    const auto play = [&](double seconds) {
      for (std::size_t frames = static_cast<std::size_t>(seconds * kSampleRate); frames > 0;)
      {
        const std::size_t now = (std::min)(frames, std::size_t{256});
        RenderStereoFrames(block.data(), now);
        audio.insert(audio.end(), block.begin(), block.begin() + 2 * now);
        frames -= now;
      }
    };
    NoteOn(track, 60, 110);
    play(2.0);
    NoteOff(track, 60);
    play(0.8);
    for (const std::uint8_t note : {60, 64, 67, 72})
    {
      NoteOn(track, note, 110);
      play(0.22);
      NoteOff(track, note);
      play(0.03);
    }
    play(1.2);
    WriteWav(folder / (id + "-" + tag + ".wav"), audio, 2);
    fresh();
    double peak = 0.0, loudness = 0.0;
    MeasurePresetNote(track, peak, loudness, kPresetLevelNotes);
    const int patch = g_engines[track].patchNumber;
    std::printf("%s entry %d loudness %.1f peak %.1f\n", id.c_str(), static_cast<int>(kPresetLevels[std::clamp(patch, 0, 255)]), loudness, peak);
  }
  std::fflush(stdout);
  _Exit(0);
}

}  // namespace

int main()
{
#if defined(_MSC_VER)
  _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
  _set_error_mode(_OUT_TO_STDERR);
  _CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
  _CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
#endif
  using namespace synth;
  using namespace synth::audio;
  storageRoot = std::filesystem::current_path() / ("synth-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  synth::storage::EnsureLayout();
  std::array<std::int16_t, 2048> pcm{};
  const auto energy = [&]() { return std::accumulate(pcm.begin(), pcm.end(), std::uint64_t{0}, [](auto n, auto v) { return n + std::abs(int(v)); }); };
  const auto oscillator = [](std::uint8_t synthId, int oscillatorId) {
    void* cursor = nullptr;
    amy_event event;
    do {
      cursor = amy_embed::yield_synth_events(synthId, &event, false, cursor);
      if (event.osc == oscillatorId) return event;
    } while (cursor);
    assert(false);
    return event;
  };

  if (std::getenv("PRINT_PRESET_LEVELS") != nullptr) PrintPresetLevels();
  if (std::getenv("PRINT_PRESET_PROFILE") != nullptr) PrintPresetProfiles();
  if (std::getenv("RENDER_PRESET_AB") != nullptr) RenderPresetAb();
  if (std::getenv("PRINT_WAVE_LEVELS") != nullptr) PrintWaveLevels();
  {
    device::SynthAudioRenderProvider provider;
    std::array<std::int16_t, 6> block;
    block.fill(99);
    provider.RenderStereo(block.data(), 3);
    assert((block == std::array<std::int16_t, 6>{0, 0, 0, 0, 0, 0}));
    provider.renderStereoFrames = [](std::int16_t* out, std::size_t) -> std::size_t {
      out[0] = -40; out[1] = 70;
      return 1;
    };
    provider.RenderStereo(block.data(), 3);
    assert((block == std::array<std::int16_t, 6>{-40, 70, 0, 0, 0, 0}));
  }
  // An asymmetric line signal must keep its channel order and frame count across a block boundary.
  {
    SetLineInput([](std::int16_t* out, std::size_t frames) {
      for (std::size_t i = 0; i < frames; ++i) {
        out[2 * i] = 3000;
        out[2 * i + 1] = -7000;
      }
      return frames;
    });
    constexpr std::size_t frames = kAmyFramesPerBlock + 7;
    std::array<std::int16_t, 2 * frames + 2> out{};
    out.front() = out.back() = 1234;
    assert(RenderStereoFrames(out.data() + 1, frames) == frames);
    for (std::size_t i = 0; i < frames; ++i) {
      assert(std::abs(out[1 + 2 * i] - 3000) <= 2);
      assert(std::abs(out[2 + 2 * i] + 7000) <= 2);
    }
    assert(out.front() == 1234 && out.back() == 1234);
    SetLineInput(nullptr);
  }
  EnsureEngine(0, SynthEngineKind::Sampler);
  NoteOn(0, 60, 127);
  RenderFrames(pcm.data(), pcm.size());
  assert(energy() == 0); // Empty slots never synthesize a fallback tone.
  auto sample = std::make_shared<SampleBuffer>();
  sample->frameCount = 32;
  sample->frames = std::make_unique<std::int16_t[]>(sample->frameCount);
  std::fill_n(sample->frames.get(), sample->frameCount, 20000);
  SetSamplerFrames(0, sample, kSampleRate);
  NoteOn(0, 60, 127);
  RenderFrames(pcm.data(), pcm.size());
  assert(energy() > 0);
  assert(std::all_of(pcm.begin() + 32, pcm.end(), [](auto v) { return v == 0; })); // No release-time wrap.
  SetEngineParameter(0, "sample.loop", 1);
  NoteOn(0, 60, 127);
  RenderFrames(pcm.data(), pcm.size());
  assert(std::any_of(pcm.begin() + 128, pcm.end(), [](auto v) { return v != 0; }));
  SetSamplerFrames(0, {}, kSampleRate);
  RenderFrames(pcm.data(), pcm.size());
  assert(energy() == 0 && sample.use_count() == 1);
  assert(!g_fx.core && !g_fx.floatPath); // Effects allocate nothing until a setting needs them.

  // A long sample on the card plays exactly as the same sample in RAM, also pitched and past the
  // first blocks, as long as the card keeps up.
  {
    constexpr std::size_t kFrames = 12000;
    auto inRam = std::make_shared<SampleBuffer>();
    inRam->frameCount = kFrames;
    inRam->frames = std::make_unique<std::int16_t[]>(kFrames);
    for (std::size_t frame = 0; frame < kFrames; ++frame) inRam->frames[frame] = static_cast<std::int16_t>((frame % 200) * 150 - 15000);
    const auto path = storageRoot / "long.pcm";
    {
      std::ofstream file(path, std::ios::binary);
      file.write(reinterpret_cast<const char*>(inRam->frames.get()), static_cast<std::streamsize>(kFrames * sizeof(std::int16_t)));
    }
    auto onCard = std::make_shared<SampleBuffer>();
    onCard->frameCount = kFrames;
    onCard->stream = SampleStream::Open(path.string(), 0, kFrames);
    assert(onCard->stream);
    SetEngineParameter(0, "sample.loop", 0);
    const auto play = [&](const SharedSampleBuffer& buffer) {
      SetSamplerFrames(0, buffer, kSampleRate);
      RenderFrames(pcm.data(), 256);
      std::this_thread::sleep_for(std::chrono::milliseconds(40));  // the start blocks arrive
      NoteOn(0, 72, 127);
      std::vector<std::int16_t> output;
      for (int block = 0; block < 40; ++block)
      {
        RenderFrames(pcm.data(), 256);
        output.insert(output.end(), pcm.begin(), pcm.begin() + 256);
        std::this_thread::sleep_for(std::chrono::milliseconds(8));
      }
      AllNotesOff(0);
      SetSamplerFrames(0, {}, kSampleRate);
      RenderFrames(pcm.data(), 256);
      return output;
    };
    const auto fromRam = play(inRam);
    assert(std::any_of(fromRam.begin(), fromRam.end(), [](auto v) { return v != 0; }));
    assert(play(onCard) == fromRam);
  }

  Dx7SynthEngine dx7;
  assert(dx7.Init({0, 0x4100, "regression-dx7"}));
  // Validate the complete ROM bank, including offsets after the operator blocks.
  for (const auto& preset : Dx7FactoryPresets())
  {
    assert(dx7.LoadPreset(std::string(preset.id)));
    assert(dx7.RestoreState(dx7.CaptureState()));
    RenderFrames(pcm.data(), pcm.size());
    assert(g_engines[0].noteOffset >= -24 && g_engines[0].noteOffset <= 24);
  }
  assert(dx7.LoadPreset("dx7.rom1a.01"));
  NoteOn(0, 60, 100);
  RenderFrames(pcm.data(), pcm.size());
  const auto brassEnergy = energy();
  assert(brassEnergy > 0);
  for (int op = 1; op <= 6; ++op) assert(dx7.SetParameterValue("op" + std::to_string(op) + ".output", 0));
  RenderFrames(pcm.data(), pcm.size());
  RenderFrames(pcm.data(), pcm.size());
  assert(energy() < brassEnergy / 10);
  assert(dx7.LoadPreset("dx7.rom1a.01"));
  SynthParameterInfo parameter;
  assert(dx7.GetParameterInfo("global.algorithm", parameter) && parameter.value == factory::kDx7[0][134] + 1);
  assert(dx7.GetParameterInfo("op1.output", parameter) && parameter.value == factory::kDx7[0][121]);
  assert(!dx7.GetParameterInfo("op1.velocity", parameter));
  assert(dx7.SetParameterValue("global.algorithm", 32));
  assert(dx7.SetParameterValue("op1.output", 41));
  assert(dx7.SetParameterValue("global.transpose", -7));
  assert(dx7.SavePreset("", "Restorable Brass"));
  const SynthEngineState saved = dx7.CaptureState();
  assert(saved.basePresetId == "dx7.rom1a.01" && saved.presetId == "user.1");
  assert(dx7.LoadPreset("dx7.rom1a.11"));
  assert(dx7.LoadPreset(saved.presetId));
  assert(dx7.CaptureState().values == saved.values);
  RenderFrames(pcm.data(), pcm.size());
  assert(g_engines[0].patchNumber == 128 && g_engines[0].dx7[134] == 31 && g_engines[0].dx7[121] == 41 && g_engines[0].noteOffset == -7);
  assert(oscillator(1, 0).algorithm == 32);
  assert(std::abs(oscillator(1, 7).amp_coefs[amy_embed::COEF_CONST] - 2.0f * Dx7Level(41)) < 0.0001f);
  SynthEngineState invalid = saved;
  invalid.values["op1.output"] = 100;
  assert(!dx7.RestoreState(invalid) && dx7.CaptureState().values == saved.values);
  Dx7SynthEngine reopened;
  assert(reopened.Init({1, 0x4101, "regression-reopen"}));
  assert(reopened.LoadPreset("user.1"));
  assert(reopened.CaptureState().basePresetId == saved.basePresetId && reopened.CaptureState().values == saved.values);
  assert(reopened.SavePreset("", "Second Track"));
  assert(reopened.CurrentPresetId() == "user.2");
  assert(dx7.SavePreset("", "Third Track"));
  assert(dx7.CurrentPresetId() == "user.3");
  const auto bank = storageRoot / "DX7" / "user.ccpreset";
  std::filesystem::rename(bank, bank.string() + ".bak");
  Dx7SynthEngine recovered;
  assert(recovered.Init({2, 0x4102, "regression-recovery"}));
  assert(recovered.LoadPreset("user.3"));
  // Failed writes and corrupt existing banks leave the current sound and disk data intact.
  const auto failedWriteState = recovered.CaptureState();
  std::filesystem::create_directory(bank.string() + ".tmp");
  assert(!recovered.SavePreset("user.3", "Must Fail"));
  assert(recovered.CaptureState().values == failedWriteState.values && recovered.CurrentPresetName() == failedWriteState.presetName);
  std::filesystem::remove(bank.string() + ".tmp");
  { std::ofstream corrupt(bank); corrupt << "INVALID BANK"; }
  assert(!recovered.SavePreset("user.3", "Must Still Fail"));
  { std::ifstream unchanged(bank); std::string text; std::getline(unchanged, text); assert(text == "INVALID BANK"); }

  // Staged project engines take the existing route without a new MIDI port allocation.
  Dx7SynthEngine staged;
  assert(staged.RestoreState(saved));
  std::filesystem::remove(bank); // The valid backup remains available for catalog refresh.
  assert(staged.RefreshPresetCatalog());
  assert(staged.ListPresets({0, 200}).totalCount == 131);
  assert(staged.CanReplace(dx7));
  const auto previousPort = dx7.PortId();
  staged.ReplaceBinding(dx7);
  assert(staged.PortId() == previousPort && dx7.PortId() == midi::MIDI_PORT_INVALID);
  assert(staged.CaptureState().values == saved.values && staged.CurrentPresetName() == saved.presetName);
  assert(!recovered.CanReplace(staged) && !dx7.CanReplace(dx7));

  // Render the real AMY backend: mute removes a Juno voice after the queued block drains.
  EnsureEngine(0, SynthEngineKind::None);
  EnsureEngine(1, SynthEngineKind::None);
  EnsureEngine(2, SynthEngineKind::None);
  RenderFrames(pcm.data(), pcm.size());
  JunoSynthEngine juno;
  assert(juno.Init({3, 0x4103, "regression-juno"}));
  for (const auto& preset : JunoFactoryPresets())
  {
    assert(juno.LoadPreset(std::string(preset.id)));
    assert(juno.RestoreState(juno.CaptureState()));
    RenderFrames(pcm.data(), pcm.size());
  }
  assert(juno.LoadPreset("juno.a51"));
  assert(juno.GetParameterInfo("vcf.cutoff", parameter) && parameter.value == factory::kJuno[32][5]);
  NoteOn(3, 60, 100);
  RenderFrames(pcm.data(), pcm.size());
  assert(energy() > 0);
  assert(juno.SetParameterValue("vca.level", 0));
  RenderFrames(pcm.data(), pcm.size());
  RenderFrames(pcm.data(), pcm.size());
  assert(energy() == 0);
  assert(juno.SetParameterValue("dco.range", 2));
  assert(juno.SetParameterValue("dco.pwm", 80));
  assert(juno.SetParameterValue("env.attack", 127));
  RenderFrames(pcm.data(), pcm.size());
  assert((g_engines[3].juno[16] & 7) == 4 && g_engines[3].juno[3] == 80 && g_engines[3].juno[11] == 127);
  assert(std::abs(oscillator(4, 2).freq_coefs[amy_embed::COEF_CONST] - 880.0f) < 0.01f);
  const auto envelope = oscillator(4, 0);
  assert(((g_engines[3].juno[17] & 4) ? envelope.eg1_times[0] : envelope.eg0_times[0]) == 1022);
  // Juno A12 carries +7/-3/-3 dB EQ and A13 carries -8/0/0 dB in AMY's ROM.
  // Loading either track must leave the shared master flat, independent of order.
  const auto assertFlatMaster = []() {
    for (const auto gain : amy_embed::amy_global.bus[0]->eq.eq) assert(std::abs(S2F(gain) - 1.0f) < 0.000001f);
  };
  EnsureEngine(0, SynthEngineKind::Juno);
  SetEnginePreset(0, "juno.a12");
  RenderFrames(pcm.data(), pcm.size());
  assertFlatMaster();
  const float firstTrackLevel = oscillator(1, 0).amp_coefs[amy_embed::COEF_CONST];
  SetEnginePreset(3, "juno.a13");
  RenderFrames(pcm.data(), pcm.size());
  assertFlatMaster();
  assert(oscillator(1, 0).amp_coefs[amy_embed::COEF_CONST] == firstTrackLevel);
  SetEnginePreset(3, "juno.a13");
  SetEnginePreset(0, "juno.a12");
  RenderFrames(pcm.data(), pcm.size());
  assertFlatMaster();
  assert(oscillator(1, 0).amp_coefs[amy_embed::COEF_CONST] == firstTrackLevel);
  // Engine switches can enqueue sampler cleanup after the new synth has already
  // received a sequencer note. Cleanup must not erase AMY's note-off bookkeeping.
  EnsureEngine(3, SynthEngineKind::None);
  SetEnginePreset(0, "juno.a51");
  NoteOn(0, 60, 100);
  RenderFrames(pcm.data(), pcm.size());
  assert(energy() > 0);
  SetSamplerFrames(0, {}, kSampleRate);
  RenderFrames(pcm.data(), pcm.size());
  assert(g_engines[0].activeNotes[60]);
  AllNotesOff(0);
  // Allow the AMY filter/release tail to decay before checking the output.
  for (int block = 0; block < 24; ++block) RenderFrames(pcm.data(), pcm.size());
  assert(energy() == 0);

  DrumsSynthEngine drums;
  assert(drums.Init({0, 0x4104, "regression-drums"}));
  assert(drums.ListParameters({0, 32}).totalCount == 16); // 8 kit levels, master and 7 track effects.
  assert(drums.CurrentPresetId() == "drums.808");
  const auto stopDrums = [&]() {
    AllNotesOff(0);
    for (int block = 0; block < 4; ++block) RenderFrames(pcm.data(), pcm.size());
    assert(energy() == 0);
  };
  std::array<std::array<std::int16_t, 2048>, 8> drumAudio;
  for (std::size_t i = 0; i < kDrumNotes.size(); ++i)
  {
    stopDrums();
    assert(drums.SetParameterValue(kDrumParameterIds[i], 127));
    NoteOn(0, kDrumNotes[i], 127);
    RenderFrames(pcm.data(), pcm.size());
    const auto loud = energy();
    assert(loud > 0);
    drumAudio[i] = pcm;
    for (std::size_t j = 0; j < i; ++j) assert(drumAudio[i] != drumAudio[j]);
    stopDrums();
    assert(drums.SetParameterValue(kDrumParameterIds[i], 32));
    NoteOn(0, kDrumNotes[i], 127);
    RenderFrames(pcm.data(), pcm.size());
    assert(energy() > 0 && energy() < loud / 2);
    stopDrums();
    assert(drums.SetParameterValue(kDrumParameterIds[i], 0));
    NoteOn(0, kDrumNotes[i], 127);
    RenderFrames(pcm.data(), pcm.size());
    assert(energy() == 0);
    assert(drums.SetParameterValue(kDrumParameterIds[i], 100));
  }
  assert(drums.SetParameterValue("master.level", 0));
  for (auto note : kDrumNotes) NoteOn(0, note, 127);
  RenderFrames(pcm.data(), pcm.size());
  assert(energy() == 0);
  stopDrums();
  assert(drums.SetParameterValue("master.level", 100));
  NoteOn(0, 46, 127);
  RenderFrames(pcm.data(), pcm.size());
  NoteOff(0, 46);
  RenderFrames(pcm.data(), pcm.size());
  assert(energy() > 0 && g_engines[0].activeNotes[46]); // Open-hat tail survives key release.
  NoteOn(0, 42, 127);
  RenderFrames(pcm.data(), pcm.size());
  assert(!g_engines[0].activeNotes[46]);
  for (int block = 0; block < 4; ++block) RenderFrames(pcm.data(), pcm.size());
  assert(energy() == 0); // Closed hat chokes the longer open-hat voice.
  NoteOn(0, 46, 127);
  RenderFrames(pcm.data(), pcm.size());
  assert(energy() > 0);
  NoteOff(0, 46);
  stopDrums(); // Explicit stop cancels even a released key's remaining tail.
  NoteOn(0, 60, 127); // Unsupported pads and malformed MIDI notes are silent.
  NoteOn(0, 128, 127);
  NoteOff(0, 255);
  RenderFrames(pcm.data(), pcm.size());
  assert(energy() == 0 && std::none_of(g_engines[0].activeNotes.begin(), g_engines[0].activeNotes.end(), [](bool active) { return active; }));

  assert(drums.SetParameterValue("kick.level", 37));
  assert(drums.SetParameterValue("master.level", 83));
  assert(drums.SavePreset("", "Quiet Kick"));
  const auto savedDrums = drums.CaptureState();
  assert(savedDrums.basePresetId == "drums.808");
  assert(drums.LoadPreset("drums.808"));
  assert(drums.LoadPreset(savedDrums.presetId));
  RenderFrames(pcm.data(), pcm.size());
  assert(g_engines[0].drumLevels[0] == 37 && g_engines[0].drumMaster == 83);
  DrumsSynthEngine restoredDrums;
  assert(restoredDrums.RefreshPresetCatalog() && restoredDrums.LoadPreset(savedDrums.presetId));
  assert(restoredDrums.CaptureState().values == savedDrums.values);
  assert(restoredDrums.CanReplace(drums));
  restoredDrums.ReplaceBinding(drums);
  NoteOn(0, 46, 127);
  RenderFrames(pcm.data(), pcm.size());
  assert(restoredDrums.LoadPreset("drums.808"));
  RenderFrames(pcm.data(), pcm.size());
  assert(energy() == 0 && g_engines[0].drumMaster == 100 && g_engines[0].drumLevels[0] == 100);

  // Stress all voice-budget extremes and repeated reallocations without raising
  // the 24-voice/160-osc limits. Each track must retain its assigned voice count.
  const std::array<SynthEngineKind, 4> kinds{{SynthEngineKind::Drums, SynthEngineKind::Juno, SynthEngineKind::Dx7, SynthEngineKind::Sampler}};
  for (int pass = 0; pass < 12; ++pass)
  {
    for (std::size_t track = 0; track < kSynthTrackCount; ++track)
    {
      const auto kind = pass < 4 ? kinds[pass] : kinds[(track + pass) % kinds.size()];
      EnsureEngine(track, kind);
      if (kind == SynthEngineKind::Drums) SetEnginePreset(track, "drums.808");
      else if (kind == SynthEngineKind::Juno) SetEnginePreset(track, "juno.a51");
      else if (kind == SynthEngineKind::Dx7) SetEnginePreset(track, "dx7.rom1a.01");
      else SetSamplerFrames(track, sample, kSampleRate);
      NoteOn(track, kind == SynthEngineKind::Drums ? 46 : 60, 100);
    }
    RenderFrames(pcm.data(), pcm.size());
    assert(energy() > 0);
    std::array<bool, kAmyMaxOscs> occupied{};
    for (std::size_t track = 0; track < kSynthTrackCount; ++track)
    {
      const auto& state = g_engines[track];
      if (UsesAmy(state.kind))
      {
        std::array<std::uint16_t, kAmyMaxVoices> voices{};
        const int count = amy_embed::instrument_get_num_voices(static_cast<std::uint8_t>(track + 1), voices.data());
        assert(count == VoiceCountFor(state.kind));
        const int oscs = state.kind == SynthEngineKind::Dx7 ? 8 : state.kind == SynthEngineKind::Juno ? 6 : 1;
        for (int voice = 0; voice < count; ++voice)
        {
          const auto base = amy_embed::voice_to_base_osc[voices[voice]];
          assert(base + oscs <= kAmyMaxOscs);
          for (int osc = base; osc < base + oscs; ++osc)
          {
            assert(!occupied[osc] && amy_embed::osc_to_voice[osc] == voices[voice]);
            occupied[osc] = true;
          }
        }
      }
      AllNotesOff(track);
    }
  }
  for (std::size_t track = 0; track < kSynthTrackCount; ++track) EnsureEngine(track, SynthEngineKind::None);
  RenderFrames(pcm.data(), pcm.size());
  assert(energy() == 0);
  EnsureEngine(0, SynthEngineKind::Juno);
  NoteOn(0, 128, 127);
  NoteOff(0, 255);
  RenderFrames(pcm.data(), pcm.size());
  assert(energy() == 0 && std::none_of(g_engines[0].activeNotes.begin(), g_engines[0].activeNotes.end(), [](bool active) { return active; }));

  // Track mixer: real-time gain and mute on every engine kind, measured on rendered audio.
  const auto rms = [&]() {
    double sum = 0.0;
    for (const auto v : pcm) sum += double(v) * double(v);
    return std::sqrt(sum / double(pcm.size()));
  };
  const auto settle = [&](int buffers) { for (int i = 0; i < buffers; ++i) RenderFrames(pcm.data(), pcm.size()); };
  const auto nearValue = [](double value, double expected, double tolerance) { return std::abs(value - expected) <= tolerance; };
  const auto resetMixTracks = [&]() {
    for (std::size_t track = 0; track < kSynthTrackCount; ++track)
    {
      AllNotesOff(track);
      EnsureEngine(track, SynthEngineKind::None);
      SetTrackGain(track, 1.0f);
      SetTrackMuted(track, false);
      SetTrackPan(track, kTrackPanCenter);
    }
    settle(4);
    assert(energy() == 0);
  };
  // Track 0's AMY voices (AMY synth 1) are routed through the render hook at the given settled gain.
  const auto amyTrackGainIs = [](float expected) -> bool {
    std::array<std::uint16_t, MAX_VOICES_PER_INSTRUMENT> voices{};
    const int count = amy_embed::instrument_get_num_voices(1, voices.data());
    for (int voice = 0; voice < count; ++voice)
    {
      if (g_amyOscTrack[amy_embed::voice_to_base_osc[voices[voice]]] != 1) return false; // Track 0.
    }
    const auto expectedQ16 = GainToQ16(expected * g_engines[0].presetGain);
    return count > 0 && g_trackMix[0].amyBlockStartQ16 == expectedQ16 && g_trackMix[0].amyBlockEndQ16 == expectedQ16;
  };
  const auto sounding = [](std::uint8_t note) {
    const auto& engine = g_engines[0];
    if (engine.kind == SynthEngineKind::Sampler)
      return std::any_of(engine.samplerVoices.begin(), engine.samplerVoices.end(), [&](const auto& voice) { return voice.active && !voice.releasing && voice.note == note; });
    return bool(engine.activeNotes[note]);
  };
  const auto setupTrack = [&](SynthEngineKind kind, const char* preset, SharedSampleBuffer frames) {
    EnsureEngine(0, kind);
    if (frames) { SetSamplerFrames(0, frames, kSampleRate); SetEngineParameter(0, "sample.loop", 1); }
    else SetEnginePreset(0, preset);
    settle(1);
  };

  resetMixTracks();
  SetTrackGain(0, 2.0f);
  assert(TrackGain(0) == 1.0f);
  SetTrackGain(0, -1.0f);
  assert(TrackGain(0) == 0.0f);
  SetTrackGain(0, 0.25f);
  assert(TrackGain(0) == 0.25f);
  SetTrackGain(0, std::nanf(""));
  assert(TrackGain(0) == 0.0f);
  SetTrackGain(kSynthTrackCount, 0.5f);
  SetTrackMuted(kSynthTrackCount, true);
  assert(TrackGain(kSynthTrackCount) == 1.0f && !TrackMuted(kSynthTrackCount) && TrackActivity(kSynthTrackCount) == 0.0f);
  SetTrackGain(0, 1.0f);

  // A looped tone with a whole number of periods keeps the sampler level steady.
  auto tone = std::make_shared<SampleBuffer>();
  tone->frameCount = 4400;
  tone->frames = std::make_unique<std::int16_t[]>(tone->frameCount);
  for (std::size_t i = 0; i < tone->frameCount; ++i) tone->frames[i] = static_cast<std::int16_t>(12000.0 * std::sin(6.283185307179586 * double(i) / 100.0));
  struct SustainedCase { SynthEngineKind kind; const char* preset; SharedSampleBuffer frames; };
  const std::array<SustainedCase, 4> sustainedCases{{
      {SynthEngineKind::Dx7, "dx7.rom1a.17", {}},
      {SynthEngineKind::Juno, "juno.a51", {}},
      {SynthEngineKind::Wave, "wave.init", {}},
      {SynthEngineKind::Sampler, nullptr, tone},
  }};

  // Track pan on every path: AMY pans the voices of a track without effects, the runtime pans a
  // routed track's bus (here through a drive insert) and a sampler track. Centred, the two channels
  // are equal; elsewhere their ratio follows the law (sqrt((128 - pan) / pan)); hard to one side, the
  // other is silent.
  {
    SetTrackPan(0, -5);
    assert(TrackPan(0) == kTrackPanLeft);
    SetTrackPan(0, 300);
    assert(TrackPan(0) == kTrackPanRight);
    SetTrackPan(kSynthTrackCount, 0);
    assert(TrackPan(kSynthTrackCount) == kTrackPanCenter);
    SetTrackPan(0, kTrackPanCenter);
    std::array<std::int16_t, 2 * 2048> stereo{};
    const auto sides = [&]() {
      for (int i = 0; i < 2; ++i) (void)RenderStereoFrames(stereo.data(), 2048);  // past the pan ramp
      double sums[2]{};
      int peaks[2]{};
      for (std::size_t i = 0; i < stereo.size(); ++i)
      {
        sums[i % 2] += double(stereo[i]) * stereo[i];
        peaks[i % 2] = (std::max)(peaks[i % 2], std::abs(int(stereo[i])));
      }
      return std::array<double, 4>{std::sqrt(sums[0] / 2048), std::sqrt(sums[1] / 2048), double(peaks[0]), double(peaks[1])};
    };
    for (const auto& [kind, preset, frames] : sustainedCases)
      for (int drive : {0, 40})
      {
        resetMixTracks();
        setupTrack(kind, preset, frames);
        SetEngineParameter(0, "fx.drive", drive);
        NoteOn(0, 60, 100);
        settle(2);
        assert(g_fx.insertRouted[0] == (drive != 0));
        auto level = sides();
        assert(level[0] > 100.0 && std::abs(level[0] - level[1]) <= 0.002 * level[0] + 1.0);
        SetTrackPan(0, 32);  // a quarter: L / R = sqrt(3)
        level = sides();
        assert(level[1] > 30.0 && nearValue(level[0] / level[1], std::sqrt(3.0), 0.08));
        SetTrackPan(0, kTrackPanRight);
        level = sides();
        assert(level[1] > 100.0 && level[2] <= 2.0);
        SetTrackPan(0, kTrackPanLeft);
        level = sides();
        assert(level[0] > 100.0 && level[3] <= 2.0);
        // OUTPUT MONO: both sides carry the mean, a track panned to one side is heard on both.
        if (drive == 0)
        {
          SetMonoOutput(true);
          level = sides();
          assert(level[0] > 50.0 && std::abs(level[0] - level[1]) <= 1.0 && std::abs(level[2] - level[3]) <= 1.0);
          SetMonoOutput(false);
          assert(!MonoOutput());
        }
        // The mono fold of a centred track is its level on each channel.
        SetTrackPan(0, kTrackPanCenter);
        settle(2);
        level = sides();
        RenderFrames(pcm.data(), pcm.size());
        assert(nearValue(rms() / level[0], 1.0, 0.15));
        NoteOff(0, 60);
      }
    resetMixTracks();
  }

  // Each run holds note 60 for 12 buffers (~0.56 s) on a fixed schedule; LFOs and operator beating
  // make the level drift within a note, so runs are compared window by window with a reference.
  static constexpr int kRunBuffers = 12;  // static: MSVC cannot use a captured constexpr local as a template argument
  const auto runNote = [&](auto beforeBuffer) {
    std::array<double, kRunBuffers> levels{};
    NoteOn(0, 60, 100);
    for (int buffer = 0; buffer < kRunBuffers; ++buffer)
    {
      beforeBuffer(buffer);
      RenderFrames(pcm.data(), pcm.size());
      levels[buffer] = rms();
    }
    if (sounding(60)) NoteOff(0, 60);
    SetTrackMuted(0, false);
    SetTrackGain(0, 1.0f);
    settle(16);
    assert(energy() == 0);
    return levels;
  };
  const auto ratio = [](const auto& run, const auto& reference, int from, int to) {
    double runSum = 0.0, referenceSum = 0.0;
    for (int buffer = from; buffer <= to; ++buffer) { runSum += run[buffer]; referenceSum += reference[buffer]; }
    return runSum / referenceSum;
  };
  for (const auto& mixCase : sustainedCases)
  {
    resetMixTracks();
    setupTrack(mixCase.kind, mixCase.preset, mixCase.frames);
    const auto reference = runNote([](int) {});
    assert(ratio(reference, reference, 0, kRunBuffers - 1) == 1.0 && reference[2] > 100.0);
    assert(nearValue(ratio(runNote([](int) {}), reference, 2, kRunBuffers - 1), 1.0, 0.05)); // Runs repeat.
    // New notes start at the track gain.
    SetTrackGain(0, 0.5f);
    settle(1);
    const auto half = runNote([&](int buffer) {
      if (buffer == 2) assert(mixCase.frames ? g_trackMix[0].samplerGain == 0.5f : amyTrackGainIs(0.5f));
    });
    assert(nearValue(ratio(half, reference, 0, kRunBuffers - 1), 0.5, 0.05));
    // A held note follows the fader down and back up.
    const auto held = runNote([&](int buffer) {
      if (buffer == 3) SetTrackGain(0, 0.5f);
      if (buffer == 7) SetTrackGain(0, 1.0f);
    });
    assert(nearValue(ratio(held, reference, 0, 2), 1.0, 0.05));
    assert(nearValue(ratio(held, reference, 4, 6), 0.5, 0.06));
    assert(nearValue(ratio(held, reference, 8, kRunBuffers - 1), 1.0, 0.06));
    // Mute silences the held note for 24 AMY blocks, longer than AMY's ten-block silence
    // suspension, and drops new notes; unmute brings the held note back.
    const auto muted = runNote([&](int buffer) {
      if (buffer == 3) { SetTrackMuted(0, true); assert(TrackMuted(0) && TrackGain(0) == 1.0f); }
      if (buffer >= 5 && buffer <= 7) assert(energy() == 0 && !sounding(67)); // Buffers 4..6.
      if (buffer == 5) NoteOn(0, 67, 100);
      if (buffer == 7) SetTrackMuted(0, false);
      if (buffer >= 8) assert(sounding(60));
    });
    assert(nearValue(ratio(muted, reference, 8, kRunBuffers - 1), 1.0, 0.06));
    // Note-offs pass while muted, so nothing hangs after unmute.
    const auto released = runNote([&](int buffer) {
      if (buffer == 2) SetTrackMuted(0, true);
      if (buffer == 3) NoteOff(0, 60);
      if (buffer == 8) SetTrackMuted(0, false);
    });
    assert(released[kRunBuffers - 1] == 0.0 && !sounding(60));
    // Back at unity the hook leaves AMY voices untouched and the sampler multiplies by exactly 1.
    assert(mixCase.frames ? g_trackMix[0].samplerGain == 1.0f : amyTrackGainIs(1.0f));
  }

  // Juno vca.level edits made with the fader down compose with the track gain, and preset
  // reloads and engine switches keep the gain.
  resetMixTracks();
  setupTrack(SynthEngineKind::Juno, "juno.a51", {});
  const auto junoReference = runNote([](int) {});
  const auto junoEdited = runNote([&](int buffer) {
    if (buffer == 3) SetEngineParameter(0, "vca.level", 50);
  });
  assert(ratio(junoEdited, junoReference, 5, kRunBuffers - 1) < 0.8);
  SetEnginePreset(0, "juno.a51");
  const auto junoEditedHalf = runNote([&](int buffer) {
    if (buffer == 0) SetTrackGain(0, 0.5f);
    if (buffer == 3) SetEngineParameter(0, "vca.level", 50);
  });
  assert(nearValue(ratio(junoEditedHalf, junoEdited, 4, kRunBuffers - 1), 0.5, 0.05));
  SetTrackGain(0, 0.5f);
  SetEnginePreset(0, "juno.a51");
  EnsureEngine(0, SynthEngineKind::Dx7);
  EnsureEngine(0, SynthEngineKind::Juno);
  SetEnginePreset(0, "juno.a51");
  settle(1);
  assert(amyTrackGainIs(0.5f));
  assert(nearValue(ratio(runNote([](int) {}), junoReference, 0, kRunBuffers - 1), 0.5, 0.05));

  // Drums: one-shots scale with the gain, master.level composes with it, mute drops pads.
  resetMixTracks();
  setupTrack(SynthEngineKind::Drums, "drums.808", {});
  const auto hit = [&](std::uint8_t note) {
    NoteOn(0, note, 100);
    RenderFrames(pcm.data(), pcm.size());
    const auto first = pcm;
    stopDrums();
    return first;
  };
  const auto rmsOf = [&](const std::array<std::int16_t, 2048>& audio) {
    double sum = 0.0;
    for (const auto v : audio) sum += double(v) * double(v);
    return std::sqrt(sum / double(audio.size()));
  };
  const auto kick = hit(36);
  SetTrackGain(0, 0.5f);
  settle(1);
  assert(nearValue(rmsOf(hit(36)) / rmsOf(kick), 0.5, 0.05));
  SetEngineParameter(0, "master.level", 60);
  const double quietKickHalf = rmsOf(hit(36));
  SetTrackGain(0, 1.0f);
  settle(1);
  const double quietKick = rmsOf(hit(36));
  assert(quietKick < rmsOf(kick) * 0.8 && nearValue(quietKickHalf / quietKick, 0.5, 0.05));
  SetEngineParameter(0, "master.level", 100);
  assert(hit(36) == kick); // A unity round trip renders the deterministic PCM path bit-identically.
  SetTrackMuted(0, true);
  NoteOn(0, 36, 127);
  RenderFrames(pcm.data(), pcm.size());
  assert(energy() == 0 && !g_engines[0].activeNotes[36]);
  SetTrackMuted(0, false);
  settle(1);
  assert(hit(36) == kick);
  // A muted open-hat tail keeps running silently and resumes on unmute.
  NoteOn(0, 46, 127);
  RenderFrames(pcm.data(), pcm.size());
  SetTrackMuted(0, true);
  settle(1);
  RenderFrames(pcm.data(), pcm.size());
  assert(energy() == 0);
  SetTrackMuted(0, false);
  RenderFrames(pcm.data(), pcm.size());
  assert(energy() > 0);
  stopDrums();

  // Meters: activity follows note-ons and the effective gain, then decays; the master peak decays too.
  resetMixTracks();
  setupTrack(SynthEngineKind::Sampler, nullptr, tone);
  NoteOn(0, 60, 127);
  settle(1);
  const float heldActivity = TrackActivity(0);
  assert(heldActivity > 0.5f && heldActivity <= 1.0f);
  settle(20);
  assert(nearValue(TrackActivity(0), 0.5, 0.01)); // Held keys keep half the note-on bump.
  SetTrackGain(0, 0.5f);
  settle(8);
  assert(nearValue(TrackActivity(0), 0.25, 0.01));
  const float peakWhilePlaying = OutputPeak();
  NoteOff(0, 60);
  settle(10);
  assert(TrackActivity(0) < 0.1f && OutputPeak() < peakWhilePlaying);
  settle(60);
  assert(TrackActivity(0) == 0.0f && OutputPeak() == 0.0f);
  SetTrackMuted(0, true);
  NoteOn(0, 60, 127);
  settle(1);
  assert(TrackActivity(0) == 0.0f);
  resetMixTracks();

  // Effects. Settings clamp and publish at once; delay times follow the tempo.
  using fx::MasterParam;
  const auto resetMasterFx = []() {
    for (std::size_t param = 0; param < fx::kMasterParamCount; ++param) SetMasterFx(static_cast<MasterParam>(param), fx::kMasterParams[param].defaultValue);
  };
  const auto neutralTrackFx = [](std::size_t track) {
    for (const char* id : fx::kTrackParameterIds) SetEngineParameter(track, id, fx::TrackParameterDefault(id));
  };
  // Renders until the effects path has handed back to the plain paths (all tails gone).
  const auto drainFx = [&](int maxBuffers) {
    RenderFrames(pcm.data(), pcm.size());
    for (int buffer = 0; buffer < maxBuffers && g_fx.floatPath; ++buffer) RenderFrames(pcm.data(), pcm.size());
    return !g_fx.floatPath;
  };
  const auto finiteFx = []() {
    return !g_fx.core || (std::all_of(g_fx.core->mix.left.begin(), g_fx.core->mix.left.end(), [](float v) { return std::isfinite(v); }) &&
                          std::all_of(g_fx.core->mix.right.begin(), g_fx.core->mix.right.end(), [](float v) { return std::isfinite(v); }) &&
                          std::isfinite(FxReturnLevel(fx::kBusDelay)) && std::isfinite(FxReturnLevel(fx::kBusReverb)));
  };
  const auto difference = [](const auto& audio, const auto& reference) {
    double diff = 0.0, sum = 0.0;
    for (std::size_t i = 0; i < reference.size(); ++i) { diff += std::abs(double(audio[i]) - double(reference[i])); sum += std::abs(double(reference[i])); }
    return diff / (std::max)(sum, 1.0);
  };
  assert(MasterFx(MasterParam::DelayTime) == fx::kMasterParams[0].defaultValue && MasterFx(MasterParam::EqLow) == 64);
  SetMasterFx(MasterParam::DelayFeedback, 500);
  SetMasterFx(MasterParam::DelayTime, -3);
  assert(MasterFx(MasterParam::DelayFeedback) == 127 && MasterFx(MasterParam::DelayTime) == 0);
  resetMasterFx();
  assert(FxBusAvailable(fx::kBusDelay) && FxBusAvailable(fx::kBusReverb) && !FxBusAvailable(fx::kBusCount) && FxReturnLevel(fx::kBusCount) == 0.0f);
  assert(nearValue(fx::dsp::DelaySeconds(5, 120.0f), 0.25, 1e-6) && nearValue(fx::dsp::DelaySeconds(7, 120.0f), 0.375, 1e-6));
  assert(nearValue(fx::dsp::DelaySeconds(11, 30.0f), 1.0, 1e-6)); // A 4 s half note halves until it fits the long line.

  // Neutral settings render bit-identically; a flat master EQ is an exact bypass, so a boost
  // changes the kick and returning to flat restores it bit for bit.
  setupTrack(SynthEngineKind::Drums, "drums.808", {});
  const auto fxHit = [&](std::uint8_t note) {
    NoteOn(0, note, 100);
    RenderFrames(pcm.data(), pcm.size());
    const auto first = pcm;
    AllNotesOff(0);
    settle(2);
    return first;
  };
  const auto dryKick = fxHit(36);
  neutralTrackFx(0);
  resetMasterFx();
  assert(fxHit(36) == dryKick && !g_fx.floatPath);
  SetMasterFx(MasterParam::EqLow, 100);
  const auto boostedKick = fxHit(36);
  assert(g_fx.floatPath && boostedKick != dryKick && rmsOf(boostedKick) > rmsOf(dryKick));
  SetMasterFx(MasterParam::EqLow, 64);
  assert(drainFx(8) && fxHit(36) == dryKick);
  // Buses allocate on their first send with a non-zero return level; tracks that never used
  // effects own no bus or chorus memory.
  assert(!g_fx.core->buses.DelayAllocated() && !g_fx.core->buses.ReverbAllocated());
  // Out of memory: the reverb reports itself unavailable and stays silent while the dry sound
  // plays on; the next settings change tries again.
  failAllocationsFrom = 4096;
  SetEngineParameter(0, "fx.reverb", 100);
  NoteOn(0, 36, 100);
  settle(1);
  failAllocationsFrom = 0;
  assert(!FxBusAvailable(fx::kBusReverb) && FxBusAvailable(fx::kBusDelay) && !g_fx.core->buses.ReverbAllocated() && energy() > 0);
  assert(FxReturnLevel(fx::kBusReverb) == 0.0f && !g_fx.routed[0]);
  SetEngineParameter(0, "fx.reverb", 0);
  AllNotesOff(0);
  assert(drainFx(4) && FxBusAvailable(fx::kBusReverb) == false && fxHit(36) == dryKick);
  assert(!g_fx.bus[1] && !g_fx.bus[2] && !g_fx.core->inserts[1].HasChorus() && !g_fx.core->inserts[2].HasChorus());
  SetMasterFx(MasterParam::DelayLevel, 0);
  SetEngineParameter(0, "fx.delay", 100);
  settle(1);
  assert(!g_fx.core->buses.DelayAllocated() && !g_fx.core->buses.ReverbAllocated());
  SetMasterFx(MasterParam::DelayLevel, 100);
  settle(1);
  assert(g_fx.core->buses.DelayAllocated() && !g_fx.core->buses.ReverbAllocated() && FxBusAvailable(fx::kBusDelay) && g_fx.routed[0]);
  SetEngineParameter(0, "fx.delay", 0);
  assert(drainFx(4) && fxHit(36) == dryKick);

  // Reverb: a closed hat grows a tail that decays to digital silence, the meter follows it, the
  // effects path then ends and the hat renders bit-identically again.
  std::array<std::uint64_t, 6> dryHatEnergy{}, wetHatEnergy{};
  NoteOn(0, 42, 100);
  for (auto& e : dryHatEnergy) { RenderFrames(pcm.data(), pcm.size()); e = energy(); }
  const auto dryHat = fxHit(42);
  SetMasterFx(MasterParam::ReverbSize, 20);
  SetEngineParameter(0, "fx.reverb", 127);
  NoteOn(0, 42, 100);
  for (auto& e : wetHatEnergy) { RenderFrames(pcm.data(), pcm.size()); e = energy(); assert(finiteFx()); }
  assert(g_fx.core->buses.ReverbAllocated() && FxBusAvailable(fx::kBusReverb) && FxReturnLevel(fx::kBusReverb) > 0.001f);
  assert(dryHatEnergy[2] == 0 && wetHatEnergy[2] > 1000 && wetHatEnergy[3] > 0 && wetHatEnergy[5] < wetHatEnergy[2]);
  SetEngineParameter(0, "fx.reverb", 0);
  assert(drainFx(100) && energy() == 0);
  settle(60);
  assert(FxReturnLevel(fx::kBusReverb) == 0.0f && fxHit(42) == dryHat);
  resetMasterFx();

  // A track whose bus cannot be allocated keeps its sends: its voices stay in AMY's mix and the
  // render hook feeds the reverb from there.
  resetMixTracks();
  EnsureEngine(2, SynthEngineKind::Drums);
  SetEnginePreset(2, "drums.808");
  settle(1);
  failAllocationsFrom = 1024;
  SetEngineParameter(2, "fx.reverb", 127);
  settle(1);
  failAllocationsFrom = 0;
  assert(!g_fx.bus[2] && g_fx.routed[2] && !g_fx.insertRouted[2]);
  NoteOn(2, 38, 120);
  settle(2);
  assert(FxReturnLevel(fx::kBusReverb) > 0.001f && finiteFx());
  SetEngineParameter(2, "fx.reverb", 0);
  AllNotesOff(2);
  assert(drainFx(150));
  resetMasterFx();

  // Delay: a sampler click echoes one synced note value later, and follows tempo changes.
  resetMixTracks();
  auto click = std::make_shared<SampleBuffer>();
  click->frameCount = 64;
  click->frames = std::make_unique<std::int16_t[]>(click->frameCount);
  std::fill_n(click->frames.get(), click->frameCount, 16000);
  EnsureEngine(1, SynthEngineKind::Sampler);
  SetSamplerFrames(1, click, kSampleRate);
  SetEngineParameter(1, "env.attack", 0);
  SetMasterFx(MasterParam::DelayTime, 5); // 1/8
  SetMasterFx(MasterParam::DelayFeedback, 0);
  SetMasterFx(MasterParam::DelayTone, 127);
  SetMasterFx(MasterParam::DelayLevel, 127);
  SetEngineParameter(1, "fx.delay", 127);
  const auto echoDelay = [&](float bpm) {
    SetTempo(bpm);
    settle(30); // Let the read head finish its tape-style glide to the new time.
    std::vector<std::int16_t> audio;
    NoteOn(1, 60, 127);
    for (int buffer = 0; buffer < 10; ++buffer) { RenderFrames(pcm.data(), pcm.size()); audio.insert(audio.end(), pcm.begin(), pcm.end()); assert(finiteFx()); }
    // Energy centroids of the click and of its echo.
    const auto centroid = [&](std::size_t from, std::size_t to) {
      double moment = 0.0, total = 0.0;
      for (std::size_t i = from; i < (std::min)(to, audio.size()); ++i) { const double v = double(audio[i]) * audio[i]; moment += v * double(i); total += v; }
      return total > 0.0 ? moment / total : 0.0;
    };
    const auto onset = static_cast<std::size_t>(std::find_if(audio.begin(), audio.end(), [](auto v) { return v != 0; }) - audio.begin());
    const double dry = centroid(onset, onset + 1500);
    const double echo = centroid(onset + 2000, audio.size());
    return (echo - dry) / double(kSampleRate);
  };
  assert(nearValue(echoDelay(120.0f), 0.25, 0.001));
  assert(nearValue(echoDelay(90.0f), 1.0 / 3.0, 0.001));
  SetEngineParameter(1, "fx.delay", 0);
  assert(drainFx(150));
  SetTempo(120.0f);
  resetMasterFx();

  // Inserts on a sampler tone: the DJ filter attenuates on both sides of its centre, crush, drive
  // and chorus change the signal, nothing goes non-finite, and the sampler's own drive is no
  // longer fed by fx.drive.
  resetMixTracks();
  setupTrack(SynthEngineKind::Sampler, nullptr, tone);
  const auto toneThrough = [&](const char* id, int value) {
    SetEngineParameter(0, id, value);
    NoteOn(0, 60, 100);
    settle(3);
    RenderFrames(pcm.data(), pcm.size());
    assert(finiteFx());
    const auto audio = pcm;
    NoteOff(0, 60);
    neutralTrackFx(0);
    assert(drainFx(20));
    return audio;
  };
  const auto plainTone = toneThrough("fx.filter", 64);
  assert(!g_fx.routed[0]);
  assert(rmsOf(toneThrough("fx.filter", 5)) < 0.2 * rmsOf(plainTone));    // Low-pass near 120 Hz.
  assert(rmsOf(toneThrough("fx.filter", 120)) < 0.1 * rmsOf(plainTone));  // High-pass near 4 kHz.
  const auto crushed = toneThrough("fx.crush", 110);
  assert(difference(crushed, plainTone) > 0.05 && rmsOf(crushed) > 0.3 * rmsOf(plainTone));
  const auto driven = toneThrough("fx.drive", 127);
  assert(difference(driven, plainTone) > 0.05 && rmsOf(driven) > 0.5 * rmsOf(plainTone));
  assert(g_engines[0].sampler.drive == 0);
  const auto chorused = toneThrough("fx.chorus", 2);
  assert(difference(chorused, plainTone) > 0.05 && g_fx.core->inserts[0].HasChorus() && !g_fx.core->inserts[2].HasChorus());

  // A routed Juno track: muting still silences it, unmuting brings it back, and presets and
  // engine switches reset the track effects (the Juno chorus follows the patch).
  resetMixTracks();
  setupTrack(SynthEngineKind::Juno, "juno.a11", {});
  assert(g_fx.tracks[0].inserts.chorus == factory::JunoValue(factory::kJuno[0], "fx.chorus") && g_fx.tracks[0].inserts.chorus == 1);
  SetEngineParameter(0, "fx.drive", 90);
  SetEngineParameter(0, "fx.filter", 30);
  NoteOn(0, 60, 100);
  settle(3);
  assert(g_fx.routed[0] && g_fx.bus[0] && energy() > 0 && finiteFx());
  {
    std::array<std::int16_t, 2 * 257> stereo;
    RenderStereoFrames(stereo.data(), 257);
    int separation = 0;
    for (std::size_t i = 0; i < stereo.size(); i += 2)
      separation = (std::max)(separation, std::abs(stereo[i] - stereo[i + 1]));
    assert(separation > 32);
  }

  SetTrackMuted(0, true);
  settle(1);
  RenderFrames(pcm.data(), pcm.size());
  assert(energy() == 0);
  SetTrackMuted(0, false);
  settle(2);
  assert(energy() > 0);
  NoteOff(0, 60);
  SetEnginePreset(0, "juno.a51");
  settle(1);
  assert(g_fx.tracks[0].inserts.drive == 0 && g_fx.tracks[0].inserts.filter == 64 && g_fx.tracks[0].inserts.chorus == 0);
  SetEngineParameter(0, "fx.reverb", 50);
  SetEngineParameter(0, "fx.chorus", 3);
  EnsureEngine(0, SynthEngineKind::Dx7);
  settle(1);
  assert(g_fx.tracks[0].reverbSend == 0 && g_fx.tracks[0].inserts.chorus == 0);
  SetEngineParameter(0, "fx.crush", 40);
  SetEnginePreset(0, "dx7.rom1a.01");
  settle(1);
  assert(g_fx.tracks[0].inserts.crush == 0 && drainFx(20));

  // New engine parameters. DX7: LFO wave, pitch-mod sensitivity, operator mode and the full
  // operator envelope.
  SetEngineParameter(0, "global.lfo_wave", 2);
  SetEngineParameter(0, "global.lfo_pitch", 50);
  SetEngineParameter(0, "global.lfo_pms", 3);
  SetEngineParameter(0, "op1.level4", 20);
  SetEngineParameter(0, "op1.mode", 1);
  SetEngineParameter(0, "op1.coarse", 1);
  settle(1);
  assert(oscillator(1, 1).wave == SAW_UP);
  assert(nearValue(oscillator(1, 0).freq_coefs[amy_embed::COEF_MOD], 0.6 * std::pow(1.7, 2.0) * 50.0 / 1188.0, 1e-5));
  assert(g_engines[0].dx7[105 + 7] == 20 && nearValue(oscillator(1, 7).eg0_values[0], Dx7Level(20), 1e-4));
  assert(std::isnan(oscillator(1, 7).ratio) && oscillator(1, 7).freq_coefs[amy_embed::COEF_CONST] > 9.0f);
  SetEngineParameter(0, "op1.mode", 0);
  settle(1);
  {
    const auto& op = g_engines[0].dx7;
    const double expectedRatio = 1.0 + (op[105 + 19] + (op[105 + 20] - 7.0) / 8.0) / 100.0;
    assert(op[105 + 17] == 0 && nearValue(oscillator(1, 7).ratio, expectedRatio, 1e-3));
  }
  // Juno: DCO LFO depth, pulse switch, VCF polarity and the VCA mode, which swaps the envelopes.
  EnsureEngine(0, SynthEngineKind::Juno);
  SetEnginePreset(0, "juno.a51");
  SetEngineParameter(0, "dco.lfo", 127);
  SetEngineParameter(0, "dco.pulse", 0);
  SetEngineParameter(0, "vcf.env", 127);
  SetEngineParameter(0, "vcf.polarity", 1);
  SetEngineParameter(0, "vca.mode", 0);
  settle(1);
  assert(nearValue(oscillator(1, 2).freq_coefs[amy_embed::COEF_MOD], 0.03, 1e-6) && oscillator(1, 2).amp_coefs[amy_embed::COEF_CONST] == 0.0f);
  auto control = oscillator(1, 0);
  const std::uint32_t attackMs = 6 + 8 * g_engines[0].juno[11];
  const auto zero = [](float coefficient) { return coefficient == 0.0f || std::isnan(coefficient); }; // AMY reports zero coefficients as unset.
  assert(control.filter_freq_coefs[amy_embed::COEF_EG0] == -11.0f && zero(control.filter_freq_coefs[amy_embed::COEF_EG1]) && control.eg0_times[0] == attackMs);
  SetEngineParameter(0, "vca.mode", 1);
  settle(1);
  control = oscillator(1, 0);
  assert(zero(control.filter_freq_coefs[amy_embed::COEF_EG0]) && control.filter_freq_coefs[amy_embed::COEF_EG1] == -11.0f);
  // Envelope 0 is now the VCA gate (held at 1, released at once); the ADSR drives the VCF from envelope 1.
  assert(control.eg0_values[1] == 1.0f && control.eg0_times[2] == 0 && control.eg0_values[2] == 0.0f && control.eg1_times[0] == attackMs);
  assert((g_engines[0].juno[17] & 6) == 6 && (g_engines[0].juno[16] & 8) == 0);

  // Everything at its extreme on three tracks at once stays finite and bounded.
  resetMixTracks();
  EnsureEngine(0, SynthEngineKind::Juno);
  SetEnginePreset(0, "juno.a11");
  EnsureEngine(1, SynthEngineKind::Drums);
  SetEnginePreset(1, "drums.808");
  EnsureEngine(2, SynthEngineKind::Sampler);
  SetSamplerFrames(2, tone, kSampleRate);
  SetEngineParameter(2, "sample.loop", 1);
  for (std::size_t track = 0; track < 3; ++track)
  {
    for (const char* id : {"fx.drive", "fx.crush", "fx.resonance", "fx.delay", "fx.reverb"}) SetEngineParameter(track, id, 127);
    SetEngineParameter(track, "fx.filter", track == 1 ? 127 : 0);
    SetEngineParameter(track, "fx.chorus", 3);
  }
  for (const auto param : {MasterParam::DelayFeedback, MasterParam::DelayLevel, MasterParam::ReverbSize, MasterParam::ReverbLevel,
                           MasterParam::Compressor, MasterParam::EqLow, MasterParam::EqHigh, MasterParam::Tape})
    SetMasterFx(param, 127);
  SetMasterFx(MasterParam::DelayTone, 0);
  SetMasterFx(MasterParam::ReverbDamp, 0);
  SetMasterFx(MasterParam::DelayTime, 0);
  for (int buffer = 0; buffer < 12; ++buffer)
  {
    NoteOn(0, std::uint8_t(48 + buffer), 127);
    NoteOn(1, buffer % 2 ? 36 : 38, 127);
    NoteOn(2, std::uint8_t(60 + buffer % 5), 127);
    RenderFrames(pcm.data(), pcm.size());
    assert(finiteFx() && energy() > 0 && OutputPeak() <= 1.0f && FxReturnLevel(fx::kBusDelay) <= 1.0f && FxReturnLevel(fx::kBusReverb) <= 1.0f);
  }
  for (std::size_t track = 0; track < 3; ++track) { AllNotesOff(track); neutralTrackFx(track); }
  resetMasterFx();
  settle(8);
  assert(finiteFx() && FxReturnLevel(fx::kBusDelay) > 0.0f); // Tails ring on after the sends close.

  // AMY's note 0: its note-off must not wipe the voice table under a note that is sounding.
  {
    for (std::size_t track = 0; track < kSynthTrackCount; ++track) AllNotesOff(track);
    EnsureEngine(1, SynthEngineKind::Juno);
    SetEnginePreset(1, "juno.a51");
    std::array<std::int16_t, 256> block{};
    for (std::size_t index = 0; index < 8; ++index) RenderFrames(block.data(), block.size());
    const std::uint32_t before = ReleasedOrphanVoiceCount();
    NoteOn(1, 60, 100);
    NoteOn(1, 0, 100);
    NoteOff(1, 0);
    for (std::size_t index = 0; index < 8; ++index) RenderFrames(block.data(), block.size());
    NoteOff(1, 60);
    for (std::size_t index = 0; index < 200; ++index) RenderFrames(block.data(), block.size());
    assert(ReleasedOrphanVoiceCount() == before);
    const NoteSet held = HeldNotes(1);
    assert(std::all_of(held.begin(), held.end(), [](std::uint32_t word) { return word == 0; }));
    // Whatever goes wrong, a voice with no note behind it gets released: here the note-off gets lost.
    NoteOn(1, 60, 100);
    for (std::size_t index = 0; index < 8; ++index) RenderFrames(block.data(), block.size());
    g_engines[1].activeNotes[60] = false;
    for (std::size_t index = 0; index < 200; ++index) RenderFrames(block.data(), block.size());
    assert(ReleasedOrphanVoiceCount() == before + 1);  // Once is enough.
    // The worst case: AMY's voice table forgets a note that is sounding, as its note-off for note 0 does.
    const auto heldVoices = [&]() {
      std::array<std::uint16_t, MAX_VOICES_PER_INSTRUMENT> voices{};
      const int count = amy_embed::instrument_get_num_voices(g_engines[1].synthId, voices.data());
      int heldCount = 0;
      for (int voice = 0; voice < count; ++voice)
      {
        const auto* root = amy_embed::synth[amy_embed::voice_to_base_osc[voices[voice]]];
        if (root != nullptr && root->status == SYNTH_AUDIBLE && root->note_off_clock == std::numeric_limits<std::uint32_t>::max()) ++heldCount;
      }
      return heldCount;
    };
    NoteOn(1, 60, 100);
    for (std::size_t index = 0; index < 8; ++index) RenderFrames(block.data(), block.size());
    assert(heldVoices() == 1);
    amy_event wipe = amy_default_event();
    wipe.synth = static_cast<std::uint8_t>(g_engines[1].synthId);
    wipe.midi_note = 0;
    wipe.velocity = 0;
    amy_add_event(&wipe);
    g_engines[1].activeNotes[60] = false;
    for (std::size_t index = 0; index < 8; ++index) RenderFrames(block.data(), block.size());
    assert(heldVoices() == 1);  // AMY has lost it: no note-off could reach it now.
    for (std::size_t index = 0; index < 200; ++index) RenderFrames(block.data(), block.size());
    assert(heldVoices() == 0 && ReleasedOrphanVoiceCount() == before + 2);
    // And the voices are usable again.
    NoteOn(1, 64, 100);
    for (std::size_t index = 0; index < 8; ++index) RenderFrames(block.data(), block.size());
    assert(heldVoices() == 1);
    NoteOff(1, 64);
    for (std::size_t index = 0; index < 8; ++index) RenderFrames(block.data(), block.size());
    assert(heldVoices() == 0);
  }

  // Output stage: every engine is loud on one note, and everything at once stays clean under the ceiling.
  {
    for (std::size_t track = 0; track < kSynthTrackCount; ++track)
    {
      SetTrackGain(track, 1.0f);
      SetTrackMuted(track, false);
    }
    EnsureEngine(0, SynthEngineKind::Drums);
    EnsureEngine(1, SynthEngineKind::Juno);
    EnsureEngine(2, SynthEngineKind::Dx7);
    EnsureEngine(3, SynthEngineKind::Juno);
    SetEnginePreset(0, "drums.808");
    SetEnginePreset(1, "juno.a51");
    SetEnginePreset(2, "dx7.rom1a.11");
    SetEnginePreset(3, "juno.a25");
    std::array<std::int16_t, 256> block{};
    for (std::size_t track = 0; track < kSynthTrackCount; ++track) AllNotesOff(track);
    const auto waitForSilence = [&]() {
      bool silent = false;
      for (std::size_t index = 0; index < 8000 && !silent; ++index)
      {
        RenderFrames(block.data(), block.size());
        silent = std::all_of(block.begin(), block.end(), [](std::int16_t sample) { return sample == 0; }) && !g_fx.floatPath;
      }
      assert(silent);
    };
    waitForSilence();
    for (const std::size_t track : {std::size_t{1}, std::size_t{2}, std::size_t{3}})
    {
      double peak = 0.0, loudness = 0.0;
      MeasurePresetNote(track, peak, loudness);
      assert(loudness > -21.0 && loudness < -15.0 && peak < -3.0);
    }
    for (const std::size_t track : {std::size_t{1}, std::size_t{2}, std::size_t{3}})
    {
      for (const std::uint8_t note : {48, 55, 60, 64, 67, 72}) NoteOn(track, note, 127);
    }
    int highest = 0;
    std::size_t flat = 0;
    for (std::size_t index = 0; index < 400; ++index)
    {
      if (index % 20 == 0) { NoteOn(0, 36, 127); NoteOn(0, 38, 127); NoteOn(0, 42, 127); }
      RenderFrames(block.data(), block.size());
      for (const std::int16_t sample : block)
      {
        highest = (std::max)(highest, std::abs(static_cast<int>(sample)));
        flat += std::abs(static_cast<int>(sample)) >= 32767 ? 1 : 0;
      }
    }
    assert(highest > 25000 && flat == 0 && g_outputGain < kOutputGain);
    for (const std::size_t track : {std::size_t{1}, std::size_t{2}, std::size_t{3}})
    {
      for (const std::uint8_t note : {48, 55, 60, 64, 67, 72}) NoteOff(track, note);
    }
    waitForSilence();
    assert(g_outputGain == kOutputGain);  // Recovered once it has gone quiet.
  }

  // A voice stays whole. Its first oscillator holds the filter and the envelope: with the filter shut
  // there is next to nothing to hear, however many voices sound and wherever they fall between the cores.
  {
    SetTrackMuted(0, true);
    EnsureEngine(0, SynthEngineKind::Drums);
    EnsureEngine(1, SynthEngineKind::Juno);
    SetEnginePreset(1, "juno.a68");
    for (const char* parameter : {"vcf.env", "vcf.keyboard", "vcf.lfo", "vcf.resonance", "fx.chorus"}) SetEngineParameter(1, parameter, 0);
    SetEngineParameter(1, "env.sustain", 127);
    std::array<std::int16_t, 256> block{};
    const auto level = [&](int cutoff, int voices, int hits) {
      SetEngineParameter(1, "vcf.cutoff", cutoff);
      for (int voice = 0; voice < voices; ++voice) NoteOn(1, static_cast<std::uint8_t>(72 + voice * 2), 110);
      for (int hit = 0; hit < hits; ++hit) NoteOn(0, static_cast<std::uint8_t>(36 + hit * 3), 127);
      double sum = 0.0;
      for (int index = 0; index < 24; ++index)
      {
        if (index == 8 && hits > 0) for (int hit = 0; hit < hits; ++hit) NoteOn(0, static_cast<std::uint8_t>(36 + hit * 3), 127);
        RenderFrames(block.data(), block.size());
        if (index < 8) continue;
        for (const std::int16_t sample : block) sum += static_cast<double>(sample) * sample;
      }
      for (int voice = 0; voice < voices; ++voice) NoteOff(1, static_cast<std::uint8_t>(72 + voice * 2));
      for (int index = 0; index < 150; ++index) RenderFrames(block.data(), block.size());
      return std::sqrt(sum / (16.0 * block.size()));
    };
    for (int voices = 1; voices <= 6; ++voices)
    {
      for (int hits = 0; hits <= 3; ++hits)
      {
        const double open = level(127, voices, hits);
        const double shut = level(0, voices, hits);
        assert(open > 500.0 && shut < open * 0.15);
      }
    }

    // A voice that has to go goes whole: nothing of it sounds on, not during the note and not after it.
    SetEngineParameter(1, "vcf.cutoff", 127);
    const auto peak = [&](int blocks) {
      int highest = 0;
      for (int index = 0; index < blocks; ++index)
      {
        RenderFrames(block.data(), block.size());
        for (const std::int16_t sample : block) highest = (std::max)(highest, std::abs(static_cast<int>(sample)));
      }
      return highest;
    };
    const std::uint32_t shedBefore = ShedVoiceCount();
    for (const std::uint8_t note : {60, 64, 67}) NoteOn(1, note, 110);
    assert(peak(16) > 1000);
    while (ShedVoice()) {}
    assert(ShedVoiceCount() == shedBefore + 3);
    (void)peak(2);
    assert(peak(8) == 0);
    for (const std::uint8_t note : {60, 64, 67}) NoteOff(1, note);
    assert(peak(50) == 0);
    // And the voice is there for the next note.
    NoteOn(1, 60, 110);
    assert(peak(16) > 1000);
    NoteOff(1, 60);
    (void)peak(150);
    SetTrackMuted(0, false);

    // Rendering keeps up: nothing happens, for as long as it plays. One long render (a preset loading)
    // does not count; rendering that keeps taking too long does, and when that stops so does the shedding.
    RenderLoad load;
    for (int index = 0; index < 2000000; ++index) assert(!load.Add(400, 5804));
    for (int index = 0; index < 100; ++index)
    {
      assert(!load.Add(46000, 5804));
      for (int settle = 0; settle < 20; ++settle) assert(!load.Add(400, 5804));
    }
    int blocks = 0;
    while (!load.Add(7000, 5804)) assert(++blocks < 20);
    assert(blocks > 3);
    for (int index = 0; index < 100; ++index) assert(!load.Add(5000, 5804));
  }

  // The delay line in 4 KB blocks: an echo comes back when it should, on the short line and on the long
  // one that replaces it, across the block edges.
  {
    namespace dsp = fx::dsp;
    const auto echoAfter = [](dsp::SendBuses& buses, float seconds) {
      dsp::SendBusSettings settings;
      settings.delaySeconds = seconds;
      settings.delayFeedback = 0;
      settings.reverbLevel = 0;
      std::array<float, 256> send{}, none{}, mix{}, right{};
      std::size_t loudest = 0;
      float peak = 0.0f;
      for (std::size_t block = 0; block < 400; ++block)
      {
        send.fill(0.0f);
        if (block == 20) send[0] = 1.0f;
        mix.fill(0.0f);
        right.fill(0.0f);
        buses.Process(send.data(), none.data(), mix.data(), right.data(), send.size(), settings);
        assert(mix == right);
        for (std::size_t frame = 0; frame < mix.size(); ++frame)
          if (block >= 20 && std::fabs(mix[frame]) > peak) { peak = std::fabs(mix[frame]); loudest = (block - 20) * 256 + frame; }
      }
      return static_cast<float>(loudest) / 44100.0f;
    };
    dsp::SendBuses buses;
    assert(!buses.DelayAllocated() && buses.AllocateDelay(false) && buses.DelayAllocated());
    (void)echoAfter(buses, 0.5f);  // settles the head
    const float shortEcho = echoAfter(buses, 0.5f);
    assert(std::fabs(shortEcho - 0.5f) < 0.004f);
    assert(buses.AllocateDelay(true));
    (void)echoAfter(buses, 1.2f);
    const float longEcho = echoAfter(buses, 1.2f);
    assert(std::fabs(longEcho - 1.2f) < 0.004f);
  }

  // Stereo effects: the reverb returns two decorrelated sides of about the same level (the delay is the
  // same on both); the chorus widens a mono track, the mean of its two sides being the mono chorus of
  // before (two taps, half the gain each); the master compressor turns both sides by one gain, so a
  // track panned hard left leaves the right side silent.
  {
    namespace dsp = fx::dsp;
    dsp::SendBuses buses;
    assert(buses.AllocateReverb());
    dsp::SendBusSettings settings;
    settings.reverbLevel = 127;
    settings.reverbSize = 90;
    std::array<float, 256> send{}, none{}, left{}, right{};
    double sums[3]{};
    for (std::size_t block = 0; block < 200; ++block)
    {
      send.fill(0.0f);
      if (block < 10) for (std::size_t frame = 0; frame < send.size(); ++frame) send[frame] = 0.2f * std::sin(0.05f * float(block * 256 + frame)) * ((frame * 7919u) % 13u < 6u ? 1.0f : -1.0f);
      left.fill(0.0f);
      right.fill(0.0f);
      buses.Process(none.data(), send.data(), left.data(), right.data(), send.size(), settings);
      for (std::size_t frame = 0; frame < left.size(); ++frame)
      {
        sums[0] += double(left[frame]) * left[frame];
        sums[1] += double(right[frame]) * right[frame];
        sums[2] += double(left[frame]) * right[frame];
      }
    }
    assert(sums[0] > 0.0 && sums[1] > 0.0);
    const double correlation = sums[2] / std::sqrt(sums[0] * sums[1]);
    assert(std::abs(correlation) < 0.5 && nearValue(std::sqrt(sums[1] / sums[0]), 1.0, 0.35));

    dsp::TrackInserts mono, stereo;
    assert(stereo.AllocateChorus());
    dsp::TrackInsertSettings chorus;
    chorus.chorus = 2;
    std::array<float, 256> wide{};
    double sideDifference = 0.0;
    for (std::size_t block = 0; block < 40; ++block)
    {
      for (std::size_t frame = 0; frame < left.size(); ++frame) left[frame] = 0.3f * std::sin(0.031f * float(block * 256 + frame));
      assert(stereo.Process(left.data(), wide.data(), left.size(), chorus));
      for (std::size_t frame = 0; frame < left.size(); ++frame) sideDifference += std::fabs(left[frame] - wide[frame]);
    }
    assert(sideDifference > 1.0);
    // Without a chorus the inserts stay mono.
    for (std::size_t frame = 0; frame < left.size(); ++frame) left[frame] = 0.1f;
    assert(!mono.Process(left.data(), wide.data(), left.size(), dsp::TrackInsertSettings{}));

    dsp::MasterChain master;
    for (std::size_t block = 0; block < 40; ++block)
    {
      for (std::size_t frame = 0; frame < left.size(); ++frame)
      {
        left[frame] = 0.8f * std::sin(0.02f * float(block * 256 + frame));
        right[frame] = 0.0f;
      }
      master.Process(left.data(), right.data(), left.size(), fx::kFilterCenter + 20, fx::kFilterCenter - 10, 100, 60);
      assert(std::all_of(right.begin(), right.end(), [](float v) { return v == 0.0f; }));
      assert(std::all_of(left.begin(), left.end(), [](float v) { return std::isfinite(v); }));
    }
  }

  // The event queue is bounded: notes queued faster than anything renders, past the bound, count as
  // not heard (they would play far too late), their note-offs still go and nothing is left on. On the
  // board an engine switch waiting for the output once queued 500 notes and took the last internal
  // RAM (the stress test's "worst", 2026-11-04).
  {
    EnsureEngine(1, SynthEngineKind::Juno);
    RenderFrames(pcm.data(), pcm.size());
    const auto before = GivenUpVoiceCounts().unheard;
    for (int index = 0; index < 500; ++index) NoteOn(1, static_cast<std::uint8_t>(36 + index % 48), 100);
    const auto dropped = GivenUpVoiceCounts().unheard - before;
    assert(dropped >= 500 - 384 && dropped < 500);
    for (int note = 36; note < 84; ++note) NoteOff(1, static_cast<std::uint8_t>(note));
    for (int block = 0; block < 8; ++block) RenderFrames(pcm.data(), pcm.size());
    const NoteSet held = HeldNotes(1);
    assert(std::all_of(held.begin(), held.end(), [](std::uint32_t word) { return word == 0; }));
  }

  TestWaveEngine();

  // The chop engine: its points stay in order and carry their neighbours, its values survive a save,
  // and the audio side plays slices as one-shots that fade rather than click.
  {
    // The row of points: a point carries the ones it reaches, in its direction only.
    ChopPoints points = ChopEvenPoints(0, kChopPositionMax, kChopSliceCount);
    assert(points[ChopPointIndex(0, false)] == 0 && points[ChopPointIndex(15, true)] == kChopPositionMax);
    assert(points[ChopPointIndex(3, true)] == points[ChopPointIndex(4, false)] && points[ChopPointIndex(4, false)] == 2500);
    ChopPoints moved = ChopChainAfterMove(points, ChopPointIndex(4, false), 1000);  // slice 5's start back past slice 3
    assert(moved[ChopPointIndex(4, false)] == 1000 && moved[ChopPointIndex(3, true)] == 1000 && moved[ChopPointIndex(3, false)] == 1000);
    assert(moved[ChopPointIndex(2, true)] == 1000 && moved[ChopPointIndex(2, false)] == 1000 && moved[ChopPointIndex(1, true)] == 1000);
    assert(moved[ChopPointIndex(1, false)] == 625);  // the first point it does not reach stays
    assert(moved[ChopPointIndex(4, true)] == points[ChopPointIndex(4, true)]);  // its own end stays: a gap opens
    moved = ChopChainAfterMove(points, ChopPointIndex(0, true), 99999);  // past the file's end
    assert(std::all_of(moved.begin() + 1, moved.end(), [](int point) { return point == kChopPositionMax; }));
    for (std::size_t index = 1; index < moved.size(); ++index) assert(moved[index] >= moved[index - 1]);
    const ChopPoints eight = ChopEvenPoints(2000, 6000, kChopFewSlices);
    assert(eight[ChopPointIndex(0, false)] == 2000 && eight[ChopPointIndex(1, false)] == 2500 && eight[ChopPointIndex(7, true)] == 6000);
    assert(eight[ChopPointIndex(8, false)] == 6000 && eight[ChopPointIndex(15, true)] == 6000);
    std::size_t parsedSlice = 0;
    ChopField parsedField = ChopField::Start;
    assert(ParseChopParameterId("slice.12.cutoff", parsedSlice, parsedField) && parsedSlice == 11 && parsedField == ChopField::Cutoff);
    assert(!ParseChopParameterId("slice.17.start", parsedSlice, parsedField) && !ParseChopParameterId("slice.00.end", parsedSlice, parsedField));
    assert(!ParseChopParameterId("slice.1.start", parsedSlice, parsedField) && !ParseChopParameterId("slice.01.pitch", parsedSlice, parsedField));
    assert(ParseChopFieldAlias("slice.mute", parsedField) && parsedField == ChopField::Mute && !ParseChopFieldAlias("slice.01.mute", parsedField));
    assert(ChopParameterId(0, ChopField::Start) == "slice.01.start" && ChopParameterId(15, ChopField::Cutoff).size() <= 15);
    assert(ChopNoteSlice(36) == 0 && ChopNoteSlice(51) == 15 && ChopNoteSlice(52) == -1 && ChopNoteSlice(35) == -1);

    // The chop alone: nothing else plays (the tests before leave tails on other tracks).
    for (const std::size_t track : {std::size_t{0}, std::size_t{1}, std::size_t{3}}) EnsureEngine(track, SynthEngineKind::None);
    for (int block = 0; block < 400; ++block) RenderFrames(pcm.data(), 256);
    ChopSynthEngine chop;
    assert(chop.Init({2, 0x4300, "regression-chop"}));
    SynthParameterInfo info;
    assert(chop.ListParameters({0, 200}).totalCount == kChopSliceCount * 5 + 3 + 7);
    assert(chop.GetParameterInfo("slice.05.start", info) && info.value == 2500);
    assert(chop.SetParameterValue("slice.05.start", 1000));  // carries slices 3 and 4 back with it
    assert(chop.GetParameterInfo("slice.04.end", info) && info.value == 1000);
    assert(chop.GetParameterInfo("slice.03.start", info) && info.value == 1000);
    assert(chop.GetParameterInfo("slice.02.end", info) && info.value == 1000);
    assert(chop.GetParameterInfo("slice.02.start", info) && info.value == 625);
    assert(chop.DescribeParameterValue("slice.05.start") == "10.00%" && chop.DescribeParameterValue("slice.05.mute") == "OFF");
    assert(chop.DescribeParameterValue("slice.05.cutoff") == "OPEN" && chop.DescribeParameterValue("slice.05.fade") == "1MS");
    assert(chop.SetParameterValue("slice.05.mute", 3) && chop.DescribeParameterValue("slice.05.mute") == "G3");
    assert(chop.HasEdits());
    const SynthEngineState chopSaved = chop.CaptureState();
    assert(chop.LoadPreset("chop.8"));
    assert(chop.GetParameterInfo(kChopSlicesId, info) && info.value == 0);
    assert(chop.GetParameterInfo("slice.09.start", info) && info.value == kChopPositionMax);
    assert(chop.RestoreState(chopSaved));
    assert(chop.GetParameterInfo("slice.03.start", info) && info.value == 1000 && chop.GetParameterInfo("slice.05.mute", info) && info.value == 3);
    // A file out of order (edited by hand) comes back in order.
    SynthEngineState disordered = chopSaved;
    disordered.values["slice.02.start"] = 9000;
    assert(chop.RestoreState(disordered));
    for (std::size_t slice = 0; slice + 1 < kChopSliceCount; ++slice)
    {
      SynthParameterInfo end, next;
      assert(chop.GetParameterInfo(ChopParameterId(slice, ChopField::End), end) && chop.GetParameterInfo(ChopParameterId(slice + 1, ChopField::Start), next));
      assert(next.value >= end.value);
    }
    assert(chop.LoadPreset("chop.16"));
    RenderFrames(pcm.data(), pcm.size());
    EngineState& state = g_engines[2];
    assert(state.kind == SynthEngineKind::Chop && state.chop.sliceCount == kChopSliceCount && state.chop.slices[4].start == 2500);

    // A second of DC: a slice is 2756 frames (a sixteenth), and every step in the output is a click.
    constexpr std::size_t kFrames = 44100;
    auto dc = std::make_shared<SampleBuffer>();
    dc->frameCount = kFrames;
    dc->frames = std::make_unique<std::int16_t[]>(kFrames);
    std::fill_n(dc->frames.get(), kFrames, 20000);
    // Every event waiting applied (a block takes them for a while only), so a note starts on the block
    // after it is sent.
    const auto drain = [&]() {
      for (int block = 0; block < 64; ++block)
      {
        RenderFrames(pcm.data(), 256);
        std::lock_guard<std::mutex> lock(g_pendingEventMutex);
        if (g_pendingEvents.empty()) break;
      }
    };
    SetSamplerFrames(2, dc, kSampleRate);
    drain();
    const auto sounding = [&]() {
      return static_cast<std::size_t>(std::count_if(state.samplerVoices.begin(), state.samplerVoices.end(), [](const SamplerVoice& voice) { return voice.active; }));
    };
    const auto render = [&](std::size_t frames) {
      std::vector<std::int16_t> out;
      for (std::size_t done = 0; done < frames; done += 256)
      {
        RenderFrames(pcm.data(), 256);
        out.insert(out.end(), pcm.begin(), pcm.begin() + 256);
      }
      return out;
    };
    const auto largestStep = [](const std::vector<std::int16_t>& out) {
      int step = 0;
      for (std::size_t index = 1; index < out.size(); ++index) step = (std::max)(step, std::abs(out[index] - out[index - 1]));
      return step;
    };
    // A note that is no slice plays nothing; a slice is a one-shot: the key going up does not stop it,
    // nor is it held any more.
    NoteOn(2, 60, 127);
    RenderFrames(pcm.data(), 256);
    assert(sounding() == 0);
    NoteOn(2, 36, 127);
    RenderFrames(pcm.data(), 256);
    assert(sounding() == 1 && (HeldNotes(2)[1] & (1u << (36 - 32))) != 0);
    NoteOff(2, 36);
    std::vector<std::int16_t> slice = render(2048);
    assert(sounding() == 1 && HeldNotes(2)[1] == 0);
    assert(std::any_of(slice.begin(), slice.end(), [](std::int16_t value) { return value != 0; }));
    slice = render(2048);  // past its end: it ends by itself, fading to nothing
    assert(sounding() == 0);
    // At full level a frame is about 10000: a millisecond's fade steps by some 230, a click by thousands.
    constexpr int kNoClick = 600;
    assert(largestStep(slice) < kNoClick);
    // One voice (the default): the next slice cuts the one sounding, which fades out in a few
    // milliseconds instead of stopping on a step.
    NoteOn(2, 36, 127);
    RenderFrames(pcm.data(), 256);
    NoteOn(2, 37, 127);
    slice = render(256);
    assert(sounding() == 1 && state.samplerVoices[0].active != (state.samplerVoices[1].active) && largestStep(slice) < kNoClick);
    render(256);
    assert(ChopPlayhead(2) >= 2756);
    // Cut before it was heard (two in one block): the first never sounds, so it goes at once.
    NoteOn(2, 38, 127);
    NoteOn(2, 39, 127);
    RenderFrames(pcm.data(), 256);
    assert(std::count_if(state.samplerVoices.begin(), state.samplerVoices.end(), [](const SamplerVoice& voice) { return voice.active && voice.note == 38; }) == 0);
    AllNotesOff(2);
    slice = render(512);
    assert(sounding() == 0 && largestStep(slice) < kNoClick && ChopPlayhead(2) == -1);
    // VOICES 3: slices layer, and the fourth cuts the oldest; a mute group cuts its own.
    SetEngineParameter(2, kChopVoicesId, 3);
    SetEngineParameter(2, "slice.05.mute", 1);
    SetEngineParameter(2, "slice.06.mute", 1);
    drain();
    for (const std::uint8_t note : {36, 37, 38})
    {
      NoteOn(2, note, 100);
      RenderFrames(pcm.data(), 256);
    }
    assert(sounding() == 3);
    NoteOn(2, 39, 100);
    RenderFrames(pcm.data(), 256);
    assert(std::count_if(state.samplerVoices.begin(), state.samplerVoices.end(), [](const SamplerVoice& voice) { return voice.active && !voice.cut; }) == 3);
    assert(std::none_of(state.samplerVoices.begin(), state.samplerVoices.end(), [](const SamplerVoice& voice) { return voice.active && voice.note == 36; }));
    AllNotesOff(2);
    render(512);
    NoteOn(2, 40, 100);
    RenderFrames(pcm.data(), 256);
    NoteOn(2, 41, 100);  // the same group: slice 5 goes
    RenderFrames(pcm.data(), 256);
    render(256);
    assert(sounding() == 1);
    assert(std::any_of(state.samplerVoices.begin(), state.samplerVoices.end(), [](const SamplerVoice& voice) { return voice.active && voice.note == 41; }));
    // The same slice again restarts it, whatever VOICES says.
    NoteOn(2, 41, 100);
    RenderFrames(pcm.data(), 256);
    render(256);
    assert(sounding() == 1);
    AllNotesOff(2);
    render(512);
    // Eight slices in play: the slices past them play nothing.
    SetEngineParameter(2, kChopSlicesId, 0);
    drain();
    NoteOn(2, 36 + 9, 100);
    RenderFrames(pcm.data(), 256);
    assert(sounding() == 0);
    SetEngineParameter(2, kChopSlicesId, 1);
    SetEngineParameter(2, kChopVoicesId, 1);
    // FADE: the slice fades to nothing at its own end, as long as it says (here all of it).
    SetEngineParameter(2, "slice.01.fade", 127);
    drain();
    NoteOn(2, 36, 127);
    slice = render(3072);
    assert(sounding() == 0);
    const auto loudest = std::max_element(slice.begin(), slice.end());
    assert(loudest - slice.begin() < 300 && slice[2000] < *loudest / 2);
    SetEngineParameter(2, "slice.01.fade", 0);
    // A slice with no length is silent.
    SetEngineParameter(2, "slice.01.end", 0);
    drain();
    NoteOn(2, 36, 127);
    RenderFrames(pcm.data(), 256);
    assert(sounding() == 0);
    SetEngineParameter(2, "slice.01.end", 625);

    // The take screen's preview: the whole file from its start, once, ended by its note-off (a slice's
    // note-off ends nothing), without a click; it cuts the slices sounding.
    NoteOn(2, 37, 127);
    RenderFrames(pcm.data(), 256);
    NoteOn(2, kChopWholeFileNote, 127);
    RenderFrames(pcm.data(), 256);
    assert(std::count_if(state.samplerVoices.begin(), state.samplerVoices.end(), [](const SamplerVoice& voice) { return voice.active && !voice.cut; }) == 1);
    render(256);
    assert(sounding() == 1 && ChopPlayhead(2) >= 256 && ChopPlayhead(2) < 1024);
    NoteOff(2, kChopWholeFileNote);
    slice = render(512);
    assert(sounding() == 0 && largestStep(slice) < kNoClick);

    // A chop's slices go the sampler's way after its voices: placed by the track's pan, through its
    // inserts when it has some (its bus), silent when muted.
    SetEngineParameter(2, "slice.01.end", kChopPositionMax);  // one slice of the whole second
    std::array<std::int16_t, 2 * 512> stereo{};
    const auto sides = [&]() {
      (void)RenderStereoFrames(stereo.data(), 512);
      std::array<int, 2> peaks{};
      for (std::size_t index = 0; index < stereo.size(); ++index) peaks[index % 2] = (std::max)(peaks[index % 2], std::abs(int(stereo[index])));
      return peaks;
    };
    for (const int drive : {0, 40})
    {
      SetEngineParameter(2, "fx.drive", drive);
      SetTrackPan(2, kTrackPanRight);
      drain();
      NoteOn(2, 36, 127);
      for (int pass = 0; pass < 3; ++pass) (void)sides();  // past the pan ramp
      assert(g_fx.insertRouted[2] == (drive != 0) && sounding() == 1);
      auto peaks = sides();
      assert(peaks[1] > 1000 && peaks[0] <= 2);
      SetTrackMuted(2, true);
      for (int pass = 0; pass < 3; ++pass) (void)sides();  // past the gain ramp
      peaks = sides();
      assert(peaks[0] == 0 && peaks[1] == 0 && sounding() == 1);  // muted, it keeps playing silently
      SetTrackMuted(2, false);
      AllNotesOff(2);
      render(1024);
      assert(sounding() == 0);
    }
    SetTrackPan(2, kTrackPanCenter);
    SetEngineParameter(2, "fx.drive", 0);
    SetEngineParameter(2, "slice.01.end", 625);
    drain();

    // From the card a slice waits for its first block rather than play its attack as silence: what is
    // heard is what the same sample plays from RAM, only later.
    constexpr std::size_t kLong = 30000;
    auto inRam = std::make_shared<SampleBuffer>();
    inRam->frameCount = kLong;
    inRam->frames = std::make_unique<std::int16_t[]>(kLong);
    for (std::size_t frame = 0; frame < kLong; ++frame) inRam->frames[frame] = static_cast<std::int16_t>((frame % 300) * 100 - 15000);
    const auto path = storageRoot / "chop.pcm";
    {
      std::ofstream file(path, std::ios::binary);
      file.write(reinterpret_cast<const char*>(inRam->frames.get()), static_cast<std::streamsize>(kLong * sizeof(std::int16_t)));
    }
    auto onCard = std::make_shared<SampleBuffer>();
    onCard->frameCount = kLong;
    onCard->stream = SampleStream::Open(path.string(), 0, kLong);
    assert(onCard->stream);
    const auto playSlice = [&](const SharedSampleBuffer& buffer) {
      SetSamplerFrames(2, buffer, kSampleRate);
      drain();
      NoteOn(2, 36 + 10, 127);  // slice 11: far from the start the card keeps at hand
      std::vector<std::int16_t> output;
      for (int block = 0; block < 24; ++block)
      {
        RenderFrames(pcm.data(), 256);
        output.insert(output.end(), pcm.begin(), pcm.begin() + 256);
        std::this_thread::sleep_for(std::chrono::milliseconds(8));
      }
      AllNotesOff(2);
      SetSamplerFrames(2, {}, kSampleRate);
      RenderFrames(pcm.data(), 256);
      output.erase(output.begin(), std::find_if(output.begin(), output.end(), [](std::int16_t value) { return value != 0; }));
      return output;
    };
    const auto fromRam = playSlice(inRam);
    const auto fromCard = playSlice(onCard);
    assert(!fromRam.empty() && fromCard.size() >= 1500);
    assert(std::equal(fromCard.begin(), fromCard.begin() + 1500, fromRam.begin()));
    EnsureEngine(2, SynthEngineKind::None);
    RenderFrames(pcm.data(), 256);
  }


  // The SoundFont track on the audio side: its patch arrives as an event and is handed back to the UI
  // thread when the track lets go of it; its notes are held, ring out and stop; it goes the sampler's
  // way after its voices (pan, inserts, mute); a new patch waits for the old one's notes to fade and
  // the notes sent meanwhile play on it.
  {
    namespace sf2 = synth::audio::sf2;
    using namespace sf2test;
    for (const std::size_t track : {std::size_t{0}, std::size_t{1}, std::size_t{3}}) EnsureEngine(track, SynthEngineKind::None);
    for (int block = 0; block < 400; ++block) RenderFrames(pcm.data(), 256);
    const auto drain = [&]() {
      for (int block = 0; block < 64; ++block)
      {
        RenderFrames(pcm.data(), 256);
        std::lock_guard<std::mutex> lock(g_pendingEventMutex);
        if (g_pendingEvents.empty()) break;
      }
    };
    // A sine looped over its last 800 frames, and a constant (a different patch to switch to).
    FontSpec spec;
    SampleSpec sine;
    sine.name = "sine";
    sine.frames = Sine(100.0, 1000, 12000.0);
    sine.loopStart = 200;
    sine.loopEnd = 1000;
    sine.pitch = 69;
    spec.samples.push_back(sine);
    SampleSpec flat;
    flat.name = "flat";
    flat.frames = Sine(50.0, 1000, 8000.0);
    flat.loopStart = 200;
    flat.loopEnd = 1000;
    spec.samples.push_back(flat);
    spec.instruments.push_back({"Sine", {{G(sf2::kSampleModes, 1), G(sf2::kSampleId, 0)}}});
    spec.instruments.push_back({"Low", {{G(sf2::kSampleModes, 1), G(sf2::kSampleId, 1)}}});
    spec.presets.push_back({"Sine", 0, 0, {{G(sf2::kInstrument, 0)}}});
    spec.presets.push_back({"Low", 1, 0, {{G(sf2::kInstrument, 1)}}});
    const std::vector<std::uint8_t> bytes = spec.Build();
    sf2::MemorySource source(bytes.data(), bytes.size());
    std::array<std::uint8_t, 1024> window{};
    sf2::Reader reader(source, window.data(), window.size());
    sf2::File file;
    assert(file.Open(reader) == sf2::Status::Ok && file.PresetCount() == 2);
    const auto build = [&](unsigned program) {
      sf2::Program::Result result = sf2::Program::Build(file, static_cast<std::size_t>(file.FindPreset(0, program)), 1u << 20);
      assert(result.program);
      return std::shared_ptr<const sf2::Program>(std::move(result.program));
    };
    std::shared_ptr<const sf2::Program> sinePatch = build(0);
    std::weak_ptr<const sf2::Program> sineWeak = sinePatch;

    EnsureEngine(2, SynthEngineKind::SoundFont);
    drain();
    EngineState& state = g_engines[2];
    assert(state.kind == SynthEngineKind::SoundFont && state.soundFont);
    const auto sounding = [&]() { return state.soundFont->track.SoundingVoices(); };
    const auto held = [&](unsigned note) { return (HeldNotes(2)[note / 32] & (1u << (note % 32))) != 0; };
    // No patch yet: a note plays nothing.
    NoteOn(2, 69, 127);
    drain();
    assert(sounding() == 0 && !held(69));
    NoteOff(2, 69);
    SetSoundFontProgram(2, sinePatch);
    drain();
    assert(state.soundFont->program == sinePatch && !state.soundFont->swapPending);
    // The caller lets go of its own: the track holds it.
    sinePatch.reset();
    assert(!sineWeak.expired());
    NoteOn(2, 69, 127);
    RenderFrames(pcm.data(), 256);
    RenderFrames(pcm.data(), 256);
    int peak = 0;
    for (const std::int16_t value : pcm) peak = (std::max)(peak, std::abs(int(value)));
    assert(sounding() == 1 && held(69) && peak > 500);
    NoteOff(2, 69);
    for (int block = 0; block < 400 && sounding() != 0; ++block) RenderFrames(pcm.data(), 256);
    assert(sounding() == 0 && !held(69));

    // Placed by the track's pan, through its inserts when it has some, silent when muted.
    std::array<std::int16_t, 2 * 512> stereo{};
    const auto sides = [&]() {
      (void)RenderStereoFrames(stereo.data(), 512);
      std::array<int, 2> peaks{};
      for (std::size_t index = 0; index < stereo.size(); ++index) peaks[index % 2] = (std::max)(peaks[index % 2], std::abs(int(stereo[index])));
      return peaks;
    };
    for (const int drive : {0, 40})
    {
      SetEngineParameter(2, "fx.drive", drive);
      SetTrackPan(2, kTrackPanLeft);
      drain();
      NoteOn(2, 69, 127);
      for (int pass = 0; pass < 3; ++pass) (void)sides();  // past the pan ramp
      assert(g_fx.insertRouted[2] == (drive != 0) && sounding() == 1);
      auto peaks = sides();
      assert(peaks[0] > 500 && peaks[1] <= 2);
      SetTrackMuted(2, true);
      for (int pass = 0; pass < 3; ++pass) (void)sides();  // past the gain ramp
      peaks = sides();
      assert(peaks[0] == 0 && peaks[1] == 0 && sounding() == 1 && held(69));  // muted, it keeps playing silently
      SetTrackMuted(2, false);
      AllNotesOff(2);
      for (int block = 0; block < 400 && sounding() != 0; ++block) RenderFrames(pcm.data(), 256);
      assert(sounding() == 0);
    }
    SetTrackPan(2, kTrackPanCenter);
    SetEngineParameter(2, "fx.drive", 0);
    drain();

    // TONE: a level of 0 silences the notes that start from then on.
    SetEngineParameter(2, "amp.level", 0);
    drain();
    NoteOn(2, 69, 127);
    RenderFrames(pcm.data(), 256);
    RenderFrames(pcm.data(), 256);
    peak = 0;
    for (const std::int16_t value : pcm) peak = (std::max)(peak, std::abs(int(value)));
    assert(sounding() == 1 && peak < 40);
    AllNotesOff(2);
    SetEngineParameter(2, "amp.level", soundfont::kDefaultLevel);
    for (int block = 0; block < 400 && sounding() != 0; ++block) RenderFrames(pcm.data(), 256);

    // Another patch while a note holds: the note fades (no click), the patch before goes back to the
    // UI thread, and a note sent right behind the patch plays on the new one.
    NoteOn(2, 69, 127);
    drain();
    assert(held(69));
    std::shared_ptr<const sf2::Program> lowPatch = build(1);
    SetSoundFontProgram(2, lowPatch);
    NoteOn(2, 60, 127);
    std::vector<std::int16_t> change;
    for (int block = 0; block < 4; ++block)
    {
      RenderFrames(pcm.data(), 256);
      change.insert(change.end(), pcm.begin(), pcm.begin() + 256);
    }
    assert(state.soundFont->program == lowPatch && !held(69) && held(60));
    int step = 0;
    for (std::size_t index = 1; index < change.size(); ++index) step = (std::max)(step, std::abs(change[index] - change[index - 1]));
    assert(step < 4000);
    assert(!sineWeak.expired());  // waits for the UI thread
    CollectSoundFontPrograms();
    assert(sineWeak.expired());
    // The same patch again (its engine synced for another reason) changes nothing: the note goes on.
    SetSoundFontProgram(2, lowPatch);
    drain();
    assert(held(60) && sounding() == 1);
    AllNotesOff(2);
    for (int block = 0; block < 400 && sounding() != 0; ++block) RenderFrames(pcm.data(), 256);

    // The track becomes another engine: its patch goes back to the UI thread too.
    std::weak_ptr<const sf2::Program> lowWeak = lowPatch;
    lowPatch.reset();
    EnsureEngine(2, SynthEngineKind::None);
    drain();
    assert(!lowWeak.expired());
    CollectSoundFontPrograms();
    assert(lowWeak.expired());
    // A patch on its way to a track that is no SoundFont track any more is dropped (and handed back).
    SetSoundFontProgram(2, build(0));
    drain();
    CollectSoundFontPrograms();
    RenderFrames(pcm.data(), 256);
    // A patch plays as loud as the other engines' factory presets (PresetLevels.inc): a held middle C
    // within 3 dB of theirs (the middle of six HERA and FM7 presets, which sit at -18 dB), measured the
    // same way, whatever level its samples are at.
    {
      EnsureEngine(2, SynthEngineKind::SoundFont);
      drain();
      std::vector<double> factory;
      for (const char* id : {"juno.a12", "juno.a25", "juno.a68", "juno.b78", "dx7.rom1a.01", "dx7.rom1a.11"})
      {
        const bool juno = id[0] == 'j';
        EnsureEngine(1, juno ? SynthEngineKind::Juno : SynthEngineKind::Dx7);
        SetEnginePreset(1, id);
        drain();
        double presetPeak = 0.0, presetLoudness = 0.0;
        MeasurePresetNote(1, presetPeak, presetLoudness, kPresetLevelNotes);
        factory.push_back(presetLoudness);
      }
      EnsureEngine(1, SynthEngineKind::None);
      for (int block = 0; block < 400; ++block) RenderFrames(pcm.data(), 256);
      std::sort(factory.begin(), factory.end());
      const double reference = 0.5 * (factory[2] + factory[3]);
      // HERA's default sound (juno.a11, the pad a new track and every engine-file fallback get) with
      // them, on a fresh track: its chorus once had the table keep a soft note of it (PresetLevels.inc).
      {
        EnsureEngine(1, SynthEngineKind::Juno);
        SetEnginePreset(1, "juno.a11");
        drain();
        double presetPeak = 0.0, presetLoudness = 0.0;
        MeasurePresetNote(1, presetPeak, presetLoudness, kPresetLevelNotes);
        std::printf("juno.a11 %.1f dB against the factory presets' %.1f dB\n", presetLoudness, reference);
        assert(std::abs(presetLoudness - reference) <= 1.5);
        EnsureEngine(1, SynthEngineKind::None);
        for (int block = 0; block < 400; ++block) RenderFrames(pcm.data(), 256);
      }
      // The stress font (Applications/Synth/StressSoundFont.h): two patches of layered keys and a pad.
      std::vector<std::uint8_t> stressBytes;
      {
        std::FILE* file = std::tmpfile();
        assert(file != nullptr && synth::stress::WriteStressSoundFont(file));
        std::fseek(file, 0, SEEK_END);
        stressBytes.resize(static_cast<std::size_t>(std::ftell(file)));
        std::rewind(file);
        assert(std::fread(stressBytes.data(), 1, stressBytes.size(), file) == stressBytes.size());
        std::fclose(file);
      }
      sf2::MemorySource stressSource(stressBytes.data(), stressBytes.size());
      std::array<std::uint8_t, 1024> stressWindow{};
      sf2::Reader stressReader(stressSource, stressWindow.data(), stressWindow.size());
      sf2::File stressFile;
      assert(stressFile.Open(stressReader) == sf2::Status::Ok);
      // The test font's sine as written, 8 dB quieter (its region attenuated) and near full scale.
      FontSpec quiet = spec;
      quiet.instruments[0].zones[0].insert(quiet.instruments[0].zones[0].begin(), G(sf2::kInitialAttenuation, 200));  // 0.4 x 200 cB = 8 dB
      FontSpec loud = spec;
      loud.samples[0].frames = Sine(100.0, 1000, 30000.0);
      const std::vector<std::uint8_t> loudBytes = loud.Build();
      sf2::MemorySource loudSource(loudBytes.data(), loudBytes.size());
      std::array<std::uint8_t, 1024> loudWindow{};
      sf2::Reader loudReader(loudSource, loudWindow.data(), loudWindow.size());
      sf2::File loudFile;
      assert(loudFile.Open(loudReader) == sf2::Status::Ok);
      const std::vector<std::uint8_t> quietBytes = quiet.Build();
      sf2::MemorySource quietSource(quietBytes.data(), quietBytes.size());
      std::array<std::uint8_t, 1024> quietWindow{};
      sf2::Reader quietReader(quietSource, quietWindow.data(), quietWindow.size());
      sf2::File quietFile;
      assert(quietFile.Open(quietReader) == sf2::Status::Ok);
      const auto level = [&](sf2::File& font, unsigned bank, unsigned program) {
        sf2::Program::Result result = sf2::Program::Build(font, static_cast<std::size_t>(font.FindPreset(bank, program)), 1u << 20);
        assert(result.program && result.program->LevelRms() > 0.0f);
        SetSoundFontProgram(2, std::shared_ptr<const sf2::Program>(std::move(result.program)));
        drain();
        double peakDb = 0.0, loudness = 0.0;
        MeasurePresetNote(2, peakDb, loudness);
        for (int block = 0; block < 400 && sounding() != 0; ++block) RenderFrames(pcm.data(), 256);
        CollectSoundFontPrograms();
        return loudness;
      };
      const double sineLevel = level(file, 0, 0);
      const double quietLevel = level(quietFile, 0, 0);
      const double loudLevel = level(loudFile, 0, 0);
      const double keysLevel = level(stressFile, 0, 0);
      const double keysUpLevel = level(stressFile, 0, 1);
      std::printf("soundfont levels against the factory presets' %.1f dB: sine %.1f, sine -8 dB %.1f, sine near full scale %.1f, stress keys %.1f / %.1f\n",
                  reference, sineLevel, quietLevel, loudLevel, keysLevel, keysUpLevel);
      for (const double sf2Level : {sineLevel, quietLevel, loudLevel, keysLevel, keysUpLevel}) assert(std::abs(sf2Level - reference) <= 3.0);
      // A patch 36 dB too quiet is raised 12 dB at most (the rest is TONE LEVEL's to do).
      FontSpec faint = spec;
      faint.instruments[0].zones[0].insert(faint.instruments[0].zones[0].begin(), G(sf2::kInitialAttenuation, 900));  // 36 dB
      const std::vector<std::uint8_t> faintBytes = faint.Build();
      sf2::MemorySource faintSource(faintBytes.data(), faintBytes.size());
      std::array<std::uint8_t, 1024> faintWindow{};
      sf2::Reader faintReader(faintSource, faintWindow.data(), faintWindow.size());
      sf2::File faintFile;
      assert(faintFile.Open(faintReader) == sf2::Status::Ok);
      const double faintLevel = level(faintFile, 0, 0);
      assert(faintLevel < sineLevel - 15.0);
      EnsureEngine(2, SynthEngineKind::None);
      drain();
      CollectSoundFontPrograms();
    }
  }

  // MACRO (the Plaits engine): a track whose voices the runtime renders itself (upstream's plaits::Voice,
  // four to a track, PlaitsTrack) at 44.1 kHz with the pitch corrected. Every preset (every model) sounds
  // and ends; a fifth note takes a voice; the budget and the safety net fade its voices as AMY's, from the
  // busiest track, tails first, never the last; it goes through the track's pan, inserts and mute; with
  // no memory for its voices it is silent and says so.
  {
    for (std::size_t param = 0; param < fx::kMasterParamCount; ++param)
      SetMasterFx(static_cast<fx::MasterParam>(param), fx::kMasterParams[param].defaultValue);
    for (std::size_t track = 0; track < kSynthTrackCount; ++track) EnsureEngine(track, SynthEngineKind::None);
    for (int block = 0; block < 400; ++block) RenderFrames(pcm.data(), 256);  // the tests before have died away
    const auto loudest = [&](int blocks) {
      int peak = 0;
      for (int block = 0; block < blocks; ++block)
      {
        RenderFrames(pcm.data(), 256);
        for (std::size_t frame = 0; frame < 256; ++frame) peak = (std::max)(peak, std::abs(static_cast<int>(pcm[frame])));
      }
      return peak;
    };
    const auto holds = [](std::size_t track, int note) { return (HeldNotes(track)[static_cast<std::size_t>(note) / 32] & (1u << (note % 32))) != 0; };
    const auto holdsNone = [](std::size_t track) {
      const NoteSet held = HeldNotes(track);
      return std::all_of(held.begin(), held.end(), [](std::uint32_t word) { return word == 0; });
    };
    const auto sounding = [](std::size_t track = 0) { return g_engines[track].plaits ? g_engines[track].plaits->SoundingVoices() : std::size_t{99}; };
    const auto lasting = [](std::size_t track) {
      std::lock_guard<std::mutex> lock(g_renderMutex);
      return OwnVoicesNoLock(track, false);
    };

    PlaitsSynthEngine plaits;
    assert(plaits.Init({0, 0x4105, "regression-plaits"}));
    assert(loudest(2) < 4);
    assert(PlaitsVoiceCount(0) == static_cast<int>(PlaitsTrack::kMaxVoices) && PlaitsVoiceCount(1) == 0);
    assert(g_engines[0].plaits && g_engines[0].plaits->VoiceCount() == PlaitsTrack::kMaxVoices);
    assert(plaits.CurrentPresetId() == "plaits.analog" && plaits.DescribeParameterValue("osc.model") == "ANALOG");
    assert(plaits.ListParameters({0, 64}).totalCount == 14 + 7);

    // Every factory preset loads, comes back from a project and sounds on a track anew; every model has
    // one. LEVEL evens them out as PresetLevels.inc does AMY's: a held C4's loudest 0.3 s at -18 dB, unless
    // its peak would pass -6 dB (a struck sound) or LEVEL is all the way up (PRINT_PLAITS_LEVELS=1 prints).
    std::size_t presetCount = 0;
    std::array<bool, kPlaitsModelCount> models{};
    for (;; ++presetCount)
    {
      const auto page = plaits.ListPresets({presetCount, 1});
      if (page.items.empty()) break;
      EnsureEngine(0, SynthEngineKind::None);
      EnsureEngine(0, SynthEngineKind::Plaits);
      assert(plaits.LoadPreset(page.items.front().id));
      assert(plaits.RestoreState(plaits.CaptureState()) && !plaits.HasEdits());
      SynthParameterInfo model;
      assert(plaits.GetParameterInfo("osc.model", model));
      models[static_cast<std::size_t>(model.value)] = true;
      double peak = 0.0, loudness = 0.0;
      MeasurePresetNote(0, peak, loudness);
      if (std::getenv("PRINT_PLAITS_LEVELS") != nullptr)
        std::cerr << page.items.front().id << " peak " << peak << " loudness " << loudness << "\n";
      SynthParameterInfo level;
      assert(plaits.GetParameterInfo("amp.level", level));
      const bool even = peak <= -5.5 && (loudness >= -18.6 || peak >= -6.6 || level.value == level.maxValue);
      if (!even) std::cerr << "MACRO preset not evened out: " << page.items.front().id << " peak " << peak << " loudness " << loudness << " dB\n";
      assert(even && loudness > -32.0);
      AllNotesOff(0);
    }
    assert(presetCount >= kPlaitsModelCount && std::all_of(models.begin(), models.end(), [](bool used) { return used; }));
    SynthParameterInfo model;
    assert(plaits.LoadPreset("plaits.modal") && plaits.GetParameterInfo("osc.model", model) && model.value == 20);
    assert(plaits.DescribeParameterValue("osc.model") == "MODAL" && plaits.DescribeParameterValue("lpg.mode") == "PING");
    assert(plaits.SetParameterValue("osc.tune", -7) && plaits.DescribeParameterValue("osc.tune") == "-7");
    assert(plaits.SetParameterValue("mod.morph", 63) && plaits.DescribeParameterValue("mod.morph") == "+63");

    // The track anew (its voices go with it, whatever still rang): one clean pitch, a short release.
    EnsureEngine(0, SynthEngineKind::None);
    EnsureEngine(0, SynthEngineKind::Plaits);
    assert(plaits.LoadPreset("plaits.analog"));
    assert(plaits.SetParameterValue("osc.harmonics", 64) && plaits.SetParameterValue("lpg.decay", 20));
    assert(loudest(2) < 4 && sounding() == 0);
    // A4 is 440 Hz: a period of 100.2 frames at 44.1 kHz. Plaits tunes itself for the rate of its own
    // codec; without the correction this would be 108.8 frames, a semitone and a half flat.
    NoteOn(0, 69, 110);
    assert(loudest(16) > 1000);
    RenderFrames(pcm.data(), pcm.size());
    std::size_t period = 0;
    double best = 0.0;
    for (std::size_t lag = 60; lag <= 140; ++lag)
    {
      double sum = 0.0;
      for (std::size_t index = 0; index + lag < pcm.size(); ++index) sum += static_cast<double>(pcm[index]) * static_cast<double>(pcm[index + lag]);
      if (sum > best)
      {
        best = sum;
        period = lag;
      }
    }
    if (period < 99 || period > 101) std::cerr << "MACRO A4 period: " << period << " frames\n";
    assert(period >= 99 && period <= 101);
    assert(holds(0, 69) && sounding() == 1);
    NoteOff(0, 69);
    (void)loudest(1);
    assert(!holds(0, 69));
    (void)loudest(240);  // 1.4 s: the gate has closed and the voice ended
    assert(loudest(8) < 4 && sounding() == 0 && holdsNone(0));

    // Four voices; a fifth note takes the oldest held one's, the same key again its own.
    for (const int note : {48, 52, 55, 59}) NoteOn(0, static_cast<std::uint8_t>(note), 100);
    (void)loudest(1);
    assert(sounding() == 4);
    const auto stolen = GivenUpVoiceCounts().stolen;
    NoteOn(0, 62, 100);
    (void)loudest(1);
    assert(GivenUpVoiceCounts().stolen == stolen + 1 && sounding() == 4 && !holds(0, 48) && holds(0, 62));
    NoteOn(0, 62, 100);
    (void)loudest(1);
    assert(GivenUpVoiceCounts().stolen == stolen + 1 && sounding() == 4 && holds(0, 52));
    // RenderLoad's net: a MACRO voice fades out like any other, over one block.
    const auto shed = ShedVoiceCount();
    assert(ShedVoice());
    (void)loudest(1);
    assert(ShedVoiceCount() == shed + 1 && sounding() == 3);
    AllNotesOff(0);
    (void)loudest(240);
    assert(sounding() == 0 && loudest(8) < 4 && holdsNone(0));

    // The budget (the board's: KeepOwnVoicesWithinBudgetNoLock gives FitOwnVoicesNoLock what is left of
    // the audio core). Two MACRO tracks, three notes on one, one on the other, every voice 1 ms a block.
    PlaitsSynthEngine second;
    assert(second.Init({1, 0x4106, "regression-plaits-2"}));
    (void)loudest(1);
    for (const int note : {60, 64, 67}) NoteOn(0, static_cast<std::uint8_t>(note), 100);
    NoteOn(1, 72, 100);
    (void)loudest(2);
    assert(sounding(0) == 3 && sounding(1) == 1);
    // A track whose voices were not measured yet is not budgeted.
    {
      std::lock_guard<std::mutex> lock(g_renderMutex);
      g_ownVoiceMicros[0] = 0.0f;
      g_ownVoiceMicros[1] = 0.0f;
      assert(FitOwnVoicesNoLock(0.0f) == 0);
      g_ownVoiceMicros[0] = 1000.0f;
      g_ownVoiceMicros[1] = 1000.0f;
    }
    // 4 ms of voices into 2.5: the busiest track gives two of its own; the other keeps its note.
    GivenUpVoices before = GivenUpVoiceCounts();
    const auto fadedBefore = FadedVoiceCount();
    {
      std::lock_guard<std::mutex> lock(g_renderMutex);
      assert(FitOwnVoicesNoLock(2500.0f) == 2);
      g_ownVoiceMicros[0] = 1000.0f;  // the renders since may have learnt the host's cost
      g_ownVoiceMicros[1] = 1000.0f;
    }
    assert(lasting(0) == 1 && lasting(1) == 1 && FadedVoiceCount() == fadedBefore + 2 && GivenUpVoiceCounts().held == before.held + 2);
    (void)loudest(1);
    assert(sounding(0) == 1 && sounding(1) == 1 && holds(1, 72));
    // Nothing fits: down to the last voice, which stays.
    {
      std::lock_guard<std::mutex> lock(g_renderMutex);
      g_ownVoiceMicros[0] = 1000.0f;
      g_ownVoiceMicros[1] = 1000.0f;
      assert(FitOwnVoicesNoLock(0.0f) == 1);
    }
    (void)loudest(1);
    assert(sounding(0) + sounding(1) == 1);
    AllNotesOff(0);
    AllNotesOff(1);
    (void)loudest(240);
    // A let-go tail goes before a held note, even a louder one.
    EnsureEngine(0, SynthEngineKind::None);
    EnsureEngine(0, SynthEngineKind::Plaits);
    assert(plaits.LoadPreset("plaits.ensemble") && plaits.SetParameterValue("lpg.decay", 120));
    NoteOn(0, 60, 127);
    NoteOn(0, 67, 40);
    (void)loudest(8);
    NoteOff(0, 60);
    (void)loudest(2);
    assert(sounding(0) == 2 && holds(0, 67) && !holds(0, 60));
    before = GivenUpVoiceCounts();
    {
      std::lock_guard<std::mutex> lock(g_renderMutex);
      g_ownVoiceMicros[0] = 1000.0f;
      assert(FitOwnVoicesNoLock(1500.0f) == 1);
    }
    assert(GivenUpVoiceCounts().tails == before.tails + 1 && GivenUpVoiceCounts().held == before.held);
    (void)loudest(1);
    assert(sounding(0) == 1 && holds(0, 67));
    // A shorter DECAY reaches the voice that sounds: it ends sooner.
    assert(plaits.SetParameterValue("lpg.decay", 20));
    AllNotesOff(0);
    (void)loudest(400);
    assert(sounding(0) == 0 && holdsNone(0));
    EnsureEngine(1, SynthEngineKind::None);

    // A struck model rings past its key: the note is no longer held the moment its key goes up, and the
    // voice ends by itself, nothing left for the safety net.
    assert(plaits.LoadPreset("plaits.mallet"));
    NoteOn(0, 60, 110);
    (void)loudest(4);
    NoteOff(0, 60);
    (void)loudest(1);
    assert(holdsNone(0) && sounding(0) == 1 && loudest(2) > 100);
    int rang = 0;
    for (; rang < 2400 && sounding(0) != 0; ++rang) (void)loudest(1);  // at most 14 s: past the 12 s any voice is let ring
    if (std::getenv("PRINT_PLAITS_LEVELS") != nullptr) std::cerr << "mallet rang " << rang * 256 / 44 << " ms after its key\n";
    assert(sounding(0) == 0 && loudest(4) < 4);

    // Through the track's mix: hard left on the dry path and through an insert, muted, and beside an
    // AMY track on the effects path with a send.
    assert(plaits.LoadPreset("plaits.analog"));
    std::array<std::int16_t, 2 * 2048> stereo{};
    const auto sides = [&]() {
      for (int i = 0; i < 2; ++i) (void)RenderStereoFrames(stereo.data(), 256);
      int peaks[2]{};
      for (std::size_t i = 0; i < 2 * 256; ++i) peaks[i % 2] = (std::max)(peaks[i % 2], std::abs(int(stereo[i])));
      return std::array<int, 2>{peaks[0], peaks[1]};
    };
    NoteOn(0, 60, 110);
    (void)loudest(8);
    auto level = sides();
    assert(level[0] > 500 && std::abs(level[0] - level[1]) <= 2);
    SetTrackPan(0, kTrackPanLeft);
    (void)loudest(4);
    level = sides();
    assert(level[0] > 500 && level[1] <= 2);
    assert(plaits.SetParameterValue("fx.drive", 30));
    (void)loudest(4);
    assert(g_fx.insertRouted[0]);
    level = sides();
    assert(level[0] > 500 && level[1] <= 2);
    SetTrackPan(0, kTrackPanCenter);
    SetTrackMuted(0, true);
    (void)loudest(8);
    assert(loudest(4) < 4 && sounding(0) == 1);  // muted voices keep running, silent
    SetTrackMuted(0, false);
    assert(loudest(8) > 500);
    EnsureEngine(1, SynthEngineKind::Juno);
    SetEnginePreset(1, "juno.a51");
    assert(plaits.SetParameterValue("fx.reverb", 80));
    NoteOn(1, 64, 100);
    assert(loudest(8) > 1000 && sounding(0) == 1);
    AllNotesOff(0);
    AllNotesOff(1);
    (void)loudest(400);
    assert(sounding(0) == 0 && holdsNone(0) && holdsNone(1));

    // Without memory for its voices the track is silent, and says so.
    failAllocationsFrom = 4096;
    EnsureEngine(0, SynthEngineKind::None);
    EnsureEngine(0, SynthEngineKind::Plaits);
    assert(plaits.LoadPreset("plaits.analog"));
    NoteOn(0, 60, 100);
    (void)loudest(2);
    assert(PlaitsVoiceCount(0) == -1 && g_engines[0].plaits && g_engines[0].plaits->VoiceCount() == 0 && !holds(0, 60));
    failAllocationsFrom = 0;
    EnsureEngine(0, SynthEngineKind::None);
    EnsureEngine(1, SynthEngineKind::None);
    (void)loudest(2);
    assert(PlaitsVoiceCount(0) == 0 && CurrentRenderModel().plaitsMicros == 0.0f);
  }

  // MACRO and SoundFont tracks share one budget (both render on the audio core after AMY's): the track
  // with the most voices gives way, whichever engine it plays, and the last voice stays.
  {
    namespace sf2 = synth::audio::sf2;
    using namespace sf2test;
    for (std::size_t track = 0; track < kSynthTrackCount; ++track) EnsureEngine(track, SynthEngineKind::None);
    for (int block = 0; block < 8; ++block) RenderFrames(pcm.data(), 256);
    FontSpec spec;
    SampleSpec sine;
    sine.name = "sine";
    sine.frames = Sine(100.0, 1000, 12000.0);
    sine.loopStart = 200;
    sine.loopEnd = 1000;
    sine.pitch = 69;
    spec.samples.push_back(sine);
    spec.instruments.push_back({"Sine", {{G(sf2::kSampleModes, 1), G(sf2::kSampleId, 0)}}});
    spec.presets.push_back({"Sine", 0, 0, {{G(sf2::kInstrument, 0)}}});
    const std::vector<std::uint8_t> bytes = spec.Build();
    sf2::MemorySource source(bytes.data(), bytes.size());
    std::array<std::uint8_t, 1024> window{};
    sf2::Reader reader(source, window.data(), window.size());
    sf2::File file;
    assert(file.Open(reader) == sf2::Status::Ok);
    sf2::Program::Result built = sf2::Program::Build(file, static_cast<std::size_t>(file.FindPreset(0, 0)), 1u << 20);
    assert(built.program);
    PlaitsSynthEngine macro;
    assert(macro.Init({0, 0x4107, "regression-shared-budget"}) && macro.LoadPreset("plaits.ensemble"));
    EnsureEngine(1, SynthEngineKind::SoundFont);
    SetSoundFontProgram(1, std::shared_ptr<const sf2::Program>(std::move(built.program)));
    for (int block = 0; block < 2; ++block) RenderFrames(pcm.data(), 256);
    const auto voices = [](std::size_t track) {
      std::lock_guard<std::mutex> lock(g_renderMutex);
      return OwnVoicesNoLock(track, false);
    };
    const auto fit = [](float allowed) {
      std::lock_guard<std::mutex> lock(g_renderMutex);
      g_ownVoiceMicros[0] = 1000.0f;
      g_ownVoiceMicros[1] = 1000.0f;
      return FitOwnVoicesNoLock(allowed);
    };
    for (const int note : {60, 64, 67}) NoteOn(0, static_cast<std::uint8_t>(note), 100);
    NoteOn(1, 69, 100);
    for (int block = 0; block < 4; ++block) RenderFrames(pcm.data(), 256);
    assert(voices(0) == 3 && voices(1) == 1);
    // The MACRO track has the most: it gives two of its own, the SoundFont note stays.
    assert(fit(2500.0f) == 2 && voices(0) == 1 && voices(1) == 1);
    RenderFrames(pcm.data(), 256);
    // Now the SoundFont track has the most: it gives way, MACRO's last note stays.
    NoteOn(1, 72, 100);
    NoteOn(1, 76, 100);
    for (int block = 0; block < 2; ++block) RenderFrames(pcm.data(), 256);
    assert(voices(1) == 3 && voices(0) == 1);
    assert(fit(2500.0f) == 2 && voices(1) == 1 && voices(0) == 1);
    // Down to the last voice of all of them.
    assert(fit(0.0f) == 1 && voices(0) + voices(1) == 1);
    RenderFrames(pcm.data(), 256);
    assert(CurrentRenderModel().plaitsMicros > 0.0f && CurrentRenderModel().soundFontMicros > 0.0f);
    AllNotesOff(0);
    AllNotesOff(1);
    EnsureEngine(0, SynthEngineKind::None);
    EnsureEngine(1, SynthEngineKind::None);
    for (int block = 0; block < 4; ++block) RenderFrames(pcm.data(), 256);
    CollectSoundFontPrograms();
    assert(CurrentRenderModel().plaitsMicros == 0.0f && CurrentRenderModel().soundFontMicros == 0.0f);
  }

  // The Vocal engine in the runtime: a track sings once it has its pack, a note sings the track's own
  // word or the one its word key names, word keys never sound, the track's level, mute, pan and effects
  // act on it like on a sampler track, and nothing of it is left when the track becomes another engine.
  {
    constexpr int kA = 0, kI = 1, kO = 4, kMi = 8, kKu = 9, kMa = 10, kSa = 12;  // the built-in pack's words
    const auto wordKey = [](std::size_t track, int word) {
      NoteOn(track, vocal::KeyNoteOfWord(word), vocal::KeyVelocityOfWord(word));
      NoteOff(track, vocal::KeyNoteOfWord(word));
    };
    const auto settle = [&](int buffers) { for (int i = 0; i < buffers; ++i) RenderFrames(pcm.data(), pcm.size()); };
    const auto silentHeld = [](std::size_t track) {
      const NoteSet held = HeldNotes(track);
      return std::all_of(held.begin(), held.end(), [](std::uint32_t word) { return word == 0; });
    };
    for (std::size_t track = 0; track < kSynthTrackCount; ++track) EnsureEngine(track, SynthEngineKind::None);
    resetMasterFx();
    settle(4);
    EnsureEngine(0, SynthEngineKind::Vocal);
    NoteOn(0, 60, 110);
    settle(2);
    assert(energy() == 0 && g_engines[0].vocal && !g_engines[0].vocal->Active());  // no pack yet: silence
    NoteOff(0, 60);
    const vocal::PackRef pack = vocal::Pack::Builtin();
    SetVocalPack(0, pack);
    for (const char* id : {"amp.level", "env.attack", "env.release", "voice.glide", "vib.depth", "vib.rate", "vib.delay", "voice.tune", "voice.mode"})
      SetEngineParameter(0, id, std::string_view(id) == "amp.level" ? 96 : std::string_view(id) == "env.release" ? 22 : std::string_view(id) == "env.attack" ? 8 : 0);
    SetEngineParameter(0, "voice.word", kMi);
    settle(1);
    assert(VocalStatus(0).singing == -1 && VocalStatus(1).singing == -1);
    // A word key alone: nothing sounds, nothing is held, and it does not wait for a note that comes
    // later (the next one sings the track's word).
    wordKey(0, kKu);
    settle(2);
    assert(energy() == 0 && VocalStatus(0).singing == -1 && silentHeld(0));
    NoteOn(0, 60, 110);
    settle(2);
    assert(energy() > 0 && VocalStatus(0).singing == kMi && TrackActivity(0) > 0.0f);
    NoteSet held = HeldNotes(0);
    assert(held[1] == 1u << (60 - 32) && held[0] == 0);
    const std::uint64_t loud = energy();
    // The track's fader and mute act on the voice; a muted track still takes its word keys, and a key
    // under a held note changes its word.
    SetTrackGain(0, 0.5f);
    settle(8);
    assert(energy() > loud / 4 && energy() < loud * 3 / 4);
    SetTrackMuted(0, true);
    settle(8);
    assert(energy() == 0);
    const std::uint32_t onsets = VocalStatus(0).onsets;
    wordKey(0, kKu);
    settle(1);
    assert(VocalStatus(0).singing == kKu && VocalStatus(0).onsets == onsets + 1);
    SetTrackMuted(0, false);
    SetTrackGain(0, 1.0f);
    settle(8);
    assert(energy() > loud / 2);
    // Let go, the release fades and the track falls silent.
    NoteOff(0, 60);
    settle(8);
    assert(energy() == 0 && VocalStatus(0).singing == -1 && silentHeld(0));
    // A key and a note of the same instant (a step holds both): the note sings the key's word, in
    // either order, and the note after it the track's again.
    wordKey(0, kSa);
    NoteOn(0, 62, 110);
    settle(1);
    assert(VocalStatus(0).singing == kSa);
    NoteOff(0, 62);
    settle(8);
    NoteOn(0, 62, 110);
    wordKey(0, kKu);
    settle(1);
    assert(VocalStatus(0).singing == kKu);
    NoteOff(0, 62);
    settle(8);
    NoteOn(0, 62, 110);
    settle(1);
    assert(VocalStatus(0).singing == kMi);
    NoteOff(0, 62);
    settle(8);
    // A key for a word the singer does not have is no key: the note sings the track's word.
    NoteOn(0, 2, 127);
    NoteOff(0, 2);
    NoteOn(0, 62, 110);
    settle(1);
    assert(VocalStatus(0).singing == kMi);
    NoteOff(0, 62);
    settle(8);
    assert(energy() == 0);
    // Placed by the track's pan, on the plain path and through its inserts (its bus), like a sampler.
    {
      std::array<std::int16_t, 2 * 512> stereo{};
      const auto sides = [&]() {
        (void)RenderStereoFrames(stereo.data(), 512);
        std::array<int, 2> peaks{};
        for (std::size_t index = 0; index < stereo.size(); ++index) peaks[index % 2] = (std::max)(peaks[index % 2], std::abs(int(stereo[index])));
        return peaks;
      };
      for (const int drive : {0, 40})
      {
        SetEngineParameter(0, "fx.drive", drive);
        SetTrackPan(0, kTrackPanRight);
        NoteOn(0, 60, 110);
        for (int pass = 0; pass < 6; ++pass) (void)sides();  // past the pan ramp
        assert(g_fx.insertRouted[0] == (drive != 0));
        std::array<int, 2> peaks = sides();
        assert(peaks[1] > 1000 && peaks[0] <= 2);
        SetTrackPan(0, kTrackPanLeft);
        for (int pass = 0; pass < 6; ++pass) (void)sides();
        peaks = sides();
        assert(peaks[0] > 1000 && peaks[1] <= 2);
        NoteOff(0, 60);
        SetTrackPan(0, kTrackPanCenter);
        settle(8);
      }
      SetEngineParameter(0, "fx.drive", 0);
      drainFx(400);
    }
    // Through the track's effects: the insert path renders it (a closed filter takes the highs), and a
    // delay send echoes it after the note has ended.
    NoteOn(0, 72, 110);
    settle(6);
    const std::uint64_t dry = energy();
    SetEngineParameter(0, "fx.filter", 8);
    settle(12);
    assert(g_fx.core && g_fx.insertRouted[0] && energy() > 0 && energy() < dry / 2);
    SetEngineParameter(0, "fx.filter", fx::kFilterCenter);
    SetEngineParameter(0, "fx.delay", 100);
    settle(12);
    NoteOff(0, 72);
    settle(6);
    assert(!g_engines[0].vocal->Active());
    bool echo = false;
    for (int block = 0; block < 12 && !echo; ++block)
    {
      settle(1);
      echo = energy() > 0;
    }
    assert(echo);
    SetEngineParameter(0, "fx.delay", 0);
    drainFx(400);
    // More notes than voices at once (POLY), then all notes off: nothing held, nothing stuck.
    SetEngineParameter(0, "voice.mode", 1);
    for (std::uint8_t note = 60; note < 70; ++note) NoteOn(0, note, 100);
    settle(2);
    assert(energy() > 0 && g_engines[0].vocal->Held());
    AllNotesOff(0);
    settle(8);
    assert(energy() == 0 && silentHeld(0));
    // Another engine on the track: the singer goes with it, and a pack sent late is dropped.
    NoteOn(0, 60, 100);
    settle(1);
    EnsureEngine(0, SynthEngineKind::Sampler);
    SetVocalPack(0, pack);
    settle(4);
    assert(!g_engines[0].vocal && energy() == 0 && VocalStatus(0).singing == -1 && VocalStatus(0).onsets == 0 && pack.use_count() >= 2);
    // Without the memory for its voices a vocal track is silent, and nothing else breaks.
    failAllocationsFrom = 1;
    EnsureEngine(0, SynthEngineKind::Vocal);
    settle(1);
    failAllocationsFrom = 0;
    SetVocalPack(0, pack);
    NoteOn(0, 60, 100);
    settle(2);
    assert(!g_engines[0].vocal && energy() == 0 && silentHeld(0));
    NoteOff(0, 60);
    for (std::size_t track = 0; track < kSynthTrackCount; ++track) EnsureEngine(track, SynthEngineKind::None);
    settle(2);

    // The built-in voice at the engine's defaults is as loud as a factory preset of the other engines
    // (PresetLevels.inc evens those out at -18 dB, their peaks under -6 dB): vocal::kVoiceGain.
    EnsureEngine(0, SynthEngineKind::Vocal);
    SetVocalPack(0, pack);
    for (const auto& [id, value] : std::initializer_list<std::pair<const char*, int>>{{"amp.level", 96}, {"env.attack", 8}, {"env.release", 22}})
      SetEngineParameter(0, id, value);
    double loudestWord = -100.0, quietestWord = 0.0, highestPeak = -100.0;
    for (const int word : {kA, kI, kO, kMi, kMa})
    {
      SetEngineParameter(0, "voice.word", word);
      settle(2);
      double peak = 0.0, loudness = 0.0;
      MeasurePresetNote(0, peak, loudness);
      if (std::getenv("PRINT_VOCAL_LEVEL") != nullptr) std::printf("vocal word %d: %.1f dB, peak %.1f dB\n", word, loudness, peak);
      loudestWord = (std::max)(loudestWord, loudness);
      quietestWord = (std::min)(quietestWord, loudness);
      highestPeak = (std::max)(highestPeak, peak);
    }
    assert(loudestWord < -14.0 && quietestWord > -22.0 && highestPeak < -6.0);
    EnsureEngine(0, SynthEngineKind::None);
    settle(2);
  }

  // What an older firmware makes of a vocal track's words: its fallback is the HERA pad juno.a11
  // (ProjectStorage's FallbackTrack), the words are notes 0..2 of the steps. Note 0 (a pack's first 127
  // words) is no note: AMY has none. Notes 1 and 2 (the words after those, packs of more than 127
  // pronunciations only) sound: a pad at 9 Hz, at the word's place among its 127 as the velocity. At
  // full velocity what a listener hears of it (above 150 Hz) is some 30 dB below the pad's middle C,
  // but its 9 Hz itself is as strong as a note (measured 2026-12-01: -18 dB, middle C -15 dB).
  {
    EnsureEngine(1, SynthEngineKind::Juno);
    SetEnginePreset(1, "juno.a11");
    std::array<std::int16_t, 256> block{};
    for (int i = 0; i < 8; ++i) RenderFrames(block.data(), block.size());
    double peak = 0.0, middle = 0.0, word = -200.0;
    MeasurePresetNote(1, peak, middle);
    const auto quiet = [&]() {
      // The pad's release dies out first.
      for (int i = 0; i < 4000; ++i)
      {
        RenderFrames(block.data(), block.size());
        if (std::all_of(block.begin(), block.end(), [](std::int16_t sample) { return sample == 0; })) return true;
      }
      return false;
    };
    for (const std::uint8_t key : {std::uint8_t{0}, std::uint8_t{1}, std::uint8_t{2}})
    {
      assert(quiet());
      double rms = 0.0, keyPeak = 0.0, audible = 0.0;
      // What a listener hears of it: above 150 Hz (two one-pole high-passes; the device's speaker
      // gives nothing much lower).
      double x1 = 0.0, y1 = 0.0, z1 = 0.0;
      const double a = 1.0 / (1.0 + 2.0 * 3.14159265 * 150.0 / 44100.0);
      NoteOn(1, key, 127);
      for (int i = 0; i < 200; ++i)
      {
        RenderFrames(block.data(), block.size());
        for (const std::int16_t sample : block)
        {
          rms += static_cast<double>(sample) * sample;
          keyPeak = (std::max)(keyPeak, std::abs(static_cast<double>(sample)));
          const double y = a * (y1 + sample - x1);
          x1 = sample;
          const double z = a * (z1 + y - y1);
          y1 = y;
          z1 = z;
          audible += z * z;
        }
      }
      const double heard = 20.0 * std::log10((std::max)(std::sqrt(audible / (200.0 * block.size())), 1.0) / 32767.0);
      NoteOff(1, key);
      for (int i = 0; i < 60; ++i) RenderFrames(block.data(), block.size());
      const double level = 20.0 * std::log10((std::max)(std::sqrt(rms / (200.0 * block.size())), 1.0) / 32767.0);
      if (std::getenv("PRINT_VOCAL_LEVEL") != nullptr)
        std::printf("HERA pad, word key %d at 127: %.1f dB, above 150 Hz %.1f dB (middle C %.1f dB)\n", key, level, heard, middle);
      if (key == 0) assert(keyPeak == 0.0);
      word = (std::max)(word, heard);
    }
    assert(word < middle - 25.0);
    EnsureEngine(1, SynthEngineKind::None);
    RenderFrames(block.data(), block.size());
  }

  // The Vocal engine's own parameters and presets: presets are how the voice sounds, the track's word
  // and lyric stay with the track.
  {
    auto engine = CreateSynthEngine(SynthEngineKind::Vocal);
    auto* vocal = VocalSynthEngine::From(engine.get());
    assert(vocal != nullptr && engine->Descriptor().id == "vocal" && ToString(SynthEngineKind::Vocal) == "Vocal");
    assert(VocalSynthEngine::From(CreateSynthEngine(SynthEngineKind::Juno).get()) == nullptr);
    assert(vocal->BuiltinPack() && vocal->Word() == 0 && vocal->WordName(0) == "A" && vocal->WordName(8) == "MI" && vocal->WordName(12) == "SA" &&
           vocal->WordName(13) == "?" && vocal->WordName(-1) == "?");
    assert(engine->CurrentPresetId() == "vocal.plain" && !engine->HasEdits());
    assert(engine->DescribeParameterValue("env.attack") == "4MS" && engine->DescribeParameterValue("env.release") == "30MS" &&
           engine->DescribeParameterValue("voice.mode") == "MONO" && engine->DescribeParameterValue("voice.word") == "A" &&
           engine->DescribeParameterValue("vib.depth") == "OFF");
    // The word steps through the pack's pronunciations and stops at its ends (the parameter's own range
    // is the largest a pack may have).
    assert(engine->AdjustParameterValue("voice.word", 1) && vocal->Word() == 1);
    assert(engine->AdjustParameterValue("voice.word", 100) && vocal->Word() == 12 && engine->DescribeParameterValue("voice.word") == "SA");
    assert(engine->AdjustParameterValue("voice.word", -100) && vocal->Word() == 0);
    vocal->SetWord(99);
    assert(vocal->Word() == 12);
    vocal->SetWord(8);
    // Loading a preset keeps the word; it is no edit of the preset, and a saved state has it.
    assert(!engine->HasEdits());
    assert(engine->LoadPreset("vocal.choir") && vocal->Word() == 8 && engine->DescribeParameterValue("voice.mode") == "POLY");
    assert(engine->SetParameterValue("vib.depth", 99) && engine->HasEdits());
    // The lyric: packed, only its methods change it; with a word in it the WORD cell says LYRIC.
    assert(vocal->LyricLength() == 0 && vocal->LyricWord(0) == -1 && !vocal->RemoveLyricWord(0) && !vocal->ClearLyric());
    assert(vocal->AppendLyricWord(9) && vocal->AppendLyricWord(12) && vocal->AppendLyricWord(0) && vocal->LyricLength() == 3);
    assert(engine->DescribeParameterValue("voice.word") == "LYRIC" && engine->DescribeParameterValue("lyric.02") == "SA" &&
           engine->DescribeParameterValue("lyric.04") == "-");
    assert(vocal->SetLyricWord(1, 4) && !vocal->SetLyricWord(1, 4) && !vocal->SetLyricWord(3, 4) && vocal->LyricWord(1) == 4);
    assert(vocal->RemoveLyricWord(0) && vocal->LyricLength() == 2 && vocal->LyricWord(0) == 4 && vocal->LyricWord(1) == 0 && vocal->LyricWord(2) == -1);
    assert(VocalSynthEngine::LyricSlotOf("lyric.16") == 15 && VocalSynthEngine::LyricSlotOf("lyric.17") == -1 &&
           VocalSynthEngine::LyricSlotOf("lyric.1") == -1 && VocalSynthEngine::LyricSlotId(0) == "lyric.01");
    for (int word = 0; vocal->LyricLength() < kLyricLength; ++word) assert(vocal->AppendLyricWord(word % 13));
    assert(!vocal->AppendLyricWord(1) && vocal->LyricLength() == kLyricLength);
    // A word of the lyric steps within the pack, never to empty (that would cut it there).
    assert(engine->AdjustParameterValue("lyric.03", -100) && vocal->LyricWord(2) == 0 && vocal->LyricLength() == kLyricLength);
    const SynthEngineState changes = engine->CaptureChanges();
    assert(changes.values.count("voice.word") == 1 && changes.values.at("voice.word") == 8 && changes.values.at("vib.depth") == 99 &&
           changes.values.at("lyric.16") >= 0);
    auto other = CreateSynthEngine(SynthEngineKind::Vocal);
    assert(other->CanRestore(changes) && other->RestoreState(changes));
    assert(VocalSynthEngine::From(other.get())->Word() == 8 && other->CurrentPresetId() == "vocal.choir" &&
           VocalSynthEngine::From(other.get())->LyricLength() == kLyricLength);
    // Presets leave the word and the lyric alone, and a saved preset holds neither.
    assert(engine->LoadPreset("vocal.plain") && vocal->Word() == 8 && vocal->LyricLength() == kLyricLength && !engine->HasEdits());
    assert(engine->SavePreset("", "Mine"));
    assert(vocal->ClearLyric() && vocal->LyricLength() == 0);
    vocal->SetWord(2);
    assert(engine->LoadPreset(engine->CurrentPresetId()) && vocal->Word() == 2 && vocal->LyricLength() == 0);
    // Another singer: a word is a place in the singer's list, so it stays where it is when the new
    // pack has that many, and goes to the pack's default when it has not.
    vocal->SetWord(8);
    vocal->SetPack(vocal::Pack::Load(vocal::kBuiltinPack.data(), vocal::kBuiltinPack.size()), "Copy.vocal");
    assert(!vocal->BuiltinPack() && vocal->PackFileName() == "Copy.vocal" && vocal->Word() == 8 && vocal->WordName(8) == "MI");
    assert(engine->SetParameterValue("voice.word", 200) && vocal->Word() == 200 && vocal->WordName(vocal->Word()) == "?");
    vocal->SetPack({}, "ignored");
    assert(vocal->BuiltinPack() && vocal->PackFileName().empty() && vocal->Word() == 0);
  }


  // A vocal track's voices are in the shared budget of the tracks the runtime renders itself (with
  // MACRO and the SoundFont): measured per track, the track with the most voices gives one of its own
  // (a let-go tail before a held note), never the last voice, and its cost is in the render model.
  {
    for (std::size_t track = 0; track < kSynthTrackCount; ++track) EnsureEngine(track, SynthEngineKind::None);
    for (int block = 0; block < 8; ++block) RenderFrames(pcm.data(), 256);
    assert(CurrentRenderModel().vocalMicros == 0.0f);
    PlaitsSynthEngine macro;
    assert(macro.Init({0, 0x4108, "regression-vocal-budget"}) && macro.LoadPreset("plaits.ensemble"));
    EnsureEngine(1, SynthEngineKind::Vocal);
    SetVocalPack(1, vocal::Pack::Builtin());
    SetEngineParameter(1, "env.release", 60);
    SetEngineParameter(1, "voice.mode", 1);  // a choir: a voice a note
    for (int block = 0; block < 2; ++block) RenderFrames(pcm.data(), 256);
    const auto voices = [](std::size_t track) {
      std::lock_guard<std::mutex> lock(g_renderMutex);
      return OwnVoicesNoLock(track, false);
    };
    const auto fit = [](float allowed) {
      std::lock_guard<std::mutex> lock(g_renderMutex);
      g_ownVoiceMicros[0] = 1000.0f;
      g_ownVoiceMicros[1] = 1000.0f;
      return FitOwnVoicesNoLock(allowed);
    };
    // Three held notes and one let go: the singer has the most, and gives its tail first.
    for (const int note : {60, 64, 67, 71}) NoteOn(1, static_cast<std::uint8_t>(note), 100);
    NoteOn(0, 57, 100);
    for (int block = 0; block < 4; ++block) RenderFrames(pcm.data(), 256);
    NoteOff(1, 71);
    RenderFrames(pcm.data(), 256);
    assert(voices(1) == 4 && voices(0) == 1);
    assert(CurrentRenderModel().vocalMicros > 0.0f && CurrentRenderModel().plaitsMicros > 0.0f);
    const GivenUpVoices before = GivenUpVoiceCounts();
    assert(fit(4500.0f) == 1 && voices(1) == 3 && voices(0) == 1);
    GivenUpVoices after = GivenUpVoiceCounts();
    assert(after.tails == before.tails + 1 && after.held == before.held);
    // Then a held one, the quietest: the MACRO note stays while the singer has more.
    assert(fit(3500.0f) == 1 && voices(1) == 2 && voices(0) == 1);
    after = GivenUpVoiceCounts();
    assert(after.held == before.held + 1);
    // A faded voice is gone after its block, and nothing clicks: the last one stays.
    RenderFrames(pcm.data(), 256);
    {
      std::lock_guard<std::mutex> lock(g_renderMutex);
      assert(g_engines[1].vocal->SoundingVoices() == 2 && g_engines[1].vocal->FadingVoices() == 0);
    }
    assert(fit(0.0f) == 2 && voices(0) + voices(1) == 1);
    RenderFrames(pcm.data(), 256);
    AllNotesOff(0);
    AllNotesOff(1);
    EnsureEngine(0, SynthEngineKind::None);
    EnsureEngine(1, SynthEngineKind::None);
    for (int block = 0; block < 4; ++block) RenderFrames(pcm.data(), 256);
    assert(CurrentRenderModel().vocalMicros == 0.0f && CurrentRenderModel().plaitsMicros == 0.0f);
  }

  std::cout << "Synth regression passed: wave (voice, routing, levels, DC, pan, stuck notes), MACRO (presets of every model, pitch, voices, release, budget and shedding, pan, inserts, mute, no memory), one budget for MACRO, soundfont and vocal, soundfont (patch hand-over, held notes, pan, inserts, mute, patch change without a click, levels evened with the factory presets), chop (points, presets, one-shots, voices, mute groups, fades, card waits, the sampler's routing), sample boundaries, factory decode, parameter routing, preset persistence/recovery, rendered VCA mute, cross-track master EQ, Drums PCM/levels/tails/stop/persistence, mixed engine switching, MIDI bounds, track gain/mute/meters, effects (bypass identity, allocation, delay timing, reverb tail, inserts, routed mute, preset reset, extremes), stereo (pan on every path, stereo reverb and chorus, linked master), new DX7/Juno parameters, the Vocal engine (words, word keys, mute, pan, inserts, sends, levels, presets, lyric, the shared budget).\n";
}
