#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

#include "Applications/Application.h"
#include "Applications/Synth/Runtime/SessionStore.h"
#include "Applications/Synth/Runtime/ProjectStorage.h"
#include "Applications/Synth/Runtime/Sampler/SamplerManager.h"
#include "Applications/Synth/Runtime/Sequencer/SynthSequencer.h"
#include "Applications/Synth/Runtime/SynthRack.h"
#include "Applications/Synth/UI/Groove/GrooveController.h"
#include "Applications/Synth/UI/Groove/GrooveHost.h"
#include "Applications/Synth/UI/Groove/Render/Animator.h"

namespace apps {

// The Cardenza groovebox: four engine tracks, the step sequencer, sampler, mixer and project
// storage behind the terminal / dither UI in Applications/Synth/UI/Groove.
//
// Storage (docs/app-storage-protocol.md), on the SD card only, below Apps/CardenzaSynth/: projects in
// Projects/, preset banks in Presets/<engine>/, samples in Samples/. SELECT and the recording gain are
// app settings in Settings/synth.cfg; the log and the theme are device settings in Settings/system.cfg
// (volume, key lights and screen are the board's: CardenzaHAL's settings, the HOME menu's)
// (os::storage). Neither changes when a project is loaded or created. The working state is the
// autosave in Session/ (SessionStore): written once changes settle and on Suspend, restored by Setup.
// A start that finds nothing of this app opens the demo project LOFI RAIN instead (synth::demo). A
// run that starts without a card says so and saves nothing (os::storage::CardMissingThisRun).
class GrooveApp : public app::Application, public groove::Host {
public:
  GrooveApp();
  ~GrooveApp() override;

  void Setup(const std::vector<std::string>& args) override;
  void Suspend() override;
  void Tick() override;
  void UpdateLeds() override;
  void RenderFrame() override;
  void HandleMatrixKeyEvent(std::size_t row, std::size_t column, bool pressed) override;
  std::uint32_t EndedOrphanNotes() const { return endedOrphanNotes_; }
  std::uint32_t loggedShedVoices_ = 0;
  std::uint32_t loggedNonFiniteBlocks_ = 0;

  // Tests replace the wall clock to make hold and repeat timing deterministic.
  // The app's clock (tests give theirs); the sampler's previews follow it too.
  void UseClock(std::uint32_t (*clock)())
  {
    clock_ = clock;
    sampler_.UseClock(clock);
  }
  // Tests stand in for the device heap (free bytes, largest free block) to run out of memory on
  // purpose; nullptr is the real heap (unlimited on the host).
  using HeapProbe = void (*)(std::size_t& freeBytes, std::size_t& largestBlock);
  void UseHeapProbe(HeapProbe probe) { heapProbe_ = probe; }

  // Writes the autosave now if something changed (not during a sample recording). The web host calls
  // it when the page is hidden or closed, where waiting for the changes to settle would lose them.
  void FlushSession();

  groove::Controller& Ui() { return controller_; }
  const groove::Controller& Ui() const { return controller_; }
  synth::SynthRack& Rack() { return rack_; }

