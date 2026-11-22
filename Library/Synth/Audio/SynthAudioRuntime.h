#pragma once

#include "Library/Synth/Audio/SampleStream.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>

#include "Library/Synth/Audio/SynthFx.h"
#include "Library/Synth/Audio/SynthVocal.h"
#include "Library/Synth/Core/SynthTypes.h"

namespace synth::audio::sf2 {
class Program;
}

namespace synth::vocal {
class Pack;
}

namespace synth::audio {

inline constexpr std::uint32_t kSampleRate = 44100;

// A published sample is immutable; replacing it only transfers shared ownership
// at the audio boundary, without allocating or copying PCM in the render loop.
// Short samples are kept in RAM (`frames`); longer ones play from the card (`stream`).
struct SampleBuffer {
  std::unique_ptr<std::int16_t[]> frames;
  std::size_t frameCount = 0;
  std::shared_ptr<SampleStream> stream;
};
using SharedSampleBuffer = std::shared_ptr<const SampleBuffer>;

void EnsureEngine(std::size_t engineIndex, SynthEngineKind kind);
void SetEnginePreset(std::size_t engineIndex, std::string_view presetId);
void SetEngineParameter(std::size_t engineIndex, std::string_view parameterId, int value);
void SetSamplerFrames(std::size_t engineIndex, SharedSampleBuffer frames, std::uint32_t sampleRate);
// A SoundFont track's patch (Library/Synth/Audio/SoundFont/Sf2Program.h), null for none. The notes it
// plays fade out (a control step) and the next ones play the new patch; the track's events wait
// meanwhile, so none is lost. Queued like every other call; dropped when the track is no SoundFont
// track by then. The caller may let go of its own references at once: the render thread never frees a
// patch, it hands the ones it lets go of back to CollectSoundFontPrograms.
void SetSoundFontProgram(std::size_t engineIndex, std::shared_ptr<const sf2::Program> program);
// Frees the patches the render thread let go of. The UI thread, every frame (SynthRack does).
void CollectSoundFontPrograms();
// A vocal track's voice pack (Library/Synth/Core/Engines/Vocal/VocalPack.h); the notes it sings stop.
// Queued like every other call; ignored when the track is not a vocal one by then.
void SetVocalPack(std::size_t engineIndex, std::shared_ptr<const vocal::Pack> pack);
// A vocal track as of the last rendered block: the word a held note sings (-1 for none) and a count of
// the words started (its low 16 bits). None and zero for any other track.
vocal::Status VocalStatus(std::size_t engineIndex);
// Sound from outside the synth (a computer playing over USB), mixed in before the output stage at
// unity gain: interleaved stereo int16 frames, the number given back. Null for none.
using LineInput = std::size_t (*)(std::int16_t* stereoFrames, std::size_t frameCount);
void SetLineInput(LineInput input);
// Fades out (over the next block) and stops the voice that will be missed least, whole, as rendering
// does when it cannot keep up (RenderLoad).
bool ShedVoice();
// Voices stopped so far because rendering fell behind anyway (0 in normal use).
std::uint32_t ShedVoiceCount();
// Voices faded out so far to keep the next block within the render budget (on the board: let-go tails
// when many pile up; 0 on hosts).
std::uint32_t FadedVoiceCount();
// Every voice given up since the start, by what it was: a let-go tail fading early (hardly heard), a
// note still held (only when the output was about to run dry), a note left out before it sounded (the
// same), and a held note whose voice a newer note took because its track had no free voice.
struct GivenUpVoices {
  std::uint32_t tails = 0;
  std::uint32_t held = 0;
  std::uint32_t unheard = 0;
  std::uint32_t stolen = 0;
};
GivenUpVoices GivenUpVoiceCounts();
// What the voice budget works with now (the board learns it from the renders; elsewhere the defaults):
// a voice's cost per block by engine, everything else in a block, and the correction from measured
// render times (1 = none). For the stress test and the log.
struct RenderModel {
  float dx7Micros = 0.0f;
  float junoMicros = 0.0f;
  float drumsMicros = 0.0f;
  float waveMicros = 0.0f;
  // A voice of the dearest MACRO track (each track learns its own: its model decides it); 0 with none.
  float plaitsMicros = 0.0f;
  // A voice of the dearest SoundFont track (each track learns its own: its patch decides it); 0 with none.
  float soundFontMicros = 0.0f;
  // A voice of the dearest vocal track (its pack's waves and how far they are pitched); 0 with none.
  float vocalMicros = 0.0f;
  float overheadMicros = 0.0f;
  float budgetScale = 1.0f;
};
RenderModel CurrentRenderModel();
// Where the audio core's time goes, by stage of a render call, since the last TakeRenderProfile (the
// on-board stress test: CARDENZA_STRESS_TEST; everywhere else it stays empty). Cycles of the CPU at 240 MHz,
// and of those the cycles the core stalled on instruction fetches (flash code through the cache) and on
// data (PSRAM, flash tables), from the Xtensa core's performance counters.
struct RenderProfile {
  static constexpr std::size_t kStages = 16;
  std::uint32_t blocks = 0;  // calls of one AMY block
  std::array<std::uint64_t, kStages> cycles{};
  std::array<std::uint64_t, kStages> instructionStalls{};
  std::array<std::uint64_t, kStages> dataStalls{};
};
RenderProfile TakeRenderProfile();
// A stage's short name: ev dr ga dl pl vo hw fi am ow in bu ma ou mt tl.
const char* RenderProfileStageName(std::size_t stage);
// One cycle of a Wave engine oscillator's wave (wave::Wave, WaveParameters.h: the wavetables, then the
// classic shapes) at a POSITION of 0..1, as `count` points of -127..127: what the screen draws. Read
// from AMY's tables as AMY plays them (render_wavetable), no audio state: any thread.
void WaveCycle(int waveIndex, float position, std::int8_t* points, std::size_t count);
// The notes a track holds, one bit per MIDI note, as of the last rendered block: played and not let
// go, tails not counted. A drum track holds nothing, its hits end by themselves.
using NoteSet = std::array<std::uint32_t, 4>;
NoteSet HeldNotes(std::size_t engineIndex);
// Voices AMY kept sounding although their track held no note (each one is a bug somewhere); they get
// released, so nothing rings on for ever.
std::uint32_t ReleasedOrphanVoiceCount();
// The voices a MACRO track got when it was set up (Plaits/PlaitsTrack.h): 1 to 4; -1 when there was no
// memory for any, the track is silent; 0 for a track that is not a MACRO track (or not yet: the render
// thread sets it up).
int PlaitsVoiceCount(std::size_t engineIndex);
void NoteOn(std::size_t engineIndex, std::uint8_t note, std::uint8_t velocity);
void NoteOff(std::size_t engineIndex, std::uint8_t note);
void AllNotesOff(std::size_t engineIndex);
// A track's pitch bend in semitones (MIDI pitch bend from a computer: ±2), on the notes it sounds now
// and later, from the next rendered block. Not queued: a wheel sends hundreds a second, and only the
// latest counts. Each AMY oscillator bends by its patch's bend amount (COEF_BEND, as AMY's own pitch
// bend would, but per track); the sampler bends its voices; drum tracks do not bend. 0 is none.
void SetPitchBend(std::size_t engineIndex, float semitones);
float PitchBend(std::size_t engineIndex);
void WarmUp();
// The output: interleaved stereo, two int16 samples (left, right) per frame.
std::size_t RenderStereoFrames(std::int16_t* destination, std::size_t frameCount);
// The same folded to mono ((L + R) / 2), one sample per frame: tests and hosts with one channel.
std::size_t RenderFrames(std::int16_t* destination, std::size_t frameCount);
// The output as one channel on both sides (SETUP > SYSTEM > OUTPUT MONO): the mean of the two before the
// limiter, so a centred track keeps its level and a panned one is heard whatever plays it.
void SetMonoOutput(bool mono);
bool MonoOutput();

inline constexpr int kTrackPanLeft = 0;
inline constexpr int kTrackPanCenter = 64;
inline constexpr int kTrackPanRight = 128;

// Track mixer. The state belongs to the track: it survives
// engine switches and preset loads. Setters are queued like every other call above and take
// effect from the next rendered block, ramping over about four AMY blocks (~23 ms) to avoid
// clicks; getters return the last requested value immediately. Out-of-range tracks are ignored
// (getters then report unity gain, unmuted, silent).
//
// Gain is linear and clamped to 0..1; 1.0 is the default and renders exactly as before the
// mixer existed. It scales held notes and new notes alike, and composes with each engine's own
// level parameters (Juno vca.level, Drums master.level, Sampler amp.level) instead of replacing
// them.
void SetTrackGain(std::size_t engineIndex, float gain);
float TrackGain(std::size_t engineIndex);
// Muting renders the track at zero gain and drops its new note-ons. Note-offs and all-notes-off
// still pass, so nothing hangs; unmuting restores the gain, and notes still held come back.
void SetTrackMuted(std::size_t engineIndex, bool muted);
bool TrackMuted(std::size_t engineIndex);
// Where the track sits between the two output channels: kTrackPanLeft (0) .. kTrackPanCenter (64,
// the default: both channels at the track's level) .. kTrackPanRight (128). Clamped; ramps like the
// gain. Every track is a mono instrument (its chorus widens it); the pan places it.
void SetTrackPan(std::size_t engineIndex, int pan);
int TrackPan(std::size_t engineIndex);
// Cheap 0..1 "this track is sounding" indicator for UI meters, not a level measurement: it is
// bumped by each note-on (velocity x effective gain), held at half that while keys are down, and
// decays with a ~300 ms time constant per rendered block. True per-track RMS is not available
// because AMY renders every AMY-based track (DX7, Juno, Drums) into one shared mixed buffer.
float TrackActivity(std::size_t engineIndex);
// Decaying (~300 ms) peak across both output channels after the limiter, 0..1 of full scale.
float OutputPeak();
// The frame of its sample a chop track plays now (its newest slice), -1 when none.
std::int32_t ChopPlayhead(std::size_t engineIndex);

// Effects (see SynthFx.h). Track inserts and sends arrive as "fx.*" engine parameters through
// SetEngineParameter; they reset to their defaults when a track changes engine or loads a preset.
// The master bus settings belong to the project. Values are clamped to the parameter range and
// queued like every other call; the getter returns the last requested value.
void SetMasterFx(fx::MasterParam param, int value);
int MasterFx(fx::MasterParam param);
// Sequencer tempo for the synced delay time.
void SetTempo(float bpm);
// Decaying 0..1 level of a bus return (fx::kBusDelay, fx::kBusReverb), for UI meters.
float FxReturnLevel(std::size_t bus);
// False after the bus could not get its delay memory; the bus then stays silent.
bool FxBusAvailable(std::size_t bus);
// The effects' memory (some 20 KB with a reverb, a delay and choruses) goes back to the heap and the
// effects stay off until ResumeEffects, which takes what the settings ask for again before it
// returns. Calls nest. For building a project, while nothing plays.
void SuspendEffects();
void ResumeEffects();
// While a project is built (load, NEW): the output fades out and stays silent, so building it may
// hold the audio for as long as it takes (setting up an engine or a preset is some 20 ms) without the
// output running dry or clicking; the first block after fades in. HoldOutput waits until the output
// is silent (a block or two). Calls nest. Hosts render at their own pace: nothing changes there.
void HoldOutput();
void ReleaseOutput();
class OutputHold {
public:
  OutputHold() { HoldOutput(); }
  ~OutputHold() { ReleaseOutput(); }
  OutputHold(const OutputHold&) = delete;
  OutputHold& operator=(const OutputHold&) = delete;
};

}  // namespace synth::audio
