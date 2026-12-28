#include "Library/Synth/Audio/SynthAudioRuntime.h"
#include "Library/Memory/Memory.h"
#include "Library/Synth/Audio/RenderLoad.h"
#include "Library/Synth/Core/Engines/Dx7/Dx7FactoryPresets.h"
#include "Library/Synth/Core/Engines/Juno/JunoFactoryPresets.h"
#include "Library/Synth/Core/Engines/Chop/ChopSynthEngine.h"
#include "Library/Synth/Core/Engines/Drums/DrumsSynthEngine.h"
#include "Library/Synth/Core/Engines/SoundFont/SoundFontParameters.h"
#include "Library/Synth/Audio/SoundFont/Sf2Track.h"
#include "Library/Synth/Core/Engines/Wave/WaveParameters.h"
#include "Library/Synth/Audio/Amy/FactoryParameters.h"
#include "Library/Synth/Audio/Fx/SynthFxDsp.h"
#include "Library/Synth/Audio/Plaits/PlaitsTrack.h"
#include "Library/Synth/Core/Engines/Vocal/VocalTrack.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <limits>
#include <thread>
#include <tuple>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <inttypes.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if !defined(_WIN32)
#include <unistd.h>
#endif

#if !defined(_WIN32)
#include <pthread.h>
#endif

#if defined(ESP_PLATFORM)
#include <esp_heap_caps.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#endif

#if defined(ESP_PLATFORM)
#include <driver/uart.h>
#endif

#if defined(ESP_PLATFORM)
#include <soc/uart_reg.h>
#endif

#if defined(ESP_PLATFORM)
#include <esp_task.h>
#endif

// The stress test's look at where the audio core's time goes (RenderProfile): the CPU's cycle count and
// the Xtensa core's two performance counters, set to the cycles it stalls on instruction fetches and on
// data. On the board's stress build only.
#if defined(ESP_PLATFORM) && defined(CARDENZA_STRESS_TEST) && defined(__XTENSA__)
#define SYNTH_RENDER_PROFILE 1
#include <esp_cpu.h>
extern "C" {
#include "eri.h"
}
#include "xtensa-debug-module.h"
#include "xtensa/xt_perf_consts.h"
#else
#define SYNTH_RENDER_PROFILE 0
#endif

namespace amy_embed {
extern "C" {
#include "amy.h"
// AMY's voice table (patches.c): the first oscillator of every allocated voice.
extern uint16_t* voice_to_base_osc;
// Where oscillator state and the event pool's blocks go (AmyEmbeddedStubs.c, amy_config_t's hooks).
void* cardenza_amy_osc_malloc(uint32_t size);
void* cardenza_amy_pool_malloc(uint32_t size);

// What AMY does to an oscillator that has gone silent (amy.c).
void reset_modosc(struct mod_synthinfo* pmsynth);
void reset_osc_state(struct synthinfo* psynth);
// The block being rendered, per core and bus (amy.c; one bus here, EnsureAmyInitialized).
extern SAMPLE** fbl[AMY_MAX_CORES];
extern SAMPLE core_max[AMY_MAX_CORES];
// One oscillator's block, as amy_render does it for each, per core and bus (amy.c).
extern SAMPLE** per_osc_fb[AMY_MAX_CORES];
SAMPLE render_osc_wave(uint16_t osc, uint8_t core, SAMPLE* buf);
void mix_with_pan(SAMPLE* stereo_dest, SAMPLE* mono_src, float pan_start, float pan_end, float level);
// The end of a block without amy_fill_buffer's pass to int16 (AmyEmbeddedStubs.c): 0 when it has to run.
int cardenza_amy_finish_block(void);
float cardenza_amy_output_ratio(void);
}
}  // namespace amy_embed

using amy_embed::amy_add_event;
using amy_embed::amy_config_t;
using amy_embed::amy_default_config;
using amy_embed::amy_default_event;
using amy_embed::amy_event;
using amy_embed::amy_simple_fill_buffer;
using amy_embed::amy_start;
using amy_embed::amy_stop;
using amy_embed::amy_update;
using amy_embed::output_sample_type;
using amy_embed::s8_23;  // what AMY's SAMPLE stands for