  // Host
  synth::ISynthEngine* Engine(std::size_t track) override;
  const synth::ISynthEngine* Engine(std::size_t track) const override;
  synth::SynthEngineKind EngineKind(std::size_t track) const override;
  bool SwitchEngine(std::size_t track, synth::SynthEngineKind kind, std::string& error) override;
  void NoteOn(std::size_t track, std::uint8_t note, std::uint8_t velocity) override;
  void NoteOff(std::size_t track, std::uint8_t note) override;
  void Panic() override;
  void SetPlaying(bool playing) override;
  synth::SynthSequencer& Sequencer() override { return sequencer_; }
  const synth::SynthSequencer& Sequencer() const override { return sequencer_; }
  synth::SamplerManager& Sampler() override { return sampler_; }
  const synth::SamplerManager& Sampler() const override { return sampler_; }
  void PreviewSample(std::size_t track) override;
  std::vector<std::string> ListSamples() const override;
  std::vector<std::string> ListSoundFonts() const override;
  bool SetSoundFont(std::size_t track, const std::string& fileName, std::string& message) override;
  std::vector<std::string> ListVoicePacks() const override;
  bool SetVoicePack(std::size_t track, const std::string& fileName, std::string& message) override;
  synth::vocal::Status VocalStatus(std::size_t track) const override;
  void SetTrackLevel(std::size_t track, std::uint8_t level) override;
  std::uint8_t TrackLevel(std::size_t track) const override;
  void SetTrackPan(std::size_t track, int pan) override;
  int TrackPan(std::size_t track) const override;
  void SetTrackMuted(std::size_t track, bool muted) override;
  bool TrackMuted(std::size_t track) const override;
  void SetTrackSoloed(std::size_t track, bool soloed) override;
  bool TrackSoloed(std::size_t track) const override;
  bool TrackAudible(std::size_t track) const override;
  void SetMasterVolume(std::uint8_t level) override;
  std::uint8_t MasterVolume() const override;
  float MasterVolumeDb() const override;
  float TrackActivity(std::size_t track) const override;
  float OutputPeak() const override;
  std::int32_t ChopPlayhead(std::size_t track) const override;
  int PlaitsVoices(std::size_t track) const override;
  void SetMasterFx(std::size_t param, int value) override;
  int MasterFx(std::size_t param) const override;
  float FxReturnLevel(std::size_t bus) const override;
  bool FxBusAvailable(std::size_t bus) const override;
  void WaveCycle(int wave, float position, std::int8_t* points, std::size_t count) const override;
  std::vector<std::string> ListProjects() const override;
  groove::SaveResult SaveProject(const std::string& name, bool overwrite, const groove::ProjectUiSettings& settings, std::string& message) override;
  groove::SaveResult RenameProject(const std::string& from, const std::string& to, std::string& message) override;
  bool LoadProject(const std::string& name, groove::ProjectUiSettings& settings, std::string& message,
                   groove::MissingProjectFiles* missing = nullptr) override;
  bool NewProject(groove::ProjectUiSettings& settings, std::string& message) override;
#if defined(CARDENZA_STRESS_TEST)
  // The stress test's way in for a project it made in memory, in a run without a card: what LoadProject
  // does once the file is read.
  bool OpenProjectData(const std::string& name, synth::ProjectData& project, groove::ProjectUiSettings& settings, std::string& message);
#endif
  void SetLogging(bool on) override;
  bool Logging() const override;
  void SetScreenTheme(os::storage::Theme theme) override;
  os::storage::Theme ScreenTheme() const override;
  void SetOutputChannels(os::storage::AudioOutput output) override;
  os::storage::AudioOutput OutputChannels() const override;
  void SetLink(bool on) override;
  bool LinkOn() const override;
  void SetLinkPlay(os::storage::LinkPlay play) override;
  os::storage::LinkPlay LinkPlayMode() const override;
  void AnswerLink(std::uint32_t peer, bool yes) override;
  void LeaveLink() override;
  groove::LinkInfo QueryLink() const override;
  groove::SystemInfo QuerySystem() const override;

  static constexpr std::array<synth::SynthEngineKind, synth::kSynthTrackCount> kDefaultKinds{{
      synth::SynthEngineKind::Drums, synth::SynthEngineKind::Juno, synth::SynthEngineKind::Dx7, synth::SynthEngineKind::Sampler}};
  // An app argument at boot (os::system::BootOptions): a first start opens an empty project, not the
  // demo. For host tests and tools that script the screens from an empty project; the device never
  // passes it.
  static constexpr const char* kNoFirstRunDemoArg = "--no-first-run-demo";

private:
  void ReadComputerMidi();
  // The guide (GrooveAppGuide.cpp): a lesson page on the computer sets the working state aside in a
  // practice project, drives the device and follows what is pressed.
  void ServiceGuide(std::uint32_t now);
  void HandleGuideMessage(const char* text, std::size_t length, std::uint32_t now);
  bool EnterGuide(std::string& reason);
  void ExitGuide();
  void GuideSetup(const char* fields, std::size_t length);
  bool FreshGuideProject(bool newKeyboard = false);
  void FillGuideSong(int stage);
  void SendGuide(const std::string& text);
  void SendGuideState(std::uint32_t now, bool always);
  void SendGuideLeds(std::uint32_t now);
  void ReleaseComputerNotes(std::size_t onlyTrack = synth::kSynthTrackCount);
  static void SendComputerMidi(std::uint8_t status, std::size_t track, std::uint8_t data1, std::uint8_t data2);
  // What the sequencer's clock plays goes to a computer from the UI loop (Tick): the clock never waits
  // for the USB, whose MIDI line a SysEx answer can hold for up to 50 ms a packet.
  void QueueComputerMidi(std::uint8_t status, std::size_t track, std::uint8_t data1, std::uint8_t data2);
  void SendQueuedComputerMidi();
  std::uint32_t NowMs() const;
  void ApplyMix();
  void ApplyMasterFx(const std::array<std::uint8_t, synth::fx::kMasterParamCount>& values);
  void SyncSamplerTrim();
  // `missing`: the files the project names that are not on the card (a named project stops at them; the
  // working state goes on without them and lists them).
  bool ReplaceSession(const std::string& name, synth::ProjectData& project, bool createNew, std::string& message, bool workingState = false,
                      groove::MissingProjectFiles* missing = nullptr);
  // Memory for engines. A plain allocation that fails ends the program, and a whole engine is many
  // of them (a DX7 is about 10 KB), so an engine is only built with room for it: the heap now, the
  // size of its kind (the most one gave back here when it was destroyed, an estimate before that),
  // and its largest block.
  struct HeapRoom {
    std::size_t freeBytes = 0;
    std::size_t largestBlock = 0;
  };
  HeapRoom Heap() const;
  std::size_t EngineBytes(synth::SynthEngineKind kind) const;
  std::size_t EngineBlockBytes(synth::SynthEngineKind kind) const;
  // A new engine with its user presets, or nullptr when there is no room for it plus `alsoNeeded`
  // (`force` builds it anyway: restoring the working state at boot, as before).
  std::unique_ptr<synth::ISynthEngine> BuildEngine(synth::SynthEngineKind kind, std::size_t alsoNeeded, bool force = false);
  // Destroys an engine of `kind` and learns its size from what the heap got back.
  void DropEngine(std::unique_ptr<synth::ISynthEngine>& engine, synth::SynthEngineKind kind);
  // The current session as project data. False (with a UI message) while a sampler take is unsaved,
  // except for the session itself: the take has its own file and comes back with it.
  bool CaptureProject(const groove::ProjectUiSettings& settings, synth::ProjectData& project, std::string& message, bool forSession = false) const;
  // The app settings file: SELECT (a preference), and at boot the keyboard older firmware kept there.
  void RestorePlaySettings();
  void StorePlaySettings();
  // The project's play settings (keyboard, chords, arpeggiators) into `settings` and the sequencer;
  // a project without them (format before 6) keeps the current ones.
  void ApplyPlaySettings(const synth::ProjectData& project, groove::ProjectUiSettings& settings);
  // The working state is kept on the card, so the power can go at any moment (SessionStore): every
  // key may have changed something, so after a key the autosave is written once the keys rest, playing
  // or not, on the device's background task. Failures are tried again without starting the wait over.
  void KeepSessionCurrent(std::uint32_t now);
  // Something changed without a key (a SoundFont patch that did not load went back): the autosave is
  // due as after a key.
  void MarkSessionChanged(std::uint32_t now);
  // The autosave written now, in the system loop. False without a card or when it failed.
  bool SaveSessionState();
  // Two projects do not always fit in RAM side by side. The current patterns go to the autosave on the
  // card and are given back, and the effects give their memory back until
  // synth::audio::ResumeEffects; a caller that still fails brings the patterns back with
  // RestoreSessionPatterns (the engines are only changed by a load that works). False (NO MEMORY)
  // when the autosave cannot be written (no card).
  bool MakeRoom(std::string& message);
  bool RestoreSessionPatterns();
  bool RestoreSessionState(groove::MissingProjectFiles* missing = nullptr);
  // The first start (synth::demo::IsFirstRun): the demo project instead of an empty one, copied to
  // Projects/ with a card. False when it could not be opened (the empty project stays).
  bool OpenFirstRunDemo();
  bool Quiet(std::uint32_t now) const;
  void CheckCard(std::uint32_t now);
  void ApplyPendingSamples();
  // A patch read in the background that did not load: its track went back, the screen says why.
  void CheckSoundFontLoads(std::uint32_t now);
  // Tells the sequencer which tracks' steps carry words (the vocal ones) and how many their singers
  // have, after an engine or a singer changed.
  void SyncTrackKeys();
  static void SendSequencerMidi(void* context, std::size_t trackIndex, const midi::MidiPacket& packet);