namespace synth::audio {

namespace {

constexpr std::size_t kAmyFramesPerBlock = AMY_BLOCK_SIZE;
constexpr std::size_t kAmyChannelCount = AMY_NCHANS;
constexpr std::size_t kSamplerVoiceCount = 4;  // then a new note takes a voice, a let-go one first
constexpr int kAmyMaxSynths = 8;
// Four tracks of the most voices (VoiceCountFor), and oscillators for four Juno tracks of them (6 a
// voice, 144) with room to spare: AMY gives each voice a contiguous run, and engines switched back and
// forth leave gaps. Oscillator state is allocated on first use (internal RAM, then PSRAM).
constexpr int kAmyMaxVoices = 24;
constexpr int kAmyMaxOscs = 192;
// The output stage, the same on every path: the mix times kOutputGain, held under the ceiling by a
// limiter that sees each block before it plays. Mix 1.0 is where AMY's own soft clip sits, so the
// tracks have about 9 dB above the ceiling before that clip could colour them.
constexpr float kOutputGain = 3.0f;
constexpr float kOutputCeiling = 0.97f;
// Recovers about 30 dB per second, slow enough not to follow the waveform of a bass note.
constexpr float kLimiterReleasePerFrame = 0.00008f;
constexpr std::size_t kLimiterShortestAttackFrames = 4;
constexpr float kSamplerVoiceGain = 0.3f;
// A chop slice: a fade in this long against the click of a slice that starts mid-waveform (half a
// millisecond keeps the attack), and a fade out this long when another slice cuts it.
constexpr float kChopAttackStep = 1.0f / 24.0f;
constexpr float kChopCutStep = 1.0f / 128.0f;
// The sampler's level at its defaults (gain and level 96): a chop has the gain only.
constexpr float kChopLevel = 96.0f / 127.0f;
// A slice from the card waits for its first block (about a block, 6 ms, when it was not on hand) rather
// than lose its attack; one still not there after this many blocks (the card is busy or gone) is
// dropped, never heard.
constexpr std::uint8_t kChopWaitBlocks = 16;
constexpr float kDx7MaxAmyVelocity = 88.0f / 127.0f;
constexpr float kTwoPi = 6.28318530717958647692f;

// RenderProfile's stages, in the order a render call runs them.
enum class ProfileStage : std::uint8_t {
  Events,   // the tracks' state, the routing: everything before the sound but the queue
  Drain,    // the queue's events applied (DrainPendingEvents)
  Gains,    // AMY's track gains and pans, the effects' plan for the block
  Deltas,   // AMY's own event queue (amy_execute_deltas)
  Plan,     // the voice runs, the budget, waking the helper
  Voices,   // the AMY voices this core renders
  Helper,   // waiting for the helper's voices on the other core
  Fill,     // the end of AMY's block (amy_fill_buffer when it has to run)
  AmyMix,   // AMY's block into the float mix
  Own,      // the tracks the runtime renders itself (sampler, chop, MACRO, SoundFont, Vocal)
  Inserts,  // routed tracks through their inserts, pan and sends
  Buses,    // delay and reverb
  Master,   // EQ, compressor, tape
  Output,   // line input, mono, limiter, to int16
  Meters,   // the output's and the tracks' meters
  Tail,     // the notes published, the budget's learning, the rest of the call
  Count,
};
static_assert(static_cast<std::size_t>(ProfileStage::Count) == RenderProfile::kStages, "one name a stage");

struct ProfileState {
  bool on = false;  // the counters are set up on the core that renders
  int core = -1;
  bool open = false;  // inside a render call
  ProfileStage stage = ProfileStage::Tail;
  std::uint32_t cycles = 0;
  std::uint32_t instructionStalls = 0;
  std::uint32_t dataStalls = 0;
  RenderProfile totals;
};
ProfileState g_profile;

#if SYNTH_RENDER_PROFILE
// A performance counter, read in place (eri_read is a call into flash: the profile must not cost what
// it measures).
inline __attribute__((always_inline)) std::uint32_t ReadPerfCounter(int address)
{
  std::uint32_t value;
  __asm__ volatile("rer %0, %1" : "=r"(value) : "r"(address));
  return value;
}

// What the counters say now, into the stage that ran since the last switch; `next` runs from here.
inline __attribute__((always_inline)) void ProfileSwitch(ProfileStage next)
{
  if (!g_profile.open) return;
  const std::uint32_t cycles = esp_cpu_get_cycle_count();
  const std::uint32_t instructionStalls = ReadPerfCounter(ERI_PERFMON_PM0);
  const std::uint32_t dataStalls = ReadPerfCounter(ERI_PERFMON_PM0 + sizeof(std::int32_t));
  const auto stage = static_cast<std::size_t>(g_profile.stage);
  g_profile.totals.cycles[stage] += cycles - g_profile.cycles;
  g_profile.totals.instructionStalls[stage] += instructionStalls - g_profile.instructionStalls;
  g_profile.totals.dataStalls[stage] += dataStalls - g_profile.dataStalls;
  g_profile.cycles = cycles;
  g_profile.instructionStalls = instructionStalls;
  g_profile.dataStalls = dataStalls;
  g_profile.stage = next;
}

// At the start of a render call (the lock held): the counters set up on this core the first time.
void ProfileBegin(std::size_t frames)
{
  const int core = static_cast<int>(xPortGetCoreID());
  if (!g_profile.on)
  {
    // Counter 0 the instruction-side stall cycles, counter 1 the data-side ones, at every interrupt level.
    const auto control = [](std::uint32_t select, std::uint32_t mask) {
      return ((0xFu & PMCTRL_TRACELEVEL_MASK) << PMCTRL_TRACELEVEL_SHIFT) | ((select & PMCTRL_SELECT_MASK) << PMCTRL_SELECT_SHIFT) |
             ((mask & PMCTRL_MASK_MASK) << PMCTRL_MASK_SHIFT);
    };
    eri_write(ERI_PERFMON_PGM, 0);
    eri_write(ERI_PERFMON_PM0, 0);
    eri_write(ERI_PERFMON_PM0 + sizeof(std::int32_t), 0);
    eri_write(ERI_PERFMON_PMCTRL0, control(XTPERF_CNT_I_STALL, XTPERF_MASK_I_STALL_ALL));
    eri_write(ERI_PERFMON_PMCTRL0 + sizeof(std::int32_t), control(XTPERF_CNT_D_STALL, XTPERF_MASK_D_STALL_ALL));
    eri_write(ERI_PERFMON_PGM, PGM_PMEN);
    g_profile.on = true;
    g_profile.core = core;
  }
  if (core != g_profile.core) return;
  g_profile.open = true;
  g_profile.stage = ProfileStage::Events;
  g_profile.cycles = esp_cpu_get_cycle_count();
  g_profile.instructionStalls = ReadPerfCounter(ERI_PERFMON_PM0);
  g_profile.dataStalls = ReadPerfCounter(ERI_PERFMON_PM0 + sizeof(std::int32_t));
  if (frames == kAmyFramesPerBlock) ++g_profile.totals.blocks;
}

void ProfileEnd()
{
  ProfileSwitch(ProfileStage::Tail);
  g_profile.open = false;
}
#else
inline void ProfileSwitch(ProfileStage) {}
inline void ProfileBegin(std::size_t) {}
inline void ProfileEnd() {}
#endif

// A stage for the rest of a scope, the one before back at its end.
class ProfileScope {
public:
  explicit ProfileScope(ProfileStage stage) : previous_(g_profile.stage) { ProfileSwitch(stage); }
  ~ProfileScope() { ProfileSwitch(previous_); }
  ProfileScope(const ProfileScope&) = delete;
  ProfileScope& operator=(const ProfileScope&) = delete;

private:
  ProfileStage previous_;
};

struct SamplerParams {
  int sampleStart = 0;
  int sampleEnd = 127;
  int sampleLoop = 0;
  int sampleTune = 0;
  int sampleRoot = 60;
  int sampleGain = 96;
  int attack = 4;
  int release = 18;
  int cutoff = 96;
  int resonance = 18;
  int drive = 0;
  int level = 96;
  float filterG = 0.5f;
  float filterDamping = 1.0f;
  float filterInverse = 1.0f / 1.5f;
  // Worked out when something changes, not per sample (UpdateSamplerDerived).
  std::uint32_t revision = 1;
  std::uint32_t derivedRevision = 0;
  float attackStep = 0.0f;
  float releaseStep = 0.0f;
  float outputGain = 0.0f;
  float driveGain = 1.0f;
  std::uint64_t startCursor = 0;
  std::uint64_t endCursor = 0;
  SharedSampleBuffer sampleFrames;
  std::uint32_t sampleRate = kSampleRate;
};

struct SamplerVoice {
  bool active = false;
  bool releasing = false;
  std::uint8_t note = 0;
  float velocity = 0.0f;
  float envelope = 0.0f;
  // Frames in 32.32 fixed point: this core has no double-precision unit.
  std::uint64_t sampleCursor = 0;
  std::uint64_t cursorStep = 0;
  std::uint32_t revision = 0;
  StreamCursor stream{};
  float filterLow = 0.0f;
  float filterBand = 0.0f;
  std::uint64_t serial = 0;
  // A chop voice plays its slice once, [sampleCursor, endCursor), at the lower of two ramps: `rise`, a
  // short fade in, and `fall`, from fadeCursor on the slice's fade to nothing at its end (or a quick one
  // once it is cut).
  std::uint64_t endCursor = 0;
  std::uint64_t fadeCursor = 0;
  float rise = 0.0f;
  float fall = 1.0f;
  float fadeStep = 0.0f;
  float filterG = 0.0f;  // the slice's lowpass, 0 when open
  float filterInverse = 1.0f;
  std::uint8_t waitBlocks = 0;
  bool fading = false;
  bool cut = false;      // another slice (or its mute group, or a stop) took over
  bool waiting = false;  // from the card: its first block is not there yet
  bool heard = false;    // has played a frame: from then on it can only fade
};

// A chop track's slices (ChopSynthEngine): where each is in the file, 0..kChopPositionMax, and how it
// plays.
struct ChopSliceParams {
  std::uint16_t start = 0;
  std::uint16_t end = 0;
  std::uint8_t fade = 0;
  std::uint8_t cutoff = kChopCutoffOpen;
  std::uint8_t mute = 0;
};

struct ChopParams {
  std::array<ChopSliceParams, kChopSliceCount> slices{};
  std::uint8_t sliceCount = static_cast<std::uint8_t>(kChopSliceCount);
  std::uint8_t voices = 1;
  std::uint8_t lastSlice = 0;  // started last: its start stays on hand when the sample is on the card
};

// A SoundFont track (Library/Synth/Audio/SoundFont): its voices, the patch they play, the patch that
// waits for them to fall silent, and what the track adds to every note (the engine's TONE page).
struct SoundFontState {
  sf2::Track track;
  std::shared_ptr<const sf2::Program> program;
  std::shared_ptr<const sf2::Program> next;
  bool swapPending = false;
  soundfont::ToneValues tone;
  // What evens the patch's level out with the other engines' presets (SoundFontLevelGain), linear:
  // the playing patch's, and the waiting one's.
  float levelGain = 1.0f;
  float nextLevelGain = 1.0f;
};

struct EngineState {
  SynthEngineKind kind = SynthEngineKind::None;
  bool configured = false;
  int synthId = 0;
  int patchNumber = -1;
  float presetGain = 1.0f;  // Evens out the factory presets (PresetLevels.inc, the Wave table's levelDb).
  bool orphanVoiceSeen = false;
  int noteOffset = 0;
  std::array<std::uint8_t, 156> dx7{};
  std::array<std::uint8_t, 18> juno{};
  std::array<bool, 128> activeNotes{};
  std::array<int, 8> drumLevels{{100, 100, 100, 100, 100, 100, 100, 100}};
  int drumMaster = 100;
  SamplerParams sampler{};
  ChopParams chop{};
  wave::Values wave = wave::Make({});  // the Wave engine's parameters (WaveParameters.h)
  int waveLevelDb = 0;                 // its factory preset's level
  std::array<SamplerVoice, kSamplerVoiceCount> samplerVoices{};
  std::uint64_t nextSamplerVoiceSerial = 1;
  // A SoundFont track's voices and patch (about 2 KB, internal RAM: read for every frame), there only
  // while the track is one. Without memory for it the track stays silent.
  std::unique_ptr<SoundFontState> soundFont;
  // A MACRO track's voices (Plaits/PlaitsTrack.h, in PSRAM), there while the track is one: allocated with
  // it on the render thread, given back with the state. Null when not even the track could be allocated.
  std::unique_ptr<PlaitsTrack> plaits;
  // A vocal track's singer (its held keys and four voices: about 1 KB of internal RAM, read for every
  // frame), there only while the track is a vocal one. Without memory for it the track stays silent.
  std::unique_ptr<vocal::Track> vocal;
};

enum class PendingEventType {
  EnsureEngine,
  SetPreset,
  SetParameter,
  SetSamplerFrames,
  SetSoundFontProgram,
  SetVocalPack,
  NoteOn,
  NoteOff,
  AllNotesOff,
  SetTrackGain,
  SetTrackMuted,
  SetTrackPan,
  SetMasterFx,
};

// The engine index of an event no track owns (the master bus): DrainPendingEvents keeps a track's events
// waiting behind its heavy one or its patch swap by this index, and no track has this one.
constexpr std::size_t kGlobalEventIndex = 31;

struct PendingEvent {
  PendingEventType type = PendingEventType::EnsureEngine;
  std::size_t engineIndex = 0;
  SynthEngineKind kind = SynthEngineKind::None;
  std::uint8_t note = 0;
  std::uint8_t velocity = 0;
  int value = 0;
  std::string text;
  SharedSampleBuffer frames;
  std::shared_ptr<const sf2::Program> program;
  vocal::PackRef pack;
  std::uint32_t sampleRate = kSampleRate;
  float gain = 1.0f;
};

// Track mixer. AMY renders every voice's root oscillator (with its chained or FM-operator
// oscillators) into a private buffer, decides from that buffer whether the voice has fallen
// silent, and then offers it to amy_external_render_hook before mixing it into the shared output.
// The hook scales each buffer by its track's gain there: post-filter and post-envelope, so the
// gain composes with every engine level (patch levels, Juno vca.level, Drums master.level) and
// survives preset loads, and it never feeds AMY's silence detection, so notes held through a
// mute or a closed fader are still playing when the gain comes back. At unity the hook leaves
// the buffer untouched, which keeps the output bit-identical to rendering without the mixer.
constexpr std::int32_t kTrackGainUnityQ16 = 1 << 16;
// Applied gain moves by at most 0.25 per AMY block, interpolated per frame: a full 0 <-> 1
// swing takes four blocks (~23 ms).
constexpr float kTrackGainStepPerBlock = 0.25f;
constexpr float kTrackGainStepPerFrame = kTrackGainStepPerBlock / static_cast<float>(kAmyFramesPerBlock);
constexpr float kMeterDecaySeconds = 0.3f;
constexpr float kMeterFloor = 0.0001f;
constexpr float kActivityHeldFraction = 0.5f;

// Render-thread mixer state, applied while draining events and rendering.
struct TrackMixState {
  float gain = 1.0f;
  bool muted = false;
  float amyGain = 1.0f;     // Gain ramping towards the target on the AMY voices.
  std::int32_t amyBlockStartQ16 = kTrackGainUnityQ16;  // Gain at the first and last frame of
  std::int32_t amyBlockEndQ16 = kTrackGainUnityQ16;    // the AMY block being rendered.
  float samplerGain = 1.0f; // Gain ramping towards the target on the sampler voices.
  float pan = 0.5f;         // Target pan, 0..1 (AMY's units).
  float amyPanStart = 0.5f; // Pan at the first and last frame of the AMY block being rendered.
  float amyPanEnd = 0.5f;
  float samplerPan = 0.5f;  // Pan ramping towards the target on the sampler voices.
  float activity = 0.0f;
  float heldLevel = 0.0f;   // Velocity-normalized level of the latest note-on.
};

// UI-visible mixer state: requested values plus the published meters.
struct PublishedTrackMix {
  std::atomic<float> gain{1.0f};
  std::atomic<bool> muted{false};
  std::atomic<int> pan{kTrackPanCenter};
  std::atomic<float> activity{0.0f};
};

std::once_flag g_amyInitFlag;
bool g_amyInitialized = false;
std::array<EngineState, kSynthTrackCount> g_engines{};
// The AMY block being read: AMY's mix bus itself (fbl, planar left then right, the helper core's added
// when it rendered voices), at g_amyBusToMix; or, when amy_fill_buffer had to run (FetchAmyBlockNoLock),
// its int16 output copied here.
std::array<std::int16_t, kAmyFramesPerBlock * kAmyChannelCount> g_amyBlock{};
bool g_amyBlockFromBuses = false;
bool g_amyHelperRendered = false;  // the helper core's bus holds voices of this block
float g_amyBusToMix = 0.0f;
std::size_t g_amyBlockCursor = kAmyFramesPerBlock;
// In PSRAM: when the render thread falls behind the queue grows, and from internal RAM it took the
// last of it (some 30 KB of waiting notes in the stress test's "worst", 2026-11-04), after which AMY
// could not set up an engine and the board restarted.
std::deque<PendingEvent, memory::SlowAllocator<PendingEvent>> g_pendingEvents;
// How many events the queue holds, written under g_pendingEventMutex with it: the render thread looks
// here first and takes the lock only when there are some (most blocks have none).
std::atomic<std::uint32_t> g_pendingEventCount{0};

// While a project is built the output holds still: the audio task fades out its last block and then
// writes silence without the render lock, so the building thread applies its events (some 20 ms
// each, heavy) at once and nothing runs dry; the first block after fades in.
std::atomic<int> g_holdRequests{0};
std::atomic<bool> g_outputHeld{false};

std::mutex g_pendingEventMutex;
std::mutex g_renderMutex;
std::array<TrackMixState, kSynthTrackCount> g_trackMix{};
// Owning track + 1 of every AMY oscillator (0: none), rebuilt whenever AMY allocates or
// releases voices.
std::array<std::uint8_t, kAmyMaxOscs> g_amyOscTrack{};
// The first oscillator of each voice. It holds the voice's filter and envelope and renders the others
// through them: any of those rendered on its own plays raw, whatever the patch says.
std::array<bool, kAmyMaxOscs> g_amyVoiceStart{};
std::array<PublishedTrackMix, kSynthTrackCount> g_publishedMix;
float g_outputPeakState = 0.0f;
// The loudest the limiter let out in the render call in progress (full scale 1): the output meter's
// reading, without another pass over the block.
float g_blockOutputPeak = 0.0f;
std::atomic<float> g_outputPeak{0.0f};

// Effects (SynthFx.h, DSP in Fx/SynthFxDsp.h). An AMY track with an active insert or send leaves
// AMY's shared mix: the render hook adds its voices, after the track gain ramp, into a private
// mono float bus (cheaper on the ESP32-S3 than AMY's own stereo mix) that runs through the track's
// insert chain and sends right after each AMY block. Without memory for its bus, a track that
// only sends stays in AMY's mix and the hook feeds the sends from it directly. Sampler tracks with
// effects render into their bus per chunk. The unrouted AMY output, routed tracks and the bus
// returns then meet in a stereo float mix, go through the master chain and the output limiter.
// Until effects are used, and again once nothing is routed, the master chain is neutral and the
// bus tails have died out, rendering takes exactly the paths above, bit for bit.
//
// Stereo (2026-12): every track is a mono instrument placed by its pan (TAPE MIX, SetTrackPan). An
// AMY track's voices are panned where AMY mixes them (RenderVoiceRunNoLock) or, on the effects path,
// after the track's inserts; the chorus is the one insert that widens a track (its two taps, one a
// side); the sends stay mono (post-fader, pre-pan) and the reverb returns in stereo.
//
// Memory is allocated on the render thread when a setting first needs it and is then kept:
// FxCore (~6 KB) on first use, 1 KB per track with effects, 1 KB per chorus, 16 KB for the delay
// line on the first delay send, 8.75 KB for the reverb on the first reverb send.
// One channel of AMY's interleaved output to the float mix, the same level on every platform. A centred
// voice leaves AMY at its centre pan gain on both channels, so each channel of the stereo mix holds what
// the mono mix ((L + R) / 2) held before the output went stereo. (amy_fill_buffer halved its output on
// the ESP32 until upstream 39eb9bd7, which came with 1.2.208 on 2026-11-05; the factor that made up for
// it stayed until 0.3.0 and put AMY's dry tracks 6 dB above everything else on the board.)
constexpr float kAmyChannelToMix = 1.0f / 32768.0f;
static_assert(kAmyFramesPerBlock <= fx::dsp::kMaxBlockFrames, "effects process whole AMY blocks");

// Track pan: 0 hard left, 64 the centre, 128 hard right (AMY's 0..1 pan times 128). Its law is AMY's
// (the square roots of 1 - pan and pan), taken relative to the centre on the paths the runtime mixes
// itself: a centred track keeps its level on both channels, a track panned hard to one side is 3 dB
// louder there, as AMY pans a voice. A pan moves at most this far per AMY block (a full sweep ~23 ms).
constexpr float kPanStepPerBlock = 0.25f;
constexpr float kPanStepPerFrame = kPanStepPerBlock / static_cast<float>(kAmyFramesPerBlock);

struct PanGains {
  float left = 1.0f;
  float right = 1.0f;
};

// AMY's own square root (an approximation: +2.6 dB at a hard pan where the exact law gives +3.0), so a
// track pans the same with an insert on as AMY pans its voices without one.
PanGains PanGainsFor(float pan)
{
  if (pan == 0.5f) return {};
  pan = std::clamp(pan, 0.0f, 1.0f);
  const float inverseCentre = 1.0f / amy_embed::dsps_sqrtf_f32_ansi(0.5f);
  return {amy_embed::dsps_sqrtf_f32_ansi(1.0f - pan) * inverseCentre, amy_embed::dsps_sqrtf_f32_ansi(pan) * inverseCentre};
}

struct TrackFxParams {
  fx::dsp::TrackInsertSettings inserts{};
  int delaySend = 0;
  int reverbSend = 0;
};

// A stereo span of float samples (two planes).
struct StereoMix {
  float* left;
  float* right;
  StereoMix At(std::size_t offset) const { return {left + offset, right + offset}; }
};

struct StereoBlock {
  std::array<float, kAmyFramesPerBlock> left{}, right{};
  StereoMix Mix() { return {left.data(), right.data()}; }
};

struct FxCore {
  StereoBlock mix{};  // Float mix of the current AMY block (or chunk).
  std::array<float, kAmyFramesPerBlock> wide{};  // A routed track's right channel, while its chorus runs.
  std::array<float, kAmyFramesPerBlock> delaySend{};
  std::array<float, kAmyFramesPerBlock> reverbSend{};
  std::array<fx::dsp::TrackInserts, kSynthTrackCount> inserts{};
  std::array<float, kSynthTrackCount> delayGain{};  // Send gains as applied, ramping per block.
  std::array<float, kSynthTrackCount> reverbGain{};
  fx::dsp::SendBuses buses;
  fx::dsp::MasterChain master;
};

// What the render hook does with one track's AMY voices during the block being rendered.
struct FxHookTrack {
  float* bus = nullptr;         // Inserts: the voices join this bus (mix units), not AMY's mix.
  float* delaySend = nullptr;   // Sends only: the voices stay in AMY's mix and also feed the sends.
  float* reverbSend = nullptr;
  float delayGain = 0.0f, delayStep = 0.0f;    // Per-frame send gains, AMY-to-mix scale included.
  float reverbGain = 0.0f, reverbStep = 0.0f;
};

constexpr std::array<int, fx::kMasterParamCount> DefaultMasterFx()
{
  std::array<int, fx::kMasterParamCount> values{};
  for (std::size_t index = 0; index < values.size(); ++index) values[index] = fx::kMasterParams[index].defaultValue;
  return values;
}

// Render-thread effects state.
struct FxState {
  std::array<TrackFxParams, kSynthTrackCount> tracks{};
  std::array<int, fx::kMasterParamCount> master = DefaultMasterFx();
  std::unique_ptr<FxCore> core;
  std::array<std::unique_ptr<float[]>, kSynthTrackCount> bus;  // Tracks with inserts (or sampler tracks with effects).
  std::array<bool, kSynthTrackCount> routed{};        // Any effect: the float path is needed.
  std::array<bool, kSynthTrackCount> insertRouted{};  // Through the track's bus and inserts.
  bool floatPath = false;
  // Output stage of the effects path: 0 = the AMY-only path's linear 0.75 gain, 1 = the soft clipper
  // of the sampler mix. It crossfades over one AMY block when the path starts or ends next to the
  // AMY-only path, so switching paths does not click.
  bool blockPrepared = false;   // core->mix holds the AMY block at g_amyBlockCursor.
  bool dirty = false;          // Settings changed: allocations may be due.
  float memoryTempo = 0.0f;    // The tempo the allocations were last checked for.
  std::array<float, fx::kBusCount> returnMeter{};
};

FxState g_fx;
// Render hook plan for the AMY block being rendered (all null outside the effects path).
std::array<FxHookTrack, kSynthTrackCount> g_fxHook{};
float g_outputGain = kOutputGain;  // The limiter's current gain.
// A mix sample above this (some 140 dB over full scale) or not a number is no sound: LimitOutputNoLock
// silences it and asks for the effects' state to be cleared (g_clearEffectsState, render thread only).
constexpr float kNonFiniteMixLevel = 1.0e7f;
std::atomic<std::uint32_t> g_nonFiniteBlocks{0};
bool g_clearEffectsState = false;
float g_fxVoiceScale = 0.0f;  // AMY voice sample (S8.23) to mix units, for the block being rendered.

template <std::size_t... Index>
std::array<std::atomic<int>, sizeof...(Index)> MakePublishedMasterFx(std::index_sequence<Index...>)
{
  return {{std::atomic<int>{fx::kMasterParams[Index].defaultValue}...}};
}

// UI-visible effects state.
std::array<std::atomic<int>, fx::kMasterParamCount> g_publishedMasterFx = MakePublishedMasterFx(std::make_index_sequence<fx::kMasterParamCount>{});
std::atomic<float> g_fxTempo{120.0f};
std::array<std::atomic<float>, fx::kBusCount> g_fxReturnLevel{};
std::array<std::atomic<bool>, fx::kBusCount> g_fxBusFailed{};

struct AmyShutdown {
  ~AmyShutdown()
  {
    if (g_amyInitialized)
    {
      amy_stop();
    }
  }
};

AmyShutdown g_amyShutdown;

float Clamp01(float value)
{
  return std::clamp(value, 0.0f, 1.0f);
}

// The limiter keeps the output under full scale: the clamp is only a guard, in integers (one
// instruction on the ESP32-S3; the float compares cost a branch each, twice a frame).
std::int16_t FloatToInt16(float sample)
{
  const auto value = static_cast<std::int32_t>(sample * 32767.0f);
  return static_cast<std::int16_t>(std::clamp<std::int32_t>(value, -32767, 32767));
}

float Normalize(int value, int minimum, int maximum)
{
  if (maximum <= minimum)
  {
    return 0.0f;
  }
  return Clamp01(static_cast<float>(value - minimum) / static_cast<float>(maximum - minimum));
}

std::size_t SamplerStartFrame(const SamplerParams& params)
{
  if (!params.sampleFrames || params.sampleFrames->frameCount == 0)
  {
    return 0;
  }

  const std::size_t lastFrame = params.sampleFrames->frameCount - 1;
  return (std::min)(lastFrame,
                    static_cast<std::size_t>((static_cast<std::uint64_t>(lastFrame) * static_cast<std::uint64_t>(std::clamp(params.sampleStart, 0, 127))) /
                                             127u));
}

std::size_t SamplerEndFrame(const SamplerParams& params, std::size_t startFrame)
{
  if (!params.sampleFrames || params.sampleFrames->frameCount == 0)
  {
    return 0;
  }

  const std::size_t frameCount = params.sampleFrames->frameCount;
  const std::size_t endFrame = static_cast<std::size_t>((static_cast<std::uint64_t>(frameCount) * static_cast<std::uint64_t>(std::clamp(params.sampleEnd, 0, 127))) /
                                                        127u);
  return std::clamp(endFrame, startFrame + 1, frameCount);
}

bool SamplerHasSample(const SamplerParams& params)
{
  return params.sampleFrames && params.sampleFrames->frameCount != 0 && (params.sampleFrames->frames || params.sampleFrames->stream);
}

void UpdateSamplerFilter(SamplerParams& params)
{
  const float cutoff = 80.0f + std::pow(Normalize(params.cutoff, 0, 127), 2.2f) * 12000.0f;
  params.filterG = std::tan(0.5f * kTwoPi * cutoff / static_cast<float>(kSampleRate));
  params.filterDamping = 1.0f / (0.7071f + Normalize(params.resonance, 0, 127) * 7.0f);
  params.filterInverse = 1.0f / (1.0f + params.filterG * (params.filterG + params.filterDamping));
}

bool UsesAmy(SynthEngineKind kind)
{
  return kind == SynthEngineKind::Dx7 || kind == SynthEngineKind::Juno || kind == SynthEngineKind::Drums || kind == SynthEngineKind::Wave;
}

// Tracks whose voices the runtime renders itself, after AMY's block, each into one mono signal that
// takes the track's gain ramp, pan, inserts and sends (RenderSamplerVoicesNoLock and the two mix
// paths): the sampler and the chop (SamplerVoice), MACRO (PlaitsTrack), the SoundFont (sf2::Track, in
// integers) and the Vocal engine (vocal::Track). MACRO's, the SoundFont's and the singers' voices are
// dear enough to be budgeted (OwnVoicesBudgeted).
bool RendersOwnVoices(SynthEngineKind kind)
{
  return EnginePlaysSample(kind) || kind == SynthEngineKind::Plaits || kind == SynthEngineKind::SoundFont || kind == SynthEngineKind::Vocal;
}

// The tracks the runtime renders itself whose voices the budget measures and fades
// (KeepOwnVoicesWithinBudgetNoLock): MACRO, the SoundFont and the Vocal engine. The sampler's and the
// chop's cost little.
constexpr bool OwnVoicesBudgeted(SynthEngineKind kind)
{
  return kind == SynthEngineKind::Plaits || kind == SynthEngineKind::SoundFont || kind == SynthEngineKind::Vocal;
}

int VoiceCountFor(SynthEngineKind kind)
{
  switch (kind)
  {
    // When every voice of a track is busy a new note takes one, a let-go one first (AMY): fine by the
    // user (2026-11-04), and fewer voices are less to render. Raised to 6 / 8 / 8 for a day, which only
    // gave the budget more to fade.
    case SynthEngineKind::Dx7:
      return 4;
    case SynthEngineKind::Juno:
    case SynthEngineKind::Drums:
    case SynthEngineKind::Wave:
      return 6;
    // The sampler and the chop play on the runtime's own voices (kSamplerVoiceCount a track), the Vocal
    // engine on its own (vocal::kVoiceCount), not AMY's.
    default:
      return 0;
  }
}

int DefaultPatchFor(SynthEngineKind kind)
{
  switch (kind)
  {
    case SynthEngineKind::Dx7:
      return 138;
    case SynthEngineKind::Juno:
      return 32;
    default:
      return -1;
  }
}

int MapDx7Preset(std::string_view presetId)
{
  if (presetId == "dx7.piano1") return 135;
  if (presetId == "dx7.piano3") return 137;
  if (presetId == "dx7.epiano1") return 138;
  if (presetId == "dx7.brass1") return 128;
  if (presetId == "dx7.organ1") return 150;
  if (presetId == "dx7.bell") return 219;
  return 138;
}

int MapJunoPreset(std::string_view presetId)
{
  if (const JunoFactoryPresetDefinition* preset = FindJunoFactoryPreset(presetId)) return preset->patchNumber;
  if (presetId == "juno.saw") return 32;
  if (presetId == "juno.pwm") return 47;
  if (presetId == "juno.hoover") return 34;
  if (presetId == "juno.strings") return 64;
  if (presetId == "juno.brass") return 80;
  if (presetId == "juno.bass") return 31;
  if (presetId == "juno.pad") return 74;
  return 32;
}

// Called by AMY (on the rendering core) for each sounding voice block, before it is mixed.
// The buses and sends are shared by the voices of both cores. Each voice adds to them for microseconds;
// the other core never holds this while waiting for anything.
// Not std::atomic_flag: with PSRAM, ESP-IDF builds everything with -mdisable-hardware-atomics, and GCC
// has no library call for test_and_set, so it became a plain load and store. A release falling between
// the other core's load and store was overwritten with "taken" and both cores spun for ever: the device
// froze on PLAY (2026-11-04). exchange() is a library call there, atomic across the cores.
std::atomic<bool> g_fxBusLock{false};
class FxBusLock {
public:
  FxBusLock() { while (g_fxBusLock.exchange(true, std::memory_order_acquire)) {} }
  ~FxBusLock() { g_fxBusLock.store(false, std::memory_order_release); }
};

SYNTH_FX_HOT std::uint8_t ApplyTrackGainToAmyVoice(std::uint16_t osc, std::int32_t* buffer, std::uint16_t length)
{
  if (osc >= g_amyOscTrack.size() || g_amyOscTrack[osc] == 0)
  {
    return 0;
  }

  const std::size_t track = g_amyOscTrack[osc] - 1u;
  const TrackMixState& mix = g_trackMix[track];


  const std::int32_t startQ16 = mix.amyBlockStartQ16;
  const std::int32_t endQ16 = mix.amyBlockEndQ16;
  if (startQ16 == 0 && endQ16 == 0)
  {
    return 1;  // "Handled": AMY skips mixing this voice block.
  }
  const FxHookTrack& fx = g_fxHook[track];
  if (float* bus = fx.bus)
  {
    // Through the track's inserts: the voice joins the track bus instead of AMY's mix, with the
    // gain ramp applied in float.
    const float inverseLength = length == kAmyFramesPerBlock ? 1.0f / static_cast<float>(kAmyFramesPerBlock) : 1.0f / static_cast<float>(length);
    const float scale = g_fxVoiceScale * (1.0f / static_cast<float>(kTrackGainUnityQ16));
    float gain = static_cast<float>(startQ16) * scale;
    const FxBusLock lock;
    if (startQ16 == endQ16)
    {
      for (std::uint16_t index = 0; index < length; ++index) bus[index] += static_cast<float>(buffer[index]) * gain;
      return 1;
    }
    const float step = static_cast<float>(endQ16 - startQ16) * scale * inverseLength;
    for (std::uint16_t index = 0; index < length; ++index)
    {
      bus[index] += static_cast<float>(buffer[index]) * gain;
      gain += step;
    }
    return 1;
  }

  if (startQ16 == endQ16)
  {
    if (startQ16 != kTrackGainUnityQ16)
    {
      for (std::uint16_t index = 0; index < length; ++index)
      {
        buffer[index] = static_cast<std::int32_t>((static_cast<std::int64_t>(buffer[index]) * startQ16) >> 16);
      }
    }
  }
  else
  {
    const std::int32_t deltaQ16 = endQ16 - startQ16;
    for (std::uint16_t index = 0; index < length; ++index)
    {
      const std::int64_t gainQ16 = startQ16 + (deltaQ16 * static_cast<std::int32_t>(index)) / static_cast<std::int32_t>(length);
      buffer[index] = static_cast<std::int32_t>((static_cast<std::int64_t>(buffer[index]) * gainQ16) >> 16);
    }
  }
  // Sends only: the (post-fader) voice also feeds the delay and reverb sends.
  if (fx.delaySend != nullptr && fx.reverbSend != nullptr)
  {
    const FxBusLock lock;
    float delayGain = fx.delayGain, reverbGain = fx.reverbGain;
    if (fx.delayStep == 0.0f && fx.reverbStep == 0.0f)
    {
      for (std::uint16_t index = 0; index < length; ++index)
      {
        const float sample = static_cast<float>(buffer[index]);
        fx.delaySend[index] += sample * delayGain;
        fx.reverbSend[index] += sample * reverbGain;
      }
      return 0;
    }
    for (std::uint16_t index = 0; index < length; ++index)
    {
      const float sample = static_cast<float>(buffer[index]);
      fx.delaySend[index] += sample * delayGain;
      fx.reverbSend[index] += sample * reverbGain;
      delayGain += fx.delayStep;
      reverbGain += fx.reverbStep;
    }
  }
  else if (float* send = fx.delaySend != nullptr ? fx.delaySend : fx.reverbSend)
  {
    const FxBusLock lock;
    const bool delay = fx.delaySend != nullptr;
    float gain = delay ? fx.delayGain : fx.reverbGain;
    const float step = delay ? fx.delayStep : fx.reverbStep;
    if (step == 0.0f)
    {
      for (std::uint16_t index = 0; index < length; ++index) send[index] += static_cast<float>(buffer[index]) * gain;
      return 0;
    }
    for (std::uint16_t index = 0; index < length; ++index)
    {
      send[index] += static_cast<float>(buffer[index]) * gain;
      gain += step;
    }
  }
  return 0;
}

void EnsureAmyInitialized()
{
  std::call_once(g_amyInitFlag, []() {
    amy_config_t config = amy_default_config();
    config.audio = AMY_AUDIO_IS_NONE;
    config.midi = AMY_MIDI_IS_NONE;
    config.features.default_synths = 0;
    config.features.startup_bleep = 0;
    config.features.audio_in = 0;
    config.features.custom = 0;
    config.features.partials = 0;
    config.features.reverb = 0;
    config.features.echo = 0;
    config.features.chorus = 0;
  #if defined(ESP_PLATFORM)
    // Not AMY's own tasks: RenderAmyVoicesNoLock shares the voices between the cores.
    config.platform.multicore = 0;
    config.platform.multithread = 0;
  #else
    config.platform.multicore = 0;
    config.platform.multithread = 0;
  #endif
    // CARDENZA sequences in SynthSequencer; AMY's own tag table would only cost internal RAM.
    config.max_sequencer_tags = 1;
  #if defined(ESP_PLATFORM)
    // The render and mix blocks and AMY's tables stay in internal RAM (ram_caps_synth is AMY's name for
    // the oscillator tables). Each oscillator's state and the event pool's blocks do not use these caps:
    // they go through our allocators (internal RAM while there is room, PSRAM after,
    // AmyEmbeddedStubs.c); an oscillator's state is given back when its voice is released.
    constexpr std::uint32_t kAmyFastCaps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    config.ram_caps_synth = kAmyFastCaps;
    // AMY's int16 output and its line inputs, which nothing of ours reads: amy_fill_buffer writes them when AMY must
    // process its bus itself (cardenza_amy_finish_block), and that is rare.
    config.ram_caps_block = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    config.ram_caps_fbl = kAmyFastCaps;
    config.ram_caps_events = kAmyFastCaps;
    config.ram_caps_oscs = kAmyFastCaps;
  #endif
    config.amy_external_osc_alloc_hook = amy_embed::cardenza_amy_osc_malloc;
    config.amy_external_delta_alloc_hook = amy_embed::cardenza_amy_pool_malloc;
    config.max_synths = kAmyMaxSynths;
    config.max_voices = kAmyMaxVoices;
    config.max_oscs = kAmyMaxOscs;
    // The tracks' effects are ours (SynthFx): AMY mixes every voice into one stereo bus.
    config.max_buses = 1;
    config.amy_external_render_hook = ApplyTrackGainToAmyVoice;
    amy_start(config);
    g_amyInitialized = true;
  });
}

// What was given up, by what it was: a let-go tail (hardly heard), a note still held, a note left out
// before it was heard, a held note whose voice a newer note took (the track has no free voice).
std::atomic<std::uint32_t> g_lostTails{0};
std::atomic<std::uint32_t> g_lostHeld{0};
std::atomic<std::uint32_t> g_lostUnheard{0};
std::atomic<std::uint32_t> g_lostStolen{0};

// A voice whose key was let go: AMY's note-off sets the note-off clock and unsets the note-on clock
// (amy.c play_delta, algo_note_off). Comparing the two clocks instead never found one (the note-on clock
// unset is the largest value), so from 1e9ce9b on the budget faded held notes and never a tail: notes a
// listener missed (2026-11-04).
bool VoiceReleased(const amy_embed::synthinfo* voice)
{
  constexpr std::uint32_t kUnset = std::numeric_limits<std::uint32_t>::max();
  return voice->note_off_clock != kUnset && (voice->note_on_clock == kUnset || voice->note_off_clock >= voice->note_on_clock);
}

void SendAmyNoteEventNoLock(const EngineState& engine, std::uint8_t note, float velocity)
{
  if (!g_amyInitialized)
  {
    return;
  }

  // AMY has no note 0: its note-on is ignored, and its note-off wipes the voice table without releasing
  // a voice, which leaves everything sounding on the track stuck for ever.
  const int amyNote = (std::min)(static_cast<int>(note) + engine.noteOffset, 127);
  if (amyNote <= 0)
  {
    return;
  }

  if (velocity > 0.0f && engine.kind != SynthEngineKind::Drums)
  {
    // Every voice of the track holding a note: AMY gives this one the voice of a held note.
    std::array<std::uint16_t, MAX_VOICES_PER_INSTRUMENT> voices{};
    const int count = amy_embed::instrument_get_num_voices(engine.synthId, voices.data());
    int held = 0;
    for (int index = 0; index < count; ++index)
    {
      const std::uint16_t base = amy_embed::voice_to_base_osc[voices[static_cast<std::size_t>(index)]];
      const auto* voice = base < kAmyMaxOscs ? amy_embed::synth[base] : nullptr;
      if (voice != nullptr && voice->status == SYNTH_AUDIBLE && !VoiceReleased(voice)) ++held;
    }
    if (count > 0 && held >= count) g_lostStolen.fetch_add(1, std::memory_order_relaxed);
  }
  amy_event event = amy_default_event();
  event.synth = static_cast<uint16_t>(engine.synthId);
  event.midi_note = static_cast<uint16_t>(amyNote);
  event.velocity = velocity;
  if (engine.kind == SynthEngineKind::Drums)
  {
    // AMY no longer maps GM drum notes to its tiny PCM kit (_SYNTH_FLAGS_MIDI_DRUMS is gone): each pad
    // names the sample its GM note had there (808 kick, snare, closed and open hat, clap, tom, cowbell,
    // maraca) at the sample's own pitch, which is also the note its release finds.
    constexpr std::array<std::uint16_t, kDrumNotes.size()> kPcmPresets{{1, 2, 6, 7, 9, 8, 10, 0}};
    const auto pad = std::find(kDrumNotes.begin(), kDrumNotes.end(), note);
    if (pad == kDrumNotes.end()) return;
    event.preset = kPcmPresets[static_cast<std::size_t>(pad - kDrumNotes.begin())];
    event.midi_note = amy_embed::pcm_map[event.preset].midinote;
    event.wave = PCM;
    event.feedback = 0;
  }
  amy_add_event(&event);
}

void ReleaseAllAmyNotesNoLock(EngineState& engine)
{
  if (engine.kind == SynthEngineKind::Drums)
  {
    // Drum key releases preserve one-shot tails. Explicit stop must still reach
    // every allocated voice, including sounds whose performance key was released.
    if (std::any_of(engine.activeNotes.begin(), engine.activeNotes.end(), [](bool active) { return active; }))
    {
      auto event = amy_default_event();
      event.synth = static_cast<std::uint8_t>(engine.synthId);
      event.velocity = 0;
      amy_add_event(&event);
    }
    engine.activeNotes.fill(false);
    return;
  }
  for (std::size_t note = 0; note < engine.activeNotes.size(); ++note)
  {
    if (!engine.activeNotes[note])
    {
      continue;
    }

    SendAmyNoteEventNoLock(engine, static_cast<std::uint8_t>(note), 0.0f);
    engine.activeNotes[note] = false;
  }
}

void ReleaseSamplerNoteNoLock(EngineState& engine, std::uint8_t note)
{
  for (SamplerVoice& voice : engine.samplerVoices)
  {
    if (voice.active && voice.note == note)
    {
      voice.releasing = true;
    }
  }
}

amy_event SynthEvent(const EngineState& engine, int oscillator)
{
  amy_event event = amy_default_event();
  event.synth = static_cast<std::uint8_t>(engine.synthId);
  event.osc = static_cast<std::uint16_t>(oscillator);
  return event;
}

void ApplyJunoParameterNoLock(EngineState& engine, std::string_view id, int value)
{
  const int offset = factory::JunoOffset(id);
  const auto setFlag = [&](std::size_t byte, unsigned flag) {
    engine.juno[byte] = static_cast<std::uint8_t>((engine.juno[byte] & ~flag) | (value ? flag : 0u));
  };
  if (offset >= 0) engine.juno[offset] = static_cast<std::uint8_t>(std::clamp(value, 0, 127));
  else if (id == "dco.saw") setFlag(16, 16u);
  else if (id == "dco.pulse") setFlag(16, 8u);
  else if (id == "dco.range") engine.juno[16] = (engine.juno[16] & ~7u) | (1u << std::clamp(value, 0, 2));
  else if (id == "dco.pwm_mode") setFlag(17, 1u);
  else if (id == "vcf.polarity") setFlag(17, 2u);
  else if (id == "vca.mode") setFlag(17, 4u);
  else return;
  const auto& p = engine.juno;
  const auto normalized = [&](int i) { return p[i] / 127.0f; };
  const std::string_view group = id.substr(0, 4);
  // vca.mode swaps the envelope that drives the VCF (gate mode: ENV -> VCF, gate -> VCA).
  const bool vcaMode = id == "vca.mode";
  if (group == "lfo.")
  {
    auto event = SynthEvent(engine, 1);
    event.freq_coefs[amy_embed::COEF_CONST] = 0.6f * std::exp2(0.04f * p[0]) - 0.1f;
    event.eg0_times[0] = static_cast<std::uint32_t>(18.0f * std::exp2(0.066f * p[1]) - 13.0f);
    event.eg0_values[0] = 1;
    event.eg0_times[1] = 10000;
    event.eg0_values[1] = 0;
    amy_add_event(&event);
    return;
  }
  if (group == "dco.")
  {
    const float baseFrequency = static_cast<float>(ZERO_LOGFREQ_IN_HZ) * ((p[16] & 1) ? 0.5f : ((p[16] & 4) ? 2.0f : 1.0f));
    for (int osc = 2; osc <= 5; ++osc)
    {
      auto event = SynthEvent(engine, osc);
      event.amp_coefs[amy_embed::COEF_CONST] = osc == 2 ? float((p[16] & 8) != 0) :
          osc == 3 ? float((p[16] & 16) != 0) : normalized(osc == 4 ? 15 : 4);
      if (osc < 5)
      {
        event.freq_coefs[amy_embed::COEF_CONST] = baseFrequency * (osc == 4 ? 0.5f : 1.0f);
        // DCO LFO depth (amy/juno.py _freq_coef_string).
        event.freq_coefs[amy_embed::COEF_MOD] = 0.03f * normalized(2);
      }
      if (osc == 2)
      {
        const bool manual = (p[17] & 1) != 0;
        event.duty_coefs[amy_embed::COEF_CONST] = 0.5f + (manual ? 0.5f * normalized(3) : 0.0f);
        event.duty_coefs[amy_embed::COEF_MOD] = manual ? 0.0f : 0.5f * normalized(3);
      }
      amy_add_event(&event);
    }
    return;
  }
  if (group == "vcf." || vcaMode)
  {
    auto event = SynthEvent(engine, 0);
    // AMY runs one biquad twice for 24 dB, which squares its peak: at the ROM's 0.7 * 2^(4 x) a full
    // resonance is +42 dB (it overflows to silence, and a lead at 3/4 whistles 30 dB over its own
    // note). This law peaks at +20 dB, a Juno's ladder more than the ROM's arithmetic.
    event.resonance = 0.7f * std::exp2(2.2f * normalized(6));
    event.filter_freq_coefs[amy_embed::COEF_CONST] = 13.0f * std::exp2(0.0938f * p[5] + 0.75f * normalized(9));
    event.filter_freq_coefs[amy_embed::COEF_NOTE] = normalized(9);
    const float amount = 11.0f * ((p[17] & 2) ? -1.0f : 1.0f) * normalized(7);
    event.filter_freq_coefs[amy_embed::COEF_EG0] = (p[17] & 4) ? 0.0f : amount;
    event.filter_freq_coefs[amy_embed::COEF_EG1] = (p[17] & 4) ? amount : 0.0f;
    event.filter_freq_coefs[amy_embed::COEF_MOD] = 1.25f * normalized(8);
    amy_add_event(&event);
  }
  if (id == "vca.level" || group == "env." || vcaMode)
  {
    auto event = SynthEvent(engine, 0);
    event.amp_coefs[amy_embed::COEF_CONST] = normalized(10);
    // Gate mode (amy/juno.py update_env): the VCA follows a gate on envelope 0 and the ADSR moves
    // to envelope 1, where only the VCF reads it.
    const bool gate = (p[17] & 4) != 0;
    auto* times = gate ? event.eg1_times : event.eg0_times;
    auto* levels = gate ? event.eg1_values : event.eg0_values;
    times[0] = 6 + 8 * p[11]; levels[0] = 1;
    times[1] = static_cast<std::uint32_t>(80 * std::exp2(0.085f * p[12]) - 80); levels[1] = normalized(13);
    times[2] = static_cast<std::uint32_t>(70 * std::exp2(0.066f * p[14]) - 70); levels[2] = 0;
    if (gate)
    {
      event.eg0_times[0] = 0; event.eg0_values[0] = 1;
      event.eg0_times[1] = 0; event.eg0_values[1] = 1;
      event.eg0_times[2] = 0; event.eg0_values[2] = 0;
    }
    amy_add_event(&event);
  }
}

// A Juno patch from our own bytes, over AMY's ROM string: the same mapping except the resonance law
// above, and it lets a factory patch differ from the ROM.
void VoiceJunoPatchNoLock(EngineState& engine)
{
  const auto& p = engine.juno;
  ApplyJunoParameterNoLock(engine, "lfo.rate", p[0]);
  ApplyJunoParameterNoLock(engine, "dco.lfo", p[2]);
  ApplyJunoParameterNoLock(engine, "vcf.resonance", p[6]);
  ApplyJunoParameterNoLock(engine, "vca.level", p[10]);
}

// The Wave engine's voice: four AMY oscillators set by typed events, no patch text to parse. The first
// plays nothing itself (SILENT) and holds the filter and both envelopes; the two that sound are chained
// to it, so its filter and amplitude envelope act on their sum; the second is the LFO of the other
// three. A group of parameters at a time (ApplyWaveGroupNoLock). The voice's pan is left at AMY's centre:
// the track's pan places it (RenderVoiceRunNoLock).
//
// An amy_event is 900 bytes and these run on the audio task (12 KB of stack): each function below that
// builds an event keeps a stack frame of its own (SYNTH_OWN_FRAME) and none calls another while it holds
// one. Folded into ConfigureAmySynthNoLock they made its frame 4.6 KB, the stack ran over into the heap
// block below it, and a track's MIDI port mutex was found broken by the UI task (2026-11-14: switching a
// track to WAVE restarted the device).
#if defined(_MSC_VER)
#define SYNTH_OWN_FRAME __declspec(noinline)
#else
#define SYNTH_OWN_FRAME __attribute__((noinline))
#endif
constexpr int kWaveControlOsc = 0;
constexpr int kWaveLfoOsc = 1;
constexpr int kWaveOsc1 = 2;
constexpr int kWaveOsc2 = 3;
constexpr int kWaveOscsPerVoice = 4;
enum class WaveGroup { Lfo, Oscillators, Filter, Amp, ModEnvelope };

// Attack 2 ms to 1 s, decay to the sustain level 5 ms to 15 s, release 5 ms to 9.5 s.
void WaveEnvelope(std::uint32_t* times, float* levels, int attack, int decay, int sustain, int release)
{
  times[0] = static_cast<std::uint32_t>(2.0f + 0.06f * static_cast<float>(attack * attack));
  levels[0] = 1.0f;
  times[1] = static_cast<std::uint32_t>(20.0f * (std::exp2(0.075f * static_cast<float>(decay)) - 1.0f) + 5.0f);
  levels[1] = static_cast<float>(sustain) / 127.0f;
  times[2] = static_cast<std::uint32_t>(20.0f * (std::exp2(0.07f * static_cast<float>(release)) - 1.0f) + 5.0f);
  levels[2] = 0.0f;
}

float WaveNormal(const EngineState& engine, wave::Param param)
{
  return static_cast<float>(engine.wave[param]) / 127.0f;
}

// How the voice hangs together: what an oscillator is chained to (0: nothing more) and that the LFO
// modulates it; the control oscillator itself sounds nothing.
SYNTH_OWN_FRAME void WaveLinkNoLock(const EngineState& engine, int osc, int chained)
{
  auto event = SynthEvent(engine, osc);
  if (osc == kWaveControlOsc) event.wave = SILENT;
  if (chained != 0) event.chained_osc = static_cast<std::uint16_t>(chained);
  event.mod_source[0] = kWaveLfoOsc;
  amy_add_event(&event);
}

// One of the two sounding oscillators: its wave (a wavetable read at POSITION, or a classic shape), its
// level in the mix, its pitch against the note with the LFO's vibrato, and its unison copies.
SYNTH_OWN_FRAME void WaveOscillatorNoLock(const EngineState& engine, int osc, int waveIndex, int position, float level, float ratio, int copies)
{
  const wave::Values& v = engine.wave;
  auto event = SynthEvent(engine, osc);
  const float place = static_cast<float>(position) / 127.0f;
  // Envelope 2 and the LFO move the POSITION of both oscillators (POS ENV / POS LFO).
  const float envelope = static_cast<float>(v[wave::kPositionEnv]) / 63.0f;
  const float lfo = static_cast<float>(v[wave::kPositionLfo]) / 127.0f;
  if (waveIndex < wave::kWavetableCount)
  {
    // A table of 64 cycles: POSITION crosses from the first to the last (render_wavetable).
    event.wave = WAVETABLE;
    event.preset = static_cast<std::int16_t>(amy_embed::pcm_wavetable_base + waveIndex);
    event.duty_coefs[amy_embed::COEF_CONST] = place;
    event.duty_coefs[amy_embed::COEF_EG1] = envelope;
    event.duty_coefs[amy_embed::COEF_MOD] = 0.5f * lfo;
  }
  else
  {
    static constexpr std::uint16_t kShapes[] = {SAW_DOWN, PULSE, TRIANGLE, SINE};
    event.wave = kShapes[std::clamp(waveIndex - wave::kWavetableCount, 0, 3)];
    // A pulse's POSITION is its width, from square to thin; the other shapes have none.
    const bool pulse = waveIndex == wave::kPulse;
    event.duty_coefs[amy_embed::COEF_CONST] = 0.5f + (pulse ? 0.45f * place : 0.0f);
    event.duty_coefs[amy_embed::COEF_EG1] = pulse ? 0.45f * envelope : 0.0f;
    event.duty_coefs[amy_embed::COEF_MOD] = pulse ? 0.45f * lfo : 0.0f;
  }
  // The control oscillator's envelope and the note's velocity shape the sum: here only the mix. At 0 AMY
  // renders nothing of the oscillator (render_osc_wave), so a second one OFF or mixed out costs nothing.
  event.amp_coefs[amy_embed::COEF_CONST] = level < 0.001f ? 0.0f : level;
  event.amp_coefs[amy_embed::COEF_VEL] = 0.0f;
  event.amp_coefs[amy_embed::COEF_EG0] = 0.0f;
  event.freq_coefs[amy_embed::COEF_CONST] = static_cast<float>(ZERO_LOGFREQ_IN_HZ) * ratio;
  const float vibrato = static_cast<float>(v[wave::kLfoPitch]) / 127.0f;
  event.freq_coefs[amy_embed::COEF_MOD] = 0.085f * vibrato * vibrato;  // up to a semitone each way
  // Unison: the copies spread evenly around the note, the outer ones quieter, up to 72 cents wide; AMY
  // keeps the cluster at the level of one copy.
  const float width = copies > 1 ? 0.06f * static_cast<float>(v[wave::kOsc1Spread]) / 127.0f : 0.0f;
  event.unison_count = static_cast<std::uint8_t>(std::clamp(copies, 1, wave::kMaxUnison));
  event.unison_spacing = copies > 1 ? width / static_cast<float>(copies - 1) : 0.0f;
  event.unison_offset = -0.5f * width;
  event.unison_blend = 0.7f;
  amy_add_event(&event);
}

SYNTH_OWN_FRAME void WaveLfoNoLock(const EngineState& engine)
{
  const wave::Values& v = engine.wave;
  auto event = SynthEvent(engine, kWaveLfoOsc);
  static constexpr std::uint16_t kShapes[] = {TRIANGLE, SINE, SAW_DOWN, PULSE};
  event.wave = kShapes[std::clamp(static_cast<int>(v[wave::kLfoWave]), 0, 3)];
  event.amp_coefs[amy_embed::COEF_CONST] = 1.0f;
  event.amp_coefs[amy_embed::COEF_VEL] = 0.0f;
  event.amp_coefs[amy_embed::COEF_EG0] = 1.0f;
  // 0.1 Hz to 20 Hz, whatever the note.
  event.freq_coefs[amy_embed::COEF_CONST] = 0.1f * std::exp2(7.64f * WaveNormal(engine, wave::kLfoRate));
  event.freq_coefs[amy_embed::COEF_NOTE] = 0.0f;
  event.freq_coefs[amy_embed::COEF_BEND] = 0.0f;
  // DELAY: it fades in over up to 9.5 s after the note starts.
  event.eg0_times[0] = static_cast<std::uint32_t>(20.0f * (std::exp2(0.07f * static_cast<float>(v[wave::kLfoDelay])) - 1.0f));
  event.eg0_values[0] = 1.0f;
  event.eg0_times[1] = 10000;
  event.eg0_values[1] = 0.0f;
  amy_add_event(&event);
}

SYNTH_OWN_FRAME void WaveFilterNoLock(const EngineState& engine)
{
  const wave::Values& v = engine.wave;
  auto event = SynthEvent(engine, kWaveControlOsc);
  static constexpr std::uint8_t kTypes[] = {FILTER_LPF24, FILTER_LPF, FILTER_BPF, FILTER_HPF};
  const int type = std::clamp(static_cast<int>(v[wave::kFilterType]), 0, 3);
  event.filter_type = kTypes[type];
  // The 24 dB lowpass runs one biquad twice, which squares its peak (ApplyJunoParameterNoLock): the
  // same law as the Juno's there, more for the single ones.
  event.resonance = 0.7f * std::exp2((type == 0 ? 2.2f : 3.0f) * WaveNormal(engine, wave::kFilterResonance));
  event.filter_freq_coefs[amy_embed::COEF_CONST] = 20.0f * std::exp2(9.65f * WaveNormal(engine, wave::kFilterCutoff));  // 20 Hz to 16 kHz
  event.filter_freq_coefs[amy_embed::COEF_NOTE] = WaveNormal(engine, wave::kFilterKeyboard);
  event.filter_freq_coefs[amy_embed::COEF_VEL] = 0.0f;
  event.filter_freq_coefs[amy_embed::COEF_EG0] = 0.0f;
  event.filter_freq_coefs[amy_embed::COEF_EG1] = 8.0f * static_cast<float>(v[wave::kFilterEnv]) / 63.0f;  // octaves
  event.filter_freq_coefs[amy_embed::COEF_MOD] = 2.0f * WaveNormal(engine, wave::kFilterLfo);
  amy_add_event(&event);
}

SYNTH_OWN_FRAME void WaveAmpNoLock(const EngineState& engine)
{
  const wave::Values& v = engine.wave;
  auto event = SynthEvent(engine, kWaveControlOsc);
  event.amp_coefs[amy_embed::COEF_CONST] = WaveNormal(engine, wave::kAmpLevel);
  event.amp_coefs[amy_embed::COEF_VEL] = 1.0f;
  event.amp_coefs[amy_embed::COEF_EG0] = 1.0f;
  WaveEnvelope(event.eg0_times, event.eg0_values, v[wave::kEnvAttack], v[wave::kEnvDecay], v[wave::kEnvSustain], v[wave::kEnvRelease]);
  amy_add_event(&event);
}

// Envelope 2 on one oscillator: it moves the filter (the control oscillator's) and the POSITION of
// each sounding oscillator, which reads its own envelope, so all three get the same one.
SYNTH_OWN_FRAME void WaveModEnvelopeNoLock(const EngineState& engine, int osc)
{
  const wave::Values& v = engine.wave;
  auto event = SynthEvent(engine, osc);
  WaveEnvelope(event.eg1_times, event.eg1_values, v[wave::kEnv2Attack], v[wave::kEnv2Decay], v[wave::kEnv2Sustain], v[wave::kEnv2Release]);
  amy_add_event(&event);
}

// No event of its own: see SYNTH_OWN_FRAME above.
void ApplyWaveGroupNoLock(const EngineState& engine, WaveGroup group)
{
  const wave::Values& v = engine.wave;
  switch (group)
  {
    case WaveGroup::Lfo:
      WaveLfoNoLock(engine);
      break;
    case WaveGroup::Oscillators:
    {
      // MIX crosses the two at equal power; without the second the first is whole. The second follows
      // the first's OCTAVE.
      const bool second = v[wave::kOsc2Wave] > 0;
      const float mix = WaveNormal(engine, wave::kOscMix) * 1.5707963f;
      const float octave = static_cast<float>(v[wave::kOsc1Octave]);
      const float detune = static_cast<float>(v[wave::kOsc2Tune]) / 12.0f + static_cast<float>(v[wave::kOsc2Fine]) / 1200.0f;
      WaveOscillatorNoLock(engine, kWaveOsc1, v[wave::kOsc1Wave], v[wave::kOsc1Position], second ? std::cos(mix) : 1.0f, std::exp2(octave),
                           v[wave::kOsc1Unison]);
      WaveOscillatorNoLock(engine, kWaveOsc2, second ? v[wave::kOsc2Wave] - 1 : static_cast<int>(wave::kSine), v[wave::kOsc2Position],
                           second ? std::sin(mix) : 0.0f, std::exp2(octave + detune), 1);
      break;
    }
    case WaveGroup::Filter:
      WaveFilterNoLock(engine);
      break;
    case WaveGroup::Amp:
      WaveAmpNoLock(engine);
      break;
    case WaveGroup::ModEnvelope:
      for (const int osc : {kWaveControlOsc, kWaveOsc1, kWaveOsc2}) WaveModEnvelopeNoLock(engine, osc);
      break;
  }
}

// The whole voice from the engine's values, after its oscillators were allocated. No event of its
// own, and not folded into ConfigureAmySynthNoLock, which holds one.
SYNTH_OWN_FRAME void VoiceWavePatchNoLock(const EngineState& engine)
{
  WaveLinkNoLock(engine, kWaveControlOsc, kWaveOsc1);
  WaveLinkNoLock(engine, kWaveOsc1, kWaveOsc2);
  WaveLinkNoLock(engine, kWaveOsc2, 0);
  for (const WaveGroup group : {WaveGroup::Lfo, WaveGroup::Oscillators, WaveGroup::Filter, WaveGroup::Amp, WaveGroup::ModEnvelope})
    ApplyWaveGroupNoLock(engine, group);
}

// One edit: the value, clamped to its range, and the group it belongs to sent again (the table's order
// is the groups' order, WaveParameters.h).
void ApplyWaveParameterNoLock(EngineState& engine, std::string_view id, int value)
{
  const int index = wave::ParamIndex(id);
  if (index < 0) return;
  const wave::ParamInfo& info = wave::kParams[static_cast<std::size_t>(index)];
  engine.wave[static_cast<std::size_t>(index)] = static_cast<std::int8_t>(std::clamp(value, static_cast<int>(info.minimum), static_cast<int>(info.maximum)));
  if (index == wave::kLfoPitch || index <= wave::kOscMix) ApplyWaveGroupNoLock(engine, WaveGroup::Oscillators);
  else if (index <= wave::kFilterKeyboard) ApplyWaveGroupNoLock(engine, WaveGroup::Filter);
  else if (index <= wave::kAmpLevel) ApplyWaveGroupNoLock(engine, WaveGroup::Amp);
  else if (index <= wave::kEnv2Release) ApplyWaveGroupNoLock(engine, WaveGroup::ModEnvelope);
  else ApplyWaveGroupNoLock(engine, WaveGroup::Lfo);
}

// A Wave voice ends in a DC blocker (one pole at 27 Hz, a shift, no multiply): many cycles of AMY's
// wavetables are not centred (the last of SIN-SAW is nearly all offset), and a thin pulse is not either,
// which the envelope would turn into a thump and six voices into headroom the limiter takes from every
// other track. By AMY voice: the voice's first oscillator holds its filter and renders all of it. Its
// state goes back to nothing when the voice falls silent or is set up anew, never while it sounds (a
// note taking over a sounding voice would click).
struct WaveDcState {
  SAMPLE in = 0;
  SAMPLE out = 0;
};
std::array<WaveDcState, kAmyMaxVoices> g_waveDc{};

SYNTH_FX_HOT void BlockWaveDc(WaveDcState& state, SAMPLE* buffer)
{
  SAMPLE in = state.in;
  SAMPLE out = state.out;
  for (std::size_t frame = 0; frame < AMY_BLOCK_SIZE; ++frame)
  {
    const SAMPLE sample = buffer[frame];
    out = sample - in + out - (out >> 8);
    in = sample;
    buffer[frame] = out;
  }
  state.in = in;
  state.out = out;
}

// The voice an oscillator belongs to, or nullptr.
WaveDcState* WaveDcFor(std::uint16_t osc)
{
  if (amy_embed::osc_to_voice == nullptr) return nullptr;
  const std::uint16_t voice = amy_embed::osc_to_voice[osc];
  return voice < g_waveDc.size() ? &g_waveDc[voice] : nullptr;
}

// A track's voices just set up: nothing of what they played before carries into them.
void ResetWaveDcNoLock(const EngineState& engine)
{
  std::array<std::uint16_t, MAX_VOICES_PER_INSTRUMENT> voices{};
  const int count = amy_embed::instrument_get_num_voices(engine.synthId, voices.data());
  for (int index = 0; index < count; ++index)
    if (voices[static_cast<std::size_t>(index)] < g_waveDc.size()) g_waveDc[voices[static_cast<std::size_t>(index)]] = WaveDcState{};
}

float Dx7Level(int value)
{
  return std::exp2((value - 99.0f) / 8.0f);
}

void Dx7OperatorEnvelope(amy_event& event, const std::uint8_t* op)
{
  int current = op[7];
  event.eg0_times[0] = 0;
  event.eg0_values[0] = Dx7Level(current);
  for (int i = 0; i < 4; ++i)
  {
    const int target = op[4 + i];
    float seconds;
    if (target > current)
    {
      const float timeConstant = 0.008f * std::exp2((65.0f - op[i]) / 6.0f);
      seconds = timeConstant * std::log((109.0f - (std::max)(34, current)) / (109.0f - (std::max)(34, target)));
    }
    else
    {
      const int difference = (i == 3 && target == current) ? 60 : current - target;
      seconds = difference / (0.5f + 0.5f * std::exp2(op[i] / 6.0f));
    }
    event.eg0_times[i + 1] = static_cast<std::uint32_t>((std::max)(0.0f, seconds * 1000.0f));
    event.eg0_values[i + 1] = Dx7Level(target);
    current = target;
  }
}

void ApplyDx7ParameterNoLock(EngineState& engine, std::string_view id, int value)
{
  const int offset = factory::Dx7Offset(id);
  if (offset < 0) return;
  if (id == "global.transpose")
  {
    if (engine.noteOffset != value) ReleaseAllAmyNotesNoLock(engine);
    engine.noteOffset = std::clamp(value, -24, 24);
    engine.dx7[offset] = static_cast<std::uint8_t>(engine.noteOffset + 24);
    return;
  }
  int raw = value;
  if (id == "global.algorithm") --raw;
  if (id.size() > 4 && id.substr(4) == "detune") raw += 7;
  int maximum = 99;
  if (id == "global.lfo_wave") maximum = 5;
  else if (id == "global.lfo_pms") maximum = 7;
  else if (offset < 126 && offset % 21 == 17) maximum = 1;  // Operator mode: 0 ratio, 1 fixed.
  engine.dx7[offset] = static_cast<std::uint8_t>(std::clamp(raw, 0, maximum));
  const auto& p = engine.dx7;
  if (id == "global.algorithm" || id == "global.feedback" || id == "global.lfo_pitch" || id == "global.lfo_pms")
  {
    auto event = SynthEvent(engine, 0);
    event.algorithm = static_cast<std::uint8_t>(p[134] + 1);
    event.feedback = 0.00125f * std::exp2(float(p[135]));
    event.freq_coefs[amy_embed::COEF_MOD] = p[143] == 0 ? 0.0f :
        0.6f * std::pow(1.7f, p[143] - 1.0f) * p[139] / 1188.0f;
    amy_add_event(&event);
  }
  else if (id == "global.lfo_speed")
  {
    const int speed = p[137];
    auto event = SynthEvent(engine, 1);
    event.freq_coefs[amy_embed::COEF_CONST] = speed == 0 ? 0.064f : speed <= 64 ? speed / 6.0f :
        speed <= 85 ? speed - 64.0f * 5.0f / 6.0f : 31.67f + (speed - 85.0f) * 1.33f;
    amy_add_event(&event);
  }
  else if (id == "global.lfo_wave")
  {
    // DX7 order TRI, SAW DOWN, SAW UP, SQUARE, SINE, S/H, as amy/fm.py lfo_wave.
    constexpr std::array<std::uint16_t, 6> kWaves{{TRIANGLE, SAW_DOWN, SAW_UP, PULSE, SINE, NOISE}};
    auto event = SynthEvent(engine, 1);
    event.wave = kWaves[p[142]];
    amy_add_event(&event);
  }
  else
  {
    const bool all = id == "global.lfo_amp";
    for (int index = 0; index < 6; ++index)
    {
      if (!all && offset / 21 != index) continue;
      const auto* op = p.data() + index * 21;
      auto event = SynthEvent(engine, index + 2);
      if (all || offset % 21 == 16 || offset % 21 == 14)
      {
        event.amp_coefs[amy_embed::COEF_CONST] = 2.0f * Dx7Level(op[16]);
        // AMY's DX7 converter supports modulation sensitivity as an on/off switch.
        event.amp_coefs[amy_embed::COEF_MOD] = op[14] ? Dx7Level(p[140]) : 0.0f;
      }
      else if (offset % 21 >= 17)
      {
        const float fine = op[19] + (op[20] - 7.0f) / 8.0f;
        if (op[17] == 0) event.ratio = (op[18] == 0 ? 0.5f : float(op[18])) * (1.0f + fine / 100.0f);
        else
        {
          event.freq_coefs[amy_embed::COEF_CONST] = std::pow(10.0f, (op[18] & 3) + fine / 100.0f);
          // A fixed operator must drop its ratio: AMY stores log2(ratio) and treats NaN as unset.
          event.ratio = -1.0f;
        }
      }
      else Dx7OperatorEnvelope(event, op);
      amy_add_event(&event);
    }
  }
}

TrackMixState& TrackMixFor(const EngineState& engine)
{
  return g_trackMix[static_cast<std::size_t>(&engine - g_engines.data())];
}

float EffectiveTrackGain(const TrackMixState& mix)
{
  return mix.muted ? 0.0f : mix.gain;
}

float ApproachGain(float current, float target, float step)
{
  return current < target ? (std::min)(target, current + step) : (std::max)(target, current - step);
}

std::int32_t GainToQ16(float gain)
{
  return static_cast<std::int32_t>(std::lround(gain * static_cast<float>(kTrackGainUnityQ16)));
}

// Runs before every AMY block: ramps each AMY track one step towards its effective gain.
void StepAmyTrackGainsNoLock()
{
  for (std::size_t index = 0; index < g_engines.size(); ++index)
  {
    const EngineState& engine = g_engines[index];
    TrackMixState& mix = g_trackMix[index];
    const float target = EffectiveTrackGain(mix);
    mix.amyGain = engine.configured && UsesAmy(engine.kind) ? ApproachGain(mix.amyGain, target, kTrackGainStepPerBlock) : target;
    mix.amyBlockStartQ16 = mix.amyBlockEndQ16;
    mix.amyBlockEndQ16 = GainToQ16(Clamp01(mix.amyGain) * engine.presetGain);
    mix.amyPanStart = mix.amyPanEnd;
    mix.amyPanEnd = ApproachGain(mix.amyPanEnd, mix.pan, kPanStepPerBlock);
  }
}

void RebuildAmyOscTrackMapNoLock()
{
  g_amyOscTrack.fill(0);
  g_amyVoiceStart.fill(false);
  if (!g_amyInitialized)
  {
    return;
  }
  for (std::size_t track = 0; track < g_engines.size(); ++track)
  {
    const EngineState& engine = g_engines[track];
    if (!engine.configured || !UsesAmy(engine.kind))
    {
      continue;
    }

    std::array<std::uint16_t, MAX_VOICES_PER_INSTRUMENT> voices{};
    const int voiceCount = amy_embed::instrument_get_num_voices(engine.synthId, voices.data());
    if (voiceCount <= 0)
    {
      continue;
    }
    const int oscsPerVoice = amy_embed::instrument_get_oscs_per_voice(engine.synthId);
    for (int voice = 0; voice < voiceCount; ++voice)
    {
      const int base = amy_embed::voice_to_base_osc[voices[voice]];
      if (base < static_cast<int>(g_amyVoiceStart.size())) g_amyVoiceStart[static_cast<std::size_t>(base)] = true;
      for (int osc = base; osc < base + oscsPerVoice && osc < static_cast<int>(g_amyOscTrack.size()); ++osc)
      {
        g_amyOscTrack[static_cast<std::size_t>(osc)] = static_cast<std::uint8_t>(track + 1);
      }
    }
  }
}

void BumpTrackActivityNoLock(std::size_t engineIndex, float level)
{
  TrackMixState& mix = g_trackMix[engineIndex];
  mix.heldLevel = Clamp01(level);
  mix.activity = (std::max)(mix.activity, mix.heldLevel * EffectiveTrackGain(mix));
}

// In dB, by AMY patch number: Juno 0..127, DX7 128..255. The patches are decades apart in level (a
// resonant Juno lead against a soft DX7 pad is 40 dB), which no single output gain can even out.
constexpr std::int8_t kPresetLevels[256] = {
#include "Library/Synth/Audio/Amy/PresetLevels.inc"
};

float PresetGainFor(const EngineState& engine)
{
  // The Wave engine's presets carry their level in its table (WaveParameters.h).
  if (engine.kind == SynthEngineKind::Wave) return std::pow(10.0f, static_cast<float>(engine.waveLevelDb) / 20.0f);
  if (engine.kind != SynthEngineKind::Juno && engine.kind != SynthEngineKind::Dx7) return 1.0f;
  const int patch = engine.patchNumber < 0 ? DefaultPatchFor(engine.kind) : engine.patchNumber;
  return std::pow(10.0f, static_cast<float>(kPresetLevels[std::clamp(patch, 0, 255)]) / 20.0f);
}

// AMY parses a ROM patch's text once for every voice it builds (each number in software double
// precision): 18-22 ms for an engine's voices on the board, which held up the audio for that long
// whenever a preset or an engine changed while playing (the stress test, 2026-11-04). Each track keeps
// its patch parsed in a memory patch of its own (1024 + track), and the voices are copied from it.
constexpr int kFirstMemoryPatch = 1024;
std::array<int, kSynthTrackCount> g_cachedAmyPatch{-1, -1, -1, -1};

int CachedAmyPatchNoLock(const EngineState& engine, int patch)
{
  const auto track = static_cast<std::size_t>(engine.synthId - 1);
  if (track >= kSynthTrackCount || patch < 0 || patch >= kFirstMemoryPatch) return patch;
  const int slot = kFirstMemoryPatch + static_cast<int>(track);
  if (g_cachedAmyPatch[track] != patch)
  {
    const char* text = amy_embed::amy_builtin_patch_command(static_cast<std::uint16_t>(patch));
    if (text == nullptr) return patch;
    amy_embed::patches_reset_patch(slot);
    amy_event store = amy_default_event();
    store.patch_number = static_cast<std::uint16_t>(slot);
    amy_embed::patches_store_patch(&store, const_cast<char*>(text));
    g_cachedAmyPatch[track] = patch;
  }
  return slot;
}

void ConfigureAmySynthNoLock(EngineState& engine)
{
  if (!UsesAmy(engine.kind))
  {
    return;
  }

  EnsureAmyInitialized();
  ReleaseAllAmyNotesNoLock(engine);
  engine.presetGain = PresetGainFor(engine);

  amy_event event = amy_default_event();
  event.synth = static_cast<uint16_t>(engine.synthId);
  event.num_voices = static_cast<uint16_t>(VoiceCountFor(engine.kind));
  if (engine.kind == SynthEngineKind::Drums)
  {
    event.oscs_per_voice = 1;
    event.wave = PCM;
    // No synth flags: AMY's IGNORE_NOTE_OFFS also suppresses explicit stop, and each pad names its
    // sample itself (SendAmyNoteEventNoLock).
    event.synth_flags = 0;
    event.amp_coefs[amy_embed::COEF_CONST] = 5.0f * Normalize(engine.drumMaster, 0, 127);
  }
  else if (engine.kind == SynthEngineKind::Wave)
  {
    // No patch: the oscillators of a voice, then VoiceWavePatchNoLock sets them.
    event.oscs_per_voice = kWaveOscsPerVoice;
  }
  else
  {
    event.patch_number = static_cast<uint16_t>(CachedAmyPatchNoLock(engine, engine.patchNumber < 0 ? DefaultPatchFor(engine.kind) : engine.patchNumber));
  }
  amy_add_event(&event);
  if (engine.kind == SynthEngineKind::Juno) VoiceJunoPatchNoLock(engine);
  if (engine.kind == SynthEngineKind::Wave)
  {
    VoiceWavePatchNoLock(engine);
    ResetWaveDcNoLock(engine);
  }

  // AMY's Juno ROM models its HPF with global EQ. In this four-track rack that
  // would recolor every track and make project sound depend on preset load order.
  // Keep the shared master flat; per-track HPF remains unsupported in this version.
  event = amy_default_event();
  event.eq_l = event.eq_m = event.eq_h = 0.0f;
  amy_add_event(&event);

  // Fresh voices are silent: start them at the track gain without a ramp.
  TrackMixState& mix = TrackMixFor(engine);
  mix.amyGain = EffectiveTrackGain(mix);
  mix.amyBlockStartQ16 = mix.amyBlockEndQ16 = GainToQ16(Clamp01(mix.amyGain) * engine.presetGain);
  RebuildAmyOscTrackMapNoLock();
}

void LoadDx7FactoryPresetNoLock(EngineState& engine, const Dx7FactoryPresetDefinition& preset)
{
  engine.patchNumber = preset.patchNumber;
  ConfigureAmySynthNoLock(engine);
}

SamplerVoice& AllocateSamplerVoice(EngineState& engine)
{
  auto iterator = std::find_if(engine.samplerVoices.begin(), engine.samplerVoices.end(), [](const SamplerVoice& voice) {
    return !voice.active;
  });

  if (iterator == engine.samplerVoices.end())
  {
    // No free voice: the oldest let-go one, a held note only when every voice holds one.
    iterator = std::min_element(engine.samplerVoices.begin(), engine.samplerVoices.end(), [](const SamplerVoice& left, const SamplerVoice& right) {
      return left.releasing != right.releasing ? left.releasing : left.serial < right.serial;
    });
    if (!iterator->releasing) g_lostStolen.fetch_add(1, std::memory_order_relaxed);
  }

  *iterator = SamplerVoice{};
  iterator->active = true;
  iterator->serial = engine.nextSamplerVoiceSerial++;
  return *iterator;
}

void UpdateSamplerDerived(SamplerParams& params)
{
  params.derivedRevision = params.revision;
  params.attackStep = 1.0f / (std::max)(16.0f, (0.002f + Normalize(params.attack, 0, 127) * 0.25f) * static_cast<float>(kSampleRate));
  params.releaseStep = 1.0f / (std::max)(16.0f, (0.01f + Normalize(params.release, 0, 127) * 1.2f) * static_cast<float>(kSampleRate));
  params.outputGain = Normalize(params.sampleGain, 0, 127) * Normalize(params.level, 0, 127);
  params.driveGain = 1.0f + Normalize(params.drive, 0, 127) * 4.0f;
  const std::size_t start = SamplerStartFrame(params);
  params.startCursor = static_cast<std::uint64_t>(start) << 32;
  params.endCursor = static_cast<std::uint64_t>(SamplerEndFrame(params, start)) << 32;
}

// One voice for `frames` frames (at most a block), added into `out` at kSamplerVoiceGain. Its state
// stays in locals over the block: called once per frame and voice it took 355 cycles a frame on the
// board, five times what reading and interpolating the sample costs, most of it the call and the state
// going to memory and back (the stress test, 2026-11-04).
void RenderSamplerVoiceBlock(SamplerParams& params, SamplerVoice& voice, float* out, std::size_t frames)
{
  if (!voice.active || !SamplerHasSample(params))
  {
    voice.active = false;
    return;
  }
  if (params.derivedRevision != params.revision) UpdateSamplerDerived(params);
  if (voice.revision != params.revision)
  {
    voice.revision = params.revision;
    const double sourceRate = static_cast<double>(params.sampleRate == 0 ? kSampleRate : params.sampleRate);
    const double pitchRatio = std::pow(2.0, static_cast<double>(static_cast<int>(voice.note) - params.sampleRoot + params.sampleTune) / 12.0);
    voice.cursorStep = static_cast<std::uint64_t>((std::max)(0.0001, (sourceRate / static_cast<double>(kSampleRate)) * pitchRatio) * 4294967296.0);
  }
  const SampleBuffer& buffer = *params.sampleFrames;
  const std::int16_t* const memory = buffer.frames.get();
  const SampleStream* const stream = buffer.stream.get();
  const std::uint64_t startCursor = params.startCursor;
  const std::uint64_t endCursor = params.endCursor;
  const std::uint64_t step = voice.cursorStep;
  const bool loop = params.sampleLoop != 0;
  const std::size_t last = static_cast<std::size_t>(endCursor >> 32) - 1;
  const bool releasing = voice.releasing;
  const float attackStep = params.attackStep;
  const float releaseStep = params.releaseStep;
  const float g = params.filterG;
  const float filterInverse = params.filterInverse;
  const float drive = params.driveGain;
  const float level = (0.2f + 0.8f * voice.velocity) * params.outputGain * kSamplerVoiceGain;
  std::uint64_t cursor = voice.sampleCursor;
  float envelope = voice.envelope;
  float low = voice.filterLow;
  float band = voice.filterBand;
  for (std::size_t frame = 0; frame < frames; ++frame)
  {
    if (releasing)
    {
      envelope -= releaseStep;
      if (envelope <= 0.0f)
      {
        voice = SamplerVoice{};
        return;
      }
    }
    else
    {
      envelope = (std::min)(1.0f, envelope + attackStep);
    }
    if (cursor < startCursor) cursor = startCursor;
    if (cursor >= endCursor && !loop)
    {
      voice = SamplerVoice{};
      return;
    }

    const std::size_t index0 = (std::min)(last, static_cast<std::size_t>(cursor >> 32));
    const std::size_t index1 = (std::min)(last, index0 + 1);
    const float fraction = static_cast<float>(static_cast<std::uint32_t>(cursor)) * (1.0f / 4294967296.0f);
    const float sample0 = static_cast<float>(stream != nullptr ? stream->Read(voice.stream, index0) : memory[index0]) * (1.0f / 32768.0f);
    const float sample1 = static_cast<float>(stream != nullptr ? stream->Read(voice.stream, index1) : memory[index1]) * (1.0f / 32768.0f);
    float sample = sample0 + (sample1 - sample0) * fraction;

    // Two-integrator state-variable lowpass, with bounded Q for predictable headroom.
    const float bandNext = (band + g * (sample - low)) * filterInverse;
    const float lowNext = low + g * bandNext;
    band = 2.0f * bandNext - band;
    low = 2.0f * lowNext - low;
    sample = lowNext;

    // A soft clip, x (27 + x^2) / (27 + 9 x^2) on [-3, 3], not a tanh per sample. The chip's FPU has no
    // division (a float divide is a call into ROM), so the reciprocal of the denominator, which stays
    // within [27, 108], comes from a linear first guess and four Newton steps: exact to float precision.
    sample = (std::clamp)(sample * drive, -3.0f, 3.0f);
    const float squared = sample * sample;
    const float denominator = 27.0f + 9.0f * squared;
    float reciprocal = 0.036133695f - 0.000267657f * denominator;
    for (int newton = 0; newton < 4; ++newton) reciprocal *= 2.0f - denominator * reciprocal;
    out[frame] += sample * (27.0f + squared) * reciprocal * envelope * level;

    cursor += step;
    if (loop && cursor >= endCursor)
    {
      const std::uint64_t span = (std::max)(std::uint64_t{1} << 32, endCursor - startCursor);
      cursor = startCursor + (cursor - startCursor) % span;
    }
  }
  voice.sampleCursor = cursor;
  voice.envelope = envelope;
  voice.filterLow = low;
  voice.filterBand = band;
}

// ---------------------------------------------------------------------------------------------
// Chop: a slice a voice, at the file's own speed, played to its end whatever the key does after. Its
// voices are the sampler's of its track (kSamplerVoiceCount): VOICES (1-3) of them sound, the rest hold
// the slices being cut while they fade, so a cut never clicks.

// A position of the file (0..kChopPositionMax) as a frame of it.
std::size_t ChopFrame(const SamplerParams& params, int position)
{
  const std::size_t frames = params.sampleFrames ? params.sampleFrames->frameCount : 0;
  return static_cast<std::size_t>(static_cast<std::uint64_t>(frames) * static_cast<std::uint64_t>(std::clamp(position, 0, kChopPositionMax)) /
                                  static_cast<std::uint64_t>(kChopPositionMax));
}

// A slice that is cut fades out over the next few milliseconds where it is; one never heard (not one
// frame played yet, or still waiting for the card) goes at once, which no one can hear.
void CutChopVoiceNoLock(SamplerVoice& voice)
{
  if (!voice.active || voice.cut) return;
  if (!voice.heard)
  {
    voice = SamplerVoice{};
    return;
  }
  voice.cut = true;
  voice.fading = true;
}

bool ChopVoiceSounds(const SamplerVoice& voice) { return voice.active && !voice.cut; }

// A slice plays to its end: the key going up only says nobody holds it any more. The whole file (the
// take screen's preview) stops there.
void ReleaseChopNoteNoLock(EngineState& engine, std::uint8_t note)
{
  for (SamplerVoice& voice : engine.samplerVoices)
  {
    if (!voice.active || voice.note != note) continue;
    voice.releasing = true;
    if (note == kChopWholeFileNote) CutChopVoiceNoLock(voice);
  }
}

// A slice starts (or the whole file, kChopWholeFileNote, for the take screen's preview): it cuts the
// same slice still sounding, the others of its mute group and, past VOICES, the oldest of the track's
// slices; the whole file cuts them all. A track's voices are its own: nothing here touches another
// track.
void StartChopVoiceNoLock(std::size_t engineIndex, EngineState& engine, std::uint8_t note, std::uint8_t velocity)
{
  SamplerParams& params = engine.sampler;
  const int slice = ChopNoteSlice(note);
  const bool whole = slice < 0;
  const ChopSliceParams shape = whole ? ChopSliceParams{0, static_cast<std::uint16_t>(kChopPositionMax), 0, kChopCutoffOpen, 0}
                                      : engine.chop.slices[static_cast<std::size_t>(slice)];
  const std::size_t startFrame = ChopFrame(params, shape.start);
  const std::size_t endFrame = ChopFrame(params, shape.end);
  if (endFrame <= startFrame) return;  // a slice with no length is silent
  for (SamplerVoice& voice : engine.samplerVoices)
  {
    if (!ChopVoiceSounds(voice)) continue;
    const int other = ChopNoteSlice(voice.note);
    if (whole || voice.note == note || (shape.mute != 0 && other >= 0 && engine.chop.slices[static_cast<std::size_t>(other)].mute == shape.mute))
      CutChopVoiceNoLock(voice);
  }
  const std::size_t voices = std::clamp<std::size_t>(engine.chop.voices, 1, kChopMaxVoices);
  for (;;)
  {
    std::size_t sounding = 0;
    SamplerVoice* oldest = nullptr;
    for (SamplerVoice& voice : engine.samplerVoices)
    {
      if (!ChopVoiceSounds(voice)) continue;
      ++sounding;
      if (oldest == nullptr || voice.serial < oldest->serial) oldest = &voice;
    }
    if (sounding < voices || oldest == nullptr) break;
    CutChopVoiceNoLock(*oldest);
  }
  // A free voice; with none (cut slices still fading in all of them), the one that has faded furthest.
  SamplerVoice* slot = nullptr;
  for (SamplerVoice& voice : engine.samplerVoices)
  {
    if (!voice.active)
    {
      slot = &voice;
      break;
    }
    if (voice.cut && (slot == nullptr || voice.fall < slot->fall)) slot = &voice;
  }
  static_assert(kChopMaxVoices < kSamplerVoiceCount, "a chop track keeps a voice for the slices it cuts");
  if (slot == nullptr) return;  // cannot happen: VOICES leaves a voice for the cut ones
  if (slot->active) g_lostTails.fetch_add(1, std::memory_order_relaxed);
  SamplerVoice& voice = *slot;
  voice = SamplerVoice{};
  voice.active = true;
  voice.serial = engine.nextSamplerVoiceSerial++;
  voice.note = note;
  voice.velocity = static_cast<float>(velocity) * (1.0f / 127.0f);
  const std::uint32_t rate = params.sampleRate == 0 ? kSampleRate : params.sampleRate;
  voice.cursorStep = (static_cast<std::uint64_t>(rate) << 32) / kSampleRate;
  voice.sampleCursor = static_cast<std::uint64_t>(startFrame) << 32;
  voice.endCursor = static_cast<std::uint64_t>(endFrame) << 32;
  // The fade ends at the slice's end: as long as FADE says, at most the whole slice.
  const auto sliceFrames = static_cast<std::uint64_t>((voice.endCursor - voice.sampleCursor) / voice.cursorStep);
  const auto fadeFrames =
      (std::max<std::uint64_t>)(1, (std::min<std::uint64_t>)(sliceFrames, static_cast<std::uint64_t>(ChopFadeSeconds(shape.fade) * static_cast<float>(kSampleRate))));
  voice.fadeStep = 1.0f / static_cast<float>(fadeFrames);
  const std::uint64_t fadeSpan = fadeFrames * voice.cursorStep;
  voice.fadeCursor = voice.endCursor - (std::min)(fadeSpan, voice.endCursor - voice.sampleCursor);
  if (shape.cutoff < kChopCutoffOpen)
  {
    const float cutoff = 80.0f + std::pow(Normalize(shape.cutoff, 0, 127), 2.2f) * 12000.0f;
    voice.filterG = std::tan(0.5f * kTwoPi * cutoff / static_cast<float>(kSampleRate));
    voice.filterInverse = 1.0f / (1.0f + voice.filterG * (voice.filterG + 1.4142f));
  }
  // From the card: it starts once its first block is there (RenderChopVoiceBlock).
  voice.waiting = params.sampleFrames->stream != nullptr;
  if (!whole) engine.chop.lastSlice = static_cast<std::uint8_t>(slice);
  BumpTrackActivityNoLock(engineIndex, voice.velocity);
}

// A slice's frames, its state in locals over the block (as RenderSamplerVoiceBlock's). No division
// here: the chip's FPU has none.
template <bool kFiltered>
void RenderChopVoiceFrames(const SampleBuffer& buffer, float level, SamplerVoice& voice, float* out, std::size_t frames)
{
  const std::int16_t* const memory = buffer.frames.get();
  const SampleStream* const stream = buffer.stream.get();
  const std::size_t last = buffer.frameCount - 1;
  const std::uint64_t step = voice.cursorStep;
  const std::uint64_t endCursor = voice.endCursor;
  const std::uint64_t fadeCursor = voice.fadeCursor;
  const float down = voice.cut ? (std::max)(voice.fadeStep, kChopCutStep) : voice.fadeStep;
  const float g = voice.filterG;
  const float filterInverse = voice.filterInverse;
  std::uint64_t cursor = voice.sampleCursor;
  float rise = voice.rise;
  float fall = voice.fall;
  bool fading = voice.fading;
  float low = voice.filterLow;
  float band = voice.filterBand;
  for (std::size_t frame = 0; frame < frames; ++frame)
  {
    if (!fading && cursor >= fadeCursor) fading = true;
    if (fading) fall -= down;
    if (rise < 1.0f) rise = (std::min)(1.0f, rise + kChopAttackStep);
    if (fall <= 0.0f || cursor >= endCursor)
    {
      voice = SamplerVoice{};
      return;
    }
    const std::size_t index0 = (std::min)(last, static_cast<std::size_t>(cursor >> 32));
    const std::size_t index1 = (std::min)(last, index0 + 1);
    const float fraction = static_cast<float>(static_cast<std::uint32_t>(cursor)) * (1.0f / 4294967296.0f);
    const float sample0 = static_cast<float>(stream != nullptr ? stream->Read(voice.stream, index0) : memory[index0]) * (1.0f / 32768.0f);
    const float sample1 = static_cast<float>(stream != nullptr ? stream->Read(voice.stream, index1) : memory[index1]) * (1.0f / 32768.0f);
    float sample = sample0 + (sample1 - sample0) * fraction;
    if constexpr (kFiltered)
    {
      const float bandNext = (band + g * (sample - low)) * filterInverse;
      const float lowNext = low + g * bandNext;
      band = 2.0f * bandNext - band;
      low = 2.0f * lowNext - low;
      sample = lowNext;
    }
    out[frame] += sample * (rise < fall ? rise : fall) * level;
    cursor += step;
  }
  voice.sampleCursor = cursor;
  voice.rise = rise;
  voice.fall = fall;
  voice.fading = fading;
  voice.filterLow = low;
  voice.filterBand = band;
  voice.heard = true;
}

// One chop voice for `frames` frames (at most a block), added into `out` (RenderSamplerVoiceBlock's
// scale: the two engines play a file equally loud).
void RenderChopVoiceBlock(const SamplerParams& params, SamplerVoice& voice, float* out, std::size_t frames)
{
  if (!voice.active || !SamplerHasSample(params))
  {
    voice = SamplerVoice{};
    return;
  }
  const SampleBuffer& buffer = *params.sampleFrames;
  if (voice.waiting)
  {
    // Its reader is out at the slice's start (PublishSampleStreamsNoLock), so the card's worker brings
    // the block in; until then the slice waits rather than play its attack as silence.
    StreamCursor probe{};
    (void)buffer.stream->Read(probe, static_cast<std::size_t>(voice.sampleCursor >> 32));
    if (probe.block == nullptr)
    {
      if (++voice.waitBlocks > kChopWaitBlocks)
      {
        g_lostUnheard.fetch_add(1, std::memory_order_relaxed);
        voice = SamplerVoice{};
      }
      return;
    }
    voice.stream = probe;
    voice.waiting = false;
  }
  const float level = (0.2f + 0.8f * voice.velocity) * Normalize(params.sampleGain, 0, 127) * kChopLevel * kSamplerVoiceGain;
  if (voice.filterG > 0.0f) RenderChopVoiceFrames<true>(buffer, level, voice, out, frames);
  else RenderChopVoiceFrames<false>(buffer, level, voice, out, frames);
}

// The frame a chop track plays now (its newest slice sounding) + 1, 0 when none: for the waveform on its
// pages. Written once a block, read by the UI.
std::array<std::atomic<std::int32_t>, kSynthTrackCount> g_chopPlayhead{};

void PublishChopPlayheadNoLock(std::size_t engineIndex, const EngineState& engine)
{
  std::int32_t frame = 0;
  if (engine.configured && engine.kind == SynthEngineKind::Chop)
  {
    const SamplerVoice* newest = nullptr;
    for (const SamplerVoice& voice : engine.samplerVoices)
      if (ChopVoiceSounds(voice) && !voice.waiting && (newest == nullptr || voice.serial > newest->serial)) newest = &voice;
    if (newest != nullptr) frame = static_cast<std::int32_t>(newest->sampleCursor >> 32) + 1;
  }
  g_chopPlayhead[engineIndex].store(frame, std::memory_order_relaxed);
}

// The budgeted tracks the runtime renders itself (OwnVoicesBudgeted: MACRO, SoundFont and Vocal) in the
// voice budget. Their voices render on the audio core after AMY's block, and what one costs depends on
// the track's sound (a MACRO track's model; a SoundFont patch filtered or not, how far it is pitched; a
// singer's pack, its waves, and its pitch): what
// a voice of each track costs a block is learnt from its renders, for the budget
// (KeepOwnVoicesWithinBudgetNoLock). 0 until a track has rendered a whole block: not known, and not
// budgeted. A guess would either give up a note of the first chord for nothing or mean nothing; one
// unbudgeted block is what the output queue is for.
std::array<float, kSynthTrackCount> g_ownVoiceMicros{};
// A track's voices are a steady load: the estimate follows fast (a model or patch change too), a
// quarter of the way a block.
constexpr float kOwnVoiceCostGain = 0.25f;
// What those tracks took of the render call in progress (RenderStereoFrames): not overhead.
float g_ownVoicePhaseMicros = 0.0f;
// The kind of each track whose voices the budget measures (0 for none), for the render model read from
// other threads.
std::array<std::atomic<std::uint8_t>, kSynthTrackCount> g_ownVoiceKind{};
// The voices each track's PlaitsTrack got, for the UI: -1 none (no memory), 0 not a MACRO track.
std::array<std::atomic<std::int8_t>, kSynthTrackCount> g_plaitsVoiceCount{};

std::int64_t VoiceClockMicros();

// One render of a budgeted track's `sounding` voices that took `spentMicros`, into its estimate. A
// render in which a voice set its sound up (`setUp`: a MACRO voice's first block on a model) is not
// what a block costs and is left out of it.
void LearnOwnVoiceCostNoLock(std::size_t track, std::int64_t spentMicros, std::size_t sounding, std::size_t frames, bool setUp = false)
{
  const float spent = static_cast<float>(spentMicros);
  g_ownVoicePhaseMicros += spent;
  if (frames != kAmyFramesPerBlock || sounding == 0 || setUp) return;
  // One division a track and block, not per sample.
  float& cost = g_ownVoiceMicros[track];
  const float measured = spent / static_cast<float>(sounding);
  cost = cost == 0.0f ? measured : cost + kOwnVoiceCostGain * (measured - cost);
}

// A MACRO track's voices for `frames` frames into `voices` (zeroed), timed for the budget.
void RenderPlaitsVoicesNoLock(EngineState& engine, float* voices, std::size_t frames)
{
  const std::size_t sounding = engine.plaits ? engine.plaits->SoundingVoices() : 0;
  if (sounding == 0) return;
  const std::int64_t begin = VoiceClockMicros();
  engine.plaits->Render(voices, frames);
  LearnOwnVoiceCostNoLock(static_cast<std::size_t>(&engine - g_engines.data()), VoiceClockMicros() - begin, sounding, frames,
                          engine.plaits->ModelSetUpInLastRender());
}

// Patches the render thread lets go of (a newer one took over, the track became another engine, an
// event came too late): they go back to the heap on the UI thread (CollectSoundFontPrograms), not
// here, since a patch is a block for each of its samples. One producer at a time (whoever holds the
// render lock), one consumer (the UI thread); the indices are 32-bit, the slots written by one side
// only between them. When it is full, the patch is let go here after all.
constexpr std::uint32_t kLetGoPrograms = 32;
std::array<std::shared_ptr<const sf2::Program>, kLetGoPrograms> g_letGoPrograms;
std::atomic<std::uint32_t> g_letGoHead{0};
std::atomic<std::uint32_t> g_letGoTail{0};

void LetGoOfProgramNoLock(std::shared_ptr<const sf2::Program>& program)
{
  if (!program) return;
  const std::uint32_t head = g_letGoHead.load(std::memory_order_relaxed);
  if (head - g_letGoTail.load(std::memory_order_acquire) >= kLetGoPrograms)
  {
    program.reset();
    return;
  }
  g_letGoPrograms[head % kLetGoPrograms] = std::move(program);
  g_letGoHead.store(head + 1, std::memory_order_release);
}

// Voice packs go the same way (up to 128 KB of PSRAM each): the render thread drops one when a track
// gets another singer, stops being a vocal track, or a pack's event comes too late for its track.
constexpr std::uint32_t kLetGoPacks = 16;
std::array<vocal::PackRef, kLetGoPacks> g_letGoPacks;
std::atomic<std::uint32_t> g_letGoPackHead{0};
std::atomic<std::uint32_t> g_letGoPackTail{0};

void LetGoOfPackNoLock(vocal::PackRef& pack)
{
  if (!pack) return;
  const std::uint32_t head = g_letGoPackHead.load(std::memory_order_relaxed);
  if (head - g_letGoPackTail.load(std::memory_order_acquire) >= kLetGoPacks)
  {
    pack.reset();
    return;
  }
  g_letGoPacks[head % kLetGoPacks] = std::move(pack);
  g_letGoPackHead.store(head + 1, std::memory_order_release);
}

// The patch that waits takes over once the track's voices have faded out (sf2::Track::Silence, a
// control step), or at once when `now` (nothing is heard: the output holds while a project is built,
// and nothing renders that could fade them).
void SwapSoundFontProgramNoLock(SoundFontState& state, bool now = false)
{
  if (!state.swapPending || (!now && state.track.Busy())) return;
  state.track.SetProgram(state.next.get());
  state.levelGain = state.nextLevelGain;
  LetGoOfProgramNoLock(state.program);
  state.program = std::move(state.next);
  state.next.reset();
  state.swapPending = false;
}

// A SoundFont patch's level evened out with the factory presets of the other engines, as
// PresetLevels.inc evens theirs: a held middle C at velocity 110 at -18 dBFS loudness at the output,
// its peak no higher than -6 dBFS, at the track's default TONE LEVEL (which trims by hand on top). The
// patch says how loud it plays (sf2::Program::LevelRms / LevelPeak, from its samples when it was read);
// the gain is what takes that there through the runtime's path (a voice at full scale is
// kSamplerVoiceGain of the mix, the output stage kOutputGain). Cut as much as it takes, raised at most
// 12 dB: a quiet patch, or a silent one, is not made a loud one. Linear, no pow: worked out when the
// patch is handed over (SetSoundFontProgram), never per block.
constexpr float kSoundFontTargetLoudness = 0.125893f;  // -18 dBFS
constexpr float kSoundFontHighestPeak = 0.501187f;     // -6 dBFS
constexpr float kSoundFontMostBoost = 3.981072f;       // +12 dB
constexpr float kSoundFontLeastGain = 0.01f;           // -40 dB
float SoundFontLevelGain(const sf2::Program* program)
{
  if (program == nullptr) return 1.0f;
  constexpr float kDefaultTone = static_cast<float>(soundfont::kDefaultLevel * soundfont::kDefaultLevel) / (127.0f * 127.0f);
  constexpr float kPath = kSamplerVoiceGain * kOutputGain * kDefaultTone;
  const float loudness = program->LevelRms() * kPath;
  const float peak = program->LevelPeak() * kPath;
  float gain = kSoundFontMostBoost;
  if (loudness > 0.0f) gain = (std::min)(gain, kSoundFontTargetLoudness / loudness);
  if (peak > 0.0f) gain = (std::min)(gain, kSoundFontHighestPeak / peak);
  return (std::max)(gain, kSoundFontLeastGain);
}

// The voices of the track the runtime renders (RenderSamplerVoicesNoLock), in float; a SoundFont track's
// voices add themselves in integers into the same block first (GCC reads a union's other member as the
// same bytes): one block of internal RAM, not two.
union VoiceMixBlock {
  std::array<float, kAmyFramesPerBlock> samples;
  std::array<std::int32_t, kAmyFramesPerBlock> sums;
};
VoiceMixBlock g_voiceMixBlock{};

// A SoundFont track's voices for `frames` frames into g_voiceMixBlock's samples (zeroed): a voice at full
// level spans the int16 range, the level the sampler plays that sample at.
void RenderSoundFontVoicesNoLock(EngineState& engine, std::size_t frames)
{
  const std::size_t sounding = engine.soundFont ? engine.soundFont->track.SoundingVoices() : 0;
  if (sounding == 0) return;
  const std::int64_t begin = VoiceClockMicros();
  // Zero floats are zero integers: the sums start from the block as it was cleared.
  std::int32_t* sum = g_voiceMixBlock.sums.data();
  engine.soundFont->track.Render(sum, frames);
  // The patch's level evened out with the rest: one gain, the same multiply, each sum to its float in place.
  const float toMix = kSamplerVoiceGain / 32768.0f * engine.soundFont->levelGain;
  float* voices = g_voiceMixBlock.samples.data();
  for (std::size_t frame = 0; frame < frames; ++frame) voices[frame] = static_cast<float>(sum[frame]) * toMix;
  LearnOwnVoiceCostNoLock(static_cast<std::size_t>(&engine - g_engines.data()), VoiceClockMicros() - begin, sounding, frames);
}

// A vocal track's voices for `frames` frames into `voices` (zeroed), a block at a time, timed for the
// budget.
void RenderVocalVoicesNoLock(EngineState& engine, float* voices, std::size_t frames)
{
  const std::size_t sounding = engine.vocal ? engine.vocal->SoundingVoices() : 0;
  if (sounding == 0) return;
  const std::int64_t begin = VoiceClockMicros();
  engine.vocal->Render(voices, frames);
  LearnOwnVoiceCostNoLock(static_cast<std::size_t>(&engine - g_engines.data()), VoiceClockMicros() - begin, sounding, frames);
}

// A sampler, chop, MACRO, SoundFont or vocal track's voices for `frames` frames (at most a block), at the
// track's level, which moves toward `target` frame by frame (in g_voiceMixBlock).
__attribute__((noinline)) const float* RenderSamplerVoicesNoLock(EngineState& engine, TrackMixState& trackMix, float target, std::size_t frames)
{
  float* voices = g_voiceMixBlock.samples.data();
  std::fill_n(voices, frames, 0.0f);
  if (engine.kind == SynthEngineKind::SoundFont)
  {
    RenderSoundFontVoicesNoLock(engine, frames);
  }
  else if (engine.kind == SynthEngineKind::Plaits)
  {
    RenderPlaitsVoicesNoLock(engine, voices, frames);
  }
  else if (engine.kind == SynthEngineKind::Vocal)
  {
    RenderVocalVoicesNoLock(engine, voices, frames);
  }
  else
  {
    // The sampler's voices; a chop's are the same voices playing slices.
    const bool chop = engine.kind == SynthEngineKind::Chop;
    for (SamplerVoice& voice : engine.samplerVoices)
    {
      if (!voice.active) continue;
      if (chop) RenderChopVoiceBlock(engine.sampler, voice, voices, frames);
      else RenderSamplerVoiceBlock(engine.sampler, voice, voices, frames);
    }
  }
  for (std::size_t frame = 0; frame < frames; ++frame)
  {
    if (trackMix.samplerGain != target) trackMix.samplerGain = ApproachGain(trackMix.samplerGain, target, kTrackGainStepPerFrame);
    voices[frame] *= trackMix.samplerGain;
  }
  return voices;
}

// The pan of a track the runtime mixes itself (a sampler) over the next `frames`: from where it was
// towards its target.
std::pair<float, float> StepSamplerPanNoLock(TrackMixState& trackMix, std::size_t frames)
{
  const float from = trackMix.samplerPan;
  trackMix.samplerPan = ApproachGain(from, trackMix.pan, kPanStepPerFrame * static_cast<float>(frames));
  return {from, trackMix.samplerPan};
}

// Adds a track's signal to the stereo mix at its pan, the pan moving from `panFrom` to `panTo` across
// the frames; `right` is `left` for a mono signal (a stereo one is balanced). A centred track adds as
// it is.
SYNTH_FX_HOT void AddPannedNoLock(StereoMix mix, const float* left, const float* right, std::size_t frames, float panFrom, float panTo)
{
  if (panFrom == 0.5f && panTo == 0.5f)
  {
    for (std::size_t frame = 0; frame < frames; ++frame)
    {
      mix.left[frame] += left[frame];
      mix.right[frame] += right[frame];
    }
    return;
  }
  const PanGains from = PanGainsFor(panFrom);
  const PanGains to = PanGainsFor(panTo);
  float leftGain = from.left, rightGain = from.right;
  const float inverse = frames == kAmyFramesPerBlock ? 1.0f / static_cast<float>(kAmyFramesPerBlock) : 1.0f / static_cast<float>(frames);
  const float leftStep = (to.left - from.left) * inverse;
  const float rightStep = (to.right - from.right) * inverse;
  for (std::size_t frame = 0; frame < frames; ++frame)
  {
    mix.left[frame] += left[frame] * leftGain;
    mix.right[frame] += right[frame] * rightGain;
    leftGain += leftStep;
    rightGain += rightStep;
  }
}

// A sampler track without effects: its voices straight into the stereo mix, at its pan.
void RenderSamplerTrackNoLock(EngineState& engine, TrackMixState& trackMix, float target, StereoMix out, std::size_t frames)
{
  const float* voices = RenderSamplerVoicesNoLock(engine, trackMix, target, frames);
  const auto pan = StepSamplerPanNoLock(trackMix, frames);
  AddPannedNoLock(out, voices, voices, frames, pan.first, pan.second);
}

void ResetEngineNoLock(EngineState& engine, std::size_t engineIndex, SynthEngineKind kind)
{
  if (engine.configured && UsesAmy(engine.kind))
  {
    ReleaseAllAmyNotesNoLock(engine);
    amy_event release = amy_default_event();
    release.synth = static_cast<std::uint8_t>(engine.synthId);
    release.num_voices = 0;
    amy_add_event(&release);
  }
  // A SoundFont track's patches go back to the UI thread (CollectSoundFontPrograms).
  if (engine.soundFont)
  {
    LetGoOfProgramNoLock(engine.soundFont->program);
    LetGoOfProgramNoLock(engine.soundFont->next);
  }
  // A vocal track's pack too (its singer's voices go with the track below: they point into it).
  if (engine.vocal)
  {
    vocal::PackRef pack = engine.vocal->SetPack(nullptr);
    LetGoOfPackNoLock(pack);
  }

  engine = EngineState{};
  engine.kind = kind;
  engine.configured = kind != SynthEngineKind::None;
  engine.synthId = static_cast<int>(engineIndex) + 1;
  engine.patchNumber = DefaultPatchFor(kind);
  UpdateSamplerFilter(engine.sampler);
  // A new kind's voices cost what they cost: learnt again.
  g_ownVoiceMicros[engineIndex] = 0.0f;
  if (kind == SynthEngineKind::SoundFont)
  {
    engine.soundFont.reset(new (std::nothrow) SoundFontState());
    if (engine.soundFont) engine.soundFont->track.SetTone(soundfont::MakeTone(engine.soundFont->tone));
    else std::printf("Groove: no memory for the SoundFont voices of track %u\n", static_cast<unsigned>(engineIndex + 1));
  }
  // A MACRO track's voices: their memory (PSRAM) and every model set up, here on the render thread as
  // part of this heavy event; fewer voices, or none and a silent track, when memory is short. The old
  // state's went back to the heap above.
  if (kind == SynthEngineKind::Plaits) engine.plaits = PlaitsTrack::Create();
  const std::size_t plaitsVoices = engine.plaits ? engine.plaits->VoiceCount() : 0;
  g_plaitsVoiceCount[engineIndex].store(kind != SynthEngineKind::Plaits ? std::int8_t{0}
                                        : plaitsVoices == 0 ? std::int8_t{-1}
                                                            : static_cast<std::int8_t>(plaitsVoices),
                                        std::memory_order_relaxed);
  // Its voices are read for every frame: internal RAM (a block this small stays there). Without the
  // memory the track is silent; its pack and parameters follow (VocalSynthEngine::OnRuntimeSynced).
  if (kind == SynthEngineKind::Vocal)
  {
    engine.vocal.reset(new (std::nothrow) vocal::Track());
    if (!engine.vocal) std::printf("Groove: no memory for the vocal voices of track %u\n", static_cast<unsigned>(engineIndex + 1));
  }
  const bool budgeted = engine.soundFont != nullptr || plaitsVoices != 0 || engine.vocal != nullptr;
  g_ownVoiceKind[engineIndex].store(budgeted ? static_cast<std::uint8_t>(kind) : std::uint8_t{0}, std::memory_order_relaxed);
  if (kind == SynthEngineKind::Chop)
  {
    // The engine's own first preset (every value follows from it, ShouldSyncParameterOnPresetLoad).
    const ChopPoints points = ChopEvenPoints(0, kChopPositionMax, kChopSliceCount);
    for (std::size_t slice = 0; slice < kChopSliceCount; ++slice)
    {
      engine.chop.slices[slice].start = static_cast<std::uint16_t>(points[ChopPointIndex(slice, false)]);
      engine.chop.slices[slice].end = static_cast<std::uint16_t>(points[ChopPointIndex(slice, true)]);
    }
  }
  RebuildAmyOscTrackMapNoLock();
}

bool MasterFxNeutral(const std::array<int, fx::kMasterParamCount>& master)
{
  return master[static_cast<std::size_t>(fx::MasterParam::EqLow)] == fx::kFilterCenter &&
         master[static_cast<std::size_t>(fx::MasterParam::EqHigh)] == fx::kFilterCenter &&
         master[static_cast<std::size_t>(fx::MasterParam::Compressor)] == 0 &&
         master[static_cast<std::size_t>(fx::MasterParam::Tape)] == 0;
}

int MasterFxValue(fx::MasterParam param)
{
  return g_fx.master[static_cast<std::size_t>(param)];
}

// The track's settings ask for effects (sends count even before their bus exists).
bool TrackFxRequested(std::size_t track)
{
  const TrackFxParams& params = g_fx.tracks[track];
  return !fx::dsp::IsNeutral(params.inserts) || params.delaySend > 0 || params.reverbSend > 0;
}

// Back to the defaults; the engine re-sends every non-default value right after.
void ResetTrackFxNoLock(std::size_t track, int chorus)
{
  g_fx.tracks[track] = TrackFxParams{};
  g_fx.tracks[track].inserts.chorus = std::clamp(chorus, 0, 3);
  g_fx.dirty = true;
}

void SetTrackFxParameterNoLock(std::size_t track, std::string_view id, int value)
{
  TrackFxParams& params = g_fx.tracks[track];
  const int clamped = std::clamp(value, 0, 127);
  if (id == "fx.drive") params.inserts.drive = clamped;
  else if (id == "fx.crush") params.inserts.crush = clamped;
  else if (id == "fx.filter") params.inserts.filter = clamped;
  else if (id == "fx.resonance") params.inserts.resonance = clamped;
  else if (id == "fx.chorus") params.inserts.chorus = std::clamp(value, 0, 3);
  else if (id == "fx.delay") params.delaySend = clamped;
  else if (id == "fx.reverb") params.reverbSend = clamped;
  else return;
  g_fx.dirty = true;
}

// Allocates what the current settings need (render thread, only when settings changed). A bus
// whose memory is missing stays silent and reports itself unavailable; the next settings change
// tries again.
// SuspendEffects calls not yet resumed (render lock).
int g_fxSuspended = 0;

// The effects run per sample and stay in internal RAM. They can do without their memory, the small
// plain allocations elsewhere cannot: no piece of it below this much internal RAM free (the device's
// nothrow new keeps the same floor for blocks of 4 KB and more; the choruses and buses are 1 KB each
// and took the heap down to 4 KB on the board, 2026-11-03).
bool FxRoom(std::size_t bytes)
{
  return memory::FastFree() >= bytes + 20 * 1024;
}

void UpdateFxNoLock()
{
  if (g_fxSuspended > 0) return;
  // A slower tempo can ask for a delay time only the long line holds.
  const float tempo = g_fxTempo.load(std::memory_order_relaxed);
  if (tempo != g_fx.memoryTempo)
  {
    g_fx.memoryTempo = tempo;
    g_fx.dirty = true;
  }
  if (!g_fx.dirty)
  {
    return;
  }
  g_fx.dirty = false;

  bool anyTrack = false;
  bool delaySends = false;
  bool reverbSends = false;
  for (std::size_t track = 0; track < g_fx.tracks.size(); ++track)
  {
    anyTrack = anyTrack || TrackFxRequested(track);
    delaySends = delaySends || g_fx.tracks[track].delaySend > 0;
    reverbSends = reverbSends || g_fx.tracks[track].reverbSend > 0;
  }
  const bool delayWanted = delaySends && MasterFxValue(fx::MasterParam::DelayLevel) > 0;
  const bool reverbWanted = reverbSends && MasterFxValue(fx::MasterParam::ReverbLevel) > 0;
  if (!g_fx.core)
  {
    if (!anyTrack && MasterFxNeutral(g_fx.master))
    {
      return;
    }
    if (FxRoom(sizeof(FxCore))) g_fx.core.reset(new (std::nothrow) FxCore());
    if (!g_fx.core)
    {
      // Without the core no effect can run: the tracks stay on AMY's mix, the buses silent.
      g_fxBusFailed[fx::kBusDelay].store(delayWanted, std::memory_order_relaxed);
      g_fxBusFailed[fx::kBusReverb].store(reverbWanted, std::memory_order_relaxed);
      return;
    }
  }

  FxCore& core = *g_fx.core;
  if (delayWanted)
  {
    // The long line only when the delay time needs it: it costs twice the memory.
    const bool longLine = fx::dsp::DelaySeconds(MasterFxValue(fx::MasterParam::DelayTime), g_fxTempo.load(std::memory_order_relaxed)) >
                          static_cast<float>(fx::dsp::kDelayLineFrames - 8) / fx::dsp::kBusRate;
    if (!core.buses.DelayAllocated() || longLine) g_fxBusFailed[fx::kBusDelay].store(!core.buses.AllocateDelay(longLine), std::memory_order_relaxed);
  }
  if (reverbWanted && !core.buses.ReverbAllocated())
  {
    g_fxBusFailed[fx::kBusReverb].store(!core.buses.AllocateReverb(), std::memory_order_relaxed);
  }
  for (std::size_t track = 0; track < g_fx.tracks.size(); ++track)
  {
    if (g_fx.tracks[track].inserts.chorus > 0 && (core.inserts[track].HasChorus() || FxRoom(fx::dsp::TrackInserts::kChorusMemoryBytes)))
    {
      (void)core.inserts[track].AllocateChorus();  // Without its line the chorus stays bypassed.
    }
    // Every track with effects renders into its bus; without the memory an AMY track still gets its
    // sends (from AMY's mix), only its inserts are lost.
    const EngineState& engine = g_engines[track];
    const bool needsBus = engine.configured && (UsesAmy(engine.kind) || RendersOwnVoices(engine.kind)) &&
                          TrackFxRequested(track);
    if (needsBus && !g_fx.bus[track] && FxRoom(kAmyFramesPerBlock * sizeof(float)))
    {
      g_fx.bus[track].reset(new (std::nothrow) float[kAmyFramesPerBlock]);
    }
  }
}

// A track goes through its effects while its settings ask for them or its inserts and sends are
// still fading out, through its bus; an AMY track without a bus keeps only its sends, fed from
// AMY's mix.
void UpdateTrackRoutingNoLock()
{
  if (!g_fx.core)
  {
    g_fx.routed.fill(false);
    g_fx.insertRouted.fill(false);
    return;
  }
  const FxCore& core = *g_fx.core;
  for (std::size_t track = 0; track < g_engines.size(); ++track)
  {
    const EngineState& engine = g_engines[track];
    const TrackFxParams& params = g_fx.tracks[track];
    const bool insertsWanted = !fx::dsp::IsNeutral(params.inserts) || !core.inserts[track].Settled();
    const bool sendsWanted = (params.delaySend > 0 && core.buses.DelayAllocated()) || core.delayGain[track] != 0.0f ||
                             (params.reverbSend > 0 && core.buses.ReverbAllocated()) || core.reverbGain[track] != 0.0f;
    const bool hasBus = g_fx.bus[track] != nullptr;
    bool inserts = false;
    bool sends = false;
    if (engine.configured && RendersOwnVoices(engine.kind))
    {
      inserts = hasBus && (insertsWanted || sendsWanted);
    }
    else if (engine.configured && UsesAmy(engine.kind))
    {
      inserts = hasBus && (insertsWanted || sendsWanted);
      sends = !inserts && sendsWanted;
    }
    g_fx.insertRouted[track] = inserts;
    g_fx.routed[track] = inserts || sends;
  }
}

bool FxFloatPathWantedNoLock()
{
  if (!g_fx.core)
  {
    return false;
  }
  const FxCore& core = *g_fx.core;
  return std::any_of(g_fx.routed.begin(), g_fx.routed.end(), [](bool routed) { return routed; }) ||
         !MasterFxNeutral(g_fx.master) || !core.master.Bypassed() ||
         (core.buses.DelayAllocated() && !core.buses.DelayIdle()) || (core.buses.ReverbAllocated() && !core.buses.ReverbIdle());
}

float DelaySendTarget(std::size_t track)
{
  return g_fx.core->buses.DelayAllocated() ? fx::dsp::KnobGain(g_fx.tracks[track].delaySend) : 0.0f;
}

float ReverbSendTarget(std::size_t track)
{
  return g_fx.core->buses.ReverbAllocated() ? fx::dsp::KnobGain(g_fx.tracks[track].reverbSend) : 0.0f;
}

// Runs a routed track's samples (mono, `samples` is overwritten) through its inserts and adds them to
// the stereo mix at the track's pan (from `panFrom` to `panTo` across the frames) and, post-fader (the
// track gain is already in the samples) and mono, to the sends. A running chorus makes the track
// stereo: its left tap in `samples`, its right one in FxCore::wide; the sends take their mean, which
// is the mono chorus of before.
SYNTH_FX_HOT void MixRoutedTrackNoLock(std::size_t track, float* samples, StereoMix mix, float* delaySend, float* reverbSend, std::size_t frames,
                                       float panFrom, float panTo)
{
  ProfileScope scope(ProfileStage::Inserts);
  FxCore& core = *g_fx.core;
  float* right = core.wide.data();
  const bool wide = core.inserts[track].Process(samples, right, frames, g_fx.tracks[track].inserts);
  AddPannedNoLock(mix, samples, wide ? right : samples, frames, panFrom, panTo);
  const float delayFrom = core.delayGain[track];
  const float delayTo = DelaySendTarget(track);
  const float reverbFrom = core.reverbGain[track];
  const float reverbTo = ReverbSendTarget(track);
  core.delayGain[track] = delayTo;
  core.reverbGain[track] = reverbTo;
  if (delayFrom == 0.0f && delayTo == 0.0f && reverbFrom == 0.0f && reverbTo == 0.0f)
  {
    return;
  }
  if (wide)
  {
    for (std::size_t index = 0; index < frames; ++index) samples[index] = 0.5f * (samples[index] + right[index]);
  }
  if (delayFrom == delayTo && reverbFrom == reverbTo)
  {
    for (std::size_t index = 0; index < frames; ++index)
    {
      const float sample = samples[index];
      delaySend[index] += sample * delayTo;
      reverbSend[index] += sample * reverbTo;
    }
    return;
  }
  const float inverse = frames == kAmyFramesPerBlock ? 1.0f / static_cast<float>(kAmyFramesPerBlock) : 1.0f / static_cast<float>(frames);
  const float delayStep = (delayTo - delayFrom) * inverse;
  const float reverbStep = (reverbTo - reverbFrom) * inverse;
  float delayGain = delayFrom, reverbGain = reverbFrom;
  for (std::size_t index = 0; index < frames; ++index)
  {
    const float sample = samples[index];
    delayGain += delayStep;
    reverbGain += reverbStep;
    delaySend[index] += sample * delayGain;
    reverbSend[index] += sample * reverbGain;
  }
}

// The queue's bound: a note that would wait behind this many events is too late to play (counted as
// a note not heard). Everything else is kept, note-offs too, so nothing that sounds is left on.
constexpr std::size_t kMaxPendingEvents = 384;
std::atomic<std::uint32_t> g_droppedNoteOns{0};

void QueuePendingEvent(PendingEvent event)
{
  std::lock_guard<std::mutex> lock(g_pendingEventMutex);
  if (event.type == PendingEventType::NoteOn && g_pendingEvents.size() >= kMaxPendingEvents)
  {
    g_droppedNoteOns.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  g_pendingEvents.push_back(std::move(event));
    g_pendingEventCount.store(static_cast<std::uint32_t>(g_pendingEvents.size()), std::memory_order_relaxed);
}

void ApplyPendingEvent(const PendingEvent& event)
{
  // The master bus belongs to no track (kGlobalEventIndex).
  if (event.type == PendingEventType::SetMasterFx)
  {
    if (event.note < fx::kMasterParamCount)
    {
      g_fx.master[event.note] = event.value;
      g_fx.dirty = true;
    }
    return;
  }
  if (event.engineIndex >= g_engines.size())
  {
    return;
  }

  EngineState& engine = g_engines[event.engineIndex];
  switch (event.type)
  {
    case PendingEventType::EnsureEngine:
      if (!engine.configured || engine.kind != event.kind)
      {
        const bool kindChanged = engine.kind != event.kind;
        ResetEngineNoLock(engine, event.engineIndex, event.kind);
        if (UsesAmy(event.kind))
        {
          ConfigureAmySynthNoLock(engine);
        }
        if (kindChanged)
        {
          ResetTrackFxNoLock(event.engineIndex, 0);
          if (g_fx.core)
          {
            // New voices: the old engine's insert state and send ramps must not leak into them.
            g_fx.core->inserts[event.engineIndex].Reset();
            g_fx.core->delayGain[event.engineIndex] = 0.0f;
            g_fx.core->reverbGain[event.engineIndex] = 0.0f;
          }
        }
      }
      break;
    case PendingEventType::SetPreset:
      if (!engine.configured)
      {
        return;
      }

      if (engine.kind == SynthEngineKind::Dx7)
      {
        if (engine.noteOffset != 0)
        {
          ReleaseAllAmyNotesNoLock(engine);
          engine.noteOffset = 0;
        }
        if (const Dx7FactoryPresetDefinition* preset = FindDx7FactoryPreset(event.text))
        {
          LoadDx7FactoryPresetNoLock(engine, *preset);
        }
        else
        {
          engine.patchNumber = MapDx7Preset(event.text);
          ConfigureAmySynthNoLock(engine);
        }
        std::copy_n(factory::kDx7[engine.patchNumber - 128], engine.dx7.size(), engine.dx7.begin());
        engine.noteOffset = factory::Dx7Value(engine.dx7.data(), "global.transpose");
      }
      else if (engine.kind == SynthEngineKind::Juno)
      {
        if (engine.noteOffset != 0)
        {
          ReleaseAllAmyNotesNoLock(engine);
          engine.noteOffset = 0;
        }
        engine.patchNumber = MapJunoPreset(event.text);
        std::copy_n(factory::kJuno[engine.patchNumber], engine.juno.size(), engine.juno.begin());
        ConfigureAmySynthNoLock(engine);
      }
      else if (engine.kind == SynthEngineKind::Wave)
      {
        // The preset's values are here (WaveParameters.h); what was edited since comes as parameters.
        const wave::FactoryPreset* preset = wave::FindFactoryPreset(event.text);
        engine.wave = preset != nullptr ? preset->values : wave::Make({});
        engine.waveLevelDb = preset != nullptr ? preset->levelDb : 0;
        ConfigureAmySynthNoLock(engine);
      }
      else if (engine.kind == SynthEngineKind::Drums && event.text == "drums.808")
      {
        engine.drumLevels.fill(100);
        engine.drumMaster = 100;
        ConfigureAmySynthNoLock(engine);
      }
      // Every preset starts from neutral effects, except the Juno chorus stored in the patch.
      ResetTrackFxNoLock(event.engineIndex, engine.kind == SynthEngineKind::Juno ?
          factory::JunoValue(factory::kJuno[std::clamp(engine.patchNumber, 0, 127)], "fx.chorus") : 0);
      break;
    case PendingEventType::SetParameter:
      if (fx::IsTrackParameter(event.text))
      {
        // Track effects belong to the track, not to the engine state (wiped on engine switches).
        SetTrackFxParameterNoLock(event.engineIndex, event.text, event.value);
        break;
      }
      switch (engine.kind)
      {
        case SynthEngineKind::Dx7:
          ApplyDx7ParameterNoLock(engine, event.text, event.value);
          break;
        case SynthEngineKind::Juno:
          ApplyJunoParameterNoLock(engine, event.text, event.value);
          break;
        case SynthEngineKind::Wave:
          ApplyWaveParameterNoLock(engine, event.text, event.value);
          break;
        case SynthEngineKind::Drums:
          if (event.text == "master.level")
          {
            engine.drumMaster = std::clamp(event.value, 0, 127);
            auto update = SynthEvent(engine, 0);
            update.amp_coefs[amy_embed::COEF_CONST] = 5.0f * Normalize(engine.drumMaster, 0, 127);
            amy_add_event(&update);
          }
          else
          {
            const auto parameter = std::find(kDrumParameterIds.begin(), kDrumParameterIds.end(), event.text);
            if (parameter != kDrumParameterIds.end()) engine.drumLevels[parameter - kDrumParameterIds.begin()] = std::clamp(event.value, 0, 127);
          }
          break;
        case SynthEngineKind::Sampler:
          if (event.text == "sample.start") engine.sampler.sampleStart = event.value;
          else if (event.text == "sample.end") engine.sampler.sampleEnd = event.value;
          else if (event.text == "sample.loop") engine.sampler.sampleLoop = event.value;
          else if (event.text == "sample.tune") engine.sampler.sampleTune = event.value;
          else if (event.text == "sample.root") engine.sampler.sampleRoot = event.value;
          else if (event.text == "sample.gain") engine.sampler.sampleGain = event.value;
          else if (event.text == "env.attack") engine.sampler.attack = event.value;
          else if (event.text == "env.release") engine.sampler.release = event.value;
          else if (event.text == "filter.cutoff") { engine.sampler.cutoff = event.value; UpdateSamplerFilter(engine.sampler); }
          else if (event.text == "filter.resonance") { engine.sampler.resonance = event.value; UpdateSamplerFilter(engine.sampler); }
          else if (event.text == "amp.level") engine.sampler.level = event.value;
          ++engine.sampler.revision;
          break;
        case SynthEngineKind::Chop:
        {
          // A slice's value applies from its next start: a slice is short, and one playing keeps the
          // shape it started with. Read without allocating (string views of the event's text).
          std::size_t slice = 0;
          ChopField field = ChopField::Start;
          if (ParseChopParameterId(event.text, slice, field))
          {
            ChopSliceParams& shape = engine.chop.slices[slice];
            switch (field)
            {
              case ChopField::Start: shape.start = static_cast<std::uint16_t>(std::clamp(event.value, 0, kChopPositionMax)); break;
              case ChopField::End: shape.end = static_cast<std::uint16_t>(std::clamp(event.value, 0, kChopPositionMax)); break;
              case ChopField::Fade: shape.fade = static_cast<std::uint8_t>(std::clamp(event.value, 0, 127)); break;
              case ChopField::Cutoff: shape.cutoff = static_cast<std::uint8_t>(std::clamp(event.value, 0, kChopCutoffOpen)); break;
              case ChopField::Mute: shape.mute = static_cast<std::uint8_t>(std::clamp(event.value, 0, kChopMuteGroups)); break;
            }
          }
          else if (event.text == kChopSlicesId) engine.chop.sliceCount = static_cast<std::uint8_t>(event.value != 0 ? kChopSliceCount : kChopFewSlices);
          else if (event.text == kChopVoicesId) engine.chop.voices = static_cast<std::uint8_t>(std::clamp(event.value, 1, kChopMaxVoices));
          else if (event.text == kChopGainId) engine.sampler.sampleGain = std::clamp(event.value, 0, 127);
          break;
        }
        case SynthEngineKind::SoundFont:
          // For the notes that start from now on.
          if (engine.soundFont && soundfont::SetToneValue(engine.soundFont->tone, event.text, event.value))
            engine.soundFont->track.SetTone(soundfont::MakeTone(engine.soundFont->tone));
          break;
        case SynthEngineKind::Vocal:
          if (engine.vocal) (void)engine.vocal->SetParameter(event.text, event.value);
          break;
        case SynthEngineKind::Plaits:
          // From its next block of 12 frames, sounding voices included.
          if (engine.plaits) engine.plaits->SetParameter(event.text, event.value);
          break;
        case SynthEngineKind::None:
        default:
          break;
      }
      break;
    case PendingEventType::SetSoundFontProgram:
      // A patch on its way to a track that is no SoundFont track any more is dropped. The voices fade
      // out first (they read the old patch's samples); the new one takes over when they have. The
      // patch the track plays, or already waits for, again (its engine synced for another reason)
      // changes nothing: its notes go on.
      if (engine.kind == SynthEngineKind::SoundFont && engine.soundFont &&
          event.program != (engine.soundFont->swapPending ? engine.soundFont->next : engine.soundFont->program))
      {
        SoundFontState& state = *engine.soundFont;
        // One that waited for the voices to fade is not wanted any more.
        LetGoOfProgramNoLock(state.next);
        state.next = event.program;
        state.nextLevelGain = event.gain;
        state.swapPending = true;
        state.track.Silence();
        SwapSoundFontProgramNoLock(state, g_outputHeld.load(std::memory_order_acquire));
      }
      break;
    case PendingEventType::SetVocalPack:
      // A pack on its way to a track that is no vocal track any more is dropped.
      if (engine.kind == SynthEngineKind::Vocal && engine.vocal)
      {
        vocal::PackRef before = engine.vocal->SetPack(event.pack);
        LetGoOfPackNoLock(before);
      }
      break;
    case PendingEventType::SetSamplerFrames:
      engine.sampler.sampleFrames = event.frames;
      engine.sampler.sampleRate = event.sampleRate == 0 ? kSampleRate : event.sampleRate;
      ++engine.sampler.revision;
      for (SamplerVoice& voice : engine.samplerVoices)
      {
        voice = SamplerVoice{};
      }
      // Sampler cleanup can arrive after a track switches to AMY and plays a
      // note. Only sampler voices are reset here; keep AMY's release tracking.
      break;
    case PendingEventType::NoteOn:
      if (!engine.configured || engine.kind == SynthEngineKind::None)
      {
        return;
      }
      // A vocal track's word keys sound nothing: they say which word the notes of their instant sing
      // (the key's velocity is the word), and pass a mute (a muted singer still follows its words).
      if (engine.kind == SynthEngineKind::Vocal && vocal::IsWordKey(event.note))
      {
        if (engine.vocal && event.velocity != 0) engine.vocal->WordKey(event.note, event.velocity);
        return;
      }
      // A muted track drops new notes. Velocity-0 note-ons act as releases, so they still pass.
      if (g_trackMix[event.engineIndex].muted && event.velocity != 0)
      {
        return;
      }

      if (UsesAmy(engine.kind))
      {
        EnsureAmyInitialized();
        float velocity = std::clamp(static_cast<float>(event.velocity) / 127.0f, 0.0f, 1.0f);
        if (engine.kind == SynthEngineKind::Drums)
        {
          const auto drum = std::find(kDrumNotes.begin(), kDrumNotes.end(), event.note);
          if (drum == kDrumNotes.end() || event.velocity == 0) return;
          velocity *= Normalize(engine.drumLevels[drum - kDrumNotes.begin()], 0, 127);
          if (velocity == 0) return;
          if (event.note == 42 && engine.activeNotes[46])
          {
            SendAmyNoteEventNoLock(engine, 46, 0.0f);
            engine.activeNotes[46] = false;
          }
        }
        if (engine.activeNotes[event.note])
        {
          SendAmyNoteEventNoLock(engine, event.note, 0.0f);
        }
        const float meterLevel = velocity;
        if (engine.kind == SynthEngineKind::Dx7)
        {
          velocity = (std::min)(velocity, kDx7MaxAmyVelocity);
        }
        SendAmyNoteEventNoLock(engine, event.note, velocity);
        engine.activeNotes[event.note] = true;
        BumpTrackActivityNoLock(event.engineIndex, meterLevel);
        return;
      }

      if (engine.kind == SynthEngineKind::Plaits)
      {
        if (!engine.plaits) return;
        if (event.velocity == 0)
        {
          engine.plaits->NoteOff(event.note);
          return;
        }
        const float velocity = std::clamp(static_cast<float>(event.velocity) / 127.0f, 0.0f, 1.0f);
        const PlaitsTrack::Taken taken = engine.plaits->NoteOn(event.note, velocity);
        if (taken == PlaitsTrack::Taken::NoVoice) return;
        // Every voice of the track held a note: this one took the oldest's.
        if (taken == PlaitsTrack::Taken::Held) g_lostStolen.fetch_add(1, std::memory_order_relaxed);
        BumpTrackActivityNoLock(event.engineIndex, velocity);
        return;
      }

      if (engine.kind == SynthEngineKind::Vocal)
      {
        if (!engine.vocal) return;
        if (event.velocity == 0)
        {
          engine.vocal->NoteOff(event.note);
          return;
        }
        const float velocity = std::clamp(static_cast<float>(event.velocity) / 127.0f, 0.0f, 1.0f);
        const std::uint32_t stolen = engine.vocal->StolenHeld();
        engine.vocal->NoteOn(event.note, velocity);
        // Every voice of the track held a note: this one took the oldest's.
        g_lostStolen.fetch_add(engine.vocal->StolenHeld() - stolen, std::memory_order_relaxed);
        BumpTrackActivityNoLock(event.engineIndex, velocity);
        return;
      }

      if (engine.kind == SynthEngineKind::SoundFont)
      {
        if (!engine.soundFont) return;
        sf2::Track& track = engine.soundFont->track;
        if (event.velocity == 0)
        {
          track.NoteOff(event.note);
          return;
        }
        // While the next patch waits for the voices to fade, the track's events wait in the queue
        // (DrainPendingEvents): this is not reached. Were it, the note is not heard.
        if (engine.soundFont->swapPending)
        {
          g_lostUnheard.fetch_add(1, std::memory_order_relaxed);
          return;
        }
        const std::uint32_t stolen = track.StolenHeld();
        track.NoteOn(event.note, event.velocity);
        // Every voice of the track held a note: this one took the oldest's.
        g_lostStolen.fetch_add(track.StolenHeld() - stolen, std::memory_order_relaxed);
        BumpTrackActivityNoLock(event.engineIndex, std::clamp(static_cast<float>(event.velocity) / 127.0f, 0.0f, 1.0f));
        return;
      }

      if (engine.kind == SynthEngineKind::Chop)
      {
        // A note that is no slice in play (a pattern from another engine) plays nothing.
        const int slice = ChopNoteSlice(event.note);
        if (event.velocity == 0)
        {
          ReleaseChopNoteNoLock(engine, event.note);
          return;
        }
        const bool whole = event.note == kChopWholeFileNote;
        if ((!whole && (slice < 0 || slice >= engine.chop.sliceCount)) || !SamplerHasSample(engine.sampler)) return;
        StartChopVoiceNoLock(event.engineIndex, engine, event.note, event.velocity);
        return;
      }

      {
        if (!SamplerHasSample(engine.sampler)) return;
        ReleaseSamplerNoteNoLock(engine, event.note);
        SamplerVoice& voice = AllocateSamplerVoice(engine);
        voice.note = event.note;
        voice.velocity = std::clamp(static_cast<float>(event.velocity) / 127.0f, 0.0f, 1.0f);
        voice.sampleCursor = static_cast<std::uint64_t>(SamplerStartFrame(engine.sampler)) << 32;
        BumpTrackActivityNoLock(event.engineIndex, voice.velocity);
      }
      break;
    case PendingEventType::NoteOff:
      if (engine.kind == SynthEngineKind::Drums) return;
      if (UsesAmy(engine.kind))
      {
        SendAmyNoteEventNoLock(engine, event.note, 0.0f);
        engine.activeNotes[event.note] = false;
        return;
      }

      if (engine.kind == SynthEngineKind::SoundFont)
      {
        if (engine.soundFont) engine.soundFont->track.NoteOff(event.note);
        return;
      }
      if (engine.kind == SynthEngineKind::Plaits)
      {
        if (engine.plaits) engine.plaits->NoteOff(event.note);
        return;
      }
      if (engine.kind == SynthEngineKind::Vocal)
      {
        if (engine.vocal) engine.vocal->NoteOff(event.note);
        return;
      }
      if (engine.kind == SynthEngineKind::Chop)
      {
        ReleaseChopNoteNoLock(engine, event.note);
        break;
      }
      ReleaseSamplerNoteNoLock(engine, event.note);
      break;
    case PendingEventType::AllNotesOff:
      if (UsesAmy(engine.kind))
      {
        ReleaseAllAmyNotesNoLock(engine);
        return;
      }
      // A SoundFont track's notes are let go: each rings out as its patch says; a singer's too.
      if (engine.soundFont) engine.soundFont->track.AllNotesOff();
      if (engine.vocal)
      {
        engine.vocal->AllNotesOff();
        return;
      }
      if (engine.kind == SynthEngineKind::Plaits)
      {
        // Its keys go up: what rings rings out (the gate closes, a tail ends by itself), as AMY's do.
        if (engine.plaits) engine.plaits->AllNotesOff();
        return;
      }

      for (SamplerVoice& voice : engine.samplerVoices)
      {
        voice.releasing = true;
        // A stop does stop a chop slice, over a few milliseconds.
        if (engine.kind == SynthEngineKind::Chop) CutChopVoiceNoLock(voice);
      }
      break;
    case PendingEventType::SetTrackGain:
      // Applied by the ramps in StepAmyTrackGainsNoLock and the sampler mix loop.
      g_trackMix[event.engineIndex].gain = event.gain;
      break;
    case PendingEventType::SetTrackMuted:
      g_trackMix[event.engineIndex].muted = event.value != 0;
      break;
    case PendingEventType::SetTrackPan:
      // Applied by the ramps in StepAmyTrackGainsNoLock and the sampler mix.
      g_trackMix[event.engineIndex].pan = static_cast<float>(event.value) / static_cast<float>(kTrackPanRight);
      break;
    case PendingEventType::SetMasterFx:  // applied above
      break;
  }
}

std::int64_t EventClockMicros()
{
#if defined(ESP_PLATFORM)
  return esp_timer_get_time();
#else
  return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
#endif
}

// Per block the render thread applies events for at most this long; the rest, in order, the next block.
// A project loading queues its engines, presets and parameters at once, and applying them all in one
// block ran the output dry (the stress test, 2026-11-04); a note behind them is a block late instead.
// The board only: hosts have no output to run dry, and tests count on an event applying by the next
// block however slow the machine.
#if defined(ESP_PLATFORM)
constexpr std::int64_t kEventBlockMicros = 1500;
#else
constexpr std::int64_t kEventBlockMicros = std::numeric_limits<std::int64_t>::max();
#endif

// How far the output is ahead of the speaker (the device queues six blocks), from how long each block
// took to render: a heavy event goes only when the queue holds more than it takes, and a block that
// renders in less than its length wins back the difference. The board only: elsewhere every event goes.
constexpr float kOutputQueueMicros = 6.0f * 1000000.0f * static_cast<float>(kAmyFramesPerBlock) / static_cast<float>(kSampleRate);
constexpr float kHeavyEventMicros = 25000.0f;
float g_outputAheadMicros = 0.0f;
// Since when a heavy event has waited for the output to get ahead (render clock, 0 for none). While
// it waits the voice budget is smaller (kHeavyWaitBudgetShare), so the blocks render faster and the
// output gains the lead: an overloaded device never got it, the engine switch waited for good and
// every later note of its track queued behind it (the stress test's "worst", 2026-11-04). After
// kHeavyEventMaxWaitMicros it goes anyway: one late block rather than a track that never changes.
std::int64_t g_heavyWaitingSince = 0;
constexpr std::int64_t kHeavyEventMaxWaitMicros = 300000;
// A heavy event was applied in the render call in progress: that call's time says nothing about what a
// block costs besides the voices (g_overheadMicros).
bool g_heavyEventApplied = false;
// When the audio task last came back from a render call (render clock; 0 before the first), and how
// long it may take before the next call for that to say its write waited for room: the queue was full
// (the device's own test for a full queue).
std::int64_t g_renderEndMicros = 0;
constexpr std::int64_t kWriteWaitedMicros = 300;

bool HeavyEventFitsNoLock()
{
#if defined(ESP_PLATFORM)
  return g_outputAheadMicros >= kHeavyEventMicros ||
         (g_heavyWaitingSince != 0 && EventClockMicros() - g_heavyWaitingSince >= kHeavyEventMaxWaitMicros);
#else
  return true;
#endif
}

// An engine set up or a preset loaded: AMY builds every voice of it again, 18-22 ms on the board (the
// stress test, 2026-11-04), more than three blocks.
bool HeavyEvent(const PendingEvent& event)
{
  // A SoundFont patch arrives on its own (SetSoundFontProgram, read from the card by another thread),
  // a MACRO or a singer's preset is only its values: their presets build no voices here. (Setting a
  // MACRO track up is heavy: its voices' memory and every model, PlaitsTrack::Create.) Called under the
  // render lock: the kind is the track's as the events before this one left it.
  if (event.type == PendingEventType::SetPreset && event.engineIndex < g_engines.size() &&
      (g_engines[event.engineIndex].kind == SynthEngineKind::SoundFont || g_engines[event.engineIndex].kind == SynthEngineKind::Plaits ||
       g_engines[event.engineIndex].kind == SynthEngineKind::Vocal))
    return false;
  return event.type == PendingEventType::EnsureEngine || event.type == PendingEventType::SetPreset;
}

// Those that are there now, in order, one at a time (a deque of its own would allocate, even an empty
// one, and a failed allocation here ends the program), until `budgetMicros` is used up. True when some
// are left. Not `heavyAllowed`: a heavy event waits, and the later events of its engine with it (the
// others go on, in their order).
bool DrainPendingEvents(std::int64_t budgetMicros = std::numeric_limits<std::int64_t>::max(), bool heavyAllowed = true)
{
  // A patch that waited for its voices to fade when the output began to hold takes over now: while
  // it holds no block renders that could fade them, and the track's events (the next project's among
  // them) would wait until it ends.
  if (g_outputHeld.load(std::memory_order_acquire))
    for (auto& engine : g_engines)
      if (engine.soundFont && engine.soundFont->swapPending) SwapSoundFontProgramNoLock(*engine.soundFont, true);
  if (g_pendingEventCount.load(std::memory_order_relaxed) == 0)
  {
    // Nothing queued: nothing waits either.
    g_heavyWaitingSince = 0;
    return false;
  }
  std::size_t count = 0;
  {
    std::lock_guard<std::mutex> lock(g_pendingEventMutex);
    count = g_pendingEvents.size();
  }
  const std::int64_t start = EventClockMicros();
  std::uint32_t waiting = 0;  // engines whose events wait behind a heavy one
  std::size_t index = 0;      // in the queue: those before it wait
  bool heavyWaits = false;    // a heavy event was left waiting in this pass
  // Engines whose events wait for a SoundFont patch to take over (its voices fade first, within the
  // next block): they are played then rather than lost. Not counted as left to do: only rendering
  // ends the wait.
  std::uint32_t swapWaiting = 0;
  for (; count > 0; --count)
  {
    PendingEvent event;
    {
      std::lock_guard<std::mutex> lock(g_pendingEventMutex);
      if (index >= g_pendingEvents.size()) break;
      const PendingEvent& next = g_pendingEvents[index];
      const std::uint32_t engine = 1u << (next.engineIndex & 31u);
      if ((swapWaiting & engine) != 0 ||
          (next.engineIndex < g_engines.size() && g_engines[next.engineIndex].soundFont && g_engines[next.engineIndex].soundFont->swapPending))
      {
        swapWaiting |= engine;
        ++index;
        continue;
      }
      if ((waiting & engine) != 0 || (!heavyAllowed && HeavyEvent(next)))
      {
        if (HeavyEvent(next))
        {
          heavyWaits = true;
          if (g_heavyWaitingSince == 0) g_heavyWaitingSince = (std::max<std::int64_t>)(1, EventClockMicros());
        }
        waiting |= engine;
        ++index;
        continue;
      }
      event = std::move(g_pendingEvents[index]);
      g_pendingEvents.erase(g_pendingEvents.begin() + static_cast<std::ptrdiff_t>(index));
      g_pendingEventCount.store(static_cast<std::uint32_t>(g_pendingEvents.size()), std::memory_order_relaxed);
    }
    if (HeavyEvent(event))
    {
      g_heavyWaitingSince = 0;
      g_heavyEventApplied = true;
    }
    ApplyPendingEvent(event);
    // What the event still holds of a patch or a pack (the track has its own reference, or dropped it).
    LetGoOfProgramNoLock(event.program);
    LetGoOfPackNoLock(event.pack);
#if defined(ESP_PLATFORM)
    // One heavy event a call: the output has to win its time back before the next. (Hosts have no
    // output to run dry, and tests count on what they queued sounding in the next block.)
    if (HeavyEvent(event)) heavyAllowed = false;
#endif
    if (count > 1 && EventClockMicros() - start >= budgetMicros) return true;
  }
  // The whole queue seen: no heavy event waits any more (gone with its engine, say), so the budget is
  // whole again.
  if (!heavyWaits) g_heavyWaitingSince = 0;
  return waiting != 0;
}

bool HasAmyEnginesNoLock()
{
  for (const EngineState& engine : g_engines)
  {
    if (engine.configured && UsesAmy(engine.kind))
    {
      return true;
    }
  }

  return false;
}

// A track the runtime renders itself (RendersOwnVoices) with a voice sounding.
bool HasActiveSamplerVoices(const EngineState& engine)
{
  if (!engine.configured) return false;
  if (engine.kind == SynthEngineKind::SoundFont) return engine.soundFont && engine.soundFont->track.Busy();
  if (engine.kind == SynthEngineKind::Plaits) return engine.plaits && engine.plaits->Sounding();
  if (engine.kind == SynthEngineKind::Vocal) return engine.vocal && engine.vocal->Active();
  return EnginePlaysSample(engine.kind) &&
         std::any_of(engine.samplerVoices.begin(), engine.samplerVoices.end(), [](const SamplerVoice& voice) { return voice.active; });
}

// What PublishSampleStreamsNoLock told the card streams last, by reader: the stream and its block.
// Publishing is an atomic exchange (a library call behind a lock with PSRAM on): sixteen of them every
// block cost more than the voices they were for, so only what changed goes, and everything again now and
// then (a new stream may sit where an old one was).
struct PublishedReader {
  const SampleStream* stream = nullptr;
  std::uint32_t block = 0;
  std::uint32_t reachBlock = 0;
};
std::array<PublishedReader, kMaxStreamReaders> g_publishedReaders{};
std::array<PublishedReader, kSynthTrackCount> g_publishedStarts{};
std::uint32_t g_publishAllCountdown = 0;
constexpr std::uint32_t kPublishAllBlocks = 32;

// Tells the card streams, once per block, where every voice is and where its notes start.
void PublishSampleStreamsNoLock()
{
  static_assert(kSynthTrackCount * kSamplerVoiceCount <= kMaxStreamReaders, "every sampler voice needs a stream reader");
  const bool all = g_publishAllCountdown == 0;
  g_publishAllCountdown = all ? kPublishAllBlocks : g_publishAllCountdown - 1;
  for (std::size_t engineIndex = 0; engineIndex < g_engines.size(); ++engineIndex)
  {
    const EngineState& engine = g_engines[engineIndex];
    const SampleStream* stream = engine.sampler.sampleFrames ? engine.sampler.sampleFrames->stream.get() : nullptr;
    // A chop keeps the start of the slice it played last at hand (a kick played on every beat).
    const bool chop = engine.kind == SynthEngineKind::Chop;
    if (stream != nullptr)
    {
      const std::size_t start = chop ? ChopFrame(engine.sampler, engine.chop.slices[engine.chop.lastSlice].start) : SamplerStartFrame(engine.sampler);
      PublishedReader& published = g_publishedStarts[engineIndex];
      const auto block = static_cast<std::uint32_t>(start / kStreamBlockFrames);
      if (all || published.stream != stream || published.block != block)
      {
        stream->PublishStart(start);
        published = PublishedReader{stream, block};
      }
    }
    if (chop) PublishChopPlayheadNoLock(engineIndex, engine);
    else if (g_chopPlayhead[engineIndex].load(std::memory_order_relaxed) != 0) g_chopPlayhead[engineIndex].store(0, std::memory_order_relaxed);
    for (std::size_t voiceIndex = 0; voiceIndex < engine.samplerVoices.size(); ++voiceIndex)
    {
      const SamplerVoice& voice = engine.samplerVoices[voiceIndex];
      const std::size_t reader = engineIndex * kSamplerVoiceCount + voiceIndex;
      const SampleStream* readerStream = voice.active ? stream : nullptr;
      const auto frame = static_cast<std::size_t>(voice.sampleCursor >> 32);
      const auto block = readerStream != nullptr ? static_cast<std::uint32_t>(frame / kStreamBlockFrames) : 0u;
      // Where it can get to in the next two blocks: a voice pitched more than two octaves up crosses
      // more than one stream block in one render block (cursorStep is 32.32), and a pump that started
      // before this publish still works from the one before.
      const auto reach = readerStream != nullptr
                             ? frame + static_cast<std::size_t>((voice.cursorStep * (2u * kAmyFramesPerBlock)) >> 32) + 1u
                             : std::size_t{0};
      const auto reachBlock = readerStream != nullptr ? static_cast<std::uint32_t>(reach / kStreamBlockFrames) : 0u;
      PublishedReader& published = g_publishedReaders[reader];
      if (!all && published.stream == readerStream && published.block == block && published.reachBlock == reachBlock) continue;
      SampleStream::PublishReader(reader, readerStream, frame, reach);
      published = PublishedReader{readerStream, block, reachBlock};
    }
  }
}

bool HasActiveSamplerVoicesNoLock()
{
  return std::any_of(g_engines.begin(), g_engines.end(), HasActiveSamplerVoices);
}

// Silent sampler tracks take a new gain at once; only sounding voices need the ramp.
void SettleIdleSamplerGainsNoLock()
{
  for (std::size_t index = 0; index < g_engines.size(); ++index)
  {
    if (!HasActiveSamplerVoices(g_engines[index]))
    {
      g_trackMix[index].samplerGain = EffectiveTrackGain(g_trackMix[index]);
      g_trackMix[index].samplerPan = g_trackMix[index].pan;
    }
  }
}

// An AMY track's held notes (EngineState::activeNotes) eight at a time: a track that holds none, the
// usual case, costs 16 loads a block instead of 128.
bool AnyActiveNote(const EngineState& engine)
{
  static_assert(sizeof(engine.activeNotes) == 128, "activeNotes is 128 bytes");
  std::uint64_t any = 0;
  for (std::size_t word = 0; word < 16; ++word)
  {
    std::uint64_t eight;
    __builtin_memcpy(&eight, engine.activeNotes.data() + 8 * word, sizeof(eight));
    any |= eight;
  }
  return any != 0;
}

void AddActiveNoteBits(const EngineState& engine, std::array<std::uint32_t, 4>& held)
{
  for (std::size_t word = 0; word < 16; ++word)
  {
    std::uint64_t eight;
    __builtin_memcpy(&eight, engine.activeNotes.data() + 8 * word, sizeof(eight));
    if (eight == 0) continue;
    for (std::size_t note = 8 * word; note < 8 * word + 8; ++note)
      if (engine.activeNotes[note]) held[note / 32] |= 1u << (note % 32);
  }
}

bool HasHeldNotes(const EngineState& engine)
{
  if (!engine.configured)
  {
    return false;
  }

  switch (engine.kind)
  {
    case SynthEngineKind::Dx7:
    case SynthEngineKind::Juno:
    case SynthEngineKind::Wave:
      return AnyActiveNote(engine);
    case SynthEngineKind::Sampler:
    case SynthEngineKind::Chop:
      return std::any_of(engine.samplerVoices.begin(), engine.samplerVoices.end(), [](const SamplerVoice& voice) {
        return voice.active && !voice.releasing;
      });
    case SynthEngineKind::SoundFont:
      return engine.soundFont && engine.soundFont->track.HoldsNotes();
    case SynthEngineKind::Plaits:
      return engine.plaits && engine.plaits->HoldsNotes();
    case SynthEngineKind::Vocal:
      return engine.vocal && engine.vocal->Held();
    default:
      // Drum pads are one-shots: their meter follows the note-on bump only.
      return false;
  }
}

// `destination` holds `frameCount` interleaved stereo frames.
void UpdateMetersNoLock(std::size_t frameCount)
{
  static const float kBlockDecay = std::exp(-static_cast<float>(kAmyFramesPerBlock) / (kMeterDecaySeconds * static_cast<float>(kSampleRate)));
  const float decay = frameCount == kAmyFramesPerBlock ? kBlockDecay
                                                       : std::exp(-static_cast<float>(frameCount) / (kMeterDecaySeconds * static_cast<float>(kSampleRate)));
  g_outputPeakState = (std::max)((std::min)(1.0f, g_blockOutputPeak), g_outputPeakState * decay);
  if (g_outputPeakState < kMeterFloor)
  {
    g_outputPeakState = 0.0f;
  }
  g_outputPeak.store(g_outputPeakState, std::memory_order_relaxed);

  for (std::size_t index = 0; index < g_engines.size(); ++index)
  {
    TrackMixState& mix = g_trackMix[index];
    mix.activity *= decay;
    if (HasHeldNotes(g_engines[index]))
    {
      mix.activity = (std::max)(mix.activity, mix.heldLevel * kActivityHeldFraction * EffectiveTrackGain(mix));
    }
    if (mix.activity < kMeterFloor)
    {
      mix.activity = 0.0f;
    }
    g_publishedMix[index].activity.store(mix.activity, std::memory_order_relaxed);
  }
}

void UpdateFxMetersNoLock(std::size_t frameCount, float delayPeak, float reverbPeak)
{
  const std::array<float, fx::kBusCount> peaks{{delayPeak, reverbPeak}};
  if (std::all_of(g_fx.returnMeter.begin(), g_fx.returnMeter.end(), [](float level) { return level == 0.0f; }) &&
      delayPeak == 0.0f && reverbPeak == 0.0f)
  {
    return;
  }
  static const float kBlockDecay = std::exp(-static_cast<float>(kAmyFramesPerBlock) / (kMeterDecaySeconds * static_cast<float>(kSampleRate)));
  const float decay = frameCount == kAmyFramesPerBlock ? kBlockDecay
                                                       : std::exp(-static_cast<float>(frameCount) / (kMeterDecaySeconds * static_cast<float>(kSampleRate)));
  for (std::size_t bus = 0; bus < fx::kBusCount; ++bus)
  {
    float& level = g_fx.returnMeter[bus];
    level = (std::max)((std::min)(1.0f, peaks[bus]), level * decay);
    if (level < kMeterFloor)
    {
      level = 0.0f;
    }
    g_fxReturnLevel[bus].store(level, std::memory_order_relaxed);
  }
}

// Scale from one AMY voice sample (S8.23) to the float mix (see kAmyChannelToMix), mirroring the gains
// a centred voice gets on its way out of AMY to each channel: mix_with_pan multiplies it by the centre
// pan gain (AMY's approximate sqrt(0.5), 0.7314) and amy_fill_buffer by MUL4_SS(0.1, volume), both
// through MUL8_SS, which keeps only gain >> 12; the S8.23 result then becomes int16 with 15 fraction
// bits. A routed track's mono bus is therefore at the level a centred track has on each channel.
float AmyVoiceToMixScale()
{
  static constexpr float kOne = 8388608.0f;  // 1.0 in S8.23 (static: MSVC asks a lambda to capture a local)
  const auto toSample = [](float value) { return static_cast<std::int32_t>(value * kOne); };
  const std::int32_t volume = ((toSample(0.1f) >> 10) * (toSample(amy_embed::amy_global.volume[0]) >> 9)) >> 4;
  const std::int32_t pan = toSample(amy_embed::dsps_sqrtf_f32_ansi(0.5f));
  return static_cast<float>(volume >> 12) / 2048.0f * static_cast<float>(pan >> 12) / 2048.0f / kOne;
}

// Reads `frames` frames of the AMY block from `start` into the two planes of `mix`.
SYNTH_FX_HOT void ReadAmyBlockNoLock(StereoMix mix, std::size_t start, std::size_t frames)
{
  static_assert(kAmyChannelCount == 2, "the float mix reads stereo AMY blocks");
  if (g_amyBlockFromBuses)
  {
    // AMY's bus 0, planar: left, then right (the helper core's beside it when it rendered voices).
    const float scale = g_amyBusToMix;
    const SAMPLE* left = amy_embed::fbl[0][0] + start;
    const SAMPLE* right = left + AMY_BLOCK_SIZE;
    if (g_amyHelperRendered)
    {
      const SAMPLE* otherLeft = amy_embed::fbl[AMY_MAX_CORES - 1][0] + start;
      const SAMPLE* otherRight = otherLeft + AMY_BLOCK_SIZE;
      for (std::size_t frame = 0; frame < frames; ++frame)
      {
        mix.left[frame] = static_cast<float>(left[frame] + otherLeft[frame]) * scale;
        mix.right[frame] = static_cast<float>(right[frame] + otherRight[frame]) * scale;
      }
    }
    else
    {
      for (std::size_t frame = 0; frame < frames; ++frame)
      {
        mix.left[frame] = static_cast<float>(left[frame]) * scale;
        mix.right[frame] = static_cast<float>(right[frame]) * scale;
      }
    }
    return;
  }
  const std::int16_t* block = g_amyBlock.data() + 2 * start;
  for (std::size_t frame = 0; frame < frames; ++frame)
  {
    mix.left[frame] = static_cast<float>(block[2 * frame]) * kAmyChannelToMix;
    mix.right[frame] = static_cast<float>(block[2 * frame + 1]) * kAmyChannelToMix;
  }
}

// Fills the float mix of the current AMY block from AMY's output plus the AMY tracks with inserts,
// each through its chain, and adds their sends (the send-only tracks' share arrived through the
// render hook). Without a fresh AMY render (joining mid-block) the sends start empty.
SYNTH_FX_HOT void PrepareFxAmyBlockNoLock(const std::array<FxHookTrack, kSynthTrackCount>& plan, bool rendered)
{
  FxCore& core = *g_fx.core;
  const StereoMix mix = core.mix.Mix();
  // With every AMY track on its own bus, AMY's mix is silent: skip reading it.
  bool amyMixUsed = !rendered;
  for (std::size_t track = 0; track < plan.size() && !amyMixUsed; ++track)
  {
    amyMixUsed = g_engines[track].configured && UsesAmy(g_engines[track].kind) && plan[track].bus == nullptr;
  }
  if (amyMixUsed)
  {
    ReadAmyBlockNoLock(mix, 0, kAmyFramesPerBlock);
  }
  else
  {
    core.mix.left.fill(0.0f);
    core.mix.right.fill(0.0f);
  }
  if (!rendered)
  {
    core.delaySend.fill(0.0f);
    core.reverbSend.fill(0.0f);
  }
  for (std::size_t track = 0; track < plan.size(); ++track)
  {
    if (plan[track].bus != nullptr)
    {
      const TrackMixState& trackMix = g_trackMix[track];
      MixRoutedTrackNoLock(track, plan[track].bus, mix, core.delaySend.data(), core.reverbSend.data(), kAmyFramesPerBlock, trackMix.amyPanStart,
                           trackMix.amyPanEnd);
    }
  }
  g_fx.blockPrepared = true;
}

// Plans what the render hook does with every AMY track in the next block: tracks with inserts
// render into their bus, tracks that only send feed the sends from AMY's mix (their send ramps
// advance here, one block at a time).
std::array<FxHookTrack, kSynthTrackCount> PlanFxAmyBlockNoLock()
{
  FxCore& core = *g_fx.core;
  UpdateTrackRoutingNoLock();
  std::array<FxHookTrack, kSynthTrackCount> plan{};
  core.delaySend.fill(0.0f);
  core.reverbSend.fill(0.0f);
  g_fxVoiceScale = AmyVoiceToMixScale();
  constexpr float kInverseBlock = 1.0f / static_cast<float>(kAmyFramesPerBlock);
  for (std::size_t track = 0; track < plan.size(); ++track)
  {
    if (!g_fx.routed[track] || !UsesAmy(g_engines[track].kind))
    {
      continue;
    }
    FxHookTrack& entry = plan[track];
    if (g_fx.insertRouted[track])
    {
      entry.bus = g_fx.bus[track].get();
      std::fill_n(entry.bus, kAmyFramesPerBlock, 0.0f);
      continue;
    }
    const float delayFrom = core.delayGain[track];
    const float delayTo = DelaySendTarget(track);
    const float reverbFrom = core.reverbGain[track];
    const float reverbTo = ReverbSendTarget(track);
    core.delayGain[track] = delayTo;
    core.reverbGain[track] = reverbTo;
    if (delayFrom != 0.0f || delayTo != 0.0f)
    {
      entry.delaySend = core.delaySend.data();
      entry.delayGain = delayFrom * g_fxVoiceScale;
      entry.delayStep = (delayTo - delayFrom) * g_fxVoiceScale * kInverseBlock;
    }
    if (reverbFrom != 0.0f || reverbTo != 0.0f)
    {
      entry.reverbSend = core.reverbSend.data();
      entry.reverbGain = reverbFrom * g_fxVoiceScale;
      entry.reverbStep = (reverbTo - reverbFrom) * g_fxVoiceScale * kInverseBlock;
    }
  }
  return plan;
}

// The voices share two cores: this thread and a helper on the other one. Each sounding voice is a run of
// oscillators that one core renders whole: its first oscillator holds the filter and the envelope and
// renders the others, which would sound raw on their own. Both cores take runs from the front of the
// list until none is left, heaviest first, so whichever core is free renders the next voice and they
// finish close together. Fixed halves by estimated weight left one core idle for most of a block while
// the other, which also runs the effects afterwards, went over the budget (DEMO-2 on the board: 4.3 ms
// against 1.6 ms, 2026-11-04). Below this much weight the helper is not woken.
constexpr std::uint32_t kNoSplitBelowWeight = 4;

int VoiceWeight(std::size_t track)
{
  // Roughly what a voice of each engine costs.
  switch (g_engines[track].kind)
  {
    case SynthEngineKind::Dx7: return 8;
    case SynthEngineKind::Juno: return 3;
    case SynthEngineKind::Wave: return 3;  // seven unison copies and both oscillators: about a Juno voice
    default: return 1;
  }
}

bool VoiceFading(std::uint16_t osc);

// A voice's first oscillator, sounding and not on its way out.
bool VoiceSounding(std::uint16_t osc)
{
  return g_amyVoiceStart[osc] && amy_embed::synth[osc] != nullptr && amy_embed::synth[osc]->status == SYNTH_AUDIBLE && !VoiceFading(osc);
}

// Five bytes: a block of internal RAM for every oscillator (kAmyMaxOscs of them, all below 256).
struct VoiceRun {
  std::uint8_t from = 0;
  std::uint8_t to = 0;
  std::uint8_t weight = 0;
  std::uint8_t kind = 0;   // SynthEngineKind of its track, None for oscillators of no track
  std::uint8_t track = 0;  // kSynthTrackCount for none
};
static_assert(kAmyMaxOscs <= 255, "a VoiceRun's oscillators fit a byte");
std::array<VoiceRun, kAmyMaxOscs> g_voiceRuns{};
std::size_t g_voiceRunCount = 0;
std::atomic<std::size_t> g_nextVoiceRun{0};

// The voices' share of the block. The voices that sound are as many as the tracks' voice counts allow
// (AMY steals the oldest let-go voice of a track that wants another), which is more than both cores
// can render in a block once release tails pile up (DEMO-2: 12 to 16 voices; a voice costs about 0.65 ms
// on the board, 2026-11-04). Rendering longer than a block runs the DMA queue dry: clicks, and the
// sequencer's notes late. So the voices are kept within the budget before that happens: what a voice of
// each engine costs is learnt from the renders themselves, and when the next block would not fit, the
// least needed voices fade out over this one (VoiceFadeVictim), a let-go tail before a held note.
// The board only: hosts render at whatever speed the machine running the tests has.
constexpr float kBlockMicros = 1000000.0f * static_cast<float>(kAmyFramesPerBlock) / static_cast<float>(kSampleRate);
constexpr float kVoiceBudgetShare = 0.92f;
constexpr float kHeavyWaitBudgetShare = 0.6f;  // while a heavy event waits for the lead (g_heavyWaitingSince)
// With fewer blocks than this ahead of the speaker the voices plan for less of a block (VoiceBudgetShareNoLock).
constexpr float kLeadEasyBlocks = 4.0f;

// How much of a block the voices may plan for: kVoiceBudgetShare while the output is well ahead of the
// speaker (the device queues six blocks); with less in hand, after blocks that ran long or a burst of
// notes and events, less, down to kHeavyWaitBudgetShare with a block or less left, so the voices give way
// before the queue runs dry and the output wins its lead back. A block's own cost is a model (a voice's
// note-on, a send waking the reverb, what other tasks take of the core come in bursts): its lead is what
// the speaker hears, so it decides. (Planned against the average alone the voices ran the queue dry in
// scenarios that only just fitted, the stress test 2026-12-01.)
float VoiceBudgetShareNoLock()
{
  if (g_heavyWaitingSince != 0) return kHeavyWaitBudgetShare;
#if defined(ESP_PLATFORM)
  const float lead = g_outputAheadMicros / kBlockMicros;
  if (lead < kLeadEasyBlocks)
  {
    const float easy = (std::clamp)((lead - 1.0f) / (kLeadEasyBlocks - 1.0f), 0.0f, 1.0f);
    return kHeavyWaitBudgetShare + easy * (kVoiceBudgetShare - kHeavyWaitBudgetShare);
  }
#endif
  return kVoiceBudgetShare;
}

// The helper shares core 0 with the UI: it renders voices for at most this long a block and leaves the
// rest to the audio core, so the UI keeps more than half of its core however much plays (with no cap,
// four DX7 tracks took 80% of it and the UI dropped a frame in four, the stress test, 2026-11-04).
constexpr float kHelperShareMicros = 0.45f * kBlockMicros;
// How long after the audio core the helper starts on the voices (woken through a task notification).
constexpr float kHelperStartMicros = 150.0f;
constexpr std::size_t kKindCount = kSynthEngineKindCount;
// By SynthEngineKind: None, DX7, Juno, Sampler, Drums, MACRO, (6), Wave, Chop, SoundFont. Only the kinds whose
// voices AMY renders have a cost here (the sampler, the chop, MACRO, the SoundFont and the Vocal engine
// render their own).
std::array<float, kKindCount> g_runCostMicros{50.0f, 700.0f, 650.0f, 200.0f, 150.0f, 0.0f, 0.0f, 450.0f, 0.0f, 0.0f};
static_assert(static_cast<std::size_t>(SynthEngineKind::Wave) == 7 && kKindCount == 10, "g_runCostMicros lists every kind");
std::array<std::array<float, kKindCount>, AMY_MAX_CORES> g_runCostSum{};
std::array<std::array<std::uint16_t, kKindCount>, AMY_MAX_CORES> g_runCostCount{};
float g_overheadMicros = 1500.0f;  // the rest of a block: deltas, effects, output
constexpr float kOverheadRiseGain = 0.1f;
constexpr float kOverheadFallGain = 0.03f;
// The costs above are a model (the helper starts late, a voice cannot be split between the cores, the
// events' cost comes in bursts): how long the blocks really take corrects it. While they take longer
// than the budget's share on average the voices' allowance shrinks, and it grows back when there is
// room, never above the model's. (Without it four DX7 tracks with effects averaged 5.6 ms a block
// against a 4.9 ms target, the stress test 2026-11-04.)
constexpr float kBudgetScaleGain = 0.02f;  // per block, times how far off the average is
constexpr float kBudgetScaleFloor = 0.2f;
float g_budgetScale = 1.0f;
float g_renderAverageMicros = 0.0f;
std::int64_t g_voicePhaseMicros = 0;
// A voice marked here fades out over its next block and then stops (whole: every oscillator of it),
// unless the oscillator has started another note since.
std::array<bool, kAmyMaxOscs> g_voiceFading{};
std::array<std::uint32_t, kAmyMaxOscs> g_voiceFadingClock{};
std::array<float, kAmyMaxOscs> g_voicePeak{};  // the last block's peak of each voice, by its first oscillator
std::atomic<std::uint32_t> g_fadedVoices{0};


std::int64_t VoiceClockMicros()
{
#if defined(ESP_PLATFORM)
  return esp_timer_get_time();
#else
  return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
#endif
}

bool VoiceFading(std::uint16_t osc)
{
  return g_voiceFading[osc] && amy_embed::synth[osc] != nullptr && amy_embed::synth[osc]->note_on_clock == g_voiceFadingClock[osc];
}

void MarkVoiceFading(std::uint16_t osc)
{
  g_voiceFading[osc] = true;
  g_voiceFadingClock[osc] = amy_embed::synth[osc]->note_on_clock;
}

// The runs of the next block, heaviest first; their total weight.
std::uint32_t PlanVoiceRunsNoLock()
{
  const auto oscs = static_cast<std::uint16_t>(amy_embed::amy_global.config.max_oscs);
  const std::uint16_t known = (std::min)(oscs, static_cast<std::uint16_t>(g_amyOscTrack.size()));
  std::uint32_t total = 0;
  g_voiceRunCount = 0;
  for (std::uint16_t from = 0; from < oscs;)
  {
    // To the next voice's first oscillator (whatever precedes the first voice is a run of its own).
    std::uint16_t to = from + 1;
    while (to < known && !g_amyVoiceStart[to]) ++to;
    if (to >= known) to = oscs;
    bool audible = false;
    for (std::uint16_t osc = from; osc < to && !audible; ++osc)
      audible = amy_embed::synth[osc] != nullptr && amy_embed::synth[osc]->status == SYNTH_AUDIBLE;
    if (audible)
    {
      const bool tracked = from < known && g_amyOscTrack[from] != 0;
      const std::size_t track = tracked ? g_amyOscTrack[from] - 1u : kSynthTrackCount;
      const int weight = tracked ? VoiceWeight(track) : 1;
      const auto kind = tracked ? static_cast<std::uint8_t>(g_engines[track].kind) : std::uint8_t{0};
      g_voiceRuns[g_voiceRunCount++] = VoiceRun{static_cast<std::uint8_t>(from), static_cast<std::uint8_t>(to), static_cast<std::uint8_t>(weight),
                                                static_cast<std::uint8_t>(kind < kKindCount ? kind : 0),
                                                static_cast<std::uint8_t>(track)};
      total += static_cast<std::uint32_t>(weight);
    }
    from = to;
  }
  // Heaviest first, equal weights in their order. An insertion sort: std::stable_sort takes a buffer
  // from the heap, and this runs every block under the render lock (a few dozen runs at most).
  for (std::size_t index = 1; index < g_voiceRunCount; ++index)
  {
    const VoiceRun run = g_voiceRuns[index];
    std::size_t to = index;
    for (; to > 0 && g_voiceRuns[to - 1].weight < run.weight; --to) g_voiceRuns[to] = g_voiceRuns[to - 1];
    g_voiceRuns[to] = run;
  }
  g_nextVoiceRun.store(0, std::memory_order_relaxed);
  return total;
}

// All of the voice: what its first oscillator leaves behind would sound raw and never end.
void StopVoiceRunNoLock(const VoiceRun& run)
{
  for (std::uint16_t osc = run.from; osc < run.to; ++osc)
  {
    if (amy_embed::synth[osc] == nullptr) continue;
    amy_embed::synth[osc]->status = SYNTH_OFF;
    amy_embed::reset_modosc(amy_embed::msynth[osc]);
    amy_embed::reset_osc_state(amy_embed::synth[osc]);
  }
  if (run.kind == static_cast<std::uint8_t>(SynthEngineKind::Wave))
    if (WaveDcState* dc = WaveDcFor(run.from)) *dc = WaveDcState{};
}

// A voice whose note started this block: not one sample of it has been heard.
bool VoiceUnheardNoLock(std::uint16_t osc)
{
  const auto* voice = amy_embed::synth[osc];
  return voice != nullptr && voice->status == SYNTH_AUDIBLE &&
         voice->note_on_clock == static_cast<std::uint32_t>(amy_embed::amy_global.total_blocks * AMY_BLOCK_SIZE);
}

// What amy_render does for each oscillator, for one run; a fading run goes to silence over the block and
// stops.
SYNTH_FX_HOT SAMPLE RenderVoiceRunNoLock(const VoiceRun& run, std::uint8_t core)
{
  const bool fading = VoiceFading(run.from);
  g_voiceFading[run.from] = false;
  SAMPLE highest = 0;
  for (std::uint16_t osc = run.from; osc < run.to; ++osc)
  {
    auto* voice = amy_embed::synth[osc];
    if (voice == nullptr || voice->status != SYNTH_AUDIBLE) continue;
    const std::uint16_t bus = voice->bus;
    SAMPLE* buffer = amy_embed::per_osc_fb[core][bus];
    std::memset(buffer, 0, AMY_BLOCK_SIZE * sizeof(SAMPLE));
    const SAMPLE peak = amy_embed::render_osc_wave(osc, core, buffer);
    WaveDcState* dc = run.kind == static_cast<std::uint8_t>(SynthEngineKind::Wave) && osc == run.from ? WaveDcFor(osc) : nullptr;
    if (dc != nullptr) BlockWaveDc(*dc, buffer);
    if (fading)
      for (std::size_t frame = 0; frame < AMY_BLOCK_SIZE; ++frame)
        buffer[frame] = static_cast<SAMPLE>(static_cast<std::int64_t>(buffer[frame]) * static_cast<std::int64_t>(AMY_BLOCK_SIZE - frame) /
                                            static_cast<std::int64_t>(AMY_BLOCK_SIZE));
    if (voice->status != SYNTH_AUDIBLE)
    {
      amy_embed::reset_modosc(amy_embed::msynth[osc]);
      amy_embed::reset_osc_state(voice);
      if (dc != nullptr) *dc = WaveDcState{};
    }
    const auto hook = amy_embed::amy_global.config.amy_external_render_hook;
    const std::uint8_t handled = hook != nullptr ? hook(osc, buffer, AMY_BLOCK_SIZE) : 0;
    if (handled == 0)
    {
      // The instrument's level (AMY's iV), on the audio only, as amy_render applies it.
      constexpr std::uint16_t kNoVoice = UINT16_MAX;  // AMY_UNSET for a uint16_t (_Generic is C only)
      const std::uint16_t owner = amy_embed::osc_to_voice != nullptr ? amy_embed::osc_to_voice[osc] : kNoVoice;
      const float level = owner != kNoVoice ? amy_embed::instrument_level_for_voice(owner) : 1.0f;
      // The voice's own pan (the centre for every engine of ours) moved by its track's.
      float panStart = amy_embed::msynth[osc]->last_pan;
      float panEnd = amy_embed::msynth[osc]->pan;
      if (osc < g_amyOscTrack.size() && g_amyOscTrack[osc] != 0)
      {
        const TrackMixState& trackMix = g_trackMix[g_amyOscTrack[osc] - 1u];
        if (trackMix.amyPanStart != 0.5f || trackMix.amyPanEnd != 0.5f)
        {
          panStart = Clamp01(panStart + trackMix.amyPanStart - 0.5f);
          panEnd = Clamp01(panEnd + trackMix.amyPanEnd - 0.5f);
        }
      }
      amy_embed::mix_with_pan(amy_embed::fbl[core][bus], buffer, panStart, panEnd, level);
    }
    highest = (std::max)(highest, peak);
  }
  g_voicePeak[run.from] = static_cast<float>(highest < 0 ? -highest : highest);
  if (fading) StopVoiceRunNoLock(run);
  return highest;
}

// The voice to fade when there is not enough time. A track gives way only to itself: the one with the
// most voices sounding (then a melodic one before drums, then the dearer one) loses one of its own,
// a let-go tail first (the longest let go), then the quietest held note (last block's peak at the
// track's level), the oldest. A track playing fewer keeps all of its voices: one track's notes never
// push out another's (the user, 2026-11-04; oldest first across the tracks once emptied one track
// while the others played on). -1 when nothing sounds.
int VoiceFadeVictimNoLock()
{
  // The candidates are this block's runs (every sounding voice starts one, PlanVoiceRunsNoLock): at
  // most a voice each, not every oscillator. Ranked in single precision and integers: the chip has no
  // double-precision hardware, and this runs once for every voice faded in a block already too heavy.
  // A voice no track owns (g_amyOscTrack 0) counts as a track of its own, the one that gives way first:
  // it would otherwise have been taken for track 4's and faded one of its notes in its place.
  constexpr std::size_t kNoTrack = kSynthTrackCount;
  const auto trackOf = [](std::uint16_t osc) -> std::size_t { return g_amyOscTrack[osc] == 0 ? kNoTrack : (g_amyOscTrack[osc] - 1u) % kSynthTrackCount; };
  std::array<int, kSynthTrackCount + 1> sounding{};
  std::array<float, kSynthTrackCount + 1> cost{};
  for (std::size_t index = 0; index < g_voiceRunCount; ++index)
  {
    const VoiceRun& run = g_voiceRuns[index];
    if (run.from >= g_amyOscTrack.size() || !VoiceSounding(run.from)) continue;
    const std::size_t track = trackOf(run.from);
    ++sounding[track];
    cost[track] += g_runCostMicros[run.kind];
  }
  sounding[kNoTrack] = sounding[kNoTrack] > 0 ? std::numeric_limits<int>::max() : 0;
  using Rank = std::tuple<int, int, float, int, float, std::int64_t>;
  int victim = -1;
  Rank victimRank{};
  for (std::size_t index = 0; index < g_voiceRunCount; ++index)
  {
    const std::uint16_t osc = g_voiceRuns[index].from;
    if (osc >= g_amyOscTrack.size() || !VoiceSounding(osc)) continue;
    const auto* voice = amy_embed::synth[osc];
    const std::size_t track = trackOf(osc);
    const bool drums = track < kSynthTrackCount && g_engines[track].kind == SynthEngineKind::Drums;
    const bool released = VoiceReleased(voice);
    const float level = static_cast<float>(g_voicePeak[osc]) * (track < kSynthTrackCount ? EffectiveTrackGain(g_trackMix[track]) : 1.0f);
    const Rank rank{sounding[track], drums ? 0 : 1, cost[track], released ? 1 : 0, -level,
                    -static_cast<std::int64_t>(released ? voice->note_off_clock : voice->note_on_clock)};
    if (victim >= 0 && rank <= victimRank) continue;
    victim = static_cast<int>(osc);
    victimRank = rank;
  }
  return victim;
}

void CountGivenUpNoLock(std::uint16_t osc)
{
  const auto* voice = amy_embed::synth[osc];
  (voice != nullptr && VoiceReleased(voice) ? g_lostTails : g_lostHeld).fetch_add(1, std::memory_order_relaxed);
}

// The budgeted tracks the runtime renders itself (OwnVoicesBudgeted: MACRO, SoundFont, Vocal) in the budget.
// Their voices render on the audio core alone, after AMY's (the helper renders AMY's voices only), so
// the two share that core's time for voices. Each side has what the other does not need, and a part the
// other cannot take: these tracks together kOwnVoiceFloorMicros, AMY's the rest. So they are allowed
// what AMY's sounding voices leave there, never less than the floor (KeepOwnVoicesWithinBudgetNoLock),
// and AMY's voices what they then take leaves (KeepVoicesWithinBudgetNoLock): never less than AMY's own
// need while that is below its part, and its part when it needs more. Within its side a track gives way
// only to itself, as AMY's do: the one with the most voices, MACRO, SoundFont or Vocal, loses one of its own (a
// let-go tail before a held note), and the last voice stays.
constexpr float kOwnVoiceFloorMicros = 0.35f * kBlockMicros;

// The time on the audio core that AMY's voices need for `total` of their modelled cost: the helper
// takes as much as this core less its late start, never more than its share (the allowance in
// KeepVoicesWithinBudgetNoLock, the other way round).
[[maybe_unused]] float AmyMainMicros(float total)
{
  if (AMY_CORES <= 1 || total <= kHelperStartMicros) return total;
  return (std::max)(0.5f * (total + kHelperStartMicros), total - kHelperShareMicros);
}

// A budgeted track's voices that render this block (`thisBlock`: the ones fading over it too) or that
// will still sound after it; 0 for any other track.
int OwnVoicesNoLock(std::size_t track, bool thisBlock)
{
  const EngineState& engine = g_engines[track];
  if (engine.kind == SynthEngineKind::Plaits && engine.plaits)
    return static_cast<int>(engine.plaits->SoundingVoices()) - (thisBlock ? 0 : static_cast<int>(engine.plaits->FadingVoices()));
  if (engine.kind == SynthEngineKind::SoundFont && engine.soundFont)
    return static_cast<int>(engine.soundFont->track.SoundingVoices()) - (thisBlock ? 0 : static_cast<int>(engine.soundFont->track.FadingVoices()));
  if (engine.kind == SynthEngineKind::Vocal && engine.vocal)
    return static_cast<int>(engine.vocal->SoundingVoices()) - (thisBlock ? 0 : static_cast<int>(engine.vocal->FadingVoices()));
  return 0;
}

// What the budgeted tracks' voices cost a block by what was measured: those that last, or
// (`thisBlock`) all that render this block. A track not measured yet counts nothing.
[[maybe_unused]] float OwnVoiceCostMicrosNoLock(bool thisBlock)
{
  float cost = 0.0f;
  for (std::size_t track = 0; track < kSynthTrackCount; ++track)
    cost += static_cast<float>(OwnVoicesNoLock(track, thisBlock)) * g_ownVoiceMicros[track];
  return cost;
}

// The most voices a budgeted track has lasting, and (`busiest`) which: the dearer one of two with as
// many. `costKnown`: only among the tracks whose voices' cost is known (the budget counts no other).
int BusiestOwnVoiceTrackNoLock(std::size_t* busiest = nullptr, bool costKnown = false)
{
  int most = 0;
  std::size_t which = kSynthTrackCount;
  for (std::size_t track = 0; track < kSynthTrackCount; ++track)
  {
    const int voices = OwnVoicesNoLock(track, false);
    if (voices == 0 || (costKnown && g_ownVoiceMicros[track] == 0.0f)) continue;
    if (voices > most || (voices == most && g_ownVoiceMicros[track] > g_ownVoiceMicros[which]))
    {
      most = voices;
      which = track;
    }
  }
  if (busiest != nullptr) *busiest = which;
  return most;
}

// One voice of the budgeted track with the most voices (`costKnown`: see BusiestOwnVoiceTrackNoLock)
// fades out over the track's next block and stops: a let-go one before a held one (each engine its
// quietest or longest let go: PlaitsTrack::FadeVoice, sf2::Track::FadeVoice). False when no such voice is
// left to fade. Counted as a tail or a held note given up; the caller counts it as faded or shed.
bool FadeOwnVoiceNoLock(bool costKnown = false)
{
  std::size_t busiest = kSynthTrackCount;
  if (BusiestOwnVoiceTrackNoLock(&busiest, costKnown) == 0) return false;
  EngineState& engine = g_engines[busiest];
  bool tail = false;
  if (engine.kind == SynthEngineKind::Plaits)
  {
    const PlaitsTrack::Faded faded = engine.plaits->FadeVoice();
    if (faded == PlaitsTrack::Faded::None) return false;
    tail = faded == PlaitsTrack::Faded::Tail;
  }
  else if (engine.kind == SynthEngineKind::Vocal)
  {
    const vocal::Track::Faded faded = engine.vocal->FadeVoice();
    if (faded == vocal::Track::Faded::None) return false;
    tail = faded == vocal::Track::Faded::Tail;
  }
  else
  {
    const sf2::Track::Faded faded = engine.soundFont->track.FadeVoice();
    if (faded == sf2::Track::Faded::None) return false;
    tail = faded == sf2::Track::Faded::Tail;
  }
  (tail ? g_lostTails : g_lostHeld).fetch_add(1, std::memory_order_relaxed);
  return true;
}

// Budgeted voices fade, the one the budget picks each time, until those that last cost at most
// `allowed` a block; the last one stays, as AMY's last voice does. How many faded.
[[maybe_unused]] int FitOwnVoicesNoLock(float allowed)
{
  int lasting = 0;
  for (std::size_t track = 0; track < kSynthTrackCount; ++track) lasting += OwnVoicesNoLock(track, false);
  int faded = 0;
  for (; lasting > 1 && OwnVoiceCostMicrosNoLock(false) > allowed; --lasting)
  {
    if (!FadeOwnVoiceNoLock(true)) break;
    g_fadedVoices.fetch_add(1, std::memory_order_relaxed);
    ++faded;
  }
  return faded;
}

// The budgeted voices that would not fit next block fade out, beside AMY's voices needing
// `amyMainMicros` of the audio core (AmyMainMicros; 0 without AMY tracks). Once a block: from
// KeepVoicesWithinBudgetNoLock when AMY renders, from RenderFramesNoLock when no track is AMY's. The
// board only.
void KeepOwnVoicesWithinBudgetNoLock(float amyMainMicros)
{
#if defined(ESP_PLATFORM)
  const float share = VoiceBudgetShareNoLock();
  // The floor is not scaled by g_budgetScale: the scale answers blocks that take longer than the model
  // says, and these voices' cost is measured, not modelled. It shrinks with the share when the output's
  // lead does (VoiceBudgetShareNoLock): then these voices give way as AMY's do.
  const float left = (share * kBlockMicros - g_overheadMicros - amyMainMicros) * g_budgetScale;
  (void)FitOwnVoicesNoLock((std::max)(kOwnVoiceFloorMicros * (share / kVoiceBudgetShare), left));
#else
  (void)amyMainMicros;
#endif
}

// Before rendering: if the voices that will still sound next block would not fit in the budget (the
// helper takes up to its share, the audio core the rest before its effects), fade the least needed
// ones out over this block, from the track with the most voices (VoiceFadeVictimNoLock).
void KeepVoicesWithinBudgetNoLock()
{
#if defined(ESP_PLATFORM)
  float total = 0.0f;
  int remaining = 0;
  for (std::size_t index = 0; index < g_voiceRunCount; ++index)
  {
    const VoiceRun& run = g_voiceRuns[index];
    if (VoiceFading(run.from)) continue;
    total += g_runCostMicros[run.kind];
    ++remaining;
  }
  // The audio core renders its part of the voices while the helper renders the rest, then the
  // effects: its part has to fit in what the effects leave. Shared evenly the helper takes as much as
  // the audio core less its late start, never more than its share. (Counting the helper's whole share
  // on top of the audio core's let four DX7 tracks with effects run 6.4 ms a block, the stress test
  // 2026-11-04.)
  // The MACRO, SoundFont and Vocal tracks' voices come after these on the audio core. They keep to what these
  // voices do not need there, never less than their floor; what they then still take is not AMY's.
  KeepOwnVoicesWithinBudgetNoLock(AmyMainMicros(total));
  const float share = VoiceBudgetShareNoLock();
  const float mainAllowed = (share * kBlockMicros - g_overheadMicros - OwnVoiceCostMicrosNoLock(false)) * g_budgetScale;
  const float helperAllowed = (std::min)(kHelperShareMicros, (std::max)(0.0f, mainAllowed - kHelperStartMicros));
  const float allowed = AMY_CORES > 1 ? mainAllowed + helperAllowed : mainAllowed;
  // As many as it takes: four tracks of eight-note pads change chords in one block, and the new
  // notes alone took 16 ms with at most eight fades a block (the stress test, 2026-11-04). The last
  // voice stays: when even that does not fit, the effects take the block, and RenderLoad is the net.
  // From the track with the most voices, its let-go tails first (VoiceFadeVictimNoLock).
  // (Holding the held notes back until the output was about to run dry ran it dry: 2026-11-04.)
  for (int faded = 0; faded < kAmyMaxVoices && total > allowed && remaining > 1; ++faded)
  {
    const int victim = VoiceFadeVictimNoLock();
    if (victim < 0) break;
    CountGivenUpNoLock(static_cast<std::uint16_t>(victim));
    MarkVoiceFading(static_cast<std::uint16_t>(victim));
    g_fadedVoices.fetch_add(1, std::memory_order_relaxed);
    --remaining;
    for (std::size_t index = 0; index < g_voiceRunCount; ++index)
      if (g_voiceRuns[index].from == victim) total -= g_runCostMicros[g_voiceRuns[index].kind];
  }

  // This block: the voices fading still render it. When it would not fit either (a chord change on
  // four tracks of pads started twenty voices in one block, which took 17 ms, the stress test
  // 2026-11-04), new voices not heard yet are left out, the busiest track's: never having sounded,
  // they stop without a click, as a voice taken by a newer note of the same track would.
  const float mainModel = kVoiceBudgetShare * kBlockMicros - g_overheadMicros - OwnVoiceCostMicrosNoLock(true);
  const float blockAllowed = mainModel + (AMY_CORES > 1 ? (std::min)(kHelperShareMicros, (std::max)(0.0f, mainModel - kHelperStartMicros)) : 0.0f);
  float thisBlock = 0.0f;
  std::array<int, kSynthTrackCount> sounding{};
  for (std::size_t index = 0; index < g_voiceRunCount; ++index)
  {
    const VoiceRun& run = g_voiceRuns[index];
    thisBlock += g_runCostMicros[run.kind];
    if (run.track < kSynthTrackCount) ++sounding[run.track];
  }
  // Only what the queue cannot take: a block longer than its length by more than the output is ahead
  // (less a block's margin) would run it dry.
  while (thisBlock - blockAllowed > g_outputAheadMicros - kBlockMicros)
  {
    // Only the track with the most voices gives up a note of its own (as VoiceFadeVictimNoLock): with
    // none new there, the block runs long and RenderLoad fades one of that track's next.
    std::size_t busiest = kSynthTrackCount;
    for (std::size_t track = 0; track < kSynthTrackCount; ++track)
    {
      const auto rank = [&](std::size_t of) { return std::make_tuple(sounding[of], g_engines[of].kind == SynthEngineKind::Drums ? 0 : 1); };
      if (sounding[track] > 0 && (busiest == kSynthTrackCount || rank(track) > rank(busiest))) busiest = track;
    }
    int chosen = -1;
    for (std::size_t index = 0; index < g_voiceRunCount && chosen < 0; ++index)
      if (g_voiceRuns[index].track == busiest && VoiceUnheardNoLock(g_voiceRuns[index].from)) chosen = static_cast<int>(index);
    if (chosen < 0) break;
    const VoiceRun& run = g_voiceRuns[static_cast<std::size_t>(chosen)];
    StopVoiceRunNoLock(run);
    g_voiceFading[run.from] = false;
    g_fadedVoices.fetch_add(1, std::memory_order_relaxed);
    g_lostUnheard.fetch_add(1, std::memory_order_relaxed);
    thisBlock -= g_runCostMicros[run.kind];
    --sounding[run.track];
  }
#endif
}

// What a voice of each engine cost this block, into the running estimate (about a tenth of a second).
void LearnVoiceCostsNoLock()
{
  for (std::size_t core = 0; core < AMY_MAX_CORES; ++core)
  {
    for (std::size_t kind = 0; kind < kKindCount; ++kind)
    {
      if (g_runCostCount[core][kind] != 0)
      {
        const float average = g_runCostSum[core][kind] / static_cast<float>(g_runCostCount[core][kind]);
        g_runCostMicros[kind] += 0.05f * (average - g_runCostMicros[kind]);
      }
      g_runCostSum[core][kind] = 0.0f;
      g_runCostCount[core][kind] = 0;
    }
  }
}

// One core's share: runs from the front until none is left (the helper, core 1 in AMY's numbering,
// stops taking more after kHelperShareMicros). AMY's chorus (rendered by amy_render on core 0) is off
// here (EnsureAmyInitialized).
SYNTH_FX_HOT void RenderClaimedRunsNoLock(std::uint8_t core)
{
  for (int bus = 0; bus <= amy_embed::amy_global.highest_bus; ++bus) std::fill_n(amy_embed::fbl[core][bus], AMY_BLOCK_SIZE * AMY_NCHANS, 0);
  SAMPLE highest = 0;
  const std::int64_t started = VoiceClockMicros();
  for (;;)
  {
#if defined(ESP_PLATFORM)
    if (core != 0 && static_cast<float>(VoiceClockMicros() - started) >= kHelperShareMicros) break;
#endif
    const std::size_t index = g_nextVoiceRun.fetch_add(1, std::memory_order_relaxed);
    if (index >= g_voiceRunCount) break;
    const VoiceRun& run = g_voiceRuns[index];
    const std::int64_t begin = VoiceClockMicros();
    highest = (std::max)(highest, RenderVoiceRunNoLock(run, core));
    g_runCostSum[core][run.kind] += static_cast<float>(VoiceClockMicros() - begin);
    ++g_runCostCount[core][run.kind];
  }
  amy_embed::core_max[core] = highest;
}

#if defined(AMY_DUALCORE) && !defined(__EMSCRIPTEN__)
#if defined(ESP_PLATFORM)
constexpr std::uint32_t kHelperStackBytes = 3584;  // Measured: under 2 KB (1.4 KB in the stress test, 2026-11-18).
constexpr UBaseType_t kHelperPriority = 6;  // above the UI on that core: sound first
constexpr BaseType_t kHelperCore = 0;
TaskHandle_t g_helperTask = nullptr;
TaskHandle_t g_helperCaller = nullptr;

void AmyHelperTask(void*)
{
  for (;;)
  {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    RenderClaimedRunsNoLock(1);
    xTaskNotifyGive(g_helperCaller);
  }
}

bool StartHelper()
{
  if (g_helperTask == nullptr && xTaskCreatePinnedToCore(AmyHelperTask, "synth_audio2", kHelperStackBytes, nullptr, kHelperPriority, &g_helperTask, kHelperCore) != pdPASS)
  {
    g_helperTask = nullptr;
    return false;
  }
  g_helperCaller = xTaskGetCurrentTaskHandle();
  xTaskNotifyGive(g_helperTask);
  return true;
}

void WaitForHelper()
{
  ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
}
#else
std::mutex g_helperMutex;
std::condition_variable g_helperWake;
bool g_helperStarted = false;
bool g_helperWork = false;

bool StartHelper()
{
  {
    std::lock_guard<std::mutex> lock(g_helperMutex);
    g_helperWork = true;
  }
  if (!g_helperStarted)
  {
    g_helperStarted = true;
    std::thread([] {
      for (;;)
      {
        std::unique_lock<std::mutex> lock(g_helperMutex);
        g_helperWake.wait(lock, [] { return g_helperWork; });
        lock.unlock();
        RenderClaimedRunsNoLock(1);
        lock.lock();
        g_helperWork = false;
        g_helperWake.notify_all();
      }
    }).detach();
  }
  g_helperWake.notify_all();
  return true;
}

void WaitForHelper()
{
  std::unique_lock<std::mutex> lock(g_helperMutex);
  g_helperWake.wait(lock, [] { return !g_helperWork; });
}
#endif

void RenderAmyVoicesNoLock()
{
  const std::int64_t start = VoiceClockMicros();
  ProfileSwitch(ProfileStage::Plan);
  const std::uint32_t total = PlanVoiceRunsNoLock();
  KeepVoicesWithinBudgetNoLock();
  const bool shared = total >= kNoSplitBelowWeight && g_voiceRunCount > 1 && StartHelper();
  ProfileSwitch(ProfileStage::Voices);
  RenderClaimedRunsNoLock(0);
  ProfileSwitch(ProfileStage::Helper);
  if (shared) WaitForHelper();
  // Whatever the second core left in its bus last time is not read (FetchAmyBlockNoLock).
  g_amyHelperRendered = shared;
  ProfileSwitch(ProfileStage::Plan);
  LearnVoiceCostsNoLock();
  g_voicePhaseMicros = VoiceClockMicros() - start;
}
#else
// One core here: the same runs, every one on it.
void RenderAmyVoicesNoLock()
{
  (void)PlanVoiceRunsNoLock();
  RenderClaimedRunsNoLock(0);
  g_amyHelperRendered = false;
  LearnVoiceCostsNoLock();
}
#endif

__attribute__((noinline)) void FetchAmyBlockNoLock(bool effects = false)
{
  ProfileScope scope(ProfileStage::Gains);
  EnsureAmyInitialized();
  StepAmyTrackGainsNoLock();
  std::array<FxHookTrack, kSynthTrackCount> plan{};
  if (effects)
  {
    plan = PlanFxAmyBlockNoLock();
    g_fxHook = plan;
  }
  ProfileSwitch(ProfileStage::Deltas);
  amy_embed::amy_execute_deltas();
  RenderAmyVoicesNoLock();
  ProfileSwitch(ProfileStage::Fill);
  // The block is read from AMY's mix bus (ReadAmyBlockNoLock): amy_fill_buffer's pass over it (the two
  // cores' buses summed, the volume, int16 with a soft clip, which our limiter makes needless) only when
  // AMY must process its bus itself.
  g_amyBlockFromBuses = amy_embed::cardenza_amy_finish_block() != 0;
  if (g_amyBlockFromBuses)
  {
    g_amyBusToMix = amy_embed::cardenza_amy_output_ratio() * kAmyChannelToMix;
  }
  else
  {
    if (!g_amyHelperRendered)
      for (int bus = 0; bus <= amy_embed::amy_global.highest_bus; ++bus)
        std::fill_n(amy_embed::fbl[AMY_MAX_CORES - 1][bus], AMY_BLOCK_SIZE * AMY_NCHANS, 0);
    const output_sample_type* block = amy_embed::amy_fill_buffer();
    if (block != nullptr) std::memcpy(g_amyBlock.data(), block, sizeof(std::int16_t) * g_amyBlock.size());
    else std::fill(g_amyBlock.begin(), g_amyBlock.end(), 0);
  }
  g_amyBlockCursor = 0;
  if (effects)
  {
    ProfileSwitch(ProfileStage::AmyMix);
    g_fxHook = {};
    PrepareFxAmyBlockNoLock(plan, true);
  }
  else
  {
    g_fx.blockPrepared = false;
  }
}

// Sampler tracks on the effects path: the legacy per-frame gain ramp and voice mix, with routed
// tracks summed into their bus first and then run through their inserts.
void RenderFxSamplerTracksNoLock(StereoMix mix, float* delaySend, float* reverbSend, std::size_t frames,
                                 const std::array<float, kSynthTrackCount>& targets)
{
  ProfileScope scope(ProfileStage::Own);
  for (std::size_t track = 0; track < g_engines.size(); ++track)
  {
    EngineState& engine = g_engines[track];
    if (!engine.configured || !RendersOwnVoices(engine.kind))
    {
      continue;
    }
    TrackMixState& trackMix = g_trackMix[track];
    const bool routed = g_fx.insertRouted[track];
    if (!routed && !HasActiveSamplerVoices(engine))
    {
      // Where the frame-by-frame ramp would have got to.
      trackMix.samplerGain = ApproachGain(trackMix.samplerGain, targets[track], kTrackGainStepPerFrame * static_cast<float>(frames));
      (void)StepSamplerPanNoLock(trackMix, frames);
      continue;
    }

    if (!routed)
    {
      RenderSamplerTrackNoLock(engine, trackMix, targets[track], mix, frames);
      continue;
    }
    float* bus = g_fx.bus[track].get();
    const float* voices = RenderSamplerVoicesNoLock(engine, trackMix, targets[track], frames);
    std::copy_n(voices, frames, bus);
    const auto pan = StepSamplerPanNoLock(trackMix, frames);
    MixRoutedTrackNoLock(track, bus, mix, delaySend, reverbSend, frames, pan.first, pan.second);
  }
}

// Every path ends here. The block is already rendered, so the limiter knows in advance the first
// sample that would go over and the gain the loudest one needs, and is there in time instead of
// clipping and reacting afterwards: polyphony gets a little quieter rather than distorted, for one
// pass over the block.
std::atomic<LineInput> g_lineInput{nullptr};
std::atomic<bool> g_monoOutput{false};

// The level rider in front of the limiter. When the limiter has to hold a dense mix well below the
// output gain block after block, every drum hit pumps everything else down and the sustained tracks
// disappear under the loud one (DEMO-2 on the board: 2 dB on average, dips of 6 dB, 2026-11-04). Then the
// whole mix comes down slowly instead (2 dB a second while the limiter takes more than 1.5 dB), and goes
// back up slowly (0.5 dB a second) once the limiter is nearly idle again, never below -6 dB, at once in
// silence. The limiter is left with the peaks;
// the balance between the tracks does not change, and a sparse mix never moves it.
float g_levelRider = 1.0f;
constexpr float kRiderFloor = 0.5f;
constexpr float kRiderDownPerFrame = 5.2e-6f;  // -2 dB a second
constexpr float kRiderUpPerFrame = 1.3e-6f;    // +0.5 dB a second
constexpr float kRiderSilence = 0.001f;        // the block's loudest output below -60 dB

// Both channels go through one gain (the louder decides), so the limiter never moves the image.
SYNTH_FX_HOT void LimitOutputNoLock(StereoMix mix, std::int16_t* out, std::size_t frames)
{
  float gain = g_outputGain;
  const float wouldClip = kOutputCeiling / gain;
  float peak = 0.0f;
  float sum = 0.0f;  // an infinity or a NaN anywhere in the block makes it one too: no branch per frame
  std::size_t firstOver = frames;
  for (std::size_t offset = 0; offset < frames; ++offset)
  {
    const float level = (std::max)(std::fabs(mix.left[offset]), std::fabs(mix.right[offset]));
    sum += level;
    if (level > peak)
    {
      peak = level;
      if (level > wouldClip && firstOver == frames) firstOver = offset;
    }
  }
  if (!(sum <= kNonFiniteMixLevel)) [[unlikely]]
  {
    // A NaN would pass the peak (no compare is true for it) and come out at full scale; an infinity
    // would pin the gain at 0. Such samples are silence, and the effects' feedback paths are cleared
    // before the next block (they would keep the NaN going round).
    peak = 0.0f;
    firstOver = frames;
    for (std::size_t offset = 0; offset < frames; ++offset)
    {
      for (float* side : {mix.left + offset, mix.right + offset})
        if (!(std::fabs(*side) <= kNonFiniteMixLevel)) *side = 0.0f;
      const float level = (std::max)(std::fabs(mix.left[offset]), std::fabs(mix.right[offset]));
      if (level > peak)
      {
        peak = level;
        if (level > wouldClip && firstOver == frames) firstOver = offset;
      }
    }
    g_nonFiniteBlocks.fetch_add(1, std::memory_order_relaxed);
    g_clearEffectsState = true;
  }
  // Silent even at full gain: the rider and the limiter are back where they rest, which nobody hears.
  const bool silent = peak * kOutputGain < kRiderSilence;
  if (silent) g_levelRider = 1.0f;
  const float target = kOutputGain * g_levelRider;
  // The release grows with the gain, from at least 60 dB down: a gain a huge spike took to nearly 0 comes
  // back within seconds instead of never.
  const float releaseBase = (std::max)(gain, kOutputGain * 0.001f);
  float next = silent ? kOutputGain : (std::min)(target, gain + releaseBase * kLimiterReleasePerFrame * static_cast<float>(frames));
  if (peak * next > kOutputCeiling)
  {
    next = kOutputCeiling / peak;
  }
  if (!silent && next < target * 0.84f)  // the limiter holds it more than 1.5 dB down
    g_levelRider = (std::max)(kRiderFloor, g_levelRider * (1.0f - kRiderDownPerFrame * static_cast<float>(frames)));
  else if (!silent && next > target * 0.97f)  // a quarter of a decibel
    g_levelRider = (std::min)(1.0f, g_levelRider * (1.0f + kRiderUpPerFrame * static_cast<float>(frames)));
  const std::size_t ramp = next < gain ? (std::min)(frames, (std::max)(firstOver, kLimiterShortestAttackFrames)) : frames;
  const float step = ramp > 0 ? (next - gain) / static_cast<float>(ramp) : 0.0f;
  for (std::size_t offset = 0; offset < ramp; ++offset)
  {
    gain += step;
    out[2 * offset] = FloatToInt16(mix.left[offset] * gain);
    out[2 * offset + 1] = FloatToInt16(mix.right[offset] * gain);
  }
  for (std::size_t offset = ramp; offset < frames; ++offset)
  {
    out[2 * offset] = FloatToInt16(mix.left[offset] * next);
    out[2 * offset + 1] = FloatToInt16(mix.right[offset] * next);
  }
  g_blockOutputPeak = (std::max)(g_blockOutputPeak, peak * (std::max)(g_outputGain, next));
  g_outputGain = next;
}

// Every render path ends here: the line input joins the mix (at unity on the output: the output gain is
// taken out first), then the output gain and the limiter. Nothing after this clips. `mix` holds at most
// one AMY block; `out` takes interleaved stereo.
SYNTH_FX_HOT void WriteOutputNoLock(StereoMix mix, std::int16_t* out, std::size_t frames)
{
  const LineInput line = g_lineInput.load(std::memory_order_relaxed);
  if (line != nullptr)
  {
    constexpr float kLineToMix = 1.0f / 32768.0f / kOutputGain;  // each channel to mix units
    std::array<std::int16_t, 2 * kAmyFramesPerBlock> stereo;
    frames = (std::min)(frames, kAmyFramesPerBlock);
    const std::size_t got = (std::min)(line(stereo.data(), frames), frames);
    for (std::size_t frame = 0; frame < got; ++frame)
    {
      mix.left[frame] += static_cast<float>(stereo[2 * frame]) * kLineToMix;
      mix.right[frame] += static_cast<float>(stereo[2 * frame + 1]) * kLineToMix;
    }
  }
  if (g_monoOutput.load(std::memory_order_relaxed))
  {
    for (std::size_t frame = 0; frame < frames; ++frame)
    {
      const float both = 0.5f * (mix.left[frame] + mix.right[frame]);
      mix.left[frame] = both;
      mix.right[frame] = both;
    }
  }
  LimitOutputNoLock(mix, out, frames);
}

// After a non-finite sample reached the limiter: every feedback path of the effects starts again from
// silence (the memory stays), so a NaN cannot go round for ever.
void ClearEffectsStateIfAskedNoLock()
{
  if (!g_clearEffectsState) return;
  g_clearEffectsState = false;
  if (!g_fx.core) return;
  FxCore& core = *g_fx.core;
  for (auto& inserts : core.inserts) inserts.Reset();
  core.buses.Clear();
  core.master = fx::dsp::MasterChain{};
}

void RenderFxFramesNoLock(std::int16_t* destination, std::size_t frameCount, bool hasAmyEngines)
{
  FxCore& core = *g_fx.core;
  ClearEffectsStateIfAskedNoLock();
  std::array<float, kSynthTrackCount> samplerTargets{};
  for (std::size_t index = 0; index < g_engines.size(); ++index)
  {
    samplerTargets[index] = EffectiveTrackGain(g_trackMix[index]);
  }
  const auto value = [](fx::MasterParam param) { return MasterFxValue(param); };
  fx::dsp::SendBusSettings buses;
  buses.delaySeconds = fx::dsp::DelaySeconds(value(fx::MasterParam::DelayTime), g_fxTempo.load(std::memory_order_relaxed));
  buses.delayFeedback = value(fx::MasterParam::DelayFeedback);
  buses.delayTone = value(fx::MasterParam::DelayTone);
  buses.delayLevel = value(fx::MasterParam::DelayLevel);
  buses.reverbSize = value(fx::MasterParam::ReverbSize);
  buses.reverbDamp = value(fx::MasterParam::ReverbDamp);
  buses.reverbLowCut = value(fx::MasterParam::ReverbLowCut);
  buses.reverbLevel = value(fx::MasterParam::ReverbLevel);

  std::size_t frameIndex = 0;
  while (frameIndex < frameCount)
  {
    std::size_t base = 0;
    std::size_t frames = 0;
    if (hasAmyEngines)
    {
      if (g_amyBlockCursor >= kAmyFramesPerBlock)
      {
        FetchAmyBlockNoLock(true);
      }
      else if (!g_fx.blockPrepared)
      {
        // Joined in the middle of a block rendered without effects: AMY already mixed every voice.
        PrepareFxAmyBlockNoLock({}, false);
      }
      base = g_amyBlockCursor;
      frames = (std::min)(frameCount - frameIndex, kAmyFramesPerBlock - base);
    }
    else
    {
      frames = (std::min)(frameCount - frameIndex, kAmyFramesPerBlock);
      std::fill_n(core.mix.left.data(), frames, 0.0f);
      std::fill_n(core.mix.right.data(), frames, 0.0f);
      std::fill_n(core.delaySend.data(), frames, 0.0f);
      std::fill_n(core.reverbSend.data(), frames, 0.0f);
      g_fx.blockPrepared = false;
    }

    const StereoMix mix = core.mix.Mix().At(base);
    float* delaySend = core.delaySend.data() + base;
    float* reverbSend = core.reverbSend.data() + base;
    UpdateTrackRoutingNoLock();
    RenderFxSamplerTracksNoLock(mix, delaySend, reverbSend, frames, samplerTargets);
    ProfileSwitch(ProfileStage::Buses);
    core.buses.Process(delaySend, reverbSend, mix.left, mix.right, frames, buses);
    ProfileSwitch(ProfileStage::Master);
    core.master.Process(mix.left, mix.right, frames, value(fx::MasterParam::EqLow), value(fx::MasterParam::EqHigh),
                        value(fx::MasterParam::Compressor), value(fx::MasterParam::Tape));
    ProfileSwitch(ProfileStage::Output);
    WriteOutputNoLock(mix, destination + 2 * frameIndex, frames);
    ProfileSwitch(ProfileStage::Meters);
    UpdateFxMetersNoLock(frames, core.buses.DelayPeak(), core.buses.ReverbPeak());
    ProfileSwitch(ProfileStage::Tail);

    if (hasAmyEngines)
    {
      g_amyBlockCursor += frames;
    }
    frameIndex += frames;
  }
}

// Without effects: AMY's stereo block as it is, and the sampler tracks at their pans. Muted sampler
// voices keep running silently, so held notes resume on unmute.
SYNTH_FX_HOT void RenderDryFramesNoLock(std::int16_t* destination, std::size_t frameCount, bool hasAmyEngines, bool hasActiveSamplerVoices)
{
  ClearEffectsStateIfAskedNoLock();
  std::array<float, kSynthTrackCount> samplerTargets{};
  if (hasActiveSamplerVoices)
    for (std::size_t index = 0; index < g_engines.size(); ++index) samplerTargets[index] = EffectiveTrackGain(g_trackMix[index]);
  StereoBlock block;
  const StereoMix mix = block.Mix();
  for (std::size_t frameIndex = 0; frameIndex < frameCount;)
  {
    std::size_t frames = (std::min)(frameCount - frameIndex, kAmyFramesPerBlock);
    if (hasAmyEngines)
    {
      if (g_amyBlockCursor >= kAmyFramesPerBlock)
      {
        FetchAmyBlockNoLock();
      }
      frames = (std::min)(frames, kAmyFramesPerBlock - g_amyBlockCursor);
      ProfileSwitch(ProfileStage::AmyMix);
      ReadAmyBlockNoLock(mix, g_amyBlockCursor, frames);
      g_amyBlockCursor += frames;
    }
    else
    {
      std::fill_n(block.left.data(), frames, 0.0f);
      std::fill_n(block.right.data(), frames, 0.0f);
    }
    if (hasActiveSamplerVoices)
    {
      ProfileSwitch(ProfileStage::Own);
      for (std::size_t index = 0; index < g_engines.size(); ++index)
        if (g_engines[index].configured && RendersOwnVoices(g_engines[index].kind))
          RenderSamplerTrackNoLock(g_engines[index], g_trackMix[index], samplerTargets[index], mix, frames);
    }
    ProfileSwitch(ProfileStage::Output);
    WriteOutputNoLock(mix, destination + 2 * frameIndex, frames);
    ProfileSwitch(ProfileStage::Tail);
    frameIndex += frames;
  }
}

std::size_t RenderFramesNoLock(std::int16_t* destination, std::size_t frameCount)
{
  if (destination == nullptr)
  {
    return 0;
  }
  g_blockOutputPeak = 0.0f;

  // A SoundFont track's next patch, once the notes of the old one have faded (in the block before):
  // before the events, so the track's events that waited for it are played in this block.
  for (EngineState& engine : g_engines)
    if (engine.soundFont) SwapSoundFontProgramNoLock(*engine.soundFont);
  ProfileSwitch(ProfileStage::Drain);
  (void)DrainPendingEvents(kEventBlockMicros, HeavyEventFitsNoLock());
  ProfileSwitch(ProfileStage::Events);
  // Vocal tracks count time whether they sound or not (a word key waits only so long for its note).
  for (EngineState& engine : g_engines)
    if (engine.vocal) engine.vocal->Tick(frameCount);
  UpdateFxNoLock();

  SettleIdleSamplerGainsNoLock();

  const bool hasAmyEngines = HasAmyEnginesNoLock();
  // With AMY tracks the MACRO, SoundFont and Vocal voices are budgeted beside AMY's, once AMY's are known for
  // the block.
  if (!hasAmyEngines) KeepOwnVoicesWithinBudgetNoLock(0.0f);
  const bool hasActiveSamplerVoices = HasActiveSamplerVoicesNoLock();
  PublishSampleStreamsNoLock();
  // The effects path starts as soon as anything needs it and ends on an AMY block boundary once
  // nothing is routed, the master chain is neutral and the delay and reverb tails have died out.
  UpdateTrackRoutingNoLock();
  const bool wanted = FxFloatPathWantedNoLock();
  if (wanted)
  {
    g_fx.floatPath = true;
  }
  std::size_t done = 0;
  if (g_fx.floatPath && !wanted)
  {
    // The AMY block in progress was rendered for the effects path: it finishes there (a caller whose
    // blocks do not line up with AMY's may end in the middle of one every time).
    if (hasAmyEngines && g_amyBlockCursor < kAmyFramesPerBlock)
    {
      done = (std::min)(frameCount, kAmyFramesPerBlock - g_amyBlockCursor);
      RenderFxFramesNoLock(destination, done, true);
    }
    if (!hasAmyEngines || g_amyBlockCursor >= kAmyFramesPerBlock)
    {
      g_fx.floatPath = false;
      g_fx.blockPrepared = false;
    }
  }
  if (g_fx.floatPath)
  {
    if (done < frameCount) RenderFxFramesNoLock(destination + 2 * done, frameCount - done, hasAmyEngines);
    ProfileSwitch(ProfileStage::Meters);
    UpdateMetersNoLock(frameCount);
    return frameCount;
  }
  if (done < frameCount)
  {
    std::int16_t* rest = destination + 2 * done;
    UpdateFxMetersNoLock(frameCount - done, 0.0f, 0.0f);
    if (!hasAmyEngines && !hasActiveSamplerVoices && g_lineInput.load(std::memory_order_relaxed) == nullptr)
      std::fill_n(rest, 2 * (frameCount - done), std::int16_t{0});
    else
      RenderDryFramesNoLock(rest, frameCount - done, hasAmyEngines, hasActiveSamplerVoices);
  }
  ProfileSwitch(ProfileStage::Meters);
  UpdateMetersNoLock(frameCount);
  return frameCount;
}

}  // namespace

void EnsureEngine(std::size_t engineIndex, SynthEngineKind kind)
{
  if (engineIndex >= g_engines.size())
  {
    return;
  }

  PendingEvent event;
  event.type = PendingEventType::EnsureEngine;
  event.engineIndex = engineIndex;
  event.kind = kind;
  QueuePendingEvent(std::move(event));
}

void SetEnginePreset(std::size_t engineIndex, std::string_view presetId)
{
  if (engineIndex >= g_engines.size())
  {
    return;
  }

  PendingEvent event;
  event.type = PendingEventType::SetPreset;
  event.engineIndex = engineIndex;
  event.text = presetId;
  QueuePendingEvent(std::move(event));
}

void SetEngineParameter(std::size_t engineIndex, std::string_view parameterId, int value)
{
  if (engineIndex >= g_engines.size())
  {
    return;
  }

  PendingEvent event;
  event.type = PendingEventType::SetParameter;
  event.engineIndex = engineIndex;
  event.value = value;
  event.text = parameterId;
  QueuePendingEvent(std::move(event));
}

void SetSamplerFrames(std::size_t engineIndex, SharedSampleBuffer frames, std::uint32_t sampleRate)
{
  if (engineIndex >= g_engines.size())
  {
    return;
  }

  PendingEvent event;
  event.type = PendingEventType::SetSamplerFrames;
  event.engineIndex = engineIndex;
  event.frames = std::move(frames);
  event.sampleRate = sampleRate;
  QueuePendingEvent(std::move(event));
}

void SetSoundFontProgram(std::size_t engineIndex, std::shared_ptr<const sf2::Program> program)
{
  if (engineIndex >= g_engines.size())
  {
    return;
  }

  PendingEvent event;
  event.type = PendingEventType::SetSoundFontProgram;
  event.engineIndex = engineIndex;
  // Worked out here, on the caller's thread: the render thread only takes the number.
  event.gain = SoundFontLevelGain(program.get());
  event.program = std::move(program);
  QueuePendingEvent(std::move(event));
}

void CollectSoundFontPrograms()
{
  std::uint32_t tail = g_letGoTail.load(std::memory_order_relaxed);
  const std::uint32_t head = g_letGoHead.load(std::memory_order_acquire);
  for (; tail != head; ++tail)
  {
    g_letGoPrograms[tail % kLetGoPrograms].reset();
    g_letGoTail.store(tail + 1, std::memory_order_release);
  }
  std::uint32_t packTail = g_letGoPackTail.load(std::memory_order_relaxed);
  const std::uint32_t packHead = g_letGoPackHead.load(std::memory_order_acquire);
  for (; packTail != packHead; ++packTail)
  {
    g_letGoPacks[packTail % kLetGoPacks].reset();
    g_letGoPackTail.store(packTail + 1, std::memory_order_release);
  }
}

void SetVocalPack(std::size_t engineIndex, vocal::PackRef pack)
{
  if (engineIndex >= g_engines.size())
  {
    return;
  }

  PendingEvent event;
  event.type = PendingEventType::SetVocalPack;
  event.engineIndex = engineIndex;
  event.pack = std::move(pack);
  QueuePendingEvent(std::move(event));
}

void NoteOn(std::size_t engineIndex, std::uint8_t note, std::uint8_t velocity)
{
  if (engineIndex >= g_engines.size() || note > 127)
  {
    return;
  }

  PendingEvent event;
  event.type = PendingEventType::NoteOn;
  event.engineIndex = engineIndex;
  event.note = note;
  event.velocity = velocity;
  QueuePendingEvent(std::move(event));
}

void NoteOff(std::size_t engineIndex, std::uint8_t note)
{
  if (engineIndex >= g_engines.size() || note > 127)
  {
    return;
  }

  PendingEvent event;
  event.type = PendingEventType::NoteOff;
  event.engineIndex = engineIndex;
  event.note = note;
  QueuePendingEvent(std::move(event));
}

void AllNotesOff(std::size_t engineIndex)
{
  if (engineIndex >= g_engines.size())
  {
    return;
  }

  PendingEvent event;
  event.type = PendingEventType::AllNotesOff;
  event.engineIndex = engineIndex;
  QueuePendingEvent(std::move(event));
}

void SetTrackGain(std::size_t engineIndex, float gain)
{
  if (engineIndex >= g_engines.size())
  {
    return;
  }

  // NaN and negative values close the fader.
  gain = gain > 0.0f ? (std::min)(gain, 1.0f) : 0.0f;
  PendingEvent event;
  event.type = PendingEventType::SetTrackGain;
  event.engineIndex = engineIndex;
  event.gain = gain;
  // Publish and queue under one lock, so concurrent setters cannot reorder the two.
  std::lock_guard<std::mutex> lock(g_pendingEventMutex);
  if (g_publishedMix[engineIndex].gain.exchange(gain, std::memory_order_relaxed) != gain)
  {
    g_pendingEvents.push_back(std::move(event));
    g_pendingEventCount.store(static_cast<std::uint32_t>(g_pendingEvents.size()), std::memory_order_relaxed);
  }
}

float TrackGain(std::size_t engineIndex)
{
  return engineIndex < g_publishedMix.size() ? g_publishedMix[engineIndex].gain.load(std::memory_order_relaxed) : 1.0f;
}

void SetTrackMuted(std::size_t engineIndex, bool muted)
{
  if (engineIndex >= g_engines.size())
  {
    return;
  }

  PendingEvent event;
  event.type = PendingEventType::SetTrackMuted;
  event.engineIndex = engineIndex;
  event.value = muted ? 1 : 0;
  std::lock_guard<std::mutex> lock(g_pendingEventMutex);
  if (g_publishedMix[engineIndex].muted.exchange(muted, std::memory_order_relaxed) != muted)
  {
    g_pendingEvents.push_back(std::move(event));
    g_pendingEventCount.store(static_cast<std::uint32_t>(g_pendingEvents.size()), std::memory_order_relaxed);
  }
}

bool TrackMuted(std::size_t engineIndex)
{
  return engineIndex < g_publishedMix.size() && g_publishedMix[engineIndex].muted.load(std::memory_order_relaxed);
}

void SetTrackPan(std::size_t engineIndex, int pan)
{
  if (engineIndex >= g_engines.size())
  {
    return;
  }

  pan = std::clamp(pan, kTrackPanLeft, kTrackPanRight);
  PendingEvent event;
  event.type = PendingEventType::SetTrackPan;
  event.engineIndex = engineIndex;
  event.value = pan;
  std::lock_guard<std::mutex> lock(g_pendingEventMutex);
  if (g_publishedMix[engineIndex].pan.exchange(pan, std::memory_order_relaxed) != pan)
  {
    g_pendingEvents.push_back(std::move(event));
    g_pendingEventCount.store(static_cast<std::uint32_t>(g_pendingEvents.size()), std::memory_order_relaxed);
  }
}

int TrackPan(std::size_t engineIndex)
{
  return engineIndex < g_publishedMix.size() ? g_publishedMix[engineIndex].pan.load(std::memory_order_relaxed) : kTrackPanCenter;
}

float TrackActivity(std::size_t engineIndex)
{
  return engineIndex < g_publishedMix.size() ? g_publishedMix[engineIndex].activity.load(std::memory_order_relaxed) : 0.0f;
}

std::int32_t ChopPlayhead(std::size_t engineIndex)
{
  return engineIndex < g_chopPlayhead.size() ? g_chopPlayhead[engineIndex].load(std::memory_order_relaxed) - 1 : -1;
}

float OutputPeak()
{
  return g_outputPeak.load(std::memory_order_relaxed);
}

void SetMasterFx(fx::MasterParam param, int value)
{
  const auto index = static_cast<std::size_t>(param);
  if (index >= fx::kMasterParamCount)
  {
    return;
  }
  value = std::clamp(value, fx::kMasterParams[index].minValue, fx::kMasterParams[index].maxValue);
  PendingEvent event;
  event.type = PendingEventType::SetMasterFx;
  event.engineIndex = kGlobalEventIndex;  // never waits behind a track's heavy event or patch swap
  event.note = static_cast<std::uint8_t>(index);
  event.value = value;
  // Publish and queue under one lock, so concurrent setters cannot reorder the two.
  std::lock_guard<std::mutex> lock(g_pendingEventMutex);
  if (g_publishedMasterFx[index].exchange(value, std::memory_order_relaxed) != value)
  {
    g_pendingEvents.push_back(std::move(event));
    g_pendingEventCount.store(static_cast<std::uint32_t>(g_pendingEvents.size()), std::memory_order_relaxed);
  }
}

int MasterFx(fx::MasterParam param)
{
  const auto index = static_cast<std::size_t>(param);
  return index < fx::kMasterParamCount ? g_publishedMasterFx[index].load(std::memory_order_relaxed) : 0;
}

void SetTempo(float bpm)
{
  if (bpm > 0.0f && std::isfinite(bpm))
  {
    g_fxTempo.store(bpm, std::memory_order_relaxed);
  }
}

float FxReturnLevel(std::size_t bus)
{
  return bus < fx::kBusCount ? g_fxReturnLevel[bus].load(std::memory_order_relaxed) : 0.0f;
}

bool FxBusAvailable(std::size_t bus)
{
  return bus < fx::kBusCount && !g_fxBusFailed[bus].load(std::memory_order_relaxed);
}

void SuspendEffects()
{
  std::lock_guard<std::mutex> lock(g_renderMutex);

  if (g_fxSuspended++ > 0) return;
  // The float path and the voice hook point into the core: both end first.
  g_fx.floatPath = false;
  g_fx.blockPrepared = false;
  g_fxHook = {};
  g_fx.routed.fill(false);
  g_fx.insertRouted.fill(false);
  for (auto& bus : g_fx.bus) bus.reset();
  g_fx.core.reset();
}

void RetryEffects()
{
  std::lock_guard<std::mutex> lock(g_renderMutex);
  g_fx.dirty = true;
}

// While the output holds nothing renders, so a patch waiting for its track's voices to fade would wait
// the whole hold, and the track's events with it (DrainPendingEvents keeps them behind the swap): the
// new project's engine and settings for that track would come only after the hold, as heavy events
// with the output live. Nothing is heard now, so the patch takes over at once.
static void SwapHeldSoundFontsNoLock()
{
  if (!g_outputHeld.load(std::memory_order_acquire)) return;
  for (EngineState& engine : g_engines)
    if (engine.soundFont) SwapSoundFontProgramNoLock(*engine.soundFont, true);
}

void ResumeEffects()
{

  // The new project's events first, a batch at a time while the effects still rest, so the audio task
  // renders between the batches (all of them under one hold of the lock ran the output dry when a
  // project loaded).
  for (bool more = true; more;)
  {
    std::lock_guard<std::mutex> lock(g_renderMutex);
    SwapHeldSoundFontsNoLock();
    more = DrainPendingEvents(kEventBlockMicros);
  }
  std::lock_guard<std::mutex> lock(g_renderMutex);
  if (g_fxSuspended == 0 || --g_fxSuspended > 0) return;
  // The memory is taken here and now, with the settings already sent, so whatever the caller does
  // next sees the heap as it is (from the render thread it came a moment later, while the next
  // project was being built).
  g_fx.dirty = true;
  DrainPendingEvents();
  UpdateFxNoLock();
}

void WarmUp()
{
#if defined(ESP_PLATFORM)
  // While the output holds (a project being built) what the engine just queued is applied here and
  // now; otherwise the audio task applies it, the heavy events when the output can spare their time.
  // Rendering a block here instead held the lock for 20-25 ms (from the UI's core, beside the helper),
  // ran the output dry and clicked at every project load (the stress test, 2026-11-04).
  if (!g_outputHeld.load(std::memory_order_acquire)) return;
  for (bool more = true; more;)
  {
    std::lock_guard<std::mutex> lock(g_renderMutex);
    SwapHeldSoundFontsNoLock();
    more = DrainPendingEvents(kEventBlockMicros);
  }
#else
  std::array<std::int16_t, 2 * kAmyFramesPerBlock> scratch{};
  std::lock_guard<std::mutex> lock(g_renderMutex);
  (void)RenderFramesNoLock(scratch.data(), kAmyFramesPerBlock);
#endif
}

namespace {

// If it still does not fit (the budget, KeepVoicesWithinBudgetNoLock, guessed wrong): the sound must
// never fall behind time, because that is what makes everything slow down and break up. Rendering that
// keeps taking longer than it lasts sheds a voice (RenderLoad): the one the budget would choose, faded.
RenderLoad g_renderLoad;
std::atomic<std::uint32_t> g_shedVoices{0};

std::int64_t RenderClockMicros()
{
#if defined(ESP_PLATFORM)
  return esp_timer_get_time();
#else
  return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
#endif
}

// When rendering still cannot keep up (RenderLoad, a safety net behind the budget): the same voice the
// budget would choose, faded out over the next block.
bool ShedVoiceNoLock()
{
  // The output has lost 12 ms to the speaker (RenderLoad): a held note may go too, tails first. From
  // the track with the most voices, an AMY track or a MACRO, SoundFont or Vocal track (that one when they have
  // as many: its voices are the dearer).
  std::array<int, kSynthTrackCount> amySounding{};
  for (std::size_t index = 0; index < g_voiceRunCount; ++index)
  {
    const VoiceRun& run = g_voiceRuns[index];
    if (run.track < kSynthTrackCount && run.from < g_amyOscTrack.size() && VoiceSounding(run.from)) ++amySounding[run.track];
  }
  const int amyMost = *std::max_element(amySounding.begin(), amySounding.end());
  const int ownMost = BusiestOwnVoiceTrackNoLock();
  if (ownMost > 0 && ownMost >= amyMost && FadeOwnVoiceNoLock())
  {
    g_shedVoices.fetch_add(1, std::memory_order_relaxed);
    return true;
  }
  const int victim = VoiceFadeVictimNoLock();
  if (victim < 0)
  {
    if (!FadeOwnVoiceNoLock()) return false;
    g_shedVoices.fetch_add(1, std::memory_order_relaxed);
    return true;
  }
  CountGivenUpNoLock(static_cast<std::uint16_t>(victim));
  MarkVoiceFading(static_cast<std::uint16_t>(victim));
  g_shedVoices.fetch_add(1, std::memory_order_relaxed);
  return true;
}

std::array<std::array<std::atomic<std::uint32_t>, 4>, kSynthTrackCount> g_heldNotes{};
std::array<std::atomic<std::uint32_t>, kSynthTrackCount> g_vocalStatus{};
std::atomic<std::uint32_t> g_orphanVoices{0};
std::uint32_t g_orphanVoiceCheckBlocks = 0;

void PublishHeldNotesNoLock()
{
  for (std::size_t track = 0; track < g_engines.size(); ++track)
  {
    const EngineState& engine = g_engines[track];
    std::array<std::uint32_t, 4> held{};
    if (engine.configured && engine.kind != SynthEngineKind::Drums)
    {
      if (UsesAmy(engine.kind))
      {
        AddActiveNoteBits(engine, held);
      }
      else if (engine.kind == SynthEngineKind::SoundFont)
      {
        if (engine.soundFont) engine.soundFont->track.AddHeldNotes(held);
      }
      else if (engine.kind == SynthEngineKind::Plaits)
      {
        if (engine.plaits) engine.plaits->AddHeldNotes(held);
      }
      else if (engine.kind == SynthEngineKind::Vocal)
      {
        // The keys held (a word key never is one).
        if (engine.vocal) engine.vocal->AddHeldNotes(held);
      }
      else
      {
        for (const SamplerVoice& voice : engine.samplerVoices)
          if (voice.active && !voice.releasing) held[voice.note / 32] |= 1u << (voice.note % 32);
      }
    }
    for (std::size_t word = 0; word < held.size(); ++word) g_heldNotes[track][word].store(held[word], std::memory_order_relaxed);
    // The word a vocal track sings, in one 32-bit value (the word + 1, and the low 16 bits of the count
    // of words started).
    std::uint32_t status = 0;
    if (engine.configured && engine.kind == SynthEngineKind::Vocal && engine.vocal)
    {
      const vocal::Status now = engine.vocal->CurrentStatus();
      status = static_cast<std::uint32_t>(now.singing + 1) | (now.onsets & 0xFFFFu) << 16;
    }
    g_vocalStatus[track].store(status, std::memory_order_relaxed);
  }
}

// A track that holds no note has no voice in its held part: if AMY has one (its voice table and ours
// disagree), it gets a note-off from here. About three times a second is plenty for a safety net.
void ReleaseOrphanVoicesNoLock()
{
  if (++g_orphanVoiceCheckBlocks < 64 || !g_amyInitialized) return;
  g_orphanVoiceCheckBlocks = 0;
  for (EngineState& engine : g_engines)
  {
    if (!engine.configured || !UsesAmy(engine.kind) || engine.kind == SynthEngineKind::Drums) continue;
    if (std::any_of(engine.activeNotes.begin(), engine.activeNotes.end(), [](bool active) { return active; }))
    {
      engine.orphanVoiceSeen = false;
      continue;
    }
    std::array<std::uint16_t, MAX_VOICES_PER_INSTRUMENT> voices{};
    const int voiceCount = amy_embed::instrument_get_num_voices(engine.synthId, voices.data());
    const auto held = [](const amy_embed::synthinfo* root) {
      return root != nullptr && root->status == SYNTH_AUDIBLE && root->note_off_clock == std::numeric_limits<std::uint32_t>::max();
    };
    bool orphan = false;
    for (int voice = 0; voice < voiceCount && !orphan; ++voice) orphan = held(amy_embed::synth[amy_embed::voice_to_base_osc[voices[voice]]]);
    // Second look: a note-off just sent may still be on its way through AMY's queue.
    const bool confirmed = orphan && engine.orphanVoiceSeen;
    engine.orphanVoiceSeen = orphan && !confirmed;
    if (!confirmed) continue;
    g_orphanVoices.fetch_add(1, std::memory_order_relaxed);
    // Through the voice table for the notes it knows, and to the voices themselves for the ones it
    // has lost: a table that disagrees with the voices is how they got here.
    amy_event event = amy_default_event();
    event.synth = static_cast<std::uint8_t>(engine.synthId);
    event.velocity = 0;
    amy_add_event(&event);
    for (int voice = 0; voice < voiceCount; ++voice)
    {
      const std::uint16_t base = amy_embed::voice_to_base_osc[voices[voice]];
      if (!held(amy_embed::synth[base])) continue;
      // AMY's events no longer name a voice: a note-off to the voice's first oscillator is what a
      // voice's note-off was (its filter and envelope live there).
      amy_event release = amy_default_event();
      release.osc = base;
      release.velocity = 0;
      amy_add_event(&release);
    }
  }
}

}  // namespace

std::size_t RenderStereoFrames(std::int16_t* destination, std::size_t frameCount)
{
  if (destination == nullptr || frameCount == 0)
  {
    return 0;
  }
#if defined(ESP_PLATFORM)
  const std::int64_t asked = RenderClockMicros();
  if (g_outputHeld.load(std::memory_order_acquire) && g_holdRequests.load(std::memory_order_acquire) > 0)
  {
    // A project is being built: silence, without the render lock; it costs nothing, so the queue fills.
    std::fill_n(destination, 2 * frameCount, std::int16_t{0});
    g_outputAheadMicros = kOutputQueueMicros;
    g_renderEndMicros = RenderClockMicros();
    return frameCount;
  }
  // What the audio task did since the last block (wrote it, sent it to a computer, was kept from its core):
  // time the queue lost, unless it was long enough to say the write waited for room in a full queue.
  if (g_renderEndMicros != 0)
  {
    const std::int64_t outside = asked - g_renderEndMicros;
    g_outputAheadMicros = outside >= kWriteWaitedMicros ? kOutputQueueMicros : (std::max)(0.0f, g_outputAheadMicros - static_cast<float>(outside));
  }
#endif
  std::lock_guard<std::mutex> lock(g_renderMutex);
  ProfileBegin(frameCount);

  const std::int64_t start = RenderClockMicros();
  g_heavyEventApplied = false;
  const std::size_t rendered = RenderFramesNoLock(destination, frameCount);
  ProfileSwitch(ProfileStage::Tail);

  const std::int64_t elapsed = RenderClockMicros() - start;
  const std::int64_t budget = static_cast<std::int64_t>(frameCount) * 1000000 / kSampleRate;
  // Everything but the voices (AMY's and the MACRO, SoundFont and Vocal tracks'), for the voice budget: one
  // block per call is the case that tells, and one that applied a heavy event (an engine or a preset set
  // up, 20 ms) says nothing about the next. Up quickly, down slowly: what a block costs besides the voices
  // comes in bursts (notes set up, a send waking the reverb), and voices planned against a low estimate are
  // what runs the queue dry; a block longer than a block counts as one.
  if (frameCount == kAmyFramesPerBlock && !g_heavyEventApplied)
  {
    const float overhead = (std::min)(static_cast<float>(elapsed - g_voicePhaseMicros) - g_ownVoicePhaseMicros, kBlockMicros);
    g_overheadMicros += (overhead > g_overheadMicros ? kOverheadRiseGain : kOverheadFallGain) * (overhead - g_overheadMicros);
  }
  g_voicePhaseMicros = 0;
  g_ownVoicePhaseMicros = 0.0f;
  if (frameCount == kAmyFramesPerBlock)
  {
    constexpr float kTarget = kVoiceBudgetShare * kBlockMicros;
    g_renderAverageMicros += 0.05f * (static_cast<float>(elapsed) - g_renderAverageMicros);
    g_budgetScale = (std::clamp)(g_budgetScale + kBudgetScaleGain * (kTarget - g_renderAverageMicros) / kTarget, kBudgetScaleFloor, 1.0f);
  }
  if (g_renderLoad.Add(elapsed, budget)) (void)ShedVoiceNoLock();
  PublishHeldNotesNoLock();
  ReleaseOrphanVoicesNoLock();

  ProfileEnd();

#if defined(ESP_PLATFORM)
  // What the output gained or lost on the speaker with this block, waiting for the lock included.
  g_renderEndMicros = RenderClockMicros();
  g_outputAheadMicros = (std::clamp)(g_outputAheadMicros + static_cast<float>(budget - (g_renderEndMicros - asked)), 0.0f, kOutputQueueMicros);
  // Into the hold: this block fades out, the next ones are silence. Out of it: the first fades in.
  const bool holdWanted = g_holdRequests.load(std::memory_order_acquire) > 0;
  const bool held = g_outputHeld.load(std::memory_order_relaxed);
  if (holdWanted != held && rendered > 0)
  {
    for (std::size_t frame = 0; frame < rendered; ++frame)
    {
      const std::int32_t weight = static_cast<std::int32_t>(holdWanted ? rendered - frame : frame);
      for (std::size_t channel = 2 * frame; channel < 2 * frame + 2; ++channel)
        destination[channel] = static_cast<std::int16_t>(static_cast<std::int32_t>(destination[channel]) * weight / static_cast<std::int32_t>(rendered));
    }
    g_outputHeld.store(holdWanted, std::memory_order_release);
  }
#endif
  return rendered;
}

std::size_t RenderFrames(std::int16_t* destination, std::size_t frameCount)
{
  if (destination == nullptr)
  {
    return 0;
  }
  std::array<std::int16_t, 2 * kAmyFramesPerBlock> stereo;
  for (std::size_t done = 0; done < frameCount;)
  {
    const std::size_t frames = (std::min)(frameCount - done, kAmyFramesPerBlock);
    (void)RenderStereoFrames(stereo.data(), frames);
    for (std::size_t frame = 0; frame < frames; ++frame)
      destination[done + frame] = static_cast<std::int16_t>((static_cast<std::int32_t>(stereo[2 * frame]) + stereo[2 * frame + 1]) / 2);
    done += frames;
  }
  return frameCount;
}

void HoldOutput()
{
#if defined(ESP_PLATFORM)
  if (g_holdRequests.fetch_add(1, std::memory_order_acq_rel) > 0) return;
  // The audio task fades out within a block or two; without one running (paused for the microphone,
  // not started yet) this gives up after a while and the building goes on as it would have.
  for (int waited = 0; waited < 8 && !g_outputHeld.load(std::memory_order_acquire); ++waited)
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
#endif
}

void ReleaseOutput()
{
#if defined(ESP_PLATFORM)
  g_holdRequests.fetch_sub(1, std::memory_order_acq_rel);
#endif
}

void SetMonoOutput(bool mono)
{
  g_monoOutput.store(mono, std::memory_order_relaxed);
}

bool MonoOutput()
{
  return g_monoOutput.load(std::memory_order_relaxed);
}

void SetLineInput(LineInput input)
{
  g_lineInput.store(input, std::memory_order_relaxed);
}

bool ShedVoice()
{
  std::lock_guard<std::mutex> lock(g_renderMutex);
  return ShedVoiceNoLock();
}

std::uint32_t ShedVoiceCount()
{
  return g_shedVoices.load(std::memory_order_relaxed);
}

std::uint32_t NonFiniteBlockCount()
{
  return g_nonFiniteBlocks.load(std::memory_order_relaxed);
}

std::uint32_t FadedVoiceCount()
{
  return g_fadedVoices.load(std::memory_order_relaxed);
}

RenderModel CurrentRenderModel()
{
  RenderModel model;
  model.dx7Micros = g_runCostMicros[static_cast<std::size_t>(SynthEngineKind::Dx7)];
  model.junoMicros = g_runCostMicros[static_cast<std::size_t>(SynthEngineKind::Juno)];
  model.drumsMicros = g_runCostMicros[static_cast<std::size_t>(SynthEngineKind::Drums)];
  model.waveMicros = g_runCostMicros[static_cast<std::size_t>(SynthEngineKind::Wave)];
  for (std::size_t track = 0; track < kSynthTrackCount; ++track)
  {
    const auto kind = static_cast<SynthEngineKind>(g_ownVoiceKind[track].load(std::memory_order_relaxed));
    if (kind == SynthEngineKind::Plaits) model.plaitsMicros = (std::max)(model.plaitsMicros, g_ownVoiceMicros[track]);
    if (kind == SynthEngineKind::SoundFont) model.soundFontMicros = (std::max)(model.soundFontMicros, g_ownVoiceMicros[track]);
    if (kind == SynthEngineKind::Vocal) model.vocalMicros = (std::max)(model.vocalMicros, g_ownVoiceMicros[track]);
  }
  model.overheadMicros = g_overheadMicros;
  model.budgetScale = g_budgetScale;
  return model;
}

RenderProfile TakeRenderProfile()
{
  std::lock_guard<std::mutex> lock(g_renderMutex);
  const RenderProfile profile = g_profile.totals;
  g_profile.totals = RenderProfile{};
  return profile;
}

const char* RenderProfileStageName(std::size_t stage)
{
  static constexpr std::array<const char*, RenderProfile::kStages> kNames{
      {"ev", "dr", "ga", "dl", "pl", "vo", "hw", "fi", "am", "ow", "in", "bu", "ma", "ou", "mt", "tl"}};
  return stage < kNames.size() ? kNames[stage] : "?";
}

void WaveCycle(int waveIndex, float position, std::int8_t* points, std::size_t count)
{
  if (points == nullptr || count == 0) return;
  position = std::clamp(position, 0.0f, 1.0f);
  if (waveIndex >= 0 && waveIndex < wave::kWavetableCount && waveIndex < static_cast<int>(amy_embed::pcm_wavetable_samples))
  {
    // As AMY renders it (render_wavetable): 256 samples a cycle, the two cycles around POSITION crossed.
    constexpr std::size_t kCycle = 256;
    const amy_embed::pcm_map_t& table = amy_embed::pcm_map[amy_embed::pcm_wavetable_base + waveIndex];
    const int cycles = static_cast<int>(table.length / kCycle);
    if (cycles >= 2)
    {
      const float place = position * static_cast<float>(cycles - 1);
      const int cycle = (std::min)(static_cast<int>(place), cycles - 2);
      const float blend = place - static_cast<float>(cycle);
      const std::int16_t* samples = amy_embed::pcm + table.offset + static_cast<std::size_t>(cycle) * kCycle;
      for (std::size_t index = 0; index < count; ++index)
      {
        const std::size_t at = index * kCycle / count;
        const float value = static_cast<float>(samples[at]) * (1.0f - blend) + static_cast<float>(samples[at + kCycle]) * blend;
        points[index] = static_cast<std::int8_t>(std::clamp(value / 258.0f, -127.0f, 127.0f));
      }
      return;
    }
  }
  for (std::size_t index = 0; index < count; ++index)
  {
    const float phase = (static_cast<float>(index) + 0.5f) / static_cast<float>(count);
    float value = 0.0f;
    switch (waveIndex)
    {
      case wave::kSaw: value = 1.0f - 2.0f * phase; break;
      // The width POSITION gives it (WaveOscillatorNoLock): a square at 0, thin at 1.
      case wave::kPulse: value = phase < 0.5f + 0.45f * position ? 1.0f : -1.0f; break;
      case wave::kTriangle: value = phase < 0.5f ? 4.0f * phase - 1.0f : 3.0f - 4.0f * phase; break;
      default: value = std::sin(kTwoPi * phase); break;
    }
    points[index] = static_cast<std::int8_t>(value * 127.0f);
  }
}

GivenUpVoices GivenUpVoiceCounts()
{
  return {g_lostTails.load(std::memory_order_relaxed), g_lostHeld.load(std::memory_order_relaxed),
          g_lostUnheard.load(std::memory_order_relaxed) + g_droppedNoteOns.load(std::memory_order_relaxed), g_lostStolen.load(std::memory_order_relaxed)};
}

NoteSet HeldNotes(std::size_t engineIndex)
{
  NoteSet held{};
  if (engineIndex >= g_heldNotes.size()) return held;
  for (std::size_t word = 0; word < held.size(); ++word) held[word] = g_heldNotes[engineIndex][word].load(std::memory_order_relaxed);
  return held;
}

vocal::Status VocalStatus(std::size_t engineIndex)
{
  vocal::Status status;
  if (engineIndex >= g_vocalStatus.size()) return status;
  const std::uint32_t packed = g_vocalStatus[engineIndex].load(std::memory_order_relaxed);
  status.singing = static_cast<std::int16_t>(static_cast<int>(packed & 0xFFFFu) - 1);
  status.onsets = packed >> 16;
  return status;
}

std::uint32_t ReleasedOrphanVoiceCount()
{
  return g_orphanVoices.load(std::memory_order_relaxed);
}

int PlaitsVoiceCount(std::size_t engineIndex)
{
  return engineIndex < g_plaitsVoiceCount.size() ? g_plaitsVoiceCount[engineIndex].load(std::memory_order_relaxed) : 0;
}

}  // namespace synth::audio