  bool initialized_ = false;
  bool guide_ = false;
  bool guideOverUsb_ = false;      // entered over a cable: pulling it ends the lesson
  bool guideInjecting_ = false;    // a key the page pressed (not reported back)
  bool guideSongMode_ = false;     // SONG / LOOP before the lesson (a performance control)
  std::uint64_t guideInjectedDown_ = 0;
  std::uint32_t guideHeardAt_ = 0;
  std::uint32_t guideStateAt_ = 0;
  std::string guideState_;
  std::uint32_t guideLedsAt_ = 0;
  std::array<char, 2 + groove::kKeyCount> guideLeds_{};  // the last GD sent
  groove::Scene guideScene_ = groove::Scene::Instrument;  // where the user was, to go back there
  groove::KeyboardSettings guideKeyboard_{};  // the user's keyboard: the practice projects play with it
  std::uint8_t guidePage_ = 0;
  // Changes the autosave does not have yet, and when the first of them came.
  bool sessionChanged_ = false;
  bool autosaveFailureShown_ = false;
  bool cardWasMounted_ = false;
  int keysHeld_ = 0;
  // The file each track's autosave names that could not be read yet (the card was out): a sampler or
  // chop track's sample, a vocal track's voice pack.
  std::array<std::string, synth::kSynthTrackCount> pendingSamples_;
  // The MISSING FILES notice at the start shows a set of missing files once (the user, 2026-12):
  // missingSeen_ is the set last seen (synth::MissingFilesKey, kept in the autosave's text), and while
  // the notice is open missingShown_ is the set it shows, seen once it closes (CheckMissingNotice).
  std::uint32_t missingSeen_ = 0;
  std::uint32_t missingShown_ = 0;
  void CheckMissingNotice(std::uint32_t now);
  std::uint32_t lastKeyAt_ = 0;
  void EndOrphanNotes(std::uint32_t now);
  std::uint32_t lastOrphanCheckAt_ = 0;
  std::array<synth::audio::NoteSet, synth::kSynthTrackCount> orphanNotes_{};
  // Notes a computer plays over USB MIDI and has not let go yet.
  std::array<synth::audio::NoteSet, synth::kSynthTrackCount> computerNotes_{};
  // The clock's MIDI for the computer (QueueComputerMidi): one producer at a time (the sequencer emits
  // under its output lock), the UI loop the consumer.
  static constexpr std::uint32_t kComputerMidiQueue = 512;
  std::array<std::array<std::uint8_t, 4>, kComputerMidiQueue> computerMidiOut_{};
  std::atomic<std::uint32_t> computerMidiHead_{0};
  std::atomic<std::uint32_t> computerMidiTail_{0};
  bool computerConnected_ = false;
  // The project an autosave this start could not restore was kept as (SessionStore::SetAside).
  std::string recoveredProject_;
  bool orphanCandidates_ = false;
  std::uint32_t endedOrphanNotes_ = 0;
  std::uint32_t sessionChangedAt_ = 0;
  std::uint32_t lastSessionTryAt_ = 0;
  // Autosaves that failed in a row (none: 0), the generation of the last one taken, and when the
  // first change of the one on its way to the card came (it is still the first if that write fails).
  std::uint32_t sessionFailures_ = 0;
  std::uint32_t sessionGeneration_ = 0;
  std::uint32_t savingSince_ = 0;
  synth::SessionInfo NextSessionInfo();
  // Takes a snapshot for the background task to write. False when there was none to take.
  bool SaveSessionToCard();
  void CheckCardSession(std::uint32_t now);
  void SessionWriteFailed(std::uint32_t since, const char* why);
  std::uint32_t lastCardCheckAt_ = 0;
  std::uint32_t lastCardProbeAt_ = 0;
  std::uint32_t (*clock_)() = nullptr;
  HeapProbe heapProbe_ = nullptr;
  // By SynthEngineKind: the most an engine of the kind gave back when destroyed (0 = none yet).
  std::array<std::size_t, synth::kSynthEngineKindCount> engineBytes_{};
  // Each track's MACRO voices as last looked at (PlaitsVoices), to say a change in the log once.
  std::array<std::int8_t, synth::kSynthTrackCount> plaitsVoices_{};
  void CheckPlaitsVoices();
  // GrooveAppLink.cpp
  void ServiceLink(std::uint32_t now);
  void FollowLink();
  void StopLink();
  // In no group and nobody asked: only then may the radio go for something else.
#if defined(CARDENZA_STRESS_LINK)
  bool LinkAlone() const { return false; }  // the stress test measures with the radio up, whoever is near
#else
  bool LinkAlone() const { return link_.members == 0 && link_.offer == 0 && link_.waiting == 0; }
#endif
  // What a radio that only listens for company makes room for: the song playing, a sample from the card, a recording, an
  // effect without memory.
  bool LinkMakesWay() const;
  bool EffectsShortOfRoom() const;
  bool GiveLinkRoom();
  void LogLinkNeighbours();
  Device::Link::Status link_{};
  std::uint32_t linkJoins_ = 0;
  std::uint32_t linkTriedAt_ = 0;
  std::uint16_t linkBpm_ = 0;     // the tempo this device and the link last agreed on
  bool linkPlayed_ = false;       // the transport was started on the link
  bool linkFailed_ = false;
  bool linkNoRoom_ = false;
  bool linkAnnounced_ = false;       // the log has said that it is on (it comes and goes with every PLAY)
  std::uint32_t linkOffer_ = 0;      // as last logged
  std::size_t linkMembers_ = 0;
  std::uint32_t linkClose_ = 0;
  synth::SynthRack rack_;
  synth::SamplerManager sampler_;
  synth::SynthSequencer sequencer_;
  groove::Controller controller_;
  groove::Animator animator_;
  std::array<std::uint8_t, synth::kSynthTrackCount> levels_{{100, 100, 100, 100}};
  std::array<std::uint8_t, synth::kSynthTrackCount> pans_{{64, 64, 64, 64}};
  // Tracks a later firmware saved with an engine this one does not have (ProjectData::foreign), and the
  // fallback each one loaded as: kept while the track stays that.
  std::array<std::optional<synth::ProjectData::ForeignTrack>, synth::kSynthTrackCount> foreign_{};
  std::array<synth::SynthEngineKind, synth::kSynthTrackCount> foreignFallbackKind_{};
  std::array<synth::SynthEngineState, synth::kSynthTrackCount> foreignFallback_{};
  std::array<std::string, synth::kSynthTrackCount> foreignFallbackSample_{};
  std::array<bool, synth::kSynthTrackCount> muted_{};
  std::array<bool, synth::kSynthTrackCount> soloed_{};
  // SELECT as last written to the app settings, to notice changes cheaply every tick.
  bool storedMultiSelect_ = false;
  int storedRecordGain_ = synth::SamplerManager::kDefaultRecordGainDb;
  // Tempo last sent to the synced delay.
  std::uint16_t fxTempo_ = 0;
  // The app's folders are on the card (made at boot, when the card is back and after a failed write);
  // the SYSTEM page reads it every frame, with whether the card is mounted.
  bool storageReady_ = false;
  std::uint32_t renderFrames_ = 0;
  std::uint64_t renderTotalUs_ = 0;
  std::uint32_t renderMaxUs_ = 0;
  // What the last render report said: it is printed when notes were lost, a frame was slow or the
  // internal RAM's low mark fell, otherwise every few minutes (it ends up on the card).
  std::uint32_t quietRenderReports_ = 0;
  std::uint32_t loggedLostNotes_ = 0;
  std::uint32_t loggedFastMinimum_ = 0;
};

void RegisterGrooveApplication();

}  // namespace apps
