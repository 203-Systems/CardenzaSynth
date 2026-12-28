// Groovebox UI workflow tests: the real GrooveApp and runtime on the simulator device, driven key by
// key with a fake clock so hold, repeat and transition timing is deterministic.
#include <algorithm>
#include <bitset>
#include <array>
#include <cassert>
#include <cctype>
#include <chrono>
#include <thread>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iterator>
#include <fstream>
#include <iostream>
#include <map>
#include <random>
#include <string>
#include <vector>

#include "Applications/Synth/GrooveApp.h"
#include "Applications/Synth/Runtime/ProjectStorage.h"
#include "Applications/Synth/Runtime/Sampler/SamplerWav.h"
#include "Applications/Synth/Runtime/SessionStore.h"
#include "Applications/Synth/Runtime/SoundFont/SoundFonts.h"
#include "Library/Synth/Core/Engines/Chop/ChopSynthEngine.h"
#include "Library/Synth/Core/Engines/SoundFont/SoundFontSynthEngine.h"
#include "tests/sf2_font_builder.h"
#include "Library/Synth/Core/Engines/Plaits/PlaitsSynthEngine.h"
#include "Library/Synth/Audio/Plaits/PlaitsTrack.h"
#include "Library/Synth/Core/Engines/Wave/WaveParameters.h"
#include "Library/Synth/Core/Engines/Vocal/VocalBuiltinPack.h"
#include "Library/Synth/Core/Engines/Vocal/VocalSynthEngine.h"
#include "Library/Synth/Core/SynthStorage.h"
#include "Library/Synth/Audio/SynthAudioRuntime.h"
#include "Applications/Synth/UI/Groove/Render/Theme.h"
#include "Library/Memory/Memory.h"
#include "Devices/CardenzaSim/SimulatorInput.h"
#include "Devices/Device.h"
#include "OS/System/System.h"

namespace {

using groove::KeyRole;
using groove::ModalKind;
using groove::Scene;

std::uint32_t gNow = 10000;
std::uint32_t FakeClock() { return gNow; }

struct Key {
  std::size_t row;
  std::size_t column;
};

constexpr Key kEsc{0, 0}, kTab{1, 0}, kFn{2, 0}, kCtrl{3, 0};
constexpr Key kAdd{0, 13}, kSub{1, 13}, kEnter{2, 13}, kPlay{3, 13};
// In text entry the top-right key ("del" on the cap) erases.
constexpr Key kDel{0, 13};

constexpr Key Digit(int digit) { return Key{0, static_cast<std::size_t>(digit == 0 ? 10 : digit)}; }
constexpr Key Grid(std::size_t index) { return Key{index / 4, 9 + index % 4}; }
constexpr Key kDrumPadA{3, 2}, kDrumPadB{3, 3};

class Harness {
public:
  explicit Harness(apps::GrooveApp& app) : app_(app) {}

  void Frames(int count = 1)
  {
    for (int index = 0; index < count; ++index)
    {
      gNow += 16;
      app_.Tick();
    }
  }
  void Wait(std::uint32_t ms) { Frames(static_cast<int>(ms / 16) + 1); }
  void Down(Key key) { app_.HandleMatrixKeyEvent(key.row, key.column, true); Frames(); }
  void Up(Key key) { app_.HandleMatrixKeyEvent(key.row, key.column, false); Frames(); }
  void Tap(Key key) { Down(key); Up(key); }
  void Hold(Key key, std::uint32_t ms) { Down(key); Wait(ms); }
  void Chord(Key modifier, Key key) { Down(modifier); Tap(key); Up(modifier); }
  void Render() { app_.RenderFrame(); }

  const groove::UiState& State() const { return app_.Ui().State(); }
  const groove::Modal* Modal() const { return app_.Ui().TopModal(); }
  synth::SequencerUiState Seq() const { return app_.Sequencer().BuildUiState(State().track); }
  apps::GrooveApp& App() { return app_; }

private:
  apps::GrooveApp& app_;
};

int ParameterValue(apps::GrooveApp& app, std::size_t track, const char* id)
{
  synth::SynthParameterInfo info;
  assert(app.Engine(track) != nullptr && app.Engine(track)->GetParameterInfo(id, info));
  return info.value;
}

// A font of three patches (out of order in the file): a looped sine (0:0 "Sine Lead"), a short
// one-shot (0:5 "Short") and the same one-shot as a drum kit (128:0 "Kit").
std::vector<std::uint8_t> TestFontBytes()
{
  using namespace sf2test;
  namespace sf2 = synth::audio::sf2;
  FontSpec spec;
  SampleSpec sine;
  sine.name = "sine";
  sine.frames = Sine(100.0, 1000, 12000.0);
  sine.loopStart = 200;
  sine.loopEnd = 1000;
  sine.pitch = 69;
  spec.samples.push_back(sine);
  SampleSpec hit;
  hit.name = "hit";
  hit.frames = Constant(8000, 2000);
  spec.samples.push_back(hit);
  spec.instruments.push_back({"Lead", {{G(sf2::kSampleModes, 1), G(sf2::kSampleId, 0)}}});
  spec.instruments.push_back({"Hit", {{G(sf2::kSampleId, 1)}}});
  spec.presets.push_back({"Short", 5, 0, {{G(sf2::kInstrument, 1)}}});
  spec.presets.push_back({"Kit", 0, 128, {{G(sf2::kInstrument, 1)}}});
  spec.presets.push_back({"Sine Lead", 0, 0, {{G(sf2::kInstrument, 0)}}});
  return spec.Build();
}

void WriteFile(const std::string& path, const std::vector<std::uint8_t>& bytes, std::size_t count)
{
  std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(count));
}

std::string ReadText(const std::string& path)
{
  std::ifstream file(path);
  return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
}

// The test font on the card, where SoundFont tracks find it.
void PutTestFont()
{
  const std::string folder = synth::storage::SoundFontDirectory();
  std::filesystem::create_directories(folder);
  const std::vector<std::uint8_t> bytes = TestFontBytes();
  WriteFile(folder + "/Test Font.sf2", bytes, bytes.size());
}

// Scenes by their number on screen (0 SETUP, 1 INSTR, 2 SEQ, 3 TAPE) = their ESC map column.
void GoToScene(Harness& h, int number)
{
  h.Chord(kEsc, Grid(static_cast<std::size_t>(number)));
  h.Wait(200);
  assert(static_cast<int>(h.State().scene) == number);
}

// SETUP (scene 0) is reached only with ESC held + GRID column 1; CTRL then walks its pages.
void GoToSetupPage(Harness& h, std::uint8_t page)
{
  GoToScene(h, 0);
  while (h.App().Ui().CurrentPage() != page) h.Tap(kCtrl);
}

// An INSTR page of the current track by its tab.
void GoToInstrumentPage(Harness& h, const char* tab)
{
  GoToScene(h, 1);
  for (std::size_t tries = 0; tries < 16 && std::string(h.App().Ui().CurrentInstrumentPage()->tab) != tab; ++tries) h.Tap(kCtrl);
  assert(std::string(h.App().Ui().CurrentInstrumentPage()->tab) == tab);
}

// Every engine: the preset list opens, every row draws, and a sound loads.
void TestPresetBrowsers(Harness& h)
{
  GoToScene(h, 1);
  for (std::size_t track = 0; track < groove::kTrackCount; ++track)
  {
    h.Chord(kTab, Grid(track));
    while (h.App().Ui().CurrentPage() != 0) h.Tap(kCtrl);
    h.Tap(Grid(1));
    assert(h.Modal() != nullptr && h.Modal()->kind == ModalKind::PresetBrowser);
    const std::size_t count = h.Modal()->Count();
    assert(count > 0);
    h.Render();
    for (std::size_t row = 0; row < count + 2; ++row)
    {
      h.Tap(kAdd);
      h.Render();
    }
    h.Tap(kEnter);
    h.Wait(50);
    h.Render();
    if (h.Modal() != nullptr) h.Tap(kEsc);
    h.Wait(400);
    assert(h.Modal() == nullptr);
  }
  h.Chord(kTab, Grid(synth::kDefaultActiveTrack));
}

void TestBoot(Harness& h)
{
  // It boots on the instrument, first page (VOICE).
  assert(h.State().scene == Scene::Instrument);
  assert(h.App().Ui().CurrentPage() == 0 && h.App().Ui().CurrentInstrumentPage()->graphic == groove::PageGraphic::Voice);
  // It starts on T1, the drum machine.
  assert(h.State().track == synth::kDefaultActiveTrack && h.State().track == 0 && h.App().EngineKind(0) == synth::SynthEngineKind::Drums);
  // A melodic track: the pads show the piano layout, two whole octaves of a pair of rows each: white
  // keys on the second and the bottom row (C at the left), black keys above each, with the gaps
  // (columns 1, 4, 8) dark; unpressed keys are half lit.
  h.Chord(kTab, Grid(1));
  assert(h.State().track == 1);
  std::array<std::uint8_t, groove::kKeyCount> leds{};
  h.App().Ui().ComputeLeds(leds);
  for (std::size_t column = 1; column <= 8; ++column)
  {
    const bool gap = column == 1 || column == 4 || column == 8;
    const std::uint8_t blackRow = gap ? groove::kLedOff : groove::kLedHalf;
    assert(leds[groove::KeyIndex(1, column)] == groove::kLedHalf && leds[groove::KeyIndex(3, column)] == groove::kLedHalf);
    assert(leds[groove::KeyIndex(0, column)] == blackRow && leds[groove::KeyIndex(2, column)] == blackRow);
  }
  // Every pad plays where it should: C3 at the bottom left, its black keys on the row above, the next
  // octave on the upper pair of rows, C4 at the second row's left (and at the bottom row's right).
  groove::KeyboardSettings keyboard;
  int note = 0;
  const auto kind = synth::SynthEngineKind::Juno;
  assert(groove::PadNote(keyboard, kind, 3, 1, note) && note == 48);
  assert(groove::PadNote(keyboard, kind, 3, 8, note) && note == 60);
  assert(groove::PadNote(keyboard, kind, 2, 2, note) && note == 49);
  assert(groove::PadNote(keyboard, kind, 2, 7, note) && note == 58);
  assert(groove::PadNote(keyboard, kind, 1, 1, note) && note == 60);
  assert(groove::PadNote(keyboard, kind, 1, 8, note) && note == 72);
  assert(groove::PadNote(keyboard, kind, 0, 2, note) && note == 61);
  assert(groove::PadNote(keyboard, kind, 0, 7, note) && note == 70);
  assert(!groove::PadNote(keyboard, kind, 2, 1, note) && !groove::PadNote(keyboard, kind, 0, 4, note));
  for (std::size_t track = 0; track < synth::kSynthTrackCount; ++track)
    assert(h.App().EngineKind(track) == apps::GrooveApp::kDefaultKinds[track]);
  assert(h.App().EngineKind(0) == synth::SynthEngineKind::Drums);
  // A melodic track's note page starts as a piano roll, a drum track's as the drum machine.
  assert(h.App().Ui().View() == groove::SeqView::Roll && h.App().Ui().PageTab(Scene::Sequence, 0) == "ROLL");
  h.Chord(kTab, Grid(0));
  assert(h.App().Ui().PageTab(Scene::Sequence, 0) == "DRUMS");
  // The walkthrough below edits T1's drum notes with the piano roll (TestDrumMachine: the other way).
  h.App().Ui().UsePianoRollOnDrums(true);
  assert(h.App().Ui().PageTab(Scene::Sequence, 0) == "ROLL");
  // The walkthrough continues in SEQ.
  GoToScene(h, 2);
}

void TestNavigation(Harness& h)
{
  // Holding ESC shows the scene map: GRID columns are the scenes (any row), the pads stay silent,
  // and the release does not also go back.
  h.Hold(kEsc, 300);
  assert(h.App().Ui().EscOverlay());
  h.Tap(Key{1, 3});
  assert(h.State().padNote[1 * 8 + 2] == 0xFF);
  h.Tap(Grid(0));  // the first column is SETUP (the only way in)
  assert(h.State().scene == Scene::Setup);
  h.Tap(Grid(9));  // row 2, column 1: INSTR
  h.Up(kEsc);
  assert(h.State().scene == Scene::Instrument);
  assert(!h.App().Ui().EscOverlay());
  // Tapping ESC walks the music scenes in a ring: INSTR, SEQ, TAPE, INSTR (never SETUP).
  h.Tap(kEsc);
  assert(h.State().scene == Scene::Sequence);
  h.Tap(kEsc);
  assert(h.State().scene == Scene::Tape);
  h.Tap(kEsc);
  assert(h.State().scene == Scene::Instrument);
  GoToScene(h, 2);

  // TAB: tap = next track; held, the GRID is laid out like MIX (columns are tracks: select, mute,
  // solo, sequencer); TAB + SUB / ADD = previous / next.
  h.Tap(kTab);
  assert(h.State().track == 1);
  h.Hold(kTab, 300);
  assert(h.App().Ui().TabOverlay());
  h.Tap(Grid(3));
  assert(h.State().track == 3);
  h.Tap(Grid(4 + 2));
  assert(h.App().TrackMuted(2));
  h.Tap(Grid(4 + 2));
  assert(!h.App().TrackMuted(2));
  h.Up(kTab);
  assert(h.State().track == 3);
  h.Chord(kTab, kSub);
  assert(h.State().track == 2);
  h.Chord(kTab, kAdd);
  h.Chord(kTab, kAdd);
  assert(h.State().track == 0);

  // CTRL: a tap steps to the next page; a hold opens the page map without moving, the GRID jumps
  // to any page and the page stays after the release; CTRL + ADD / SUB step.
  h.Tap(kCtrl);
  assert(h.App().Ui().CurrentPage() == 1);
  h.Hold(kCtrl, 400);
  assert(h.App().Ui().CtrlOverlay());
  assert(h.App().Ui().CurrentPage() == 1);
  h.Tap(Grid(2));
  assert(h.App().Ui().CurrentPage() == 2);
  h.Tap(Grid(9));  // SEQ has three pages: nothing there
  assert(h.App().Ui().CurrentPage() == 2);
  h.Tap(kAdd);
  assert(h.App().Ui().CurrentPage() == 0);
  h.Tap(kSub);
  assert(h.App().Ui().CurrentPage() == 2);
  h.Up(kCtrl);
  assert(h.App().Ui().CurrentPage() == 2 && !h.App().Ui().CtrlOverlay());
  h.Tap(kCtrl);
  assert(h.App().Ui().CurrentPage() == 0);

  // Held FN shows the menu of this screen after the hold threshold: the SEQ items on rows 0-2, the
  // shared row (SAVE, TAP, PLAY, SETUP) at the bottom. Nothing touches the screen underneath until an
  // item runs.
  const auto steps = h.Seq().populatedStepCount;
  h.Down(kFn);
  assert(!h.App().Ui().FnOverlay());
  h.Wait(300);
  assert(h.App().Ui().FnOverlay() && h.App().Ui().Menu()[0].action == groove::MenuAction::Copy);
  assert(h.App().Ui().Menu()[15].action == groove::MenuAction::Setup);
  h.Render();
  // FN + GRID 16 (column 4) runs SETUP; a tap on ESC goes back to where it came from, and taps
  // never cycle into SETUP.
  h.Tap(Grid(15));
  h.Up(kFn);
  assert(h.State().scene == Scene::Setup && !h.App().Ui().FnOverlay());
  h.Render();
  h.Tap(kEsc);
  assert(h.State().scene == Scene::Sequence);
  for (int tap = 0; tap < 3; ++tap)
  {
    h.Tap(kEsc);
    assert(h.State().scene != Scene::Setup);
  }
  assert(h.State().scene == Scene::Sequence);
  // A tap on FN keeps the menu open; the GRID runs an item and closes it. FN + GRID runs it too.
  h.Tap(kFn);
  assert(h.App().Ui().MenuOpen());
  h.Render();
  h.Tap(Grid(5));  // VIEW: ROLL -> STEP
  assert(!h.App().Ui().MenuOpen() && h.App().Ui().View() == groove::SeqView::Step);
  h.Chord(kFn, Grid(5));
  assert(h.App().Ui().View() == groove::SeqView::Roll);
  // FN + CTRL steps back a page.
  h.Chord(kFn, kCtrl);
  assert(h.App().Ui().CurrentPage() == 2);
  h.Tap(kCtrl);
  assert(h.Seq().populatedStepCount == steps && h.App().Ui().CurrentPage() == 0);
  assert(h.State().track == 0);
}

void TestStepEditing(Harness& h)
{
  auto& sequencer = h.App().Sequencer();
  assert(h.State().scene == Scene::Sequence && h.App().Ui().CurrentPage() == 0 && h.State().track == 0);
  // Hold a pad, tap steps: the snare goes onto steps 1 and 3 without selecting them.
  h.Down(Key{2, 2});
  h.Tap(Grid(0));
  h.Tap(Grid(2));
  h.Up(Key{2, 2});
  auto seq = h.Seq();
  assert(seq.steps[0].hasEvents && seq.steps[0].lowestNote == 38);
  assert(seq.steps[2].hasEvents && !seq.hasHeldSteps);
  assert(h.State().dirty);

  // Tap selects; pads then toggle notes on the selection.
  h.Tap(Grid(0));
  seq = h.Seq();
  assert(seq.hasHeldSteps && seq.steps[0].held);
  h.Tap(Key{2, 3});
  assert(h.Seq().steps[0].noteCount == 2);
  h.Tap(Key{2, 3});
  assert(h.Seq().steps[0].noteCount == 1);

  // ENTER cycles the lane, ADD edits it.
  assert(h.Seq().editLane == synth::SequencerEditLane::Note);
  h.Tap(kEnter);
  assert(h.Seq().editLane == synth::SequencerEditLane::Length);
  h.Tap(kEnter);
  assert(h.Seq().editLane == synth::SequencerEditLane::Velocity);
  const std::string before = h.Seq().valueLabel;
  h.Tap(kSub);
  assert(h.Seq().valueLabel != before);

  // ESC clears the selection before it leaves the scene.
  h.Tap(kEsc);
  assert(!h.Seq().hasHeldSteps && h.State().scene == Scene::Sequence);

  // Fn + C / V copies step 1 onto a selected step.
  h.Tap(Grid(0));
  h.Chord(kFn, Key{3, 5});  // C
  h.Tap(kEsc);
  h.Tap(Grid(5));
  h.Chord(kFn, Key{3, 6});  // V
  assert(h.Seq().steps[5].hasEvents && h.Seq().steps[5].lowestNote == 38);
  // Fn + X clears the selected steps.
  h.Chord(kFn, Key{3, 4});
  assert(!h.Seq().steps[5].hasEvents);
  h.Tap(kEsc);
  assert(sequencer.ActivePattern(0) == 0);
}

void TestPatterns(Harness& h)
{
  auto& sequencer = h.App().Sequencer();
  h.Tap(kCtrl);
  assert(h.App().Ui().CurrentPage() == 1);
  // The slot after the last pattern creates one; while stopped the switch is immediate.
  h.Tap(Grid(1));
  assert(sequencer.PatternCount(0) == 2 && sequencer.ActivePattern(0) == 1);
  h.Tap(Grid(0));
  assert(sequencer.ActivePattern(0) == 0);
  // Fn + D duplicates the active pattern into the next free slot.
  h.Chord(kFn, Key{2, 4});
  assert(sequencer.PatternCount(0) == 3 && sequencer.ActivePattern(0) == 2);
  assert(h.Seq().patternHasEvents[2]);
  h.Tap(Grid(0));
  // TRACK page: step count and the sequence switch.
  h.Tap(kCtrl);
  assert(h.App().Ui().CurrentPage() == 2);
  h.Tap(Grid(1));
  h.Tap(kSub);
  assert(sequencer.TrackStepCount(0) == 15);
  h.Tap(kAdd);
  assert(sequencer.TrackStepCount(0) == 16);
  h.Tap(Grid(0));
  assert(!sequencer.TrackEnabled(0));
  h.Tap(Grid(0));
  assert(sequencer.TrackEnabled(0));
  h.Tap(kCtrl);
  assert(h.App().Ui().CurrentPage() == 0);
}

void TestTransport(Harness& h)
{
  auto& sequencer = h.App().Sequencer();
  h.Tap(kPlay);
  assert(sequencer.Playing());
  h.Chord(kFn, kPlay);
  assert(sequencer.RecordArmed());
  h.Tap(kPlay);
  assert(!sequencer.Playing());
  h.Chord(kFn, kPlay);
  assert(!sequencer.RecordArmed());
  // Tap tempo: the interval between two Fn + T taps sets the BPM.
  h.Down(kFn);
  const std::uint32_t first = gNow;
  h.Tap(Key{1, 5});
  h.Wait(480);
  const std::uint32_t second = gNow;
  h.Tap(Key{1, 5});
  h.Up(kFn);
  const std::uint32_t interval = second - first;
  assert(h.Seq().bpm == (60000 + interval / 2) / interval);
  // The HOME side key is unassigned; FN + ESC is the panic stop.
  h.Tap(kPlay);
  assert(sequencer.Playing());
  const std::uint32_t panic = h.State().panicAt;
  h.App().HandleHomeButtonEvent(true);
  h.App().HandleHomeButtonEvent(false);
  assert(sequencer.Playing() && h.State().panicAt == panic);
  h.Chord(kFn, kEsc);
  assert(!sequencer.Playing() && h.State().panicAt != panic);
}

void TestInstrument(Harness& h)
{
  auto& app = h.App();
  GoToScene(h, 1);
  h.Chord(kTab, Grid(1));  // Juno
  assert(app.EngineKind(1) == synth::SynthEngineKind::Juno);
  assert(h.App().Ui().CurrentPage() == 0);

  // VOICE: SUB / ADD step through presets immediately.
  const std::string first = app.Engine(1)->CurrentPresetId();
  h.Tap(kAdd);
  assert(app.Engine(1)->CurrentPresetId() != first);
  h.Tap(kSub);
  assert(app.Engine(1)->CurrentPresetId() == first);

  // VOICE, then the track's MIDI effects CHORD and ARP, then the engine: DCO.
  h.Tap(kCtrl);
  assert(std::string(h.App().Ui().CurrentInstrumentPage()->tab) == "CHORD");
  h.Tap(kCtrl);
  assert(std::string(h.App().Ui().CurrentInstrumentPage()->tab) == "ARP");
  h.Tap(kCtrl);
  // DCO page: GRID focuses PWM, ADD raises it, Fn + ENTER restores the default.
  assert(std::string(h.App().Ui().CurrentInstrumentPage()->tab) == "DCO");
  h.Tap(Grid(3));
  const int pwm = ParameterValue(app, 1, "dco.pwm");
  h.Tap(kAdd);
  assert(ParameterValue(app, 1, "dco.pwm") == std::min(127, pwm + 1));
  // FN + ADD / SUB take big steps (PWM by ten); FN + ENTER, or RESET in the menu, restores the
  // default.
  h.Chord(kFn, kAdd);
  assert(ParameterValue(app, 1, "dco.pwm") == std::min(127, pwm + 11));
  h.Chord(kFn, kSub);
  assert(ParameterValue(app, 1, "dco.pwm") == std::min(127, pwm + 1));
  h.Chord(kFn, kEnter);
  assert(ParameterValue(app, 1, "dco.pwm") == 48);
  h.Tap(kAdd);
  assert(h.App().Ui().Menu()[4].action == groove::MenuAction::Default && h.App().Ui().Menu()[4].detail == "PWM");
  h.Chord(kFn, Grid(4));
  assert(ParameterValue(app, 1, "dco.pwm") == 48);
  // A second press on a focused toggle flips it.
  const int saw = ParameterValue(app, 1, "dco.saw");
  h.Tap(Grid(1));
  h.Tap(Grid(1));
  assert(ParameterValue(app, 1, "dco.saw") != saw);

  // Auto-repeat on a held ADD.
  h.Tap(Grid(5));
  const int sub = ParameterValue(app, 1, "dco.sub");
  h.Hold(kAdd, 800);
  h.Up(kAdd);
  assert(ParameterValue(app, 1, "dco.sub") >= std::min(127, sub + 4));

  // Each track keeps its own INSTR page.
  h.Chord(kTab, Grid(2));
  assert(h.App().Ui().CurrentPage() == 0);
  h.Chord(kTab, Grid(1));
  assert(std::string(h.App().Ui().CurrentInstrumentPage()->tab) == "DCO");

  // FX page through the CTRL page map: drive, crush, filter, chorus and the two sends are sound
  // parameters of the track's engine.
  h.Down(kCtrl);
  h.Tap(Grid(7));
  h.Up(kCtrl);
  assert(std::string(h.App().Ui().CurrentInstrumentPage()->tab) == "FX");
  h.Tap(Grid(5));
  for (int press = 0; press < 11; ++press) h.Tap(kAdd);
  assert(ParameterValue(app, 1, "fx.delay") == 11);
  h.Tap(Grid(4));
  const int chorus = ParameterValue(app, 1, "fx.chorus");
  h.Tap(kEnter);
  assert(ParameterValue(app, 1, "fx.chorus") == (chorus + 1) % 4);
  h.Tap(Grid(2));
  h.Tap(kSub);
  assert(ParameterValue(app, 1, "fx.filter") == 63);
  assert(app.Engine(1)->DescribeParameterValue("fx.filter").rfind("LP", 0) == 0);
  h.Chord(kFn, kEnter);
  assert(ParameterValue(app, 1, "fx.filter") == 64 && app.Engine(1)->DescribeParameterValue("fx.filter") == "OFF");
  h.Render();

  // SETUP KEYS: the keyboard settings for every track. ESC goes back to INSTR.
  GoToSetupPage(h, groove::kSetupKeys);
  h.Render();
  h.Tap(Grid(3));  // OCTAVE
  h.Tap(kAdd);
  assert(h.State().keyboard.octave == 1);
  h.Chord(kFn, kEnter);  // FN + ENTER: the default
  assert(h.State().keyboard.octave == 0);
  h.Tap(kEsc);
  assert(h.State().scene == Scene::Instrument);

  // ENGINE picker: switch track 2 from Juno to DX7. Its sound has the edits made above, so the switch
  // asks first: ESC goes back to the picker with the Juno kept, ENTER switches.
  while (h.App().Ui().CurrentPage() != 0) h.Tap(kCtrl);
  h.Tap(Grid(0));
  assert(h.Modal() != nullptr && h.Modal()->kind == ModalKind::EnginePicker);
  h.Render();
  assert(app.Engine(1)->HasEdits());
  h.Tap(Grid(0));
  assert(h.Modal() != nullptr && h.Modal()->kind == ModalKind::Confirm && h.Modal()->confirmPurpose == groove::ConfirmPurpose::ChangeEngine);
  assert(h.Modal()->title == "SWITCH TO FM7?" && app.EngineKind(1) == synth::SynthEngineKind::Juno);
  h.Render();
  h.Tap(kEsc);
  assert(h.Modal() != nullptr && h.Modal()->kind == ModalKind::EnginePicker && app.EngineKind(1) == synth::SynthEngineKind::Juno);
  h.Tap(Grid(0));
  h.Tap(kEnter);
  assert(app.EngineKind(1) == synth::SynthEngineKind::Dx7);
  assert(h.Modal() == nullptr);
  // The preset browser types its search in place (scrolling plays: TestPresetPreview); with an empty
  // search ADD / SUB browse the list.
  h.Tap(Grid(1));
  assert(h.Modal() != nullptr && h.Modal()->kind == ModalKind::PresetBrowser);
  const std::size_t all = h.Modal()->Count();
  const std::size_t start = h.Modal()->cursor;
  h.Tap(kSub);
  assert(h.Modal()->cursor == start + 1);
  h.Tap(kAdd);
  assert(h.Modal()->cursor == start);
  // FN + . / ; (the yellow arrows) go down and up like SUB and ADD.
  h.Chord(kFn, Key{3, 11});
  assert(h.Modal()->cursor == start + 1);
  h.Chord(kFn, Key{2, 11});
  assert(h.Modal()->cursor == start);
  h.Tap(Key{2, 2});  // A on a pad.
  assert(h.Modal()->kind == ModalKind::PresetBrowser && h.Modal()->search == "A" && h.Modal()->Count() < all);
  h.Tap(Key{1, 10});  // P on the GRID.
  assert(h.Modal()->search == "AP");
  h.Tap(kAdd);  // DEL erases P.
  assert(h.Modal()->search == "A" && h.App().Ui().AdjustKeysMean() == groove::AdjustMeaning::Search);
  const bool playing = app.Sequencer().Playing();
  h.Tap(kPlay);  // Space is text in this browser.
  assert(h.Modal()->search == "A " && app.Sequencer().Playing() == playing);
  h.Render();
  h.Tap(kEsc);
  assert(h.Modal() != nullptr && h.Modal()->search.empty() && h.Modal()->Count() == all);
  h.Tap(kSub);
  h.Tap(kEnter);
  assert(h.Modal() == nullptr);
}

// Loading a preset (ADD / SUB on VOICE, the browser) asks first when the track's sound has edits;
// without edits it loads at once.
void TestPresetEdits(Harness& h)
{
  auto& app = h.App();
  GoToScene(h, 1);
  h.Chord(kTab, Grid(2));
  while (h.App().Ui().CurrentPage() != 0) h.Tap(kCtrl);
  synth::ISynthEngine* engine = app.Engine(2);
  assert(engine != nullptr && !engine->HasEdits());
  const auto isConfirm = [&] {
    return h.Modal() != nullptr && h.Modal()->kind == ModalKind::Confirm && h.Modal()->confirmPurpose == groove::ConfirmPurpose::ChangePreset;
  };
  const auto edit = [&] {
    const int delay = ParameterValue(app, 2, "fx.delay");
    assert(engine->SetParameterValue("fx.delay", delay < 100 ? delay + 9 : delay - 9) && engine->HasEdits());
  };
  const std::string first = engine->CurrentPresetId();
  h.Tap(kAdd);
  const std::string second = engine->CurrentPresetId();
  assert(second != first && h.Modal() == nullptr);

  // ADD with an edit asks; ESC keeps the sound and the edit.
  edit();
  h.Tap(kAdd);
  assert(isConfirm() && h.Modal()->danger && h.Modal()->detail.find("WILL BE LOST") != std::string::npos);
  assert(h.Modal()->title.rfind("LOAD ", 0) == 0);
  h.Render();
  h.Tap(kEsc);
  assert(h.Modal() == nullptr && engine->CurrentPresetId() == second && engine->HasEdits());
  // ENTER loads: the edit is gone, so the next SUB does not ask.
  h.Tap(kAdd);
  h.Tap(kEnter);
  assert(h.Modal() == nullptr && engine->CurrentPresetId() != second && !engine->HasEdits());
  h.Tap(kSub);
  assert(h.Modal() == nullptr && engine->CurrentPresetId() == second);

  // The browser: the confirm sits over it, ESC goes back to the list, ENTER loads and closes both.
  edit();
  h.Tap(Grid(1));
  assert(h.Modal() != nullptr && h.Modal()->kind == ModalKind::PresetBrowser);
  h.Tap(kAdd);  // up the list: the current preset is its last (ADD on VOICE went back from the first)
  h.Tap(kEnter);
  assert(isConfirm());
  h.Tap(kEsc);
  assert(h.Modal() != nullptr && h.Modal()->kind == ModalKind::PresetBrowser && engine->HasEdits());
  h.Tap(kEnter);
  assert(isConfirm());
  h.Tap(kEnter);
  assert(h.Modal() == nullptr && !engine->HasEdits() && engine->CurrentPresetId() != second);
}

// The preset browser previews: a pad plays the preset under the cursor on the track's own engine, as
// long as it is held. The track keeps its own sound (preset and edits) until a preset is chosen with
// ENTER: ESC, or the browser going any other way, brings it back, and the autosave keeps it meanwhile.
void TestPresetPreview(Harness& h)
{
  auto& app = h.App();
  std::array<std::int16_t, 256> block{};
  const auto settle = [&]() { for (int frame = 0; frame < 6; ++frame) { h.Frames(1); synth::audio::RenderFrames(block.data(), block.size()); } };
  // Time passing as on the board: the audio renders while the UI runs (the audition's note-off comes from a
  // tick, not a key, and the orphan net would see a note the audio side has not let go yet).
  const auto pass = [&](std::uint32_t ms) {
    for (std::uint32_t at = 0; at < ms; at += 16)
    {
      h.Frames(1);
      synth::audio::RenderFrames(block.data(), block.size());
    }
    settle();
  };
  // The cursor rests: the audition starts. Its note is over after kPresetAuditionNoteMs.
  const auto rest = [&]() { pass(groove::kPresetAuditionRestMs + 40); };
  const auto quiet = [&]() { pass(groove::kPresetAuditionNoteMs + 40); };
  const auto sounding = [&]() {
    const synth::audio::NoteSet held = synth::audio::HeldNotes(1);
    return std::any_of(held.begin(), held.end(), [](std::uint32_t word) { return word != 0; });
  };
  const auto browsing = [&]() { return h.Modal() != nullptr && h.Modal()->kind == ModalKind::PresetBrowser; };
  const auto cursorId = [&]() { return h.Modal()->Row(h.Modal()->cursor)->id; };
  const auto marked = [&](const std::string& id) {
    for (const groove::ListItem& item : h.Modal()->items)
      if (item.id == id) return item.marked;
    return false;
  };
  const std::uint32_t orphansBefore = app.EndedOrphanNotes();
  const std::uint32_t voicesBefore = synth::audio::ReleasedOrphanVoiceCount();
  GoToScene(h, 1);
  h.Chord(kTab, Grid(1));
  while (h.App().Ui().CurrentPage() != 0) h.Tap(kCtrl);
  synth::ISynthEngine* engine = app.Engine(1);
  assert(engine != nullptr);
  const synth::SynthEngineState start = engine->CaptureChanges();
  const std::string own = engine->CurrentPresetId();
  std::string ownName = engine->CurrentPresetName();
  std::transform(ownName.begin(), ownName.end(), ownName.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
  // An edit the browser must not lose.
  const int delay = ParameterValue(app, 1, "fx.delay");
  const int edited = delay < 100 ? delay + 9 : delay - 9;
  assert(engine->SetParameterValue("fx.delay", edited) && engine->HasEdits());
  const bool dirty = h.State().dirty;
  const std::size_t auditionPad = groove::KeyIndex(3, 1);  // the bottom-left pad: its note is the audition's

  h.Tap(Grid(1));
  assert(browsing() && cursorId() == own && marked(own));
  const std::string state = app.Ui().GuideState();
  // Opening plays nothing.
  rest();
  assert(!sounding() && engine->CurrentPresetId() == own && app.Ui().PresetHeard().empty());
  // Scrolling: nothing loads while the cursor moves; once it rests, the preset under it goes on the track
  // and plays the bottom-left pad's note for a moment. The track's own preset keeps the mark, the lesson
  // page still sees it, the keys that type are half and the bottom-left pad is full while it sounds.
  h.Tap(kSub);
  const std::string next = cursorId();
  assert(next != own && engine->CurrentPresetId() == own);
  rest();
  assert(sounding() && engine->CurrentPresetId() == next && !engine->HasEdits() && app.Ui().PresetHeard() == next);
  assert(browsing() && marked(own) && !marked(next));
  std::array<std::uint8_t, groove::kKeyCount> leds{};
  app.Ui().ComputeLeds(leds);
  assert(leds[auditionPad] == groove::kLedFull && leds[groove::KeyIndex(2, 2)] == groove::kLedHalf);  // A types
  assert(leds[groove::KeyIndex(2, 1)] == groove::kLedOff);  // types nothing
  h.Render();
  quiet();
  assert(!sounding() && engine->CurrentPresetId() == next && app.Ui().PresetHeard().empty());
  app.Ui().ComputeLeds(leds);
  assert(leds[auditionPad] == groove::kLedOff);
  assert(app.Ui().GuideState() == state);
  // The autosave keeps the track's own sound, not the one on trial.
  app.FlushSession();
  synth::SessionInfo info;
  synth::ProjectData saved;
  assert(synth::SessionStore::ReadInfo(info) && synth::SessionStore::Load(info, saved));
  assert(saved.engines[1].presetId == own && saved.engines[1].values.count("fx.delay") == 1 && saved.engines[1].values.at("fx.delay") == edited);
  // Back on the track's own row: its own sound again, edits and all.
  h.Tap(kAdd);
  rest();
  assert(sounding() && engine->CurrentPresetId() == own && engine->HasEdits() && ParameterValue(app, 1, "fx.delay") == edited);
  quiet();
  // Two quick steps: only where the cursor rests is played.
  h.Tap(kSub);
  h.Tap(kSub);
  const std::string third = cursorId();
  rest();
  assert(third != next && engine->CurrentPresetId() == third && sounding());
  // ESC: the note ends, the track's own sound is back with its edit, and the project has not changed.
  h.Tap(kEsc);
  settle();
  assert(h.Modal() == nullptr && !sounding() && engine->CurrentPresetId() == own && engine->HasEdits());
  assert(ParameterValue(app, 1, "fx.delay") == edited && h.State().dirty == dirty);

  // ENTER on a preset tried: the edits at stake are the track's own, so it asks; ESC goes back to the
  // list with the trial still on, ENTER ENTER keeps it.
  h.Tap(Grid(1));
  h.Tap(kSub);
  const std::string chosen = cursorId();
  rest();
  assert(engine->CurrentPresetId() == chosen);
  h.Tap(kEnter);
  assert(h.Modal() != nullptr && h.Modal()->kind == ModalKind::Confirm && h.Modal()->confirmPurpose == groove::ConfirmPurpose::ChangePreset);
  assert(h.Modal()->detail == "EDITS TO " + ownName + " WILL BE LOST");
  h.Tap(kEsc);
  assert(browsing() && engine->CurrentPresetId() == chosen);
  h.Tap(kEnter);
  h.Tap(kEnter);
  settle();
  assert(h.Modal() == nullptr && engine->CurrentPresetId() == chosen && !engine->HasEdits() && h.State().dirty && !sounding());
  // Without edits ENTER takes the preset on trial at once; ESC after it changes nothing.
  h.Tap(Grid(1));
  h.Tap(kSub);
  const std::string taken = cursorId();
  rest();
  h.Tap(kEnter);
  assert(h.Modal() == nullptr && engine->CurrentPresetId() == taken && !engine->HasEdits());
  h.Tap(kEsc);
  assert(engine->CurrentPresetId() == taken);
  while (h.State().scene != Scene::Instrument) h.Tap(kEsc);
  settle();
  assert(!sounding());

  // A scene change closes the browser too: the note ends and the track gets its own sound back.
  h.Tap(Grid(1));
  h.Tap(kSub);
  rest();
  assert(sounding() && engine->CurrentPresetId() != taken);
  h.Chord(kEsc, Grid(2));
  settle();
  assert(h.State().scene == Scene::Sequence && h.Modal() == nullptr && engine->CurrentPresetId() == taken && !sounding());
  h.Wait(400);
  settle();
  assert(!sounding());
  assert(app.EndedOrphanNotes() == orphansBefore && synth::audio::ReleasedOrphanVoiceCount() == voicesBefore);

  // The audition plays a straight note and keeps nothing: not the arpeggiator, not the pattern with REC
  // on, not a take.
  GoToScene(h, 1);
  auto& sequencer = app.Sequencer();
  synth::ArpSettings arp = sequencer.GetArpSettings(1);
  const synth::ArpSettings arpBefore = arp;
  arp.mode = synth::ArpMode::Up;
  sequencer.SetArpSettings(1, arp);
  const std::size_t takes = app.Ui().TakeCount();
  const std::uint32_t newest = takes > 0 ? app.Ui().TakeAt(0)->id : 0;
  const std::size_t written = sequencer.BuildUiState(1).tracks[1].populatedStepCount;
  sequencer.SetRecordArmed(true);
  sequencer.Play();
  h.Tap(Grid(1));
  h.Tap(kSub);
  rest();
  assert(sounding() && !sequencer.ArpActive(1));
  quiet();
  h.Tap(kEsc);
  sequencer.Stop();
  sequencer.SetRecordArmed(false);
  sequencer.SetArpSettings(1, arpBefore);
  settle();
  assert(sequencer.BuildUiState(1).tracks[1].populatedStepCount == written && app.Ui().TakeCount() == takes);
  assert(takes == 0 || app.Ui().TakeAt(0)->id == newest);
  assert(engine->CurrentPresetId() == taken);

  // The track as the tests before left it, and T3 current as they did.
  assert(engine->RestoreState(start));
  GoToScene(h, 1);
  h.Chord(kTab, Grid(2));
}

void TestTape(Harness& h)
{
  auto& sequencer = h.App().Sequencer();
  GoToScene(h, 3);
  while (h.App().Ui().CurrentPage() != groove::kTapeSong) h.Tap(kCtrl);
  assert(sequencer.SongLength() == 0);
  // The first empty column appends rows; each new row copies the one before.
  h.Tap(Grid(0));
  h.Tap(Grid(1));
  h.Tap(Grid(2));
  assert(sequencer.SongLength() == 3);
  assert(h.State().songRow == 2 && h.State().songTrack == 0);
  // GRID row = track, column = song row. ADD steps the cell through silent and the track's patterns.
  h.Tap(Grid(5));
  assert(h.State().songRow == 1 && h.State().songTrack == 1);
  const int before = sequencer.SongRowAt(1).patterns[1];
  h.Tap(kAdd);
  const int after = sequencer.SongRowAt(1).patterns[1];
  assert(after != before && after >= -1);
  h.Tap(kSub);
  assert(sequencer.SongRowAt(1).patterns[1] == before);
  // A second tap on the cell switches to the row length (BARS); ADD lengthens the row.
  h.Tap(Grid(5));
  assert(h.State().songLane == 1);
  h.Tap(kAdd);
  assert(sequencer.SongRowAt(1).repeats == 2);
  h.Tap(Grid(5));
  assert(h.State().songLane == 0);
  // ENTER cues the row and switches to song mode; Fn + ENTER toggles back to loop mode.
  h.Tap(kEnter);
  assert(sequencer.SongMode());
  h.Chord(kFn, kEnter);
  assert(!sequencer.SongMode());
  // Row clipboard: copy, paste after the cursor, delete, duplicate.
  h.Chord(kFn, Key{3, 5});  // C
  h.Chord(kFn, Key{3, 6});  // V
  assert(sequencer.SongLength() == 4 && sequencer.SongRowAt(2).repeats == 2);
  h.Chord(kFn, Key{3, 4});  // X
  assert(sequencer.SongLength() == 3);
  h.Chord(kFn, Key{2, 4});  // D
  assert(sequencer.SongLength() == 4);
  // More columns than the GRID's four: FN + ADD / SUB walk the columns and the view follows (walking
  // appends nothing); the empty column comes into view at the end and a tap there appends.
  assert(h.State().songScroll == 0);
  for (int step = 0; step < 6; ++step) h.Chord(kFn, kAdd);
  assert(h.State().songRow == 4 && h.State().songScroll == 1 && sequencer.SongLength() == 4);
  h.Tap(Grid(3));                     // the empty column, now the GRID's last: appends row 5
  assert(sequencer.SongLength() == 5 && h.State().songRow == 4 && h.State().songScroll == 1);
  h.Chord(kFn, kAdd);
  assert(h.State().songRow == 5 && h.State().songScroll == 2);
  for (int step = 0; step < 5; ++step) h.Chord(kFn, kSub);
  assert(h.State().songRow == 0 && h.State().songScroll == 0);
  h.Tap(Grid(2));
  // Lights: the cursor cell shimmers at focus level, empty columns stay dark.
  std::array<std::uint8_t, groove::kKeyCount> levels{};
  h.App().Ui().ComputeLeds(levels);
  const std::size_t cursor = h.State().songTrack * 4 + (h.State().songRow - h.State().songScroll);
  assert(levels[groove::KeyIndex(cursor / 4, 9 + cursor % 4)] >= 12);
  h.Render();
}

void TestMix(Harness& h)
{
  auto& app = h.App();
  GoToScene(h, 3);
  while (h.App().Ui().CurrentPage() != groove::kTapeMix) h.Tap(kCtrl);
  h.Tap(Grid(4));   // mute T1
  h.Tap(Grid(9));   // solo T2
  assert(app.TrackMuted(0) && app.TrackSoloed(1));
  assert(!app.TrackAudible(0) && app.TrackAudible(1) && !app.TrackAudible(2));
  h.Tap(Grid(1));   // focus T2
  assert(h.State().track == 1);
  h.Tap(kSub);
  assert(app.TrackLevel(1) == 99);
  for (int press = 0; press < 10; ++press) h.Tap(kSub);
  assert(app.TrackLevel(1) == 89);
  h.Tap(kEnter);    // master focus
  const std::uint8_t master = app.MasterVolume();
  h.Tap(kSub);
  assert(app.MasterVolume() == master - 1);
  h.Tap(kEnter);
  h.Tap(Grid(9));
  assert(!app.TrackSoloed(1) && app.TrackAudible(2));
  // PAN: a second press on the focused track's top cell switches ADD / SUB to its pan (on release), and
  // back; FN + ENTER centres it; it is the project's.
  assert(h.State().mixFocus == 1 && h.State().mixLane == groove::kMixLevel && app.TrackPan(1) == groove::kPanCenter);
  h.Tap(Grid(1));
  assert(h.State().mixLane == groove::kMixPan && app.TrackLevel(1) == 89);
  h.Tap(kSub);
  assert(app.TrackPan(1) == groove::kPanCenter - 1 && app.TrackLevel(1) == 89);
  h.Chord(kFn, kAdd);
  assert(app.TrackPan(1) == groove::kPanCenter + 15);
  for (int press = 0; press < 6; ++press) h.Chord(kFn, kAdd);
  assert(app.TrackPan(1) == groove::kPanRight);
  {
    // Saved with the project and loaded back.
    std::string message;
    auto settings = app.Ui().Settings();
    assert(app.SaveProject("PAN TEST", true, settings, message) == groove::SaveResult::Ok);
    app.SetTrackPan(1, groove::kPanCenter);
    assert(app.LoadProject("PAN TEST", settings, message) && app.TrackPan(1) == groove::kPanRight && app.TrackPan(0) == groove::kPanCenter);
  }
  h.Chord(kFn, kEnter);
  assert(app.TrackPan(1) == groove::kPanCenter && h.State().mixLane == groove::kMixPan);
  h.Hold(Grid(1), 300);  // the picker offers the lane's values: the pads span left to right
  assert(app.Ui().CellPickerActive());
  h.Up(Grid(1));
  assert(h.State().mixLane == groove::kMixPan);  // a hold for the picker does not switch
  h.Tap(Grid(1));
  assert(h.State().mixLane == groove::kMixLevel);
  // FN + a number does nothing (the menu is on the GRID); it never mutes.
  h.Chord(kFn, Digit(1));
  assert(app.TrackMuted(0) && h.Modal() == nullptr);
  // The MIX menu: UNMUTE ALL, then T1 muted again on the GRID.
  h.Chord(kFn, Grid(0));
  assert(!app.TrackMuted(0));
  h.Tap(Grid(4));
  assert(app.TrackMuted(0));
}

void TestSendsAndFx(Harness& h)
{
  auto& app = h.App();
  GoToScene(h, 3);
  // SENDS: columns are tracks, rows filter / chorus / delay / reverb of each track's engine.
  h.Down(kCtrl);
  h.Tap(Grid(groove::kTapeSends));
  h.Up(kCtrl);
  assert(h.App().Ui().CurrentPage() == groove::kTapeSends);
  h.Tap(Grid(8 + 2));  // T3 delay send, also selects T3
  assert(h.State().track == 2);
  for (int press = 0; press < 11; ++press) h.Tap(kAdd);
  assert(ParameterValue(app, 2, "fx.delay") == 11);
  h.Tap(kEnter);       // switches the send off ...
  assert(ParameterValue(app, 2, "fx.delay") == 0);
  h.Tap(kEnter);       // ... and back to where it was
  assert(ParameterValue(app, 2, "fx.delay") == 11);
  h.Tap(Grid(0));      // T1 filter: bipolar, low-pass below the centre
  h.Tap(kSub);
  assert(ParameterValue(app, 0, "fx.filter") == 63);
  h.Chord(kFn, kEnter);
  assert(ParameterValue(app, 0, "fx.filter") == 64);
  h.Tap(Grid(4 + 1));  // T2 chorus: a second press steps the mode
  const int chorus = ParameterValue(app, 1, "fx.chorus");
  h.Tap(Grid(4 + 1));
  assert(ParameterValue(app, 1, "fx.chorus") == (chorus + 1) % 4);
  h.Render();

  // FX: the master bus belongs to the project.
  h.Tap(kCtrl);
  assert(h.App().Ui().CurrentPage() == groove::kTapeFx);
  using synth::fx::MasterParam;
  const auto param = [](MasterParam value) { return static_cast<std::size_t>(value); };
  const int time = app.MasterFx(param(MasterParam::DelayTime));
  h.Tap(Grid(param(MasterParam::DelayTime)));
  h.Tap(kEnter);
  assert(app.MasterFx(param(MasterParam::DelayTime)) == (time + 1) % 12);
  h.Tap(Grid(param(MasterParam::EqLow)));
  for (int press = 0; press < 10; ++press) h.Tap(kAdd);
  assert(app.MasterFx(param(MasterParam::EqLow)) == 74);
  h.Chord(kFn, kEnter);
  assert(app.MasterFx(param(MasterParam::EqLow)) == 64);
  h.Tap(Grid(param(MasterParam::ReverbSize)));
  h.Tap(kSub);
  assert(app.MasterFx(param(MasterParam::ReverbSize)) == synth::fx::kMasterParams[param(MasterParam::ReverbSize)].defaultValue - 1);
  h.Tap(Grid(13));     // the last row is the bus display, not a parameter
  assert(h.State().fxFocus == param(MasterParam::ReverbSize));
  h.Render();
}

void TypeText(Harness& h, const std::string& text)
{
  for (const char c : text)
  {
    for (std::size_t row = 0; row < 4; ++row)
      for (std::size_t column = 1; column < 14; ++column)
        if (groove::LegendChar(row, column) == c) { h.Tap(Key{row, column}); goto typed; }
    assert(false && "character has no key");
  typed:;
  }
}

void TestProject(Harness& h)
{
  auto& app = h.App();
  GoToSetupPage(h, groove::kSetupProject);
  // SAVE AS (in the FN menu, like everything that types): the name field starts with a suggestion;
  // DEL erases, letters type.
  h.Chord(kFn, Grid(2));
  assert(h.Modal() != nullptr && h.Modal()->kind == ModalKind::TextEntry);
  h.Tap(kSub);  // the second key does not erase while typing
  assert(h.Modal()->text == "SONG");
  for (int index = 0; index < 8; ++index) h.Tap(kDel);
  assert(h.Modal()->text.empty());
  TypeText(h, "GROOVE 1");
  assert(h.Modal()->text == "GROOVE 1");
  h.Render();
  h.Tap(kEnter);
  assert(h.Modal() == nullptr);
  assert(h.State().projectName == "GROOVE 1" && !h.State().dirty);
  const auto projects = app.ListProjects();
  assert(std::find(projects.begin(), projects.end(), "GROOVE 1") != projects.end());

  // Keys pressed before the name field opened are released cleanly.
  assert(!h.State().gridDown[2]);

  // RENAME (FN menu, next to SAVE AS): the file on the card changes its name, no copy is left, and the
  // open project goes on under the new one.
  h.Chord(kFn, Grid(3));
  assert(h.Modal() != nullptr && h.Modal()->kind == ModalKind::TextEntry && h.Modal()->text == "GROOVE 1");
  for (int index = 0; index < 8; ++index) h.Tap(kDel);
  TypeText(h, "GROOVE 2");
  h.Tap(kEnter);
  assert(h.Modal() == nullptr && h.State().projectName == "GROOVE 2" && !h.State().dirty);
  {
    const auto renamed = app.ListProjects();
    assert(std::find(renamed.begin(), renamed.end(), "GROOVE 2") != renamed.end());
    assert(std::find(renamed.begin(), renamed.end(), "GROOVE 1") == renamed.end());
  }
  // A name another project has is refused; both stay as they were.
  h.Chord(kFn, Grid(2));  // SAVE AS GROOVE 3: a second project
  for (int index = 0; index < 8; ++index) h.Tap(kDel);
  TypeText(h, "GROOVE 3");
  h.Tap(kEnter);
  assert(h.State().projectName == "GROOVE 3");
  h.Chord(kFn, Grid(3));
  for (int index = 0; index < 8; ++index) h.Tap(kDel);
  TypeText(h, "GROOVE 2");
  h.Tap(kEnter);
  assert(h.Modal() == nullptr && h.State().projectName == "GROOVE 3");
  assert(h.State().toast.text.find("TAKEN") != std::string::npos);
  {
    const auto both = app.ListProjects();
    assert(std::count(both.begin(), both.end(), "GROOVE 2") == 1 && std::count(both.begin(), both.end(), "GROOVE 3") == 1);
  }
  // Back to GROOVE 1, the name the rest of this test expects (and ESC in the field changes nothing).
  h.Chord(kFn, Grid(3));
  h.Tap(kEsc);
  assert(h.Modal() == nullptr && h.State().projectName == "GROOVE 3");
  h.Chord(kFn, Grid(3));
  for (int index = 0; index < 8; ++index) h.Tap(kDel);
  TypeText(h, "GROOVE 1");
  h.Tap(kEnter);
  assert(h.State().projectName == "GROOVE 1");

  // Saving again under the same name overwrites silently.
  h.Tap(Grid(0));
  assert(h.Modal() == nullptr && !h.State().dirty);

  // NEW with unsaved changes asks first; ESC keeps the session.
  h.Tap(Grid(4));
  h.Tap(kAdd);  // BPM + 1 marks the project dirty
  assert(h.State().dirty);
  h.Tap(Grid(2));
  assert(h.Modal() != nullptr && h.Modal()->kind == ModalKind::Confirm);
  h.Tap(kEsc);
  assert(h.Modal() == nullptr && h.State().projectName == "GROOVE 1");
  h.Tap(Grid(2));
  h.Tap(kEnter);
  assert(h.State().projectName.empty() && !h.State().dirty);
  assert(!app.TrackMuted(0));
  assert(app.EngineKind(1) == synth::SynthEngineKind::Juno);
  assert(!app.Sequencer().BuildUiState(0).steps[0].hasEvents);
  const auto reverbSize = static_cast<std::size_t>(synth::fx::MasterParam::ReverbSize);
  assert(app.MasterFx(reverbSize) == synth::fx::kMasterParams[reverbSize].defaultValue);
  assert(ParameterValue(app, 2, "fx.delay") == 0);

  // FILES: load the saved project back, mixer and engines included.
  h.Tap(Grid(1));
  assert(h.App().Ui().CurrentPage() == groove::kSetupFiles);
  assert(!h.State().projects.empty());
  h.Tap(kEnter);
  assert(h.State().projectName == "GROOVE 1");
  assert(app.TrackMuted(0) && app.TrackLevel(1) == 89);
  assert(app.EngineKind(1) == synth::SynthEngineKind::Dx7);
  assert(app.Sequencer().BuildUiState(0).steps[0].hasEvents);
  assert(app.Sequencer().PatternCount(0) == 3);
  // Master effects and the track sends come back with the project.
  assert(app.MasterFx(reverbSize) == synth::fx::kMasterParams[reverbSize].defaultValue - 1);
  assert(ParameterValue(app, 2, "fx.delay") == 11);

  // RENAME on FILES acts on the project under the cursor, not the open one.
  h.Tap(kSub);
  assert(h.State().projects[h.State().fileCursor] == "GROOVE 2");
  h.Chord(kFn, Grid(3));
  assert(h.Modal() != nullptr && h.Modal()->text == "GROOVE 2");
  for (int index = 0; index < 8; ++index) h.Tap(kDel);
  TypeText(h, "OTHER");
  h.Tap(kEnter);
  assert(h.State().projectName == "GROOVE 1");
  assert(std::count(h.State().projects.begin(), h.State().projects.end(), "OTHER") == 1);
  assert(std::count(h.State().projects.begin(), h.State().projects.end(), "GROOVE 2") == 0);
  assert(h.State().projects[h.State().fileCursor] == "OTHER");

  // SETUP SYSTEM page (CTRL steps the pages): the log, the theme and the output. The volume, the key lights and the
  // screen are the board's (the HOME menu's): not here.
  while (h.App().Ui().CurrentPage() != groove::kSetupSystem) h.Tap(kCtrl);
  assert(std::string(h.App().Ui().SettingsPageShown()->tab) == "SYSTEM");
  for (const auto& slot : h.App().Ui().SettingsPageShown()->slots)
    assert(!slot.IsParameter() || (std::string(slot.id) != "sys.volume" && std::string(slot.id) != "sys.led" && std::string(slot.id) != "sys.screen"));
  h.Render();
  // LOG: the console log on the card, on unless someone turns it off.
  assert(app.Logging());
  h.Tap(Grid(0));
  h.Tap(kSub);
  assert(!app.Logging());
  h.Tap(kAdd);
  assert(app.Logging());
  // THEME: the screen's palette (sys.theme), DARK unless picked; the next frame draws in it.
  const auto fieldShown = [&] {
    // The field is what most of a frame is.
    h.Render();
    const auto frame = Device::Display::CurrentFrameBuffer();
    std::map<Device::Display::Pixel, std::size_t> counts;
    for (std::size_t index = 0; index < static_cast<std::size_t>(frame.width) * frame.height; ++index) ++counts[frame.pixels[index]];
    return std::max_element(counts.begin(), counts.end(), [](const auto& a, const auto& b) { return a.second < b.second; })->first;
  };
  assert(app.ScreenTheme() == os::storage::Theme::Dark && fieldShown() == groove::theme::kDarkPalette.field);
  h.Tap(Grid(1));
  h.Tap(kAdd);
  assert(app.ScreenTheme() == os::storage::Theme::Light && fieldShown() == groove::theme::kLightPalette.field);
  h.Tap(kAdd);
  h.Tap(kAdd);  // RETRO is the last
  assert(app.ScreenTheme() == os::storage::Theme::Retro && fieldShown() == groove::theme::kRetroPalette.field);
  h.Chord(kFn, kEnter);  // the default
  assert(app.ScreenTheme() == os::storage::Theme::Dark && fieldShown() == groove::theme::kDarkPalette.field);
  // OUTPUT: STEREO unless picked; MONO puts the mean of the two sides on both (sys.output).
  assert(app.OutputChannels() == os::storage::AudioOutput::Stereo && !synth::audio::MonoOutput());
  h.Tap(Grid(2));
  h.Tap(kAdd);
  assert(app.OutputChannels() == os::storage::AudioOutput::Mono && synth::audio::MonoOutput());
  h.Tap(kAdd);  // MONO is the last
  assert(app.OutputChannels() == os::storage::AudioOutput::Mono);
  h.Chord(kFn, kEnter);
  assert(app.OutputChannels() == os::storage::AudioOutput::Stereo && !synth::audio::MonoOutput());
  h.Tap(kEsc);
  assert(h.State().scene != Scene::Setup);
}

void TestQuickSaveReleasesFn(Harness& h)
{
  // Fn + S on an unnamed project saves it at once as SONG nn: no name field. Letting go of FN
  // must not leave it stuck down. The name field is one step further: SAVE AS.
  GoToSetupPage(h, groove::kSetupProject);
  // FN + ADD / SUB take big steps: BPM by ten.
  h.Tap(Grid(4));
  const auto tempo = h.App().Sequencer().Tempo();
  h.Chord(kFn, kAdd);
  assert(h.App().Sequencer().Tempo() == tempo + 10);
  h.Chord(kFn, kSub);
  h.Tap(Grid(2));  // NEW
  if (h.Modal() != nullptr) h.Tap(kEnter);
  assert(h.State().projectName.empty());
  h.Down(kFn);
  h.Tap(Key{2, 3});  // S
  assert(h.Modal() == nullptr && h.State().projectName.rfind("SONG ", 0) == 0);
  h.Up(kFn);
  assert(!h.State().left[2].down && !h.App().Ui().FnOverlay());
  h.Chord(kFn, Grid(2));  // SAVE AS
  assert(h.Modal() != nullptr && h.Modal()->kind == ModalKind::TextEntry);
  // FN in text entry is the yellow keycap layer: , / move the cursor, ; . jump to the start / end,
  // FN + del deletes forward. No FN panel shows meanwhile.
  while (!h.Modal()->text.empty()) h.Tap(kDel);  // the field opens with a suggested name
  h.Tap(Key{2, 2});  // A
  h.Tap(Key{3, 7});  // B
  h.Down(kFn);
  h.Wait(300);
  assert(!h.App().Ui().FnOverlay());
  h.Tap(Key{3, 10});  // ,
  h.Up(kFn);
  h.Tap(Key{3, 5});  // C
  assert(h.Modal()->text == "ACB" && h.Modal()->textCursor == 2);
  h.Render();
  h.Chord(kFn, Key{2, 11});  // ;
  h.Chord(kFn, kDel);
  assert(h.Modal()->text == "CB" && h.Modal()->textCursor == 0);
  h.Chord(kFn, Key{3, 11});  // .
  h.Tap(kDel);
  assert(h.Modal()->text == "C");
  h.Tap(kEsc);
  assert(h.Modal() == nullptr);
}

// Every key is off (nothing there), half (there, not chosen) or full (chosen, held, sounding).
constexpr int kOff = groove::kLedOff, kHalf = groove::kLedHalf, kFull = groove::kLedFull;

void TestLeds(Harness& h)
{
  // A fresh project on T2 (Juno) in SEQ: no notes anywhere.
  GoToSetupPage(h, groove::kSetupProject);
  h.Tap(Grid(2));  // NEW
  if (h.Modal() != nullptr) h.Tap(kEnter);
  GoToScene(h, 2);
  while (h.App().Ui().CurrentPage() != 0) h.Tap(kCtrl);
  h.Chord(kTab, Grid(1));
  std::array<std::uint8_t, groove::kKeyCount> levels{};
  auto level = [&](Key key) {
    h.App().Ui().ComputeLeds(levels);
    return static_cast<int>(levels[groove::KeyIndex(key.row, key.column)]);
  };

  // Steps: empty off; with notes half; selected full.
  for (std::size_t step = 0; step < 16; ++step) assert(level(Grid(step)) == kOff);
  const std::uint8_t e3 = 52;
  h.App().Sequencer().PressStep(5, &e3, 1);
  h.App().Sequencer().ReleaseStep(5);
  assert(level(Grid(5)) == kHalf && level(Grid(4)) == kOff);
  h.Tap(Grid(5));
  assert(h.Seq().steps[5].held && level(Grid(5)) == kFull);
  // The selected step's note is full on the pads (E3 on the bottom white row), the other keys half.
  assert(level(Key{3, 3}) == kFull && level(Key{3, 1}) == kHalf);
  h.Tap(Grid(5));
  assert(level(Grid(5)) == kHalf);

  // PIANO keyboard: the bottom row is white keys, all half; the row above is the black keys, half
  // where there is one and off in the gaps (before C#, between E and F, after A#).
  for (std::size_t column = 1; column <= 8; ++column) assert(level(Key{3, column}) == kHalf);
  for (std::size_t column = 1; column <= 8; ++column)
  {
    const bool gap = column == 1 || column == 4 || column == 8;
    assert(level(Key{2, column}) == (gap ? kOff : kHalf));
  }
  // A held key is full; letting go brings it back to half.
  h.Down(Key{3, 1});
  assert(level(Key{3, 1}) == kFull && level(Key{3, 2}) == kHalf);
  h.Up(Key{3, 1});
  assert(level(Key{3, 1}) == kHalf);

  // Edge keys: navigation half (CTRL too, SEQ has pages), ADD / SUB half, OK half (the record key:
  // full in the STEP view), PLAY half when stopped and full while playing.
  for (std::size_t row = 0; row < 4; ++row) assert(level(Key{row, 0}) == kHalf);
  assert(level(kAdd) == kHalf && level(kSub) == kHalf && level(kEnter) == kHalf && level(kPlay) == kHalf);
  h.Down(kTab);
  assert(level(kTab) == kFull);
  h.Up(kTab);
  h.Tap(kPlay);
  h.Wait(200);
  assert(level(kPlay) == kFull);
  // The playhead runs full over the steps.
  const auto seq = h.Seq();
  assert(seq.playing && level(Grid(seq.currentStep)) == kFull);
  h.Tap(kPlay);
  h.Wait(200);
  assert(level(kPlay) == kHalf);
  h.Chord(kTab, Grid(0));
}

// Publishes one LED frame the way os::system::RunFrame does and reads a key back.
int Led(Harness& h, Key key)
{
  Device::LED::BeginFrame();
  Device::LED::Clear();
  h.App().UpdateLeds();
  Device::LED::Present();
  return Device::LED::Brightness(key.row, key.column);
}

// The lights fade toward new levels frame by frame (falls take about half a second): publish
// frames until they arrive.
void Settle(Harness& h)
{
  for (int frame = 0; frame < 40; ++frame)
  {
    h.Frames();
    Led(h, kEsc);
  }
}

void TestLedMotion(Harness& h)
{
  GoToScene(h, 2);
  h.Wait(1200);
  // A press lights only its own key: no ring spills onto the neighbours.
  const int before = Led(h, Key{0, 11});
  h.Down(Grid(0));
  h.Wait(70);
  assert(Led(h, Grid(0)) == kFull && Led(h, Key{0, 11}) == before);
  h.Up(Grid(0));
  h.Tap(Grid(0));  // the release selected it: deselect again
  h.Wait(1200);
  // ESC map: the GRID keys come on corner to corner; each column is a scene.
  h.Down(kEsc);
  h.Wait(250);
  assert(h.App().Ui().EscOverlay());
  const int early = Led(h, Grid(15));
  h.Wait(250);
  // Column 4 (TAPE, another scene) is half once it has lit; the current scene (SEQ, column 3) is
  // full; the first column (SETUP) is half like any other scene; the pads go dark.
  assert(Led(h, Grid(15)) > early && Led(h, Grid(15)) == kHalf);
  assert(Led(h, Grid(2)) == kFull && Led(h, Grid(14)) == kFull);
  assert(Led(h, Grid(0)) == kHalf && Led(h, Key{1, 4}) == kOff);
  h.Up(kEsc);
  h.Wait(600);
  // CTRL map: one key per page of the current scene.
  h.Down(kCtrl);
  h.Wait(600);
  assert(h.App().Ui().CtrlOverlay());
  Settle(h);
  assert(Led(h, Grid(0)) == kFull && Led(h, Grid(1)) == kHalf && Led(h, Grid(2)) == kHalf && Led(h, Grid(3)) == kOff);
  h.Up(kCtrl);
  assert(h.App().Ui().CurrentPage() == 0);
  h.Wait(600);
  // Panic (FN + ESC): every key flares, then the lights settle back.
  h.Chord(kFn, kEsc);
  h.Frames();
  // The edge keys never go above the dimmest glow, even here.
  // (A playable key rests at half; the chord takes a few frames, so the flare has begun to fade.)
  assert(Led(h, Key{1, 5}) >= 12 && Led(h, Key{3, 0}) <= groove::kLedEdgeMax && Led(h, Key{3, 0}) > 0);
  h.Wait(900);
  assert(Led(h, Key{1, 5}) < 12);
}

std::size_t PadSlot(Key key) { return key.row * groove::kPadColumns + (key.column - groove::kPadFirstColumn); }

void TestPlayFeatures(Harness& h)
{
  auto& app = h.App();
  const auto& keys = h.State().keyboard;
  GoToScene(h, 1);
  h.Chord(kTab, Grid(1));  // T2, a melodic track
  assert(h.State().track == 1 && app.EngineKind(1) != synth::SynthEngineKind::Drums);
  h.Wait(900);
  // The default keyboard is the piano with C on the second row from the bottom, C major.
  assert(keys.layout == groove::KeyboardLayout::Piano && keys.scale == 0 && keys.root == 0);
  const Key c3{3, 1}, e3{3, 3}, g3{3, 5}, cSharp{2, 2};
  int note = 0;
  assert(app.Ui().PadNoteFor(c3.row, c3.column, note) && note == 48);
  assert(app.Ui().PadNoteFor(cSharp.row, cSharp.column, note) && note == 49);
  // Key lights: every key that sounds is half, white or black.
  std::array<std::uint8_t, groove::kKeyCount> levels{};
  app.Ui().ComputeLeds(levels);
  assert(levels[groove::KeyIndex(c3.row, c3.column)] == kHalf && levels[groove::KeyIndex(e3.row, e3.column)] == kHalf);
  assert(levels[groove::KeyIndex(cSharp.row, cSharp.column)] == kHalf);

  // INSTR CHORD (the track's MIDI effect): TRIAD turns one key into C E G, and the chord tones light
  // on the pads. Each page starts focused on its first setting.
  GoToInstrumentPage(h, "CHORD");
  assert(app.Ui().InstrumentFocus() == 0);
  h.Tap(kAdd);
  const auto& shape = h.State().chords[1];
  assert(shape.chord == groove::ChordType::Triad);
  h.Down(c3);
  const auto& chord = h.State().padChord[PadSlot(c3)];
  assert(h.State().padChordCount[PadSlot(c3)] == 3 && chord[0] == 48 && chord[1] == 52 && chord[2] == 55);
  app.Ui().ComputeLeds(levels);
  assert(levels[groove::KeyIndex(c3.row, c3.column)] == kFull && levels[groove::KeyIndex(e3.row, e3.column)] == kFull &&
         levels[groove::KeyIndex(g3.row, g3.column)] == kFull);
  h.Render();
  h.Up(c3);
  // VOICING INV1 lifts the root an octave; Fn + ENTER restores the default.
  h.Tap(Grid(1));
  h.Tap(kAdd);
  h.Down(c3);
  assert(chord[0] == 52 && chord[1] == 55 && chord[2] == 60);
  h.Up(c3);
  h.Chord(kFn, kEnter);
  assert(shape.voicing == 0);
  // The chord belongs to T2: T3 still plays single notes, and comes back to its own page.
  h.Chord(kTab, Grid(2));
  h.Down(c3);
  assert(h.State().padChordCount[PadSlot(c3)] == 1 && h.State().chords[2].chord == groove::ChordType::Off);
  h.Up(c3);
  h.Chord(kTab, Grid(1));
  assert(std::string(app.Ui().CurrentInstrumentPage()->tab) == "CHORD");
  // A chord's pad on a selected step: the chord goes in whole and comes out whole. With one of its notes
  // in the step (E, alone) a press takes it out and puts nothing in; then all three go in, then out.
  {
    auto& sequencer = app.Sequencer();
    GoToScene(h, 2);
    while (app.Ui().CurrentPage() != 0) h.Tap(kCtrl);
    assert(h.State().scene == Scene::Sequence && h.State().track == 1);
    const std::uint8_t e = 52;
    std::array<synth::SynthSequencer::StepNoteView, 8> views{};
    // An empty step of the page on the GRID (the project's pattern has notes on some); it is empty again after.
    const std::size_t first = h.Seq().firstViewStep;
    std::size_t cell = 0;
    while (cell < 16 && sequencer.StepNoteEvents(1, first + cell, views) != 0) ++cell;
    assert(cell < 16);
    const std::size_t step = first + cell;
    assert(sequencer.ToggleStepNotes(1, step, &e, 1));
    h.Tap(Grid(cell));
    assert(h.Seq().steps[cell].held);
    h.Tap(c3);  // C E G: E is there, so it comes out and C and G stay out
    assert(sequencer.StepNoteEvents(1, step, views) == 0);
    h.Tap(c3);  // none there: all three go in
    assert(sequencer.StepNoteEvents(1, step, views) == 3);
    std::array<int, 3> pitches{views[0].note, views[1].note, views[2].note};
    std::sort(pitches.begin(), pitches.end());
    assert((pitches == std::array<int, 3>{48, 52, 55}));
    h.Tap(c3);
    assert(sequencer.StepNoteEvents(1, step, views) == 0);
    h.Tap(kEsc);  // lets the step go
    assert(!h.Seq().hasHeldSteps);
    GoToScene(h, 1);
    assert(std::string(app.Ui().CurrentInstrumentPage()->tab) == "CHORD");
  }
  // SETUP KEYS LOCK (the keyboard of every track): MUTE silences keys outside the scale (and darkens
  // them); SNAP moves them down to it.
  GoToSetupPage(h, groove::kSetupKeys);
  h.Tap(Grid(5));
  h.Tap(kAdd);
  assert(keys.lock == groove::ScaleLock::Mute);
  h.Down(cSharp);
  assert(h.State().padNote[PadSlot(cSharp)] == 0xFF);
  h.Up(cSharp);
  app.Ui().ComputeLeds(levels);
  assert(levels[groove::KeyIndex(cSharp.row, cSharp.column)] == 0);
  h.Tap(kAdd);
  h.Down(cSharp);
  assert(h.State().padChordCount[PadSlot(cSharp)] == 3 && h.State().padChord[PadSlot(cSharp)][0] == 48);
  h.Up(cSharp);
  h.Chord(kFn, kEnter);
  assert(keys.lock == groove::ScaleLock::Off);
  // VELO: what every pad plays.
  h.Tap(Grid(4));
  h.Tap(kSub);
  assert(keys.velocity == 109);
  h.Chord(kFn, kEnter);
  assert(keys.velocity == 110);
  // Every SETUP page draws; ESC goes back to INSTR, still on CHORD.
  for (std::uint8_t page = 0; page < groove::kSetupPageCount; ++page)
  {
    while (app.Ui().CurrentPage() != page) h.Tap(kCtrl);
    h.Render();
  }
  h.Tap(kEsc);
  assert(h.State().scene == Scene::Instrument && std::string(app.Ui().CurrentInstrumentPage()->tab) == "CHORD");
  // CHORD back to OFF (a second press on the focused CHORD steps it); then ARP, T2's own: UP.
  assert(app.Ui().InstrumentFocus() == 1);  // the page kept its focus: VOICING
  h.Tap(Grid(0));
  assert(app.Ui().InstrumentFocus() == 0 && shape.chord == groove::ChordType::Triad);
  h.Tap(Grid(0));
  assert(shape.chord != groove::ChordType::Triad);
  while (shape.chord != groove::ChordType::Off) h.Tap(kSub);
  h.Tap(kCtrl);
  assert(std::string(app.Ui().CurrentInstrumentPage()->tab) == "ARP");
  h.Render();
  h.Tap(kAdd);  // ARP UP
  assert(app.Sequencer().GetArpSettings(1).mode == synth::ArpMode::Up && app.Sequencer().GetArpSettings(2).mode == synth::ArpMode::Off);
  // ARP: a held key feeds T2's arpeggiator; letting go stops it (latch is off). The menu draws over it.
  h.Down(c3);
  assert(app.Sequencer().ArpActive(1));
  h.Wait(300);
  h.Down(kFn);
  h.Wait(300);
  h.Render();
  h.Up(kFn);
  h.Up(c3);
  h.Wait(50);
  assert(!app.Sequencer().ArpActive());
  h.Tap(kSub);
  assert(app.Sequencer().GetArpSettings(1).mode == synth::ArpMode::Off);

  // FN + TAB = previous track, FN + ESC = all stop; neither does its plain job.
  h.Chord(kFn, kTab);
  assert(h.State().track == 0 && h.State().scene == Scene::Instrument);
  const std::uint32_t panic = h.State().panicAt;
  h.Chord(kFn, kEsc);
  assert(h.State().panicAt != panic && h.State().scene == Scene::Instrument);
  h.Wait(900);
  // After a track change the left column says which track: T2 = the second key.
  h.Tap(kTab);
  h.Wait(60);
  assert(Led(h, kTab) == groove::kLedEdgeMax && Led(h, kEsc) == 0 && Led(h, kCtrl) == 0);
  h.Wait(900);
  // Holding FN lights only the keys that have an FN function: the menu items on the GRID, their
  // letters and the quick keys on the pads, ADD / SUB (big steps).
  h.Down(kFn);
  h.Wait(300);
  app.Ui().ComputeLeds(levels);
  assert(levels[groove::KeyIndex(0, 13)] == kHalf && levels[groove::KeyIndex(1, 13)] == kHalf);  // big steps
  assert(levels[groove::KeyIndex(0, 1)] == kOff && levels[groove::KeyIndex(0, 3)] == kOff);      // 1, 3: nothing
  assert(levels[groove::KeyIndex(0, 6)] == kHalf && levels[groove::KeyIndex(1, 6)] == kHalf);  // quick BPM + / -
  assert(levels[groove::KeyIndex(Grid(0).row, Grid(0).column)] == kHalf);                         // PRESETS
  assert(levels[groove::KeyIndex(Grid(15).row, Grid(15).column)] == kHalf);                       // SETUP
  assert(levels[groove::KeyIndex(Grid(8).row, Grid(8).column)] == kOff);                          // nothing there
  assert(levels[groove::KeyIndex(3, 5)] == kOff);                                                 // C: no COPY in INSTR
  assert(levels[groove::KeyIndex(3, 13)] == kHalf && levels[groove::KeyIndex(0, 0)] == kHalf);  // REC, STOP
  assert(levels[groove::KeyIndex(1, 2)] == kOff);                                                 // W: nothing
  assert(levels[groove::KeyIndex(2, 3)] == kHalf);                                                // S: SAVE
  h.Up(kFn);
}

// SEQ note page, a lit pad (its note is in a selected step): a tap takes the note out when it lets go,
// never while it is held; held, ADD / SUB act on its notes alone, on the current edit lane. NOTE moves
// them a key of the keyboard at a time, past the step's other notes (on a drum track to the next drum
// of the kit); LEN / VEL / TIME change only their values.
void TestHeldPadEdits(Harness& h)
{
  auto& app = h.App();
  auto& sequencer = app.Sequencer();
  const Scene startScene = h.State().scene;
  const std::size_t startTrack = h.State().track;
  GoToScene(h, 2);
  while (app.Ui().CurrentPage() != 0) h.Tap(kCtrl);
  h.Chord(kTab, Grid(1));  // T2, melodic, chord off, the piano keyboard in C major
  assert(h.State().track == 1 && !app.Ui().DrumTrack() && h.State().chords[1].chord == groove::ChordType::Off);
  assert(h.State().keyboard.layout == groove::KeyboardLayout::Piano && h.State().keyboard.lock == groove::ScaleLock::Off &&
         h.State().keyboard.octave == 0 && h.State().keyboard.scale == 0 && !h.State().keyboard.multiSelect);
  assert(!sequencer.Playing() && h.Seq().editLane == synth::SequencerEditLane::Note);
  const Key c3{3, 1}, d3{3, 2}, e3{3, 3}, g3{3, 5};
  // Empty steps of the page on the GRID (the project's pattern has notes on some).
  std::array<synth::SynthSequencer::StepNoteView, 8> views{};
  std::vector<std::size_t> cells;
  const std::size_t first = h.Seq().firstViewStep;
  for (std::size_t cell = 0; cell < 16 && cells.size() < 3; ++cell)
    if (sequencer.StepNoteEvents(1, first + cell, views) == 0) cells.push_back(cell);
  assert(cells.size() == 3);
  const auto pitches = [&](std::size_t cell) {
    std::vector<int> notes;
    const std::size_t count = sequencer.StepNoteEvents(1, first + cell, views);
    for (std::size_t slot = 0; slot < count; ++slot) notes.push_back(views[slot].note);
    std::sort(notes.begin(), notes.end());
    return notes;
  };
  const auto event = [&](std::size_t cell, int note) {
    const std::size_t count = sequencer.StepNoteEvents(1, first + cell, views);
    for (std::size_t slot = 0; slot < count; ++slot)
      if (views[slot].note == note) return views[slot];
    assert(false);
    return views[0];
  };
  const std::array<std::uint8_t, 3> triad{48, 52, 55};
  assert(sequencer.ToggleStepNotes(1, first + cells[0], triad.data(), triad.size()));
  h.Tap(Grid(cells[0]));
  assert(h.Seq().steps[cells[0]].held);

  // A tap on a lit pad: E comes out at the release, not before.
  h.Down(e3);
  assert((pitches(cells[0]) == std::vector<int>{48, 52, 55}));
  h.Wait(600);  // however long it is held
  assert((pitches(cells[0]) == std::vector<int>{48, 52, 55}));
  h.Up(e3);
  assert((pitches(cells[0]) == std::vector<int>{48, 55}));
  // A pad whose note is not there puts it in as it goes down.
  h.Down(e3);
  assert((pitches(cells[0]) == std::vector<int>{48, 52, 55}));
  h.Up(e3);
  assert((pitches(cells[0]) == std::vector<int>{48, 52, 55}));

  // Held + ADD: C moves up a semitone, the chord's other notes stay, and the release keeps it. It sounds
  // where it went (stopped), and the next ADD moves the same note, now on another pad's key; E is taken,
  // so C# D D# ... F.
  const auto velocity = event(cells[0], 48).velocity;
  const auto length = event(cells[0], 48).lengthPulses;
  h.Down(c3);
  h.Tap(kAdd);
  assert((pitches(cells[0]) == std::vector<int>{49, 52, 55}) && h.State().hud.label == "NOTE" && h.State().hud.value == "C#3");
  assert(h.State().padChord[PadSlot(c3)][0] == 49 && h.State().padChordCount[PadSlot(c3)] == 1);
  h.Tap(kAdd);
  h.Tap(kAdd);
  assert((pitches(cells[0]) == std::vector<int>{51, 52, 55}));
  h.Tap(kAdd);  // past E
  assert((pitches(cells[0]) == std::vector<int>{52, 53, 55}) && h.State().hud.value == "F3");
  assert(event(cells[0], 53).velocity == velocity && event(cells[0], 53).lengthPulses == length);
  h.Tap(kSub);
  assert((pitches(cells[0]) == std::vector<int>{51, 52, 55}));
  h.Up(c3);
  assert((pitches(cells[0]) == std::vector<int>{51, 52, 55}) && h.Seq().steps[cells[0]].held);
  // ADD / SUB without a pad are the lane's again: the whole step.
  h.Tap(kAdd);
  assert((pitches(cells[0]) == std::vector<int>{52, 53, 56}));
  h.Tap(kSub);
  // The pad lets go while ADD repeats: the repeat does nothing more (no lane edit, no page flip).
  h.Down(e3);
  h.Down(kAdd);
  h.Up(e3);
  const auto moved = pitches(cells[0]);
  assert((moved == std::vector<int>{51, 53, 55}));
  h.Wait(900);
  assert(pitches(cells[0]) == moved && h.Seq().steps[cells[0]].held);
  h.Up(kAdd);

  // Other lanes: the held pad's note alone. VEL (OK twice), then LEN and TIME.
  h.Tap(kEnter);
  h.Tap(kEnter);
  assert(h.Seq().editLane == synth::SequencerEditLane::Velocity);
  const auto gVelocity = event(cells[0], 55).velocity;
  const auto otherVelocity = event(cells[0], 51).velocity;
  h.Down(g3);
  h.Tap(kSub);
  h.Tap(kSub);
  h.Up(g3);
  assert(event(cells[0], 55).velocity == gVelocity - 2 && event(cells[0], 51).velocity == otherVelocity);
  assert(h.State().hud.label == "VEL G3" && h.State().hud.value == std::to_string(gVelocity - 2));
  assert((pitches(cells[0]) == std::vector<int>{51, 53, 55}));  // the release kept it
  h.Tap(kEnter);  // TIME
  assert(h.Seq().editLane == synth::SequencerEditLane::Micro);
  h.Down(g3);
  h.Tap(kAdd);
  h.Up(g3);
  assert(event(cells[0], 55).microstep == 1 && event(cells[0], 51).microstep == 0 && event(cells[0], 53).microstep == 0);
  // HITS: the held pad's note fires 3 times in its step, the others stay single; the edit strip names
  // the lane and the HUD the note.
  h.Tap(kEnter);
  assert(h.Seq().editLane == synth::SequencerEditLane::Hits && h.Seq().valueLabel == "HITS 1");
  h.Down(g3);
  h.Tap(kAdd);
  h.Tap(kAdd);
  h.Up(g3);
  assert(event(cells[0], 55).hits == 3 && event(cells[0], 51).hits == 1 && event(cells[0], 53).hits == 1);
  assert(h.State().hud.label == "HITS G3" && h.State().hud.value == "3" && h.Seq().valueLabel == "HITS MIXED");
  assert((pitches(cells[0]) == std::vector<int>{51, 53, 55}));  // the release kept it
  // Without a pad, the whole step: up to 4 and no further, back down to 1.
  for (int press = 0; press < 4; ++press) h.Tap(kAdd);
  assert(event(cells[0], 55).hits == 4 && event(cells[0], 51).hits == 4 && h.Seq().valueLabel == "HITS 4");
  for (int press = 0; press < 4; ++press) h.Tap(kSub);
  assert(event(cells[0], 55).hits == 1 && event(cells[0], 53).hits == 1 && h.Seq().valueLabel == "HITS 1");
  h.Tap(kEnter);  // NOTE
  h.Tap(kEnter);  // LEN
  assert(h.Seq().editLane == synth::SequencerEditLane::Length);
  const auto gLength = event(cells[0], 55).lengthPulses;
  h.Down(g3);
  h.Tap(kAdd);
  h.Up(g3);
  assert(event(cells[0], 55).lengthPulses > gLength && event(cells[0], 51).lengthPulses == length);
  h.Tap(kEnter);
  h.Tap(kEnter);
  h.Tap(kEnter);
  h.Tap(kEnter);  // back to NOTE
  assert(h.Seq().editLane == synth::SequencerEditLane::Note);
  h.Tap(kEsc);
  assert(!h.Seq().hasHeldSteps);

  // Several steps selected (held together): the note moves on each that has it; a step without it
  // neither moves nor blocks the move.
  const std::uint8_t c = 48, d = 50;
  assert(sequencer.SetStepNotes(1, first + cells[1], &c, 1, 100) && sequencer.SetStepNotes(1, first + cells[2], &d, 1, 100));
  h.Down(Grid(cells[1]));
  h.Down(Grid(cells[2]));
  h.Down(c3);
  h.Tap(kAdd);
  h.Tap(kAdd);  // C# D: D is only in the step that has no C
  h.Up(c3);
  h.Up(Grid(cells[2]));
  h.Up(Grid(cells[1]));
  assert((pitches(cells[1]) == std::vector<int>{50}) && (pitches(cells[2]) == std::vector<int>{50}));
  assert((pitches(cells[0]) == std::vector<int>{51, 53, 55}) && !h.Seq().hasHeldSteps);

  // The CHORD effect: a pad is its chord, and its notes move as the next key's chord (C# borrows a
  // major chord, D is the scale's D minor).
  GoToInstrumentPage(h, "CHORD");
  h.Tap(kAdd);
  assert(h.State().chords[1].chord == groove::ChordType::Triad);
  GoToScene(h, 2);
  assert(sequencer.SetStepNotes(1, first + cells[1], triad.data(), triad.size(), 100));
  h.Tap(Grid(cells[1]));
  h.Down(c3);
  h.Tap(kAdd);
  assert((pitches(cells[1]) == std::vector<int>{49, 53, 56}));
  h.Tap(kAdd);
  assert((pitches(cells[1]) == std::vector<int>{50, 53, 57}) && h.State().hud.value == "D3 F3 A3");
  h.Up(c3);
  assert((pitches(cells[1]) == std::vector<int>{50, 53, 57}));
  h.Tap(d3);  // D's chord is there now: a tap takes it out
  assert(pitches(cells[1]).empty());
  h.Tap(kEsc);
  GoToInstrumentPage(h, "CHORD");
  h.Tap(kSub);
  assert(h.State().chords[1].chord == groove::ChordType::Off);
  GoToScene(h, 2);
  for (const std::size_t cell : cells) assert(sequencer.SetStepNotes(1, first + cell, nullptr, 0, 0));

  // A drum track: NOTE moves a held hit to the next drum of the kit the step does not hold, keeping its
  // values (and the release keeps it); the other lanes edit it.
  h.Chord(kTab, Grid(0));
  assert(app.Ui().DrumTrack());
  const Key bd{0, 1}, sd{0, 2};
  const std::size_t drumFirst = h.Seq().firstViewStep;
  std::size_t drumCell = 0;
  while (drumCell < 16 && sequencer.StepNoteEvents(0, drumFirst + drumCell, views) != 0) ++drumCell;
  assert(drumCell < 16);
  const std::array<std::uint8_t, 2> hits{36, 38};
  assert(sequencer.SetStepNotes(0, drumFirst + drumCell, hits.data(), hits.size(), 100));
  const auto drumPitches = [&]() {
    std::vector<int> notes;
    const std::size_t count = sequencer.StepNoteEvents(0, drumFirst + drumCell, views);
    for (std::size_t slot = 0; slot < count; ++slot) notes.push_back(views[slot].note);
    std::sort(notes.begin(), notes.end());
    return notes;
  };
  h.Tap(Grid(drumCell));
  h.Down(bd);
  h.Tap(kAdd);  // BD past SD (there already) to CH
  assert((drumPitches() == std::vector<int>{38, 42}) && h.State().hud.label == "DRUM" && h.State().hud.value == "CH");
  assert(app.Ui().DrumLane() == 2);
  for (std::size_t slot = 0; slot < sequencer.StepNoteEvents(0, drumFirst + drumCell, views); ++slot) assert(views[slot].velocity == 100);
  h.Tap(kSub);  // back past SD to BD
  assert((drumPitches() == std::vector<int>{36, 38}) && h.State().hud.value == "BD");
  h.Tap(kSub);  // no drum below BD
  assert((drumPitches() == std::vector<int>{36, 38}));
  h.Up(bd);
  assert((drumPitches() == std::vector<int>{36, 38}));
  h.Down(sd);
  assert(sequencer.StepNoteEvents(0, drumFirst + drumCell, views) == 2);
  h.Up(sd);
  assert(sequencer.StepNoteEvents(0, drumFirst + drumCell, views) == 1 && views[0].note == 36);
  h.Tap(kEnter);
  h.Tap(kEnter);  // VEL
  h.Down(bd);
  h.Tap(kSub);
  h.Up(bd);
  assert(sequencer.StepNoteEvents(0, drumFirst + drumCell, views) == 1 && views[0].velocity == 99 && h.State().hud.label == "VEL BD");
  h.Tap(kEnter);
  h.Tap(kEnter);  // HITS: a roll on the held hit
  h.Down(bd);
  h.Tap(kAdd);
  h.Tap(kAdd);
  h.Tap(kAdd);
  h.Up(bd);
  assert(sequencer.StepNoteEvents(0, drumFirst + drumCell, views) == 1 && views[0].hits == 4 && h.State().hud.label == "HITS BD" &&
         h.State().hud.value == "4");
  h.Tap(kEnter);  // back to NOTE
  assert(h.Seq().editLane == synth::SequencerEditLane::Note);
  h.Tap(kEsc);
  assert(sequencer.SetStepNotes(0, drumFirst + drumCell, nullptr, 0, 0));
  h.Chord(kTab, Grid(startTrack));
  if (h.State().scene != startScene) GoToScene(h, static_cast<int>(startScene));
}

void TestFnQuick(Harness& h)
{
  auto& app = h.App();
  // FN + 6 / Y: BPM up / down, FN + 7 / U: volume, FN + 8 / I: octave, from any FN page, with a
  // pop-up showing the value. Holding repeats.
  const auto bpm = app.Sequencer().Tempo();
  const auto volume = app.MasterVolume();
  const int octave = h.State().keyboard.octave;
  h.Down(kFn);
  h.Tap(Key{0, 6});
  assert(app.Sequencer().Tempo() == bpm + 1 && h.State().hud.label == "BPM");
  h.Tap(Key{1, 6});
  assert(app.Sequencer().Tempo() == bpm);
  // The volume is a level of the board's table, 0-127, a level a press; its dB beside the name.
  h.Tap(Key{1, 7});
  assert(app.MasterVolume() == std::max(0, volume - 1) && h.State().hud.label.rfind("VOLUME -", 0) == 0 &&
         h.State().hud.label.find(" DB") != std::string::npos && h.State().hud.value == std::to_string(app.MasterVolume()));
  h.Tap(Key{0, 7});
  assert(app.MasterVolume() == volume);
  h.Tap(Key{0, 8});
  assert(h.State().keyboard.octave == std::min(3, octave + 1) && h.State().hud.label == "OCTAVE");
  h.Tap(Key{1, 8});
  assert(h.State().keyboard.octave == octave);
  // Held: repeats until the key is let go, and the quick key is lit full meanwhile.
  h.Down(Key{0, 6});
  h.Wait(800);
  std::array<std::uint8_t, groove::kKeyCount> levels{};
  app.Ui().ComputeLeds(levels);
  assert(levels[groove::KeyIndex(0, 6)] == kFull && levels[groove::KeyIndex(0, 13)] == kHalf);
  h.Up(Key{0, 6});
  const auto raised = app.Sequencer().Tempo();
  assert(raised >= bpm + 4);
  h.Wait(300);
  assert(app.Sequencer().Tempo() == raised);
  while (app.Sequencer().Tempo() > bpm) h.Tap(Key{1, 6});
  // Never louder in a rush (the user's headphones, 2026-12-01): held, FN + 7 rises fast only up to the default
  // (43, -42 dB), then a level (0.5 dB) at most every kVolumeRiseMs; lowering is fast.
  app.SetMasterVolume(10);
  h.Down(Key{0, 7});
  h.Wait(2000);
  assert(app.MasterVolume() >= 43);  // fast to the default, then calm
  h.Wait(3000);
  h.Up(Key{0, 7});
  const int held = app.MasterVolume();
  assert(held > 43 && held - 43 <= static_cast<int>(5000 / groove::kVolumeRiseMs) + 1);  // under 5 dB a second
  h.Down(Key{1, 7});
  h.Wait(2500);
  h.Up(Key{1, 7});
  assert(app.MasterVolume() < 43);  // down fast
  app.SetMasterVolume(volume);
  h.Up(kFn);
  // The pads play again after FN.
  assert(!h.App().Ui().FnOverlay());
}

void TestRecording(Harness& h)
{
  auto& app = h.App();
  auto& sequencer = app.Sequencer();
  GoToScene(h, 2);
  while (app.Ui().CurrentPage() != 0) h.Tap(kCtrl);
  h.Chord(kTab, Grid(1));  // T2 (Juno)
  if (sequencer.Playing()) h.Tap(kPlay);
  // A fresh pattern to write into.
  const std::size_t patterns = sequencer.PatternCount(1);
  h.Down(kCtrl);
  h.Wait(300);
  h.Up(kCtrl);
  h.Chord(kCtrl, Grid(1));  // PATTERN page
  h.Tap(Grid(patterns));    // new pattern
  h.Chord(kCtrl, Grid(0));
  assert(sequencer.ActivePattern(1) == patterns && !h.Seq().populatedStepCount);

  // A tap on OK switches the note page between PIANO ROLL and STEPS. Both take the same keys.
  if (app.Ui().View() != groove::SeqView::Roll) h.Tap(kEnter);
  assert(app.Ui().View() == groove::SeqView::Roll && app.Ui().PageTab(Scene::Sequence, 0) == "ROLL");
  h.Render();
  h.Tap(kEnter);
  assert(app.Ui().View() == groove::SeqView::Step && h.State().hud.value == "STEPS" && app.Ui().PageTab(Scene::Sequence, 0) == "STEP");
  groove::LedFrame frame{};
  app.Ui().ComputeLeds(frame);
  assert(frame[groove::KeyIndex(kEnter.row, kEnter.column)].level == kFull);
  for (std::size_t step = 0; step < 16; ++step)
    assert(frame[groove::KeyIndex(Grid(step).row, Grid(step).column)].effect == groove::LedEffect::Steady);  // no write cursor
  const auto gridLevel = [&](std::size_t step) {
    app.Ui().ComputeLeds(frame);
    return static_cast<int>(frame[groove::KeyIndex(Grid(step).row, Grid(step).column)].level);
  };

  // A tap selects a step and keeps it: the pads put their notes in or take them out, and the
  // selection stays where it is (nothing moves on by itself).
  const Key c3{3, 1}, e3{3, 3}, g3{3, 5};
  std::array<std::uint8_t, 8> notes{};
  h.Tap(Grid(0));
  assert(h.Seq().hasHeldSteps && h.Seq().steps[0].held && gridLevel(0) == kFull);
  h.Tap(c3);
  h.Tap(e3);
  assert(sequencer.StepNotes(0, notes) == 2 && notes[0] == 48 && notes[1] == 52 && h.Seq().steps[0].held && h.Seq().heldStepCount == 1);
  h.Tap(e3);
  assert(sequencer.StepNotes(0, notes) == 1 && notes[0] == 48);
  // ADD / SUB and OK edit it, as in the piano roll; the selection stays.
  h.Tap(kEnter);
  assert(h.Seq().editLane == synth::SequencerEditLane::Length && app.Ui().View() == groove::SeqView::Step);
  h.Tap(kEnter);
  h.Tap(kEnter);
  h.Tap(kEnter);
  assert(h.Seq().editLane == synth::SequencerEditLane::Hits);
  h.Tap(kEnter);
  assert(h.Seq().editLane == synth::SequencerEditLane::Note && h.Seq().steps[0].held);
  // A tap on the step selected alone lets it go, and the pads play again.
  h.Tap(Grid(0));
  assert(!h.Seq().hasHeldSteps);
  h.Tap(c3);
  assert(sequencer.StepNotes(0, notes) == 1);
  // A tap on another step moves the selection there (SELECT ONE).
  h.Tap(Grid(0));
  h.Tap(Grid(3));
  assert(!h.Seq().steps[0].held && h.Seq().steps[3].held && h.Seq().heldStepCount == 1);
  h.Tap(Grid(3));
  assert(!h.Seq().hasHeldSteps);

  // Held (MatrixOS): a step is selected while its key is down, steps held together are edited
  // together, and they let go with their keys.
  h.Down(Grid(1));
  h.Down(Grid(2));
  assert(h.Seq().heldStepCount == 2);
  h.Tap(g3);
  h.Up(Grid(2));
  h.Up(Grid(1));
  assert(!h.Seq().hasHeldSteps);
  assert(sequencer.StepNotes(1, notes) == 1 && notes[0] == 55 && sequencer.StepNotes(2, notes) == 1 && notes[0] == 55);
  // Held long with nothing else pressed: still a hold.
  h.Down(Grid(3));
  h.Wait(400);
  assert(h.Seq().steps[3].held);
  h.Up(Grid(3));
  assert(!h.Seq().hasHeldSteps);
  // A selected step held to edit it stays selected.
  h.Tap(Grid(1));
  h.Down(Grid(1));
  h.Tap(kAdd);
  h.Up(Grid(1));
  assert(h.Seq().steps[1].held);
  h.Tap(kEsc);
  assert(!h.Seq().hasHeldSteps && h.State().scene == Scene::Sequence);

  // Pads held, steps tapped: their notes go in, or come out of a step that has them. The steps
  // that hold them are full; steps left alone are rests.
  h.Down(e3);
  h.Tap(Grid(8));
  h.Tap(Grid(10));
  assert(sequencer.StepNotes(8, notes) == 1 && notes[0] == 52 && sequencer.StepNotes(10, notes) == 1 && notes[0] == 52);
  assert(gridLevel(8) == kFull && gridLevel(1) == kHalf && gridLevel(9) == kOff);
  h.Tap(Grid(10));
  assert(sequencer.StepNotes(10, notes) == 0 && !h.Seq().hasHeldSteps);
  h.Up(e3);
  assert(gridLevel(8) == kHalf);
  // FN + X clears the selected step, not the pattern.
  h.Tap(Grid(8));
  h.Down(kFn);
  assert(h.App().Ui().Menu()[2].detail == "STEPS");
  h.Tap(Key{3, 4});  // X
  h.Up(kFn);
  assert(!h.App().Ui().MenuOpen() && h.Modal() == nullptr);
  assert(sequencer.StepNotes(8, notes) == 0 && sequencer.StepNotes(1, notes) == 1 && h.State().toast.text == "STEPS CLEARED");
  h.Tap(kEsc);
  for (const std::size_t step : {std::size_t{0}, std::size_t{1}, std::size_t{2}}) assert(sequencer.SetStepNotes(1, step, nullptr, 0, 0));
  assert(h.Seq().populatedStepCount == 0);  // nothing left in the pattern
  h.Render();
  h.Tap(kEnter);
  assert(app.Ui().View() == groove::SeqView::Roll);
  h.Render();

  // Capture: notes played without recording are kept as takes, split by pauses (the pads played
  // above are the take before).
  h.Wait(3000);
  const std::size_t takes = app.Ui().TakeCount();
  for (const Key pad : {c3, e3, g3, e3})
  {
    h.Down(pad);
    h.Wait(100);
    h.Up(pad);
    h.Wait(150);
  }
  assert(app.Ui().TakeCount() == takes + 1);
  const groove::CaptureTake* take = app.Ui().TakeAt(0);
  assert(take != nullptr && take->count == 4 && take->track == 1 && !take->synced);
  h.Wait(3000);
  h.Tap(c3);
  assert(app.Ui().TakeCount() == takes + 2 && app.Ui().TakeAt(0)->count == 1 && app.Ui().TakeAt(1)->count == 4);

  // Hold OK: the RECORD panel, on the newest take. The previous take goes into a new pattern.
  h.Down(kEnter);
  h.Wait(600);
  assert(app.Ui().RecordOpen() && h.State().record.focus == groove::kRecordFirstTake);
  h.Up(kEnter);
  assert(app.Ui().RecordOpen());
  h.Render();
  h.Tap(Grid(groove::kRecordFirstTake + 1));
  std::vector<groove::Controller::PlacedNote> placed;
  app.Ui().ForEachTakeBarNote(*app.Ui().TakeAt(1), 0, [](const groove::Controller::PlacedNote& note, void* context) {
    static_cast<std::vector<groove::Controller::PlacedNote>*>(context)->push_back(note);
  }, &placed);
  assert(placed.size() == 4 && placed[0].step == 0 && placed[1].step == 2);
  h.Render();
  const std::size_t before = sequencer.PatternCount(1);
  h.Tap(kEnter);
  assert(!app.Ui().RecordOpen() && sequencer.PatternCount(1) == before + 1 && sequencer.ActivePattern(1) == before);
  assert(h.State().hud.label.rfind("TAKE", 0) == 0 && h.Seq().populatedStepCount == 4);
  assert(sequencer.StepNotes(0, notes) == 1 && notes[0] == 48);
  // FN + OK merges the newest take into the pattern that is playing.
  h.Down(kEnter);
  h.Wait(600);
  h.Up(kEnter);
  h.Chord(kFn, kEnter);
  assert(sequencer.PatternCount(1) == before + 1 && h.State().hud.value.rfind("MERGED", 0) == 0);
  // REC from the panel arms recording like FN + PLAY.
  h.Down(kEnter);
  h.Wait(600);
  h.Up(kEnter);
  h.Tap(Grid(groove::kRecordRec));
  assert(sequencer.RecordArmed());
  h.Tap(Grid(groove::kRecordRec));
  assert(!sequencer.RecordArmed());
  h.Tap(kEsc);
  assert(!app.Ui().RecordOpen());
}

void TestSession(Harness& h)
{
  auto& app = h.App();
  auto& sequencer = app.Sequencer();
  GoToScene(h, 3);
  while (h.App().Ui().CurrentPage() != groove::kTapeSession) h.Tap(kCtrl);
  if (sequencer.Playing()) h.Tap(kPlay);
  const std::size_t patterns = sequencer.PatternCount(1);
  assert(patterns < 4);
  // Columns are tracks, rows pattern slots. The slot after the last pattern creates one, and while
  // stopped the track switches to it at once.
  h.Tap(Grid(patterns * 4 + 1));
  assert(sequencer.PatternCount(1) == patterns + 1 && sequencer.ActivePattern(1) == patterns);
  assert(h.State().track == 1 && h.State().sessionTrack == 1 && h.State().sessionPattern == patterns);
  h.Wait(400);
  std::array<std::uint8_t, groove::kKeyCount> levels{};
  app.Ui().ComputeLeds(levels);
  const auto grid = [](std::size_t index) { return groove::KeyIndex(index / 4, 9 + index % 4); };
  assert(levels[grid(patterns * 4 + 1)] == kFull);                 // the track's current pattern
  assert(levels[grid(0 * 4 + 1)] == kHalf);                         // another pattern of T2
  assert(levels[grid((patterns + 1) * 4 + 1)] == kOff);             // "+": no pattern there yet
  assert(levels[grid(3 * 4 + 0)] == kOff || sequencer.PatternCount(0) > 3);  // nothing there
  // While playing a launch waits for the loop end: the cell is queued and blinks.
  h.Render();
  h.Tap(kPlay);
  h.Tap(Grid(1));
  auto ui = sequencer.BuildUiState(1);
  assert(ui.tracks[1].queuedPattern == 0 && h.State().hud.label == "T2 NEXT");
  groove::LedFrame frame{};
  app.Ui().ComputeLeds(frame);
  assert(frame[grid(1)].level == kFull && frame[grid(1)].effect == groove::LedEffect::Blink);
  h.Render();
  // Fn + ENTER captures what plays (or is queued) into the SONG as a new row.
  const std::size_t rows = sequencer.SongLength();
  h.Chord(kFn, kEnter);
  assert(sequencer.SongLength() == rows + 1 && sequencer.SongRowAt(rows).patterns[1] == 0);
  assert(h.State().hud.label == "CAPTURED");
  h.Tap(kPlay);
  // Launching from the session leaves SONG mode.
  sequencer.SetSongMode(true);
  h.Tap(Grid(patterns * 4 + 1));
  assert(!sequencer.SongMode());
  // ENTER launches the cursor's row on every track that has that pattern.
  h.Tap(kEnter);
  assert(sequencer.ActivePattern(1) == patterns && h.State().hud.label == "ROW");
  // SUB and ADD walk down and up the patterns and scroll the grid.
  assert(app.Ui().AdjustKeysMean() == groove::AdjustMeaning::List);
  for (int press = 0; press < 8; ++press) h.Tap(kSub);
  assert(h.State().sessionPattern == std::min<std::size_t>(patterns + 8, 15) && h.State().sessionScroll + 3 == h.State().sessionPattern);
  for (int press = 0; press < 16; ++press) h.Tap(kAdd);
  assert(h.State().sessionPattern == 0 && h.State().sessionScroll == 0);
  h.Render();
}

// What PLAY plays (SONG / LOOP) is on every screen's FN menu, in the shared row (GRID 15), and the
// other ways to switch it (FN + ENTER on SONG, SETUP PROJECT's PLAY) stay in step. SONG needs a row.
void TestPlayModeEverywhere(Harness& h)
{
  auto& app = h.App();
  auto& sequencer = app.Sequencer();
  if (sequencer.Playing()) h.Tap(kPlay);
  // Start from an empty song in LOOP; the song and the switch come back at the end.
  const bool wasSong = sequencer.SongMode();
  std::vector<synth::SongRow> song;
  for (std::size_t row = 0; row < sequencer.SongLength(); ++row) song.push_back(sequencer.SongRowAt(row));
  while (sequencer.SongLength() > 0) assert(sequencer.DeleteSongRow(0));
  sequencer.SetSongMode(false);

  constexpr std::size_t kPlayItem = 14;  // row 3, the third key
  const Key playKey = Grid(kPlayItem);
  std::array<std::uint8_t, groove::kKeyCount> levels{};
  const auto level = [&](Key key) {
    app.Ui().ComputeLeds(levels);
    return static_cast<int>(levels[groove::KeyIndex(key.row, key.column)]);
  };

  // Every page of every scene: SAVE, TAP, PLAY, SETUP / BACK. PLAY says LOOP, a switch that is off,
  // its FN shortcut OK only on SONG (where FN + ENTER switches it). REC (FN + PLAY anywhere) keeps a
  // tile on SEQ, beside RECORD.
  for (int scene = 0; scene < 4; ++scene)
  {
    GoToScene(h, scene);
    const std::size_t pages = app.Ui().PageCount(h.State().scene);
    for (std::size_t page = 0; page < pages; ++page)
    {
      while (app.Ui().CurrentPage() != page) h.Tap(kCtrl);
      const groove::MenuItems menu = app.Ui().Menu();
      assert(menu[12].action == groove::MenuAction::Save && menu[13].action == groove::MenuAction::TapTempo &&
             menu[15].action == groove::MenuAction::Setup);
      const groove::MenuItem& play = menu[kPlayItem];
      assert(play.action == groove::MenuAction::SongMode && std::string(play.label) == "PLAY" && play.detail == "LOOP" && play.available &&
             !play.on);
      const bool songPage = h.State().scene == Scene::Tape && page == groove::kTapeSong;
      assert(songPage ? play.key != nullptr && std::string(play.key) == "OK" : play.key == nullptr);
      for (std::size_t index = 0; index < groove::kGridCount; ++index)
      {
        assert(index == kPlayItem || menu[index].action != groove::MenuAction::SongMode);
        if (menu[index].action == groove::MenuAction::Record)
          assert(h.State().scene == Scene::Sequence && index == 7 && std::string(menu[index].key) == "PLAY");
      }
    }
  }

  // No song yet: the tile is lit half (it answers), and switching says so and stays on LOOP.
  GoToScene(h, 1);
  h.Down(kFn);
  h.Wait(300);
  assert(app.Ui().FnOverlay() && level(playKey) == kHalf);
  h.Tap(playKey);
  assert(!sequencer.SongMode() && h.State().toast.kind == groove::ToastKind::Error && h.State().toast.text.find("SONG IS EMPTY") == 0);
  h.Up(kFn);
  // A switch left on by an earlier song (a new project keeps it) plays loops: the menu says LOOP, and
  // the refusal turns the switch off, so a row added later does not start SONG unasked.
  sequencer.SetSongMode(true);
  assert(!app.Ui().PlaysSong() && app.Ui().Menu()[kPlayItem].detail == "LOOP" && !app.Ui().Menu()[kPlayItem].on);
  h.Chord(kFn, playKey);
  assert(!sequencer.SongMode());
  // SETUP PROJECT's PLAY and FN + ENTER on SONG refuse the same way.
  GoToSetupPage(h, groove::kSetupProject);
  h.Tap(Grid(7));
  assert(!sequencer.SongMode() && h.State().toast.text.find("SONG IS EMPTY") == 0);
  GoToScene(h, 3);
  while (app.Ui().CurrentPage() != groove::kTapeSong) h.Tap(kCtrl);
  h.Chord(kFn, kEnter);
  assert(!sequencer.SongMode());

  // One row (the empty column appends it; FN + SUB brings the view back to the first column): now
  // PLAY switches from any screen, with a HUD, and the tile is a switch lit full in SONG.
  h.Chord(kFn, kSub);
  h.Tap(Grid(0));
  assert(sequencer.SongLength() == 1 && !sequencer.SongMode());
  GoToScene(h, 2);
  h.Down(kFn);
  h.Wait(300);
  h.Tap(playKey);
  assert(sequencer.SongMode() && app.Ui().PlaysSong() && h.State().hud.label == "PLAY" && h.State().hud.value == "SONG");
  assert(app.Ui().Menu()[kPlayItem].detail == "SONG" && app.Ui().Menu()[kPlayItem].on && level(playKey) == kFull);
  h.Up(kFn);
  h.Render();
  // The menu kept open by a tap on FN runs it too (and closes).
  h.Tap(kFn);
  assert(app.Ui().MenuOpen());
  h.Tap(playKey);
  assert(!sequencer.SongMode() && !app.Ui().MenuOpen() && h.State().hud.value == "LOOP");
  // SETUP PROJECT's PLAY cell and the menu agree, its LED too.
  GoToSetupPage(h, groove::kSetupProject);
  h.Tap(Grid(7));
  assert(sequencer.SongMode() && level(Grid(7)) == kFull && app.Ui().Menu()[kPlayItem].on && h.State().hud.value == "SONG");
  h.Render();
  h.Tap(Grid(7));
  assert(!sequencer.SongMode() && level(Grid(7)) == kHalf && !app.Ui().Menu()[kPlayItem].on);
  // TAPE SONG: FN + ENTER, the shared row's OK.
  GoToScene(h, 3);
  while (app.Ui().CurrentPage() != groove::kTapeSong) h.Tap(kCtrl);
  h.Chord(kFn, kEnter);
  assert(sequencer.SongMode() && h.State().hud.label == "PLAY" && h.State().hud.value == "SONG");
  h.Render();
  // The last row deleted: nothing plays as a song, the menu says LOOP again.
  h.Tap(Grid(0));
  h.Chord(kFn, Key{3, 4});  // X: delete the row
  assert(sequencer.SongLength() == 0 && !app.Ui().PlaysSong() && app.Ui().Menu()[kPlayItem].detail == "LOOP");
  h.Render();

  for (std::size_t row = 0; row < song.size(); ++row) assert(sequencer.InsertSongRow(row, song[row]));
  sequencer.SetSongMode(wasSong);
}

// FN + X without selected steps acts on the current pattern: notes in it are cleared (CLEAR P01?),
// a pattern without notes is deleted (DELETE P02?), both after ENTER. A track keeps its only one.
void TestClearDeletesEmptyPattern(Harness& h)
{
  auto& app = h.App();
  auto& sequencer = app.Sequencer();
  GoToScene(h, 2);
  while (app.Ui().CurrentPage() != 0) h.Tap(kCtrl);
  h.Chord(kTab, Grid(2));
  if (sequencer.Playing()) h.Tap(kPlay);
  assert(!h.Seq().hasHeldSteps);
  constexpr std::size_t track = 2;
  constexpr Key x{3, 4}, c{3, 5};
  const std::uint8_t note = 60;
  // A clean slate: one empty pattern on T3, no song.
  while (sequencer.PatternCount(track) > 1) assert(sequencer.DeletePattern(sequencer.PatternCount(track) - 1));
  assert(sequencer.ClearPatternEvents(track, 0));
  while (sequencer.SongLength() > 0) assert(sequencer.DeleteSongRow(0));
  groove::LedFrame frame{};
  // The menu while FN is held: its X tile, and whether the X key lights.
  const auto fnX = [&](groove::MenuItem& item) {
    h.Down(kFn);
    h.Wait(400);
    item = app.Ui().Menu()[2];
    app.Ui().ComputeLeds(frame);
    const int level = frame[groove::KeyIndex(x.row, x.column)].level;
    h.Up(kFn);
    h.Wait(400);
    return level;
  };
  groove::MenuItem item;

  // The only pattern, empty: nothing to clear and nothing to delete. The tile says DELETE but is not
  // usable, the X key is dark, and FN + X says why.
  assert(fnX(item) == kOff && std::string(item.label) == "DELETE" && item.detail == "P01" && !item.available);
  h.Chord(kFn, x);
  assert(h.Modal() == nullptr && h.State().toast.text == "ONLY PATTERN" && sequencer.PatternCount(track) == 1);

  // P01 and P03 hold notes, P02 and P04 none; the song plays P02, P03, P04 on T3.
  assert(sequencer.SetStepNotes(track, 0, &note, 1, 100));
  assert(sequencer.SelectOrCreatePattern(1) && sequencer.SelectOrCreatePattern(2) && sequencer.SetStepNotes(track, 3, &note, 1, 100));
  assert(sequencer.SelectOrCreatePattern(3));
  for (std::size_t row = 0; row < 3; ++row)
  {
    synth::SongRow songRow;
    songRow.patterns[track] = static_cast<std::int8_t>(row + 1);
    assert(sequencer.InsertSongRow(row, songRow));
  }
  const auto column = [&]() {
    std::vector<int> patterns;
    for (std::size_t row = 0; row < sequencer.SongLength(); ++row) patterns.push_back(sequencer.SongRowAt(row).patterns[track]);
    return patterns;
  };
  // P04 copied: the clipboard follows it when it moves down.
  h.Chord(kFn, c);
  assert(h.State().clipboardValid && h.State().clipboardIsPattern && h.State().clipboardTrack == track && h.State().clipboardPattern == 3);
  h.Chord(kFn, Key{2, 3});  // S: saved, so what follows is the unsaved change
  assert(!h.State().dirty);

  // P02 is empty: X is DELETE P02, and asks first. ESC keeps it.
  assert(sequencer.SelectOrCreatePattern(1));
  assert(fnX(item) == kHalf && std::string(item.label) == "DELETE" && item.detail == "P02" && item.available);
  h.Chord(kFn, x);
  assert(h.Modal() != nullptr && h.Modal()->kind == ModalKind::Confirm && h.Modal()->confirmPurpose == groove::ConfirmPurpose::DeletePattern);
  assert(h.Modal()->title == "DELETE P02?" && h.Modal()->detail == "SONG ROWS ON IT BECOME --" && h.Modal()->danger);
  h.Render();
  h.Tap(kEsc);
  h.Wait(300);
  assert(h.Modal() == nullptr && sequencer.PatternCount(track) == 4 && column() == (std::vector<int>{1, 2, 3}) && !h.State().dirty);
  // ENTER deletes it: P03 and P04 move down one, the song's rows with them, its row is silent, and
  // P01 (the one before) is current.
  h.Chord(kFn, x);
  h.Tap(kEnter);
  assert(h.Modal() == nullptr && sequencer.PatternCount(track) == 3 && sequencer.ActivePattern(track) == 0);
  assert(sequencer.PatternHasEvents(0) && sequencer.PatternHasEvents(1) && !sequencer.PatternHasEvents(2));
  assert(column() == (std::vector<int>{-1, 1, 2}) && h.State().clipboardPattern == 2 && h.State().clipboardValid);
  assert(h.State().toast.text == "P02 DELETED" && h.State().hud.label == "PATTERN 1/3" && h.State().hud.value == "P01");
  assert(h.State().dirty);
  h.Wait(1200);

  // P01 has notes: X is CLEAR PATTERN as before, and the pattern stays.
  assert(fnX(item) == kHalf && std::string(item.label) == "CLEAR" && item.detail == "PATTERN" && item.available);
  h.Chord(kFn, x);
  assert(h.Modal() != nullptr && h.Modal()->confirmPurpose == groove::ConfirmPurpose::ClearPattern && h.Modal()->title == "CLEAR P01?");
  h.Tap(kEnter);
  assert(h.State().toast.text == "PATTERN CLEARED" && !sequencer.PatternHasEvents(0) && sequencer.PatternCount(track) == 3);
  // Again: now it is empty, so it goes, and the next one (now P01) takes over.
  assert(fnX(item) == kHalf && std::string(item.label) == "DELETE" && item.detail == "P01");
  h.Chord(kFn, x);
  assert(h.Modal() != nullptr && h.Modal()->title == "DELETE P01?" && h.Modal()->detail == "P02-P03 BECOME P01-P02");
  h.Tap(kEnter);
  assert(sequencer.PatternCount(track) == 2 && sequencer.ActivePattern(track) == 0 && sequencer.PatternHasEvents(0));
  assert(column() == (std::vector<int>{-1, 0, 1}) && h.State().clipboardPattern == 1);
  assert(h.State().toast.text == "P01 DELETED" && h.State().hud.label == "PATTERN 1/2");

  // The last one, empty and copied: the copy goes with it; the one before takes over.
  assert(sequencer.SelectOrCreatePattern(1));
  h.Chord(kFn, x);
  assert(h.Modal() != nullptr && h.Modal()->detail == "SONG ROWS ON IT BECOME --");
  h.Tap(kEnter);
  assert(sequencer.PatternCount(track) == 1 && sequencer.ActivePattern(track) == 0 && !h.State().clipboardValid);
  assert(column() == (std::vector<int>{-1, 0, -1}));

  // Steps selected: X clears them, whatever the pattern holds (no DELETE).
  h.Tap(Grid(0));
  assert(h.Seq().hasHeldSteps && fnX(item) == kHalf && std::string(item.label) == "CLEAR" && item.detail == "STEPS");
  h.Chord(kFn, x);
  assert(h.Modal() == nullptr && h.State().toast.text == "STEPS CLEARED" && sequencer.PatternCount(track) == 1);
  h.Tap(kEsc);
  assert(!h.Seq().hasHeldSteps && h.State().scene == Scene::Sequence);

  // A pattern that got notes while the question was open (live recording) is kept.
  assert(sequencer.SelectOrCreatePattern(1));
  h.Chord(kFn, x);
  assert(h.Modal() != nullptr && h.Modal()->title == "DELETE P02?" && h.Modal()->detail == "THE EMPTY PATTERN IS REMOVED");
  assert(sequencer.SetStepNotes(track, 5, &note, 1, 100));
  h.Tap(kEnter);
  assert(sequencer.PatternCount(track) == 2 && h.State().toast.text == "P02 HAS NOTES - KEPT");
  h.Wait(2200);

  // The same on the PATTERN page, and from the menu kept open (a tap on FN, then the GRID).
  assert(sequencer.ClearPatternEvents(track, 1));
  h.Tap(kCtrl);
  assert(app.Ui().CurrentPage() == 1);
  h.Tap(kFn);
  assert(app.Ui().MenuOpen() && std::string(app.Ui().Menu()[2].label) == "DELETE");
  h.Tap(Grid(2));
  assert(h.Modal() != nullptr && h.Modal()->title == "DELETE P02?");
  h.Tap(kEnter);
  assert(sequencer.PatternCount(track) == 1 && sequencer.ActivePattern(track) == 0);
  h.Render();
  while (app.Ui().CurrentPage() != 0) h.Tap(kCtrl);
  while (sequencer.SongLength() > 0) assert(sequencer.DeleteSongRow(0));
  h.Wait(2200);
}

// Every FN menu item says what it did (toast, HUD or a pop-up), and the tile under the key lights.
// COPY on one track, PASTE on another (the user, 2026-11-20: another instrument plays what a track's
// pattern holds). The clipboard keeps its track and pattern, PASTE names them, a pattern over notes
// asks first, a drum track takes only its kit's drums, and deleting patterns moves the clipboard along.
void TestPasteAcrossTracks(Harness& h)
{
  auto& app = h.App();
  auto& sequencer = app.Sequencer();
  GoToScene(h, 2);
  while (app.Ui().CurrentPage() != 0) h.Tap(kCtrl);
  if (sequencer.Playing()) h.Tap(kPlay);
  constexpr Key c{3, 5}, v{3, 6}, x{3, 4}, s{2, 3};
  // A clean slate on T1-T3: one empty 16-step pattern each, no song.
  for (std::size_t track = 0; track < 3; ++track)
  {
    h.Chord(kTab, Grid(track));
    while (sequencer.PatternCount(track) > 1) assert(sequencer.DeletePattern(sequencer.PatternCount(track) - 1));
    assert(sequencer.ClearPatternEvents(track, 0));
    sequencer.SetTrackStepCount(track, 16);
  }
  while (sequencer.SongLength() > 0) assert(sequencer.DeleteSongRow(0));
  const auto pitches = [&](std::size_t track, std::size_t step) {
    std::array<synth::SynthSequencer::StepNoteView, 8> notes{};
    std::vector<int> result;
    for (std::size_t index = 0; index < sequencer.StepNoteEvents(track, step, notes); ++index) result.push_back(notes[index].note);
    std::sort(result.begin(), result.end());
    return result;
  };
  using Pitches = std::vector<int>;
  groove::LedFrame frame{};
  // The PASTE tile while FN is held, and how the V key is lit.
  int level = 0;
  const auto pasteTile = [&]() {
    h.Down(kFn);
    h.Wait(400);
    const groove::MenuItem item = app.Ui().Menu()[1];
    app.Ui().ComputeLeds(frame);
    level = frame[groove::KeyIndex(v.row, v.column)].level;
    h.Up(kFn);
    h.Wait(400);
    return item;
  };
  const auto set = [&](std::size_t track, std::size_t step, std::uint8_t note) { assert(sequencer.SetStepNotes(track, step, &note, 1, 100)); };

  // T2's P01, 32 steps: C, E and a kick.
  h.Chord(kTab, Grid(1));
  set(1, 0, 60);
  set(1, 4, 64);
  set(1, 12, 36);
  sequencer.SetTrackStepCount(1, 32);
  h.Chord(kFn, c);
  assert(h.State().toast.text == "COPIED T2 P01" && h.State().clipboardValid && h.State().clipboardIsPattern);
  assert(h.State().clipboardTrack == 1 && h.State().clipboardPattern == 0);
  // Onto itself: nothing to paste, and the tile says so.
  groove::MenuItem item = pasteTile();
  assert(std::string(item.label) == "PASTE" && item.detail == "T2 P01" && !item.available && level == kOff);
  h.Chord(kFn, v);
  assert(h.Modal() == nullptr && h.State().toast.text == "SAME PATTERN");
  h.Wait(2200);

  // On T3 the copy is still there; its P01 is empty, so it pastes at once: notes and length.
  h.Chord(kTab, Grid(2));
  h.Chord(kFn, s);
  assert(!h.State().dirty && h.State().clipboardValid);
  item = pasteTile();
  assert(item.detail == "T2 P01" && item.available && level == kHalf);
  h.Chord(kFn, v);
  assert(h.Modal() == nullptr && h.State().toast.text == "T2 P01 > T3 P01" && h.State().toast.kind == groove::ToastKind::Ok);
  assert(pitches(2, 0) == Pitches{60} && pitches(2, 4) == Pitches{64} && pitches(2, 12) == Pitches{36});
  assert(sequencer.PatternStepCount(2, 0) == 32 && sequencer.ActivePattern(2) == 0 && h.State().dirty);
  h.Render();
  h.Wait(2200);

  // Over notes it asks first (danger): ESC keeps them, ENTER replaces them.
  set(2, 8, 67);
  h.Chord(kFn, v);
  assert(h.Modal() != nullptr && h.Modal()->kind == ModalKind::Confirm && h.Modal()->confirmPurpose == groove::ConfirmPurpose::PastePattern);
  assert(h.Modal()->title == "PASTE T2 P01 TO T3 P01?" && h.Modal()->detail == "NOTES IN T3 P01 ARE REPLACED" && h.Modal()->danger);
  h.Render();
  h.Tap(kEsc);
  h.Wait(300);
  assert(h.Modal() == nullptr && pitches(2, 8) == Pitches{67});
  // What PASTE takes is what the source holds then: a note added on T2 since COPY goes too.
  set(1, 2, 62);
  h.Chord(kFn, v);
  h.Tap(kEnter);
  h.Wait(300);
  assert(h.Modal() == nullptr && pitches(2, 8).empty() && pitches(2, 2) == Pitches{62} && h.State().toast.text == "T2 P01 > T3 P01");
  h.Wait(2200);

  // Onto the drums: only the kit's drums go across (the kick), the toast counts the rest.
  h.Chord(kTab, Grid(0));
  assert(app.Ui().DrumTrack() && pasteTile().available);
  h.Chord(kFn, v);
  assert(h.Modal() == nullptr && h.State().toast.text == "T2 P01 > T1 P01 - 3 NOT DRUMS");
  assert(pitches(0, 12) == Pitches{36} && pitches(0, 0).empty() && pitches(0, 4).empty() && sequencer.PatternStepCount(0, 0) == 32);
  h.Render();
  h.Wait(2200);
  // A melody with none of them is no paste: said before anything is asked, the drums stay.
  h.Chord(kTab, Grid(1));
  assert(sequencer.SelectOrCreatePattern(1));
  set(1, 0, 60);
  h.Chord(kFn, c);
  assert(h.State().toast.text == "COPIED T2 P02");
  h.Chord(kTab, Grid(0));
  h.Chord(kFn, v);
  assert(h.Modal() == nullptr && h.State().toast.text == "T2 P02 HAS NO DRUMS" && h.State().toast.kind == groove::ToastKind::Error);
  assert(pitches(0, 12) == Pitches{36});
  h.Wait(2200);
  // Drums onto a melodic track: their pitches become its notes.
  h.Chord(kFn, c);
  assert(h.State().toast.text == "COPIED T1 P01" && h.State().clipboardTrack == 0);
  h.Chord(kTab, Grid(2));
  h.Chord(kFn, v);
  assert(h.Modal() != nullptr && h.Modal()->title == "PASTE T1 P01 TO T3 P01?");
  h.Tap(kEnter);
  h.Wait(300);
  assert(pitches(2, 12) == Pitches{36} && pitches(2, 0).empty() && h.State().toast.text == "T1 P01 > T3 P01");
  h.Wait(2200);

  // A step: copied on T2 (P01's step 5, the E), pasted into T3's selected steps.
  h.Chord(kTab, Grid(1));
  assert(sequencer.SelectOrCreatePattern(0));
  h.Tap(Grid(4));
  assert(h.Seq().hasHeldSteps);
  h.Chord(kFn, c);
  assert(h.State().toast.text == "COPIED T2 P01 STEP 5" && !h.State().clipboardIsPattern && h.State().clipboardStep == 4);
  h.Chord(kTab, Grid(2));
  assert(!h.Seq().hasHeldSteps);
  item = pasteTile();
  assert(item.detail == "T2 S5" && !item.available && level == kOff);
  h.Chord(kFn, v);
  assert(h.State().toast.text == "SELECT STEPS TO PASTE");
  sequencer.SetStepSelected(1, true);
  sequencer.SetStepSelected(3, true);
  assert(pasteTile().available && level == kHalf);
  h.Chord(kFn, v);
  assert(h.State().toast.text == "T2 P01 STEP 5 > T3 P01" && pitches(2, 1) == Pitches{64} && pitches(2, 3) == Pitches{64});
  h.Render();
  h.Tap(kEsc);
  h.Wait(2200);
  // Onto the drums: the E is no drum; the kick of step 13 is.
  h.Chord(kTab, Grid(0));
  sequencer.SetStepSelected(3, true);
  h.Chord(kFn, v);
  assert(h.State().toast.text == "T2 STEP 5 HAS NO DRUMS" && pitches(0, 3).empty());
  h.Tap(kEsc);
  h.Chord(kTab, Grid(1));
  h.Tap(Grid(12));
  h.Chord(kFn, c);
  assert(h.State().toast.text == "COPIED T2 P01 STEP 13");
  h.Tap(kEsc);
  h.Chord(kTab, Grid(0));
  sequencer.SetStepSelected(3, true);
  h.Chord(kFn, v);
  assert(h.State().toast.text == "T2 P01 STEP 13 > T1 P01" && pitches(0, 3) == Pitches{36});
  h.Tap(kEsc);
  h.Wait(2200);

  // Deleting patterns: T2 has P01 (notes), P02 (emptied) and P03 (copied, empty). P02 goes: the
  // copy, now P02, follows.
  h.Chord(kTab, Grid(1));
  assert(sequencer.ClearPatternEvents(1, 1) && sequencer.SelectOrCreatePattern(2));
  h.Chord(kFn, c);
  assert(h.State().toast.text == "COPIED T2 P03");
  assert(sequencer.SelectOrCreatePattern(1));
  h.Chord(kFn, x);
  assert(h.Modal() != nullptr && h.Modal()->title == "DELETE P02?");
  h.Tap(kEnter);
  assert(sequencer.PatternCount(1) == 2 && h.State().clipboardValid && h.State().clipboardTrack == 1 && h.State().clipboardPattern == 1);
  h.Wait(2200);
  // A pattern deleted on another track leaves it alone.
  h.Chord(kTab, Grid(2));
  assert(sequencer.SelectOrCreatePattern(1));
  h.Chord(kFn, x);
  h.Tap(kEnter);
  assert(sequencer.PatternCount(2) == 1 && h.State().clipboardValid && h.State().clipboardPattern == 1);
  assert(pasteTile().detail == "T2 P02");
  h.Wait(2200);
  // The copied pattern itself deleted: the copy goes with it.
  h.Chord(kTab, Grid(1));
  assert(sequencer.SelectOrCreatePattern(1));
  h.Chord(kFn, x);
  h.Tap(kEnter);
  assert(sequencer.PatternCount(1) == 1 && !h.State().clipboardValid);
  item = pasteTile();
  assert(!item.available && item.detail == "PATTERN" && std::string(item.refusal) == "NOTHING TO PASTE");
  h.Chord(kFn, v);
  assert(h.State().toast.text == "NOTHING TO PASTE");
  h.Render();
  h.Wait(2200);
}

void TestMenuFeedback(Harness& h)
{
  auto& app = h.App();
  GoToScene(h, 2);
  h.Chord(kTab, Grid(1));
  while (app.Ui().CurrentPage() != 0) h.Tap(kCtrl);
  if (app.Sequencer().Playing()) h.Tap(kPlay);
  const auto feedback = [&](std::size_t index) {
    const std::uint32_t toast = h.State().toast.until, hud = h.State().hud.at;
    h.Down(kFn);
    h.Wait(400);  // the menu shows once FN has been held a moment
    assert(app.Ui().FnOverlay());
    h.Down(Grid(index));
    assert(h.State().menuPress.down && h.State().menuPress.index == index);
    h.Up(Grid(index));
    const bool popup = h.Modal() != nullptr;
    h.Up(kFn);
    assert(!h.State().menuPress.down);
    assert(popup || h.State().toast.until != toast || h.State().hud.at != hud);
    while (h.Modal() != nullptr) h.Tap(kEsc);
    h.Wait(1200);
  };
  const groove::MenuItems menu = app.Ui().Menu();
  for (std::size_t index = 0; index < groove::kGridCount; ++index)
  {
    const groove::MenuAction action = menu[index].action;
    // SETUP leaves the scene; REC arms recording; the rest stays on the page.
    if (action == groove::MenuAction::None || action == groove::MenuAction::Setup || action == groove::MenuAction::Record ||
        action == groove::MenuAction::Save)
      continue;
    feedback(index);
  }
  // An item that does not apply here says so (why, when it knows).
  for (std::size_t index = 0; index < groove::kGridCount; ++index)
    if (menu[index].action != groove::MenuAction::None && !app.Ui().Menu()[index].available)
    {
      const char* refusal = app.Ui().Menu()[index].refusal;
      h.Chord(kFn, Grid(index));
      assert(refusal != nullptr ? h.State().toast.text == refusal : h.State().toast.text.find("NOT HERE") != std::string::npos);
      break;
    }
  h.Render();
}

void TestSelectMode(Harness& h)
{
  // ROLL with SELECT ONE (the default): a GRID tap walks to that one step, its notes are full on the
  // pads, and the same step again lets go so the pads play.
  GoToScene(h, 2);
  while (h.App().Ui().CurrentPage() != 0) h.Tap(kCtrl);
  h.Chord(kTab, Grid(1));
  assert(!h.State().keyboard.multiSelect);
  // Steps 1 and 5 hold just the C at the bottom left.
  const Key c{3, 1};
  int noteC = 0;
  assert(groove::PadNote(h.State().keyboard, h.App().EngineKind(h.State().track), c.row, c.column, noteC));
  const std::uint8_t cNote = static_cast<std::uint8_t>(noteC);
  for (const std::size_t step : {std::size_t{0}, std::size_t{4}})
    assert(h.App().Sequencer().SetStepNotes(h.State().track, step, &cNote, 1, 110));
  h.Tap(Grid(0));
  assert(h.Seq().steps[0].held && h.Seq().heldStepCount == 1);
  h.Tap(Grid(4));
  assert(!h.Seq().steps[0].held && h.Seq().steps[4].held && h.Seq().heldStepCount == 1);
  std::array<std::uint8_t, groove::kKeyCount> leds{};
  h.App().Ui().ComputeLeds(leds);
  assert(leds[groove::KeyIndex(c.row, c.column)] == groove::kLedFull && leds[groove::KeyIndex(2, 2)] == groove::kLedHalf);
  assert(leds[groove::KeyIndex(Grid(4).row, Grid(4).column)] == groove::kLedFull);
  h.Tap(Grid(4));
  assert(!h.Seq().hasHeldSteps);

  // Playing with nothing selected: the notes of the step under the playhead light up (playback
  // starts on step 1, which holds C).
  h.Tap(kPlay);
  h.Wait(20);
  assert(h.Seq().playing && h.Seq().currentStep == 0);
  h.App().Ui().ComputeLeds(leds);
  assert(leds[groove::KeyIndex(c.row, c.column)] == groove::kLedFull && leds[groove::KeyIndex(2, 2)] == groove::kLedHalf);
  h.Tap(kPlay);
  h.Wait(100);
  h.App().Ui().ComputeLeds(leds);
  assert(leds[groove::KeyIndex(c.row, c.column)] == groove::kLedHalf);

  // SELECT MULTI (FN panel, KEYS page): taps add steps to the selection.
  auto settings = h.App().Ui().Settings();
  settings.keyboard.multiSelect = true;
  h.App().Ui().Restore(settings, h.State().projectName, h.State().dirty);
  h.Tap(Grid(0));
  h.Tap(Grid(4));
  assert(h.Seq().steps[0].held && h.Seq().steps[4].held && h.Seq().heldStepCount == 2);
  h.App().Sequencer().ClearSelectedSteps();
  settings.keyboard.multiSelect = false;
  h.App().Ui().Restore(settings, h.State().projectName, h.State().dirty);
}

// Everything the pads play is kept: a long phrase is one take, and old takes make room for new notes.
void TestLongCapture(Harness& h)
{
  auto& ui = h.App().Ui();
  h.Wait(groove::kCaptureGapMs + 100);
  const Key pad{2, 2};
  h.Tap(pad);
  const std::uint32_t firstTake = ui.TakeAt(0)->id;
  for (int note = 1; note < 100; ++note) h.Tap(pad);
  assert(ui.TakeAt(0)->id == firstTake && ui.TakeAt(0)->count == 100);
  h.Render();
  // A new take after a pause; the old one stays until its notes are needed.
  h.Wait(groove::kCaptureGapMs + 100);
  for (std::size_t note = 0; note < 250; ++note) h.Tap(pad);
  assert(ui.TakeAt(0)->id == firstTake + 1 && ui.TakeAt(0)->count == 250 && ui.TakeAt(1)->id == firstTake && ui.TakeAt(1)->count == 100);
  h.Wait(groove::kCaptureGapMs + 100);
  for (std::size_t note = 0; note < 100; ++note) h.Tap(pad);
  assert(ui.TakeAt(0)->id == firstTake + 2 && ui.TakeAt(1)->id == firstTake + 1 && ui.TakeAt(1)->count == 250);
  assert(ui.TakeAt(2) == nullptr || ui.TakeAt(2)->id != firstTake);  // the 100 notes of the first gave way
  // The panel shows and places every bar of the long take.
  h.Hold(kEnter, 500);
  h.Render();
  h.Up(kEnter);
  h.Tap(kEsc);
}

// A long pattern on the GRID: FN flips its pages and sets its length.
void TestLongPatternUi(Harness& h)
{
  auto& sequencer = h.App().Sequencer();
  GoToScene(h, 2);
  while (h.App().Ui().CurrentPage() != 0) h.Tap(kCtrl);
  const std::size_t track = h.State().track;
  const std::size_t length = sequencer.TrackStepCount(track);
  // The menu's row 2: PAGE - / PAGE + / LEN - / LEN +. A big step lands on a page boundary.
  sequencer.SetTrackStepCount(track, 16);
  h.Chord(kFn, Grid(11));
  assert(sequencer.TrackStepCount(track) == 32 && h.Seq().viewPageCount == 2);
  h.Chord(kFn, Grid(11));
  assert(sequencer.TrackStepCount(track) == 48 && h.Seq().viewPageCount == 3);
  h.Chord(kFn, Grid(10));
  assert(sequencer.TrackStepCount(track) == 32);
  h.Chord(kFn, Grid(9));
  assert(h.Seq().viewPage == 1 && h.Seq().firstViewStep == 16);
  h.Render();
  // ADD / SUB flip the pages (the keys show sideways arrows); FN + ADD / SUB go through the patterns.
  assert(h.App().Ui().AdjustKeysMean() == groove::AdjustMeaning::Sideways);
  h.Tap(kSub);
  assert(h.Seq().viewPage == 0 && h.State().hud.label == "PAGE");
  h.Tap(kAdd);
  assert(h.Seq().viewPage == 1);
  const std::size_t pattern = sequencer.ActivePattern(track);
  const std::size_t patterns = sequencer.PatternCount(track);
  h.Chord(kFn, kAdd);
  assert(sequencer.ActivePattern(track) == (pattern + 1) % patterns && h.State().hud.label.rfind("PATTERN", 0) == 0);
  h.Chord(kFn, kSub);
  assert(sequencer.ActivePattern(track) == pattern && h.State().hud.value == "P" + std::string(pattern + 1 < 10 ? "0" : "") + std::to_string(pattern + 1));
  // Another pattern shows its first page; back on the second.
  if (h.Seq().viewPage != 1) h.Tap(kAdd);
  assert(h.Seq().viewPage == 1);
  h.Render();
  // The GRID edits the page it shows: its third cell is step 19 here.
  h.Tap(Grid(2));
  auto ui = h.Seq();
  assert(ui.hasHeldSteps && ui.primaryHeldStep == 18 && ui.steps[2].held);
  h.Render();
  // Arrow keys walk off the page and take the GRID along.
  h.Tap(Grid(2));
  assert(!h.Seq().hasHeldSteps);
  // Hold a pad, tap a step: it lands on this page.
  const std::size_t before = h.Seq().tracks[track].populatedStepCount;
  h.Down(Key{2, 2});
  h.Tap(Grid(4));
  h.Up(Key{2, 2});
  assert(sequencer.StepHasEvents(20) && h.Seq().tracks[track].populatedStepCount == before + 1);
  h.Render();
  sequencer.ClearStep(20);
  // STEP view: the same keys on the same page.
  h.Chord(kFn, Grid(5));
  assert(h.App().Ui().View() == groove::SeqView::Step);
  h.Tap(Grid(1));
  assert(h.Seq().primaryHeldStep == 17 && h.Seq().viewPage == 1);
  h.Render();
  // ADD / SUB flip the page once nothing is selected.
  h.Tap(kEsc);
  h.Tap(kSub);
  assert(h.Seq().viewPage == 0 && !h.Seq().hasHeldSteps);
  h.Chord(kFn, Grid(5));
  // The longest pattern is 256 steps; TRACK steps by one, FN by a page.
  sequencer.SetTrackStepCount(track, 255);
  h.Chord(kFn, Grid(11));
  assert(sequencer.TrackStepCount(track) == 256 && h.Seq().viewPageCount == 16);
  h.Chord(kFn, Grid(11));
  assert(sequencer.TrackStepCount(track) == 256);
  h.Render();
  h.Tap(kCtrl);
  h.Tap(kCtrl);
  assert(h.App().Ui().CurrentPage() == 2);
  h.Tap(Grid(1));
  h.Render();
  h.Tap(kSub);
  assert(sequencer.TrackStepCount(track) == 255);
  h.Down(kFn);
  h.Tap(kSub);
  h.Up(kFn);
  assert(sequencer.TrackStepCount(track) == 240);
  sequencer.SetTrackStepCount(track, length);
  while (h.App().Ui().CurrentPage() != 0) h.Tap(kCtrl);
  GoToScene(h, 1);
}

// The whole sample recording flow through the keys, with a microphone that delivers in real time.
void TestSampleRecording(Harness& h)
{
  namespace sim = CardenzaSim::Input;
  auto& sampler = h.App().Sampler();
  const std::size_t track = 3;
  sim::SetMicrophonePresent(true);
  h.Chord(kTab, Grid(track));
  assert(h.App().EngineKind(track) == synth::SynthEngineKind::Sampler);
  GoToInstrumentPage(h, "SAMPLE");
  auto openRecord = [&] {
    h.Tap(Grid(1));
    assert(h.Modal() != nullptr && h.Modal()->kind == ModalKind::SampleRecord);
    h.Render();
  };
  auto feed = [&](int frames) {
    for (int index = 0; index < frames; ++index)
    {
      sim::FeedMicrophone(735);
      h.Frames();
      h.Render();
    }
  };

  // Adjust input gain without starting a take, then adjust it again while recording.
  openRecord();
  assert(!sampler.BuildUiState(track).recording);
  const int gain = sampler.RecordGainDb();
  h.Tap(kAdd);
  assert(sampler.RecordGainDb() == gain + 1);
  h.Chord(kFn, Key{2, 11});  // FN + ; is up, like ADD
  assert(sampler.RecordGainDb() == gain + 2);
  h.Chord(kFn, Key{3, 11});
  assert(sampler.RecordGainDb() == gain + 1);
  h.Tap(kEnter);
  assert(sampler.BuildUiState(track).recording);
  h.Tap(kSub);
  assert(sampler.RecordGainDb() == gain);
  feed(20);
  assert(sampler.BuildUiState(track).frameCount == 20 * 735);
  h.Tap(kEnter);
  assert(!sampler.BuildUiState(track).recording && sampler.BuildUiState(track).hasDraft);
  h.Render();
  // The take plays, and ESC + ENTER discards it.
  h.Tap(kPlay);
  assert(sampler.BuildUiState(track).previewing);
  h.Wait(100);
  h.Render();
  h.Tap(kEsc);
  assert(h.Modal() != nullptr && h.Modal()->kind == ModalKind::Confirm);
  h.Render();
  h.Tap(kEnter);
  assert(h.Modal() == nullptr && !sampler.BuildUiState(track).hasDraft);

  // ESC cancels a running recording; the screen stays open and can start again. GRID 1 (REC on
  // the screen) records like ENTER.
  openRecord();
  h.Tap(Grid(0));
  assert(sampler.BuildUiState(track).recording);
  feed(5);
  h.Tap(kEsc);
  assert(!sampler.BuildUiState(track).recording && !sampler.BuildUiState(track).hasDraft);
  h.Render();
  h.Tap(kEnter);
  feed(5);
  // A recording that reaches its limit stops by itself and SAVE keeps it as a file.
  const std::uint32_t limit = sampler.BuildUiState(track).recordMaxFrameCount;
  assert(limit != 0);
  sim::FeedMicrophone(limit);
  h.Frames(2);
  h.Render();
  assert(!sampler.BuildUiState(track).recording && sampler.BuildUiState(track).hasDraft);
  h.Tap(Grid(3));
  h.Frames(3);
  h.Render();
  assert(h.Modal() == nullptr && sampler.BuildUiState(track).hasSample && !sampler.BuildUiState(track).hasDraft);

  // Leaving the screen while recording never leaves the microphone running.
  openRecord();
  h.Tap(kEnter);
  assert(sampler.BuildUiState(track).recording);
  h.Chord(kEsc, Grid(2));
  h.Wait(100);
  h.Render();
  assert(!sampler.BuildUiState(track).recording);
  GoToInstrumentPage(h, "SAMPLE");

  sim::SetMicrophonePresent(false);
  // No microphone: an error on the screen, not a dead end.
  openRecord();
  h.Tap(kEnter);
  h.Render();
  assert(!sampler.BuildUiState(track).recording);
  h.Tap(kEsc);
  assert(h.Modal() == nullptr);
  GoToScene(h, 1);
  h.Chord(kTab, Grid(synth::kDefaultActiveTrack));
}

// A track with the drum engine plays the drum machine on the note page: the pads choose a lane, the
// GRID is that lane's 16 steps, a tap adds at once, a tap on a hit removes it when let go, and a hit
// held with ADD / SUB changes its velocity.
void TestDrumMachine(Harness& h)
{
  h.App().Ui().UsePianoRollOnDrums(false);
  GoToSetupPage(h, groove::kSetupProject);
  h.Tap(Grid(2));  // NEW
  if (h.Modal() != nullptr) h.Tap(kEnter);
  h.Chord(kTab, Grid(0));
  GoToScene(h, 2);
  while (h.App().Ui().CurrentPage() != 0) h.Tap(kCtrl);
  assert(h.App().Ui().DrumLayout() && h.State().track == 0);
  auto& sequencer = h.App().Sequencer();
  std::array<synth::SynthSequencer::StepNoteView, 8> notes{};
  const auto hitsOn = [&](std::size_t step) { return sequencer.StepNoteEvents(0, step, notes); };
  const std::uint8_t drumA = groove::kDrumNotes[kDrumPadA.column - groove::kPadFirstColumn];
  const std::uint8_t drumB = groove::kDrumNotes[kDrumPadB.column - groove::kPadFirstColumn];
  // Pads choose the drum the GRID view shows.
  const std::size_t firstLane = h.App().Ui().DrumLane();
  h.Tap(kDrumPadA);
  assert(h.App().Ui().DrumLane() != firstLane);
  // The step keys are the note page's. A tap selects a step and adds nothing.
  assert(hitsOn(5) == 0);
  h.Tap(Grid(5));
  assert(hitsOn(5) == 0 && h.Seq().steps[5].held);
  // Pads on the selected step: each drum goes in (as hard as its pad's row) or comes out.
  h.Tap(kDrumPadA);
  h.Tap(kDrumPadB);
  assert(hitsOn(5) == 2 && notes[0].velocity == groove::kDrumRowVelocity[kDrumPadA.row]);
  h.Tap(kDrumPadA);
  assert(hitsOn(5) == 1 && notes[0].note == drumB);
  h.Tap(Grid(5));  // the step selected alone: let go
  assert(!h.Seq().hasHeldSteps && hitsOn(5) == 1);
  // Hold a drum pad, tap steps: it goes in there, and comes out of a step that has it.
  h.Down(kDrumPadA);
  h.Tap(Grid(6));
  h.Tap(Grid(7));
  h.Up(kDrumPadA);
  assert(hitsOn(6) == 1 && hitsOn(7) == 1 && notes[0].note == drumA && !h.Seq().hasHeldSteps);
  h.Down(kDrumPadA);
  h.Tap(Grid(7));
  h.Up(kDrumPadA);
  assert(hitsOn(7) == 0);
  // A held step is selected only while held; nothing is edited by holding it long.
  h.Down(Grid(6));
  h.Wait(500);
  assert(h.Seq().steps[6].held && hitsOn(6) == 1);
  // ADD / SUB: the NOTE lane does not move a drum off its pad; OK goes on to LEN, VEL, TIME.
  h.Tap(kAdd);
  assert(hitsOn(6) == 1 && notes[0].note == drumA && h.State().hud.value == "PADS PICK DRUMS");
  h.Tap(kEnter);
  h.Tap(kEnter);
  assert(h.Seq().editLane == synth::SequencerEditLane::Velocity);
  const std::uint8_t before = notes[0].velocity;
  h.Tap(kSub);
  assert(hitsOn(6) == 1 && notes[0].velocity == before - 1);
  h.Up(Grid(6));
  assert(!h.Seq().hasHeldSteps && hitsOn(6) == 1);
  // The drum machine is the STEP view; OK switches drum tracks to the piano roll and back.
  h.Render();
  h.Tap(kEnter);
  assert(h.App().Ui().View() == groove::SeqView::Roll && !h.App().Ui().DrumLayout() && h.App().Ui().PageTab(Scene::Sequence, 0) == "ROLL");
  h.Down(kDrumPadA);
  h.Render();
  h.Up(kDrumPadA);
  h.Tap(kEnter);
  assert(h.App().Ui().DrumLayout() && h.App().Ui().PageTab(Scene::Sequence, 0) == "DRUMS");
  GoToScene(h, 1);
}

// Every key, in any order, on every screen: once all keys are up, the transport stopped and the
// arpeggiators off, nothing may still hold a note, and the safety net must not have had to step in.
void TestNoStuckNotes(Harness& h)
{
  auto& app = h.App();
  // T3 is a SoundFont track (its notes held, rung out and cut by the patch's own rules).
  PutTestFont();
  const synth::SynthEngineKind third = app.EngineKind(2);
  {
    std::string error;
    assert(app.SwitchEngine(2, synth::SynthEngineKind::SoundFont, error));
    const auto* font = synth::SoundFontSynthEngine::From(app.Engine(2));
    assert(font != nullptr && font->Loaded());
  }
  const char* seed = std::getenv("CARDENZA_FUZZ_SEED");
  std::mt19937 random(seed != nullptr ? static_cast<std::uint32_t>(std::atoi(seed)) : 20261101u);
  const std::uint32_t orphansBefore = app.EndedOrphanNotes();
  const std::uint32_t voicesBefore = synth::audio::ReleasedOrphanVoiceCount();
  std::vector<Key> down;
  std::vector<std::string> trace;
  std::array<std::int16_t, 256> block{};
  const auto render = [&](int blocks) { for (int index = 0; index < blocks; ++index) synth::audio::RenderFrames(block.data(), block.size()); };
  const auto press = [&](Key key, bool pressed) {
    trace.push_back(std::string(pressed ? "down " : "up ") + std::to_string(key.row) + "," + std::to_string(key.column));
    if (trace.size() > 60) trace.erase(trace.begin());
    pressed ? h.Down(key) : h.Up(key);
  };
  const auto pick = [&]() -> Key {
    const std::uint32_t kind = random() % 100;
    if (kind < 55) return Key{random() % 4, 1 + random() % 8};   // Pads.
    if (kind < 70) return Key{random() % 4, 0};                  // ESC, TAB, FN, CTRL.
    if (kind < 90) return Key{random() % 4, 9 + random() % 4};   // GRID.
    return Key{random() % 4, 13};                                // ADD, SUB, ENTER, PLAY.
  };
  const char* roundsText = std::getenv("CARDENZA_FUZZ_ROUNDS");
  const int rounds = roundsText != nullptr && std::atoi(roundsText) > 0 ? std::atoi(roundsText) : 60;
  for (int round = 0; round < rounds; ++round)
  {
    for (int event = 0; event < 300; ++event)
    {
      // The HAL reports at most four keys at a time.
      if (down.size() >= 4 || (!down.empty() && random() % 2 == 0))
      {
        const std::size_t index = random() % down.size();
        press(down[index], false);
        down.erase(down.begin() + static_cast<std::ptrdiff_t>(index));
      }
      else
      {
        const Key key = pick();
        const bool held = std::any_of(down.begin(), down.end(), [&](const Key& other) { return other.row == key.row && other.column == key.column; });
        if (held) continue;
        press(key, true);
        down.push_back(key);
      }
      for (std::uint32_t frame = 1 + random() % 3; frame > 0; --frame)
      {
        h.Frames(1);
        render(1);
      }
      if (app.EndedOrphanNotes() != orphansBefore || synth::audio::ReleasedOrphanVoiceCount() != voicesBefore)
      {
        std::cerr << "safety net fired: round " << round << " event " << event << " scene " << static_cast<int>(h.State().scene) << " track " << h.State().track << " orphans " << app.EndedOrphanNotes() << " voices " << synth::audio::ReleasedOrphanVoiceCount() << "\n";
        for (std::size_t track = 0; track < synth::kSynthTrackCount; ++track) std::cerr << "kind " << static_cast<int>(app.EngineKind(track)) << "\n";
        for (const std::string& line : trace) std::cerr << line << " ";
        std::cerr << "\n";
        std::abort();
      }
    }
    for (const Key& key : down) press(key, false);
    down.clear();
    for (int frame = 0; frame < 8; ++frame) { h.Frames(1); render(1); }
    // Close whatever is open, let every screen settle.
    for (int index = 0; index < 4 && h.Modal() != nullptr; ++index) { press(kEsc, true); press(kEsc, false); for (int frame = 0; frame < 4; ++frame) { h.Frames(1); render(1); } }
    for (int frame = 0; frame < 8; ++frame) { h.Frames(1); render(1); }
    // Stopped, with no arpeggiator running: no key is down, so nothing has a reason to sound.
    if (!app.Sequencer().Playing())
    {
      for (std::size_t track = 0; track < synth::kSynthTrackCount; ++track)
      {
        const synth::audio::NoteSet held = synth::audio::HeldNotes(track);
        if (app.Sequencer().ArpActive(track) || std::all_of(held.begin(), held.end(), [](std::uint32_t word) { return word == 0; })) continue;
        std::cerr << "a note sounds with no key down: round " << round << " track " << track << "\n";
        for (const std::string& line : trace) std::cerr << line << " ";
        std::cerr << "\n";
        std::abort();
      }
    }
    app.Sequencer().Stop();
    for (std::size_t track = 0; track < synth::kSynthTrackCount; ++track)
    {
      synth::ArpSettings arp = app.Sequencer().GetArpSettings(track);
      arp.mode = synth::ArpMode::Off;
      app.Sequencer().SetArpSettings(track, arp);
    }
    for (int frame = 0; frame < 16; ++frame) { h.Frames(1); render(1); }
    // With every key up, nothing may still behave as if one were down.
    const auto& state = h.State();
    bool keysClear = !app.Ui().EscOverlay() && !app.Ui().TabOverlay() && !app.Ui().FnOverlay() && !app.Ui().CtrlOverlay() && !state.repeat.down;
    for (const auto& left : state.left) keysClear = keysClear && !left.down;
    for (const bool grid : state.gridDown) keysClear = keysClear && !grid;
    for (const auto note : state.padNote) keysClear = keysClear && note == groove::kNoNote;
    if (!keysClear)
    {
      std::cerr << "a key still counts as down: round " << round << " esc " << state.left[0].down << " tab " << state.left[1].down << " fn " << state.left[2].down << " ctrl " << state.left[3].down << " repeat " << state.repeat.down << "\n";
      for (const std::string& line : trace) std::cerr << line << "\n";
      std::abort();
    }
    for (std::size_t track = 0; track < synth::kSynthTrackCount; ++track)
    {
      const synth::audio::NoteSet held = synth::audio::HeldNotes(track);
      const bool silent = std::all_of(held.begin(), held.end(), [](std::uint32_t word) { return word == 0; });
      if (silent && app.EndedOrphanNotes() == orphansBefore && synth::audio::ReleasedOrphanVoiceCount() == voicesBefore) continue;
      std::cerr << "stuck note: round " << round << " track " << track << " silent " << silent << " orphans " << app.EndedOrphanNotes() << " voices " << synth::audio::ReleasedOrphanVoiceCount() << "\n";
      for (const std::string& line : trace) std::cerr << line << "\n";
      std::abort();
    }
  }
  {
    std::string error;
    assert(app.SwitchEngine(2, third, error));
  }
  GoToScene(h, 1);
}

// ADD and SUB's icons say what they do, and a list goes the way its arrows point.
void TestAdjustIcons(Harness& h)
{
  auto& app = h.App();
  using Meaning = groove::AdjustMeaning;
  app.Ui().UsePianoRollOnDrums(false);
  GoToScene(h, 1);
  h.Chord(kTab, Grid(1));
  while (app.Ui().CurrentInstrumentPage()->graphic != groove::PageGraphic::Voice) h.Tap(kCtrl);
  // The instrument's first page walks the presets: up goes up the list, as in the browser. (The
  // earlier tests left edits on T2, which would make the first step ask: they go first.)
  assert(app.Ui().AdjustKeysMean() == Meaning::List);
  assert(app.Engine(1)->LoadPreset(app.Engine(1)->CurrentPresetId()) && !app.Engine(1)->HasEdits());
  h.Tap(kSub);
  h.Tap(kSub);
  const std::string lower = app.Engine(1)->CurrentPresetName();
  h.Tap(kAdd);
  const std::string upper = app.Engine(1)->CurrentPresetName();
  assert(lower != upper);
  h.Tap(Grid(1));
  assert(app.Ui().AdjustKeysMean() == Meaning::List);
  const std::size_t cursor = h.Modal()->cursor;
  h.Tap(kAdd);
  assert(h.Modal()->cursor + 1 == cursor);
  h.Tap(kEsc);
  // Parameters are values; an engine choice is a row.
  h.Tap(kCtrl);
  assert(app.Ui().AdjustKeysMean() == Meaning::Value);
  h.Tap(kCtrl);
  h.Tap(kCtrl);
  assert(app.Ui().AdjustKeysMean() == Meaning::Value);
  while (app.Ui().CurrentInstrumentPage()->graphic != groove::PageGraphic::Voice) h.Tap(kCtrl);
  h.Tap(Grid(0));
  assert(h.Modal() != nullptr && h.Modal()->kind == ModalKind::EnginePicker && app.Ui().AdjustKeysMean() == Meaning::Sideways);
  h.Tap(kEsc);
  // Holding CTRL or TAB, they step the pages or the tracks.
  h.Down(kCtrl);
  assert(app.Ui().AdjustKeysMean() == Meaning::Sideways);
  h.Tap(kAdd);
  h.Up(kCtrl);
  h.Down(kTab);
  assert(app.Ui().AdjustKeysMean() == Meaning::Sideways);
  h.Tap(kAdd);
  h.Up(kTab);
  h.Chord(kTab, Grid(1));
  // SEQ note page: sideways (pages) with nothing selected, in both views; a value with a step
  // selected (its edit lane).
  GoToScene(h, 2);
  while (app.Ui().CurrentPage() != 0) h.Tap(kCtrl);
  assert(app.Ui().AdjustKeysMean() == Meaning::Sideways);
  h.Tap(kEnter);
  h.Wait(50);
  assert(app.Ui().AdjustKeysMean() == Meaning::Sideways);
  if (app.Ui().View() == groove::SeqView::Step) { h.Tap(kEnter); h.Wait(50); }
  h.Tap(Grid(0));
  assert(app.Ui().AdjustKeysMean() == Meaning::Value);
  h.Tap(kEsc);
  // TAPE: the session is a list, the rest values.
  GoToScene(h, 3);
  while (app.Ui().CurrentPage() != groove::kTapeSession) h.Tap(kCtrl);
  assert(app.Ui().AdjustKeysMean() == Meaning::List);
  const std::size_t before = h.State().sessionPattern;
  h.Tap(kSub);
  assert(h.State().sessionPattern == before + 1);
  h.Tap(kAdd);
  assert(h.State().sessionPattern == before);
  while (app.Ui().CurrentPage() != groove::kTapeMix) h.Tap(kCtrl);
  assert(app.Ui().AdjustKeysMean() == Meaning::Value);
  // SETUP: the file list is a list; a name field erases; a confirmation has no use for them.
  GoToSetupPage(h, groove::kSetupFiles);
  assert(app.Ui().AdjustKeysMean() == Meaning::List);
  GoToSetupPage(h, groove::kSetupProject);
  assert(app.Ui().AdjustKeysMean() == Meaning::Value);
  h.Chord(kFn, Grid(2));
  assert(h.Modal() != nullptr && h.Modal()->kind == ModalKind::TextEntry && app.Ui().AdjustKeysMean() == Meaning::Erase);
  h.Tap(kEsc);
  if (h.Modal() != nullptr) h.Tap(kEsc);
  GoToScene(h, 1);
}

// On a drum track a column of pads is a drum and its rows how hard: the top row hardest. The column
// shows it as a bar, and a hit runs along it, further the harder it was.
void TestDrumPads(Harness& h)
{
  auto& app = h.App();
  app.Ui().UsePianoRollOnDrums(false);
  GoToScene(h, 1);
  h.Chord(kTab, Grid(0));
  assert(app.EngineKind(0) == synth::SynthEngineKind::Drums);
  std::array<std::uint8_t, groove::kKeyCount> leds{};
  const auto logical = [&](Key key) {
    app.Ui().ComputeLeds(leds);
    return leds[groove::KeyIndex(key.row, key.column)];
  };
  // Every row of a column plays the same drum, each with its own velocity.
  for (std::size_t row = 0; row < groove::kRows; ++row)
  {
    const Key pad{row, 2};
    h.Down(pad);
    const std::size_t index = row * groove::kPadColumns + 1;
    assert(h.State().padNote[index] == groove::kDrumNotes[1] && h.State().padVelocity[index] == groove::kDrumRowVelocity[row]);
    // A bar from the bottom up to this row; the other columns are not touched.
    for (std::size_t other = 0; other < groove::kRows; ++other)
    {
      assert(logical(Key{other, 2}) == (other >= row ? groove::kLedFull : groove::kLedHalf));
      assert(logical(Key{other, 3}) == groove::kLedHalf);
    }
    h.Up(pad);
    assert(logical(pad) == groove::kLedHalf);
  }
  // A melodic track goes on playing at the keyboard's velocity, on every row.
  h.Chord(kTab, Grid(1));
  h.Down(Key{0, 1});
  assert(h.State().padVelocity[0] == h.State().keyboard.velocity);
  h.Up(Key{0, 1});
  h.Chord(kTab, Grid(0));
  h.Wait(1000);

  // At rest every drum pad is half, no brighter than a melodic pad; a hard hit strikes at once and
  // runs down the whole column, a soft one stays near its key.
  for (std::size_t row = 0; row < groove::kRows; ++row) assert(Led(h, Key{row, 5}) == groove::kLedHalf);
  const int restTop = groove::kLedHalf;
  const int restBottom = groove::kLedHalf;
  h.Down(Key{0, 5});
  assert(Led(h, Key{0, 5}) >= 12 && Led(h, Key{3, 5}) == restBottom);  // Not there yet.
  h.Up(Key{0, 5});
  int bottom = 0;
  for (int frame = 0; frame < 12; ++frame) { h.Frames(1); bottom = std::max(bottom, Led(h, Key{3, 5})); }
  assert(bottom > restBottom + 2);
  h.Wait(1000);
  assert(Led(h, Key{0, 5}) == restTop && Led(h, Key{3, 5}) == restBottom);
  // Held, the bar stays: from the bottom up to the row played.
  h.Down(Key{1, 5});
  h.Wait(300);
  assert(Led(h, Key{1, 5}) == groove::kLedFull && Led(h, Key{3, 5}) == groove::kLedFull && Led(h, Key{0, 5}) == restTop);
  h.Up(Key{1, 5});
  h.Wait(1000);
  h.Down(Key{3, 5});
  assert(Led(h, Key{3, 5}) >= 12);
  h.Up(Key{3, 5});
  int top = 0;
  for (int frame = 0; frame < 12; ++frame) { h.Frames(1); top = std::max(top, Led(h, Key{0, 5})); }
  assert(top == restTop);
  h.Wait(1000);

  // On the drum page a pad chooses the drum and how hard: held, the steps tapped take it at its row's
  // velocity.
  GoToScene(h, 2);
  while (app.Ui().CurrentPage() != 0) h.Tap(kCtrl);
  auto& sequencer = app.Sequencer();
  std::array<synth::SynthSequencer::StepNoteView, 8> notes{};
  std::size_t step = 0;
  while (sequencer.StepNoteEvents(0, step, notes) != 0 && step < 15) ++step;
  assert(sequencer.StepNoteEvents(0, step, notes) == 0);
  h.Tap(Key{1, 4});
  assert(app.Ui().DrumLane() == 3 && h.State().drumVelocity[0] == groove::kDrumRowVelocity[1]);
  assert(logical(Key{1, 4}) == groove::kLedFull && logical(Key{3, 4}) == groove::kLedFull && logical(Key{0, 4}) == groove::kLedHalf);
  h.Down(Key{1, 4});
  h.Tap(Grid(step));
  h.Up(Key{1, 4});
  assert(sequencer.StepNoteEvents(0, step, notes) == 1 && notes[0].note == groove::kDrumNotes[3] && notes[0].velocity == groove::kDrumRowVelocity[1]);
  // A tapped step stays selected: its pad takes the drum out, a pad of another row puts it back as
  // hard as that row.
  h.Tap(Grid(step));
  assert(h.Seq().steps[step].held && sequencer.StepNoteEvents(0, step, notes) == 1);
  h.Tap(Key{0, 4});
  assert(sequencer.StepNoteEvents(0, step, notes) == 0);
  h.Tap(Key{0, 4});
  assert(sequencer.StepNoteEvents(0, step, notes) == 1 && notes[0].velocity == groove::kDrumRowVelocity[0]);
  // Its values as on the note page: OK picks the lane (NOTE, LEN, VEL, TIME), ADD / SUB change it.
  h.Tap(kEnter);
  h.Tap(kEnter);
  h.Tap(kSub);
  assert(sequencer.StepNoteEvents(0, step, notes) == 1 && notes[0].velocity == groove::kDrumRowVelocity[0] - 1 && notes[0].microstep == 0);
  h.Tap(kEnter);
  h.Tap(kAdd);
  assert(sequencer.StepNoteEvents(0, step, notes) == 1 && notes[0].microstep == 1);
  h.Render();
  h.Tap(Grid(step));
  assert(!h.Seq().hasHeldSteps && sequencer.StepNoteEvents(0, step, notes) == 1);
  assert(sequencer.RemoveNote(0, sequencer.ActivePattern(0), step, groove::kDrumNotes[3]));
  // Moving a note that is not there, or out of the step, does nothing.
  assert(sequencer.InsertNote(0, sequencer.ActivePattern(0), step, 2, groove::kDrumNotes[3], 100, 24));
  assert(!sequencer.MoveNote(0, sequencer.ActivePattern(0), step, groove::kDrumNotes[3], 0, 1));
  assert(!sequencer.MoveNote(0, sequencer.ActivePattern(0), step, groove::kDrumNotes[3], 2, synth::kSequencerMicrostepCount));
  assert(sequencer.MoveNote(0, sequencer.ActivePattern(0), step, groove::kDrumNotes[3], 2, 4));
  assert(sequencer.StepNoteEvents(0, step, notes) == 1 && notes[0].microstep == 4);
  assert(sequencer.RemoveNote(0, sequencer.ActivePattern(0), step, groove::kDrumNotes[3]));
  GoToScene(h, 1);
}

// Holding a parameter's GRID cell turns the pads into its values: lit where there is a value, the
// current one full, a press sets it. A tap on the cell still does what it did, and the pads play again.
void TestCellPicker(Harness& h)
{
  auto& app = h.App();
  h.App().Ui().UsePianoRollOnDrums(false);
  std::array<std::uint8_t, groove::kKeyCount> leds{};
  const auto padLed = [&](std::size_t pad) {
    app.Ui().ComputeLeds(leds);
    return leds[groove::KeyIndex(pad / groove::kPadColumns, groove::kPadFirstColumn + pad % groove::kPadColumns)];
  };
  const auto padKey = [](std::size_t pad) { return Key{pad / groove::kPadColumns, groove::kPadFirstColumn + pad % groove::kPadColumns}; };
  GoToScene(h, 1);
  h.Chord(kTab, Grid(1));
  // ARP page of T2: mode (a choice), rate, range (a number of four), gate (a long range), HOLD.
  while (std::string(app.Ui().CurrentInstrumentPage()->tab) != "ARP") h.Tap(kCtrl);
  const std::size_t modes = synth::kArpModeCount, rates = synth::kArpRateCount;
  // Not yet: a short press leaves the pads alone, and a pad pressed meanwhile plays.
  h.Down(Grid(1));
  assert(!app.Ui().CellPickerActive());
  h.Up(Grid(1));
  assert(!app.Ui().CellPickerActive());
  // Held: as many pads as values.
  h.Hold(Grid(1), 300);
  assert(app.Ui().CellPickerActive());
  std::string label, text;
  synth::SynthParameterInfo info;
  assert(app.Ui().CellParameter(1, label, info, text) && label == "RATE");
  for (std::size_t pad = 0; pad < rates; ++pad) assert(padLed(pad) == (pad == static_cast<std::size_t>(info.value) ? groove::kLedFull : groove::kLedHalf));
  assert(padLed(rates) == groove::kLedOff);
  // A press sets it, reports it and plays nothing; a press where nothing is lit does nothing.
  h.Tap(padKey(1));
  assert(app.Sequencer().GetArpSettings(1).rate == 1 && h.State().hud.label == "RATE" && h.State().padNote[0] == groove::kNoNote);
  assert(padLed(1) == groove::kLedFull && padLed(info.value) == groove::kLedHalf);
  h.Tap(padKey(rates));
  assert(app.Sequencer().GetArpSettings(1).rate == 1);
  h.Up(Grid(1));
  // Letting go: the pads are the keyboard again, and picking did not also step the value.
  assert(!app.Ui().CellPickerActive() && app.Sequencer().GetArpSettings(1).rate == 1);
  h.Down(padKey(16));
  assert(h.State().padNote[16] != groove::kNoNote);
  h.Up(padKey(16));
  // A tap on the focused cell still steps it; a long hold without a pick does not.
  h.Tap(Grid(1));
  assert(app.Sequencer().GetArpSettings(1).rate == 2);
  h.Hold(Grid(1), 300);
  h.Up(Grid(1));
  assert(app.Sequencer().GetArpSettings(1).rate == 2);
  // A long range spreads over all the pads, ends included.
  h.Hold(Grid(3), 300);
  h.Tap(padKey(30));  // An even range: 31 pads, so that the middle is on one.
  assert(app.Sequencer().GetArpSettings(1).gate == 100);
  h.Tap(padKey(0));
  assert(app.Sequencer().GetArpSettings(1).gate == 10);
  h.Up(Grid(3));
  (void)modes;
  // A left key takes over: the page map, not the values.
  h.Hold(Grid(1), 300);
  h.Hold(kCtrl, 300);
  assert(!app.Ui().CellPickerActive());
  h.Up(kCtrl);
  h.Up(Grid(1));
  while (std::string(app.Ui().CurrentInstrumentPage()->tab) != "ARP") h.Tap(kCtrl);
  // Cells with no parameter: nothing.
  h.Hold(Grid(15), 300);
  assert(!app.Ui().CellPickerActive());
  h.Up(Grid(15));

  // HOLD: one tap, the arp plays on after the keys let go; a new press starts a new set; off stops it.
  h.Tap(Grid(0));
  while (app.Sequencer().GetArpSettings(1).mode == synth::ArpMode::Off) h.Tap(Grid(0));
  assert(!app.Sequencer().GetArpSettings(1).latch);
  h.Tap(Grid(4));
  assert(app.Sequencer().GetArpSettings(1).latch);
  app.Ui().ComputeLeds(leds);
  assert(leds[groove::KeyIndex(Grid(4).row, Grid(4).column)] == groove::kLedFull);
  h.Tap(Key{2, 1});
  assert(app.Sequencer().ArpActive(1));
  h.Tap(Grid(4));
  assert(!app.Sequencer().GetArpSettings(1).latch && !app.Sequencer().ArpActive(1));
  synth::ArpSettings off = app.Sequencer().GetArpSettings(1);
  off.mode = synth::ArpMode::Off;
  app.Sequencer().SetArpSettings(1, off);

  // SETUP, the mixer and the effects offer their values too.
  GoToSetupPage(h, groove::kSetupKeys);
  h.Hold(Grid(1), 300);
  assert(app.Ui().CellPickerActive());
  h.Up(Grid(1));
  GoToSetupPage(h, groove::kSetupProject);
  h.Hold(Grid(5), 300);  // SWING
  assert(app.Ui().CellPickerActive());
  h.Up(Grid(5));
  h.Hold(Grid(7), 300);  // PLAY mode, an action rather than a value.
  assert(!app.Ui().CellPickerActive());
  h.Up(Grid(7));
  if (app.Sequencer().SongMode()) h.Tap(Grid(7));
  GoToScene(h, 3);
  while (app.Ui().CurrentPage() != groove::kTapeMix) h.Tap(kCtrl);
  h.Hold(Grid(2), 300);
  assert(app.Ui().CellPickerActive());
  h.Tap(padKey(30));
  assert(app.TrackLevel(2) == 100);
  h.Tap(padKey(15));
  assert(app.TrackLevel(2) == 50);
  h.Up(Grid(2));
  h.Hold(Grid(4 + 2), 300);  // Mute is a switch, no value to pick.
  assert(!app.Ui().CellPickerActive());
  h.Up(Grid(4 + 2));
  if (app.TrackMuted(2)) h.Tap(Grid(4 + 2));
  while (app.Ui().CurrentPage() != groove::kTapeSends) h.Tap(kCtrl);
  h.Hold(Grid(4 + 1), 300);  // T2's chorus modes.
  assert(app.Ui().CellPickerActive());
  h.Up(Grid(4 + 1));
  GoToScene(h, 1);
}

// A mono 16-bit WAV of `frames` frames in the card's samples: a decaying burst at the start of every
// sixteenth, silence between.
void WriteChopWav(const std::string& name, std::size_t frames)
{
  std::vector<std::int16_t> data(frames);
  for (std::size_t frame = 0; frame < frames; ++frame)
  {
    const std::size_t inSlice = frame % (frames / 16);
    data[frame] = static_cast<std::int16_t>(inSlice < 600 ? ((frame / 7) % 2 == 0 ? 12000 : -12000) * (600 - static_cast<int>(inSlice)) / 600 : 0);
  }
  assert(synth::sampler::WriteMono16Wav((std::filesystem::path(synth::storage::SampleDirectory()) / name).string(), data.data(), frames, 44100));
}

// A vocal track from end to end: the engine in the picker, its pages, the track's own word and the
// word table, another singer from the card, a project that keeps all of it, and a step's word on the
// note page's WORD lane.
void TestVocal(Harness& h)
{
  auto& app = h.App();
  auto& sequencer = app.Sequencer();
  std::array<std::int16_t, 256> block{};
  const auto heard = [&]() { for (int index = 0; index < 4; ++index) synth::audio::RenderFrames(block.data(), block.size()); };
  const auto sung = [&]() { h.Frames(2); heard(); return static_cast<int>(app.VocalStatus(1).singing); };
  const Key pad{3, 1}, otherPad{3, 2};  // C3 and D3 on the piano layout
  // The word table's pads, in the pack's order: A I U E O M K S / MI KU MA KA SA.
  const auto wordPad = [](std::size_t word) { return Key{word / groove::kPadColumns, groove::kPadFirstColumn + word % groove::kPadColumns}; };
  constexpr int kA = 0, kI = 1, kMi = 8, kKu = 9, kMa = 10, kSa = 12;

  // The track as a new project has it (the tests before left a chord and an arpeggiator on it): the
  // piano keyboard, one note a pad, played at once.
  groove::ProjectUiSettings fresh;
  fresh.activeTrack = 1;
  app.Ui().Restore(fresh, h.State().projectName, h.State().dirty);
  sequencer.SetArpSettings(1, synth::ArpSettings{});
  sequencer.Stop();
  // The sixth engine of the picker, on the GRID key under it (the second row's second): the tiles in
  // kind order, filled one after another.
  std::string error;
  assert(app.EngineKind(1) == synth::SynthEngineKind::Juno || app.SwitchEngine(1, synth::SynthEngineKind::Juno, error));
  GoToScene(h, 1);
  h.Chord(kTab, Grid(1));
  while (app.Ui().CurrentPage() != 0) h.Tap(kCtrl);
  h.Tap(Grid(0));
  assert(h.Modal() != nullptr && h.Modal()->kind == ModalKind::EnginePicker && h.Modal()->items.size() == 9);
  const std::array<const char*, 9> tiles{{"FM7", "HERA", "SAMPLE", "DRUMS", "MACRO", "VOCAL", "WAVE", "CHOP", "SFONT"}};
  for (std::size_t index = 0; index < tiles.size(); ++index) assert(h.Modal()->items[index].label == tiles[index]);
  assert(groove::EngineShortName(synth::SynthEngineKind::Vocal) == "VOCAL" && groove::EngineCode(synth::SynthEngineKind::Vocal) == "VOC" &&
         groove::EngineDetail(synth::SynthEngineKind::Vocal) == "SINGS WORDS");
  h.Render();
  h.Tap(Grid(5));
  if (h.Modal() != nullptr && h.Modal()->kind == ModalKind::Confirm) h.Tap(kEnter);
  h.Wait(100);
  assert(h.Modal() == nullptr && app.EngineKind(1) == synth::SynthEngineKind::Vocal);
  synth::VocalSynthEngine* vocal = synth::VocalSynthEngine::From(app.Engine(1));
  assert(vocal != nullptr && static_cast<const groove::Controller&>(app.Ui()).ActiveVocal() == vocal &&
         synth::VocalSynthEngine::From(app.Engine(0)) == nullptr);
  // Its pages, in signal order, and every one draws.
  const groove::InstrumentPageList pages = app.Ui().InstrumentPages();
  const std::array<const char*, 7> tabs{{"VOICE", "CHORD", "ARP", "SING", "LYRIC", "AMP", "FX"}};
  assert(pages.count == tabs.size());
  for (std::size_t page = 0; page < pages.count; ++page)
  {
    assert(std::string(pages.pages[page].tab) == tabs[page]);
    h.Chord(kCtrl, Grid(page));
    h.Wait(200);
    h.Render();
  }
  // The built-in voice, singing its first word; the sequencer knows this track's steps carry words.
  assert(vocal->BuiltinPack() && std::string(vocal->Pack().Name()) == "Synthetic Vowels" && vocal->Pack().EntryCount() == 13);
  assert(vocal->Word() == kA && vocal->WordName(kA) == "A" && vocal->WordName(kMi) == "MI" && vocal->WordName(kSa) == "SA" && vocal->WordName(13) == "?");
  assert(sequencer.TrackWords(1) == 13 && sequencer.TrackWords(0) == 0 && sequencer.TrackWords(2) == 0);
  assert(app.Engine(1)->CurrentPresetName() == "Plain" && !app.Engine(1)->HasEdits());

  // SING: the pads sing the track's own word, every note anew; a note played over a held one is a slur.
  GoToInstrumentPage(h, "SING");
  assert(sung() == -1);
  h.Down(pad);
  assert(sung() == kA);
  h.Render();
  std::uint32_t onsets = app.VocalStatus(1).onsets;
  h.Down(otherPad);
  assert(sung() == kA && app.VocalStatus(1).onsets == onsets);
  h.Up(otherPad);
  h.Up(pad);
  assert(sung() == -1);
  // WORD is the page's first cell. With the focus on it, ADD / SUB step it through the singer's
  // pronunciations (FN ten at a time; to the last one, no further), and a tap steps it too and goes
  // round.
  h.Tap(Grid(2));
  h.Tap(Grid(0));
  assert(app.Ui().InstrumentFocus() == 0 && vocal->Word() == kA);
  h.Tap(kAdd);
  assert(vocal->Word() == kI && h.State().dirty);
  h.Chord(kFn, kAdd);
  assert(vocal->WordName(vocal->Word()) == "KA");
  h.Tap(kAdd);
  h.Tap(kAdd);
  assert(vocal->Word() == kSa);
  h.Tap(Grid(0));
  assert(vocal->Word() == kA);
  h.Tap(Grid(0));
  assert(vocal->Word() == kI);
  h.Tap(kSub);
  h.Tap(kSub);
  assert(vocal->Word() == kA);

  // The cell held: the pads are the singer's pronunciations (the word table), and one of them becomes
  // the track's word, heard as it is chosen.
  h.Hold(Grid(0), groove::kCellPickMs + 60);
  assert(app.Ui().WordPickerActive() && app.Ui().WordCellPickerActive() && !app.Ui().StepWordPickerActive() && app.Ui().CellPickerActive());
  assert(app.Ui().WordPickPageCount() == 1 && app.Ui().WordPickPage() == 0 && app.Ui().WordPickCurrent() == kA);
  assert(app.Ui().AdjustKeysMean() == groove::AdjustMeaning::None);
  h.Render();
  std::array<std::uint8_t, groove::kKeyCount> leds{};
  app.Ui().ComputeLeds(leds);
  const auto padLed = [&](std::size_t word) { return leds[groove::KeyIndex(word / groove::kPadColumns, groove::kPadFirstColumn + word % groove::kPadColumns)]; };
  // The track's word full, the singer's other words half, the pads past its last dark.
  assert(padLed(kA) == groove::kLedFull && padLed(kMi) == groove::kLedHalf && padLed(kSa) == groove::kLedHalf && padLed(13) == groove::kLedOff);
  h.Down(wordPad(kMi));
  assert(vocal->Word() == kMi && app.Ui().IsPadDown(1, groove::kPadFirstColumn) && sung() == kMi);
  h.Render();
  h.Up(wordPad(kMi));
  h.Down(wordPad(31));  // a pad past the pack's last pronunciation: nothing
  h.Up(wordPad(31));
  assert(vocal->Word() == kMi);
  h.Up(Grid(0));
  assert(!app.Ui().WordPickerActive() && vocal->Word() == kMi && sung() == -1);
  h.Down(pad);
  assert(sung() == kMi);
  h.Up(pad);
  h.Render();
  GoToInstrumentPage(h, "AMP");
  h.Render();

  // Presets are how the voice sounds: loading one leaves the track's word alone, and the word is no
  // edit of the preset.
  assert(app.Engine(1)->LoadPreset("vocal.choir") && ParameterValue(app, 1, "voice.mode") == 1);
  assert(vocal->Word() == kMi && !app.Engine(1)->HasEdits());
  vocal->SetWord(kKu);
  assert(!app.Engine(1)->HasEdits());
  assert(app.Engine(1)->LoadPreset("vocal.plain") && vocal->Word() == kKu);

  // The singer: the built-in voice, and the packs in Voices/ on the card.
  GoToInstrumentPage(h, "VOICE");
  h.Tap(Grid(2));
  assert(h.Modal() != nullptr && h.Modal()->kind == ModalKind::VoiceBrowser && h.Modal()->items.size() == 1 && h.Modal()->items[0].marked);
  h.Render();
  h.Tap(kEsc);
  {
    std::filesystem::create_directories(synth::storage::VoiceDirectory());
    std::ofstream pack(synth::storage::VoiceDirectory() + "/Test Voice.vocal", std::ios::binary);
    pack.write(reinterpret_cast<const char*>(synth::vocal::kBuiltinPack.data()), static_cast<std::streamsize>(synth::vocal::kBuiltinPack.size()));
    std::ofstream bad(synth::storage::VoiceDirectory() + "/Broken.vocal", std::ios::binary);
    bad.write(reinterpret_cast<const char*>(synth::vocal::kBuiltinPack.data()), 500);
    std::ofstream other(synth::storage::VoiceDirectory() + "/notes.txt");
    other << "not a pack";
  }
  const auto voices = app.ListVoicePacks();
  assert(voices.size() == 2 && voices[0] == "Broken.vocal" && voices[1] == "Test Voice.vocal");
  h.Tap(Grid(2));
  assert(h.Modal() != nullptr && h.Modal()->items.size() == 3 && h.Modal()->items[2].label == "TEST VOICE");
  assert(app.Ui().AdjustKeysMean() == groove::AdjustMeaning::List);
  h.Tap(kSub);
  h.Tap(kEnter);  // the broken file: refused, and nothing changes
  assert(vocal->BuiltinPack() && vocal->Word() == kKu && h.State().toast.kind == groove::ToastKind::Error);
  if (h.Modal() == nullptr) h.Tap(Grid(2));
  assert(h.Modal() != nullptr && h.Modal()->kind == ModalKind::VoiceBrowser);
  while (h.Modal()->cursor != 2) h.Tap(kSub);
  h.Tap(kEnter);  // another singer, at once: the words are places in its list, so they stay
  assert(h.Modal() == nullptr && vocal->PackFileName() == "Test Voice.vocal" && !vocal->BuiltinPack());
  assert(vocal->Word() == kKu && h.State().toast.text == "SINGER SYNTHETIC VOWELS" && sequencer.TrackWords(1) == 13);
  h.Render();
  h.Down(pad);
  assert(sung() == kKu);
  h.Up(pad);
  h.Tap(Grid(2));
  assert(h.Modal() != nullptr && h.Modal()->cursor == 2 && h.Modal()->items[2].marked);
  h.Tap(kEsc);
  // The menu names the singer.
  const groove::MenuItems menu = app.Ui().Menu();
  assert(menu[8].action == groove::MenuAction::VoicePack && menu[8].detail == "TEST VOICE");

  // SEQ: a step's notes are its pitches; its word is beside them, set on the WORD lane, which OK
  // reaches right after NOTE.
  h.Chord(kTab, Grid(1));
  GoToScene(h, 2);
  while (app.Ui().CurrentPage() != 0) h.Tap(kCtrl);
  const std::size_t pattern = sequencer.ActivePattern(1);
  (void)sequencer.ClearPatternEvents(1, pattern);
  h.Down(pad);
  h.Tap(Grid(0));
  h.Tap(Grid(2));
  h.Up(pad);
  assert(h.Seq().steps[0].hasEvents && h.Seq().steps[0].word == -1 && sequencer.StepWord(1, 0) == -1);
  h.Tap(Grid(0));
  assert(h.Seq().hasHeldSteps && h.Seq().editLane == synth::SequencerEditLane::Note && !app.Ui().StepWordPickerActive());
  h.Tap(kEnter);
  assert(h.Seq().editLane == synth::SequencerEditLane::Word && h.Seq().valueLabel == "WORD --");
  // On the WORD lane the pads are the word table: the step's word full (none yet), every word half.
  assert(app.Ui().StepWordPickerActive() && app.Ui().WordPickerActive() && !app.Ui().WordCellPickerActive() && app.Ui().WordPickCurrent() == -1);
  h.Render();
  app.Ui().ComputeLeds(leds);
  assert(padLed(kA) == groove::kLedHalf && padLed(kSa) == groove::kLedHalf && padLed(13) == groove::kLedOff);
  // A pad gives the step its word, and sings it on the step's note while it is down.
  std::uint32_t hudAt = h.State().hud.at;
  h.Down(wordPad(kKu));
  // The table's title and the footer say it (no pop-up over the pads).
  assert(sequencer.StepWord(1, 0) == kKu && h.Seq().steps[0].word == kKu && h.Seq().valueLabel == "WORD 10" && h.State().hud.at == hudAt);
  assert(sung() == kKu && app.Ui().IsPadDown(1, groove::kPadFirstColumn + 1) && h.State().dirty);
  app.Ui().ComputeLeds(leds);
  assert(padLed(kKu) == groove::kLedFull && padLed(kA) == groove::kLedHalf);
  h.Render();
  h.Up(wordPad(kKu));
  assert(sung() == -1 && h.Seq().valueLabel == "WORD 10");
  // The word is no note of the step: the pad wrote none, and the views see the pitch alone.
  std::array<synth::SynthSequencer::StepNoteView, 8> events{};
  std::array<std::uint8_t, 8> pitches{};
  assert(sequencer.StepNoteEvents(1, 0, events) == 1 && events[0].note == 48 && sequencer.StepNotes(0, pitches) == 1 && pitches[0] == 48);
  assert(h.Seq().steps[0].noteCount == 1 && h.Seq().steps[0].lowestNote == 48 && h.Seq().primaryLowestNote == 48 && h.Seq().noteNames == "C3");
  // ADD / SUB step it too: below the singer's first word the step has none and sings the track's;
  // FN goes a page of the table at a time.
  h.Tap(kAdd);
  assert(sequencer.StepWord(1, 0) == kMa && h.Seq().valueLabel == "WORD 11");
  h.Chord(kFn, kSub);
  assert(sequencer.StepWord(1, 0) == -1 && h.Seq().valueLabel == "WORD --");
  h.Tap(kSub);
  assert(sequencer.StepWord(1, 0) == -1);
  h.Tap(kAdd);
  assert(sequencer.StepWord(1, 0) == kA && h.Seq().valueLabel == "WORD 1");
  h.Chord(kFn, kAdd);
  assert(sequencer.StepWord(1, 0) == kSa);
  // Another step: the lane stays WORD, so a line is written step, word, step, word. A step without a
  // note takes a word too.
  h.Tap(Grid(2));
  assert(h.Seq().editLane == synth::SequencerEditLane::Word && h.Seq().primaryHeldStep == 2 && h.Seq().heldStepCount == 1 && app.Ui().StepWordPickerActive());
  h.Down(wordPad(kMi));
  h.Up(wordPad(kMi));
  assert(sequencer.StepWord(1, 2) == kMi && sequencer.StepWord(1, 0) == kSa);
  h.Tap(Grid(5));
  h.Down(wordPad(kA));
  h.Up(wordPad(kA));
  assert(sequencer.StepWord(1, 5) == kA && h.Seq().steps[5].hasEvents && h.Seq().steps[5].noteCount == 0 && sequencer.StepNoteEvents(1, 5, events) == 0);
  h.Chord(kFn, kSub);
  assert(sequencer.StepWord(1, 5) == -1 && !h.Seq().steps[5].hasEvents);
  // The lanes after it, in order, and back to NOTE (the pads are the keyboard again): moving the
  // notes leaves the word where it is.
  h.Tap(Grid(0));
  for (const auto lane : {synth::SequencerEditLane::Length, synth::SequencerEditLane::Velocity, synth::SequencerEditLane::Micro,
                          synth::SequencerEditLane::Hits, synth::SequencerEditLane::Note})
  {
    h.Tap(kEnter);
    assert(h.Seq().editLane == lane && !app.Ui().StepWordPickerActive());
    h.Render();
  }
  h.Tap(kAdd);
  h.Chord(kFn, kSub);
  assert(sequencer.StepNoteEvents(1, 0, events) == 1 && events[0].note == 37 && sequencer.StepWord(1, 0) == kSa);
  h.Chord(kFn, kSub);
  h.Chord(kFn, kSub);
  h.Chord(kFn, kSub);
  h.Chord(kFn, kSub);
  assert(sequencer.StepNoteEvents(1, 0, events) == 1 && events[0].note >= synth::vocal::kWordKeyCount && sequencer.StepWord(1, 0) == kSa);
  h.Tap(kEsc);
  assert(!h.Seq().hasHeldSteps);
  // Both views draw the word; stopped, a held step sings its word, and one without sings the track's.
  h.Render();
  h.Tap(kEnter);
  h.Render();
  h.Tap(kEnter);
  h.Down(Grid(0));
  assert(sung() == kSa);
  h.Up(Grid(0));
  h.Tap(kEsc);
  assert(sequencer.SetStepNotes(1, 6, pitches.data(), 1, 100));
  h.Down(Grid(6));
  assert(sung() == kKu);
  h.Up(Grid(6));
  h.Tap(kEsc);
  // A track without words has no WORD lane.
  h.Chord(kTab, Grid(2));
  assert(sequencer.TrackWords(2) == 0);
  sequencer.SetEditLane(synth::SequencerEditLane::Word);
  assert(sequencer.EditLane() == synth::SequencerEditLane::Note);
  h.Chord(kTab, Grid(1));

  // LYRIC, a performance's words: none at first, and on its page the pads add them, each heard as it
  // goes in; the GRID is the lyric, a word per key, then a "+".
  GoToInstrumentPage(h, "LYRIC");
  assert(vocal->LyricLength() == 0 && app.Ui().LyricPageActive() && app.Ui().WordPickerActive() && !app.Ui().WordCellPickerActive());
  assert(app.Engine(1)->DescribeParameterValue("voice.word") == "KU" && app.Ui().AdjustKeysMean() == groove::AdjustMeaning::None);
  h.Render();
  const auto gridLed = [&](std::size_t index) { return leds[groove::KeyIndex(index / 4, 9 + index % 4)]; };
  app.Ui().ComputeLeds(leds);
  assert(padLed(kA) == groove::kLedHalf && padLed(kSa) == groove::kLedHalf && padLed(13) == groove::kLedOff && gridLed(0) == groove::kLedOff);
  hudAt = h.State().hud.at;
  for (const int word : {kSa, kMi, kKu})
  {
    h.Down(wordPad(static_cast<std::size_t>(word)));
    assert(sung() == word);
    h.Up(wordPad(static_cast<std::size_t>(word)));
  }
  assert(vocal->LyricLength() == 3 && vocal->LyricWord(0) == kSa && vocal->LyricWord(1) == kMi && vocal->LyricWord(2) == kKu && vocal->LyricWord(3) == -1);
  assert(h.State().hud.at == hudAt);  // the lyric's cells say it
  // With a lyric the keys sing it, and WORD says so; the track's word is still what a step without a
  // word of its own sings.
  assert(app.Engine(1)->DescribeParameterValue("voice.word") == "LYRIC" && vocal->Word() == kKu);
  h.Render();
  app.Ui().ComputeLeds(leds);
  assert(gridLed(0) == groove::kLedFull && gridLed(1) == groove::kLedHalf && gridLed(2) == groove::kLedHalf && gridLed(3) == groove::kLedOff);
  assert(padLed(kSa) == groove::kLedHalf && padLed(kKu) == groove::kLedHalf);  // nothing chosen: the pads add
  // A word's key held: it is the next one sung, and the pads change it (its word full).
  h.Down(Grid(1));
  assert(app.Ui().LyricPlaceHeld() == 1 && app.Ui().WordPickCurrent() == kMi && app.Ui().LyricNext() == 1 && !app.Ui().CellPickerActive());
  app.Ui().ComputeLeds(leds);
  assert(padLed(kMi) == groove::kLedFull && gridLed(1) == groove::kLedFull && gridLed(0) == groove::kLedHalf);
  h.Render();
  h.Down(wordPad(kA));
  assert(sung() == kA && vocal->LyricWord(1) == kA && vocal->LyricLength() == 3 && h.State().hud.at == hudAt);
  h.Up(wordPad(kA));
  h.Up(Grid(1));
  assert(app.Ui().LyricPlaceHeld() == -1 && vocal->LyricLength() == 3);
  // The "+" only says where the pads add; the keys after it do nothing.
  h.Tap(Grid(3));
  assert(vocal->LyricLength() == 3 && h.State().toast.text == "PADS ADD WORDS");
  h.Tap(Grid(7));
  assert(vocal->LyricLength() == 3 && app.Ui().LyricNext() == 1);
  // RESTART (FN menu) goes back to its first word. Played by hand the keys sing the words in turn,
  // round again after the last; the track's word and the steps' are left alone.
  h.Chord(kFn, Grid(9));
  assert(app.Ui().LyricNext() == 0 && h.State().hud.label == "NEXT 1" && h.State().hud.value == "SA");
  GoToInstrumentPage(h, "SING");
  for (const int word : {kSa, kA, kKu, kSa})
  {
    h.Down(pad);
    assert(sung() == word);
    h.Up(pad);
    assert(sung() == -1);
  }
  assert(app.Ui().LyricNext() == 1 && vocal->Word() == kKu && sequencer.StepWord(1, 0) == kSa);
  h.Render();
  GoToInstrumentPage(h, "VOICE");
  h.Render();
  // Sixteen words at most: one more is refused. DELETE takes the last one out; CLEAR asks first.
  GoToInstrumentPage(h, "LYRIC");
  for (std::size_t word = 0; vocal->LyricLength() < synth::kLyricLength; word = (word + 1) % 13)
  {
    h.Down(wordPad(word));
    h.Up(wordPad(word));
  }
  h.Down(wordPad(kSa));
  h.Up(wordPad(kSa));
  assert(vocal->LyricLength() == synth::kLyricLength && h.State().toast.kind == groove::ToastKind::Error && h.State().toast.text == "LYRIC FULL - 16 WORDS");
  h.Render();
  const std::string lastWord = vocal->WordName(vocal->LyricWord(synth::kLyricLength - 1));
  assert(app.Ui().Menu()[10].action == groove::MenuAction::LyricDelete && app.Ui().Menu()[10].detail == lastWord);
  h.Chord(kFn, Grid(10));
  assert(vocal->LyricLength() == synth::kLyricLength - 1 && h.State().hud.label == "DELETE");
  h.Chord(kFn, Grid(11));
  assert(h.Modal() != nullptr && h.Modal()->kind == ModalKind::Confirm);
  h.Tap(kEsc);
  assert(h.Modal() == nullptr && vocal->LyricLength() == synth::kLyricLength - 1);
  h.Chord(kFn, Grid(11));
  h.Tap(kEnter);
  assert(h.Modal() == nullptr && vocal->LyricLength() == 0 && app.Ui().LyricNext() == 0 && app.Engine(1)->DescribeParameterValue("voice.word") == "KU");
  {
    const groove::MenuItems items = app.Ui().Menu();
    assert(items[9].action == groove::MenuAction::LyricRestart && !items[9].available && items[10].action == groove::MenuAction::LyricDelete && !items[10].available);
  }
  h.Render();
  // Two words for the project. Presets leave them alone, and they are no edit of one.
  h.Down(wordPad(kKu));
  h.Up(wordPad(kKu));
  h.Down(wordPad(kSa));
  h.Up(wordPad(kSa));
  assert(app.Engine(1)->LoadPreset("vocal.choir") && vocal->LyricLength() == 2 && !app.Engine(1)->HasEdits());
  assert(app.Engine(1)->LoadPreset("vocal.plain") && vocal->LyricLength() == 2 && vocal->LyricWord(1) == kSa);

  // A project keeps the track: its engine, its singer's file, its own word, its lyric, its settings
  // and its steps' words.
  assert(app.Engine(1)->SetParameterValue("vib.depth", 40));
  std::string message;
  assert(app.SaveProject("VOCAL SONG", true, app.Ui().Settings(), message) == groove::SaveResult::Ok);
  const auto readText = [](const std::string& path) {
    std::ifstream file(path);
    return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
  };
  const std::string projectPath = synth::storage::ProjectDirectory() + "/VOCAL SONG.ccproj";
  const std::string enginePath = synth::storage::ProjectDirectory() + "/VOCAL SONG.ccx";
  {
    // The .ccproj holds what older firmware opens: a HERA pad without a file. The vocal track, with its
    // singer's file, its word and its lyric, is in the engine file.
    const std::string text = readText(projectPath);
    assert(text.find("CARDENZA_PROJECT 8\n") == 0 && text.find("\nTRACK 1 2 \"juno.a11\" \"juno.a11\" \"Plain\" \"\"\nPARAM 0\n") != std::string::npos);
    assert(text.find(".vocal") == std::string::npos && text.find("voice.word") == std::string::npos);
    const std::string engines = readText(enginePath);
    assert(engines.find("CARDENZA_ENGINES 1\nTRACK 1 6 \"vocal.plain\" \"vocal.plain\" \"Plain\" \"Test Voice.vocal\" ") == 0);
    assert(engines.find("\"voice.word\" 9\n") != std::string::npos && engines.find("\"word.") == std::string::npos);
    assert(engines.find("\"lyric.01\" 9\n") != std::string::npos && engines.find("\"lyric.02\" 12\n") != std::string::npos &&
           engines.find("\"lyric.03\" -1\n") != std::string::npos);
  }
  assert(app.SwitchEngine(1, synth::SynthEngineKind::Juno, error) && sequencer.TrackWords(1) == 0);
  groove::ProjectUiSettings settings;
  assert(app.LoadProject("VOCAL SONG", settings, message));
  app.Ui().Restore(settings, "VOCAL SONG");
  vocal = synth::VocalSynthEngine::From(app.Engine(1));
  assert(vocal != nullptr && vocal->PackFileName() == "Test Voice.vocal" && vocal->Word() == kKu && ParameterValue(app, 1, "vib.depth") == 40);
  assert(vocal->LyricLength() == 2 && vocal->LyricWord(0) == kKu && vocal->LyricWord(1) == kSa);
  assert(sequencer.TrackWords(1) == 13 && sequencer.StepWord(1, 0) == kSa && sequencer.StepWord(1, 2) == kMi && sequencer.StepWord(1, 6) == -1);
  assert(sequencer.StepNoteEvents(1, 2, events) == 1 && events[0].note == 48);
  // A project whose singer is not on the card does not load, and nothing changes.
  std::filesystem::rename(synth::storage::VoiceDirectory() + "/Test Voice.vocal", synth::storage::VoiceDirectory() + "/Away.vocal");
  assert(app.SwitchEngine(1, synth::SynthEngineKind::Juno, error));
  assert(!app.LoadProject("VOCAL SONG", settings, message) && message == "VOICE MISSING" && app.EngineKind(1) == synth::SynthEngineKind::Juno);
  std::filesystem::rename(synth::storage::VoiceDirectory() + "/Away.vocal", synth::storage::VoiceDirectory() + "/Test Voice.vocal");
  assert(app.LoadProject("VOCAL SONG", settings, message));
  app.Ui().Restore(settings, "VOCAL SONG");
  vocal = synth::VocalSynthEngine::From(app.Engine(1));
  assert(vocal != nullptr && sequencer.StepWord(1, 0) == kSa);
  // Without the engine file (a firmware without the Vocal engine, or the file lost) the project opens
  // with its fallback: a HERA pad, no singer, the words left in the steps as notes it does not sound.
  {
    const std::string engines = readText(enginePath);
    std::filesystem::remove(enginePath);
    assert(app.LoadProject("VOCAL SONG", settings, message));
    app.Ui().Restore(settings, "VOCAL SONG");
    assert(app.EngineKind(1) == synth::SynthEngineKind::Juno && synth::VocalSynthEngine::From(app.Engine(1)) == nullptr &&
           app.Engine(1)->CurrentPresetId() == "juno.a11" && sequencer.TrackWords(1) == 0);
    assert(sequencer.StepNoteEvents(1, 0, events) == 2);
    const bool keyThere = (events[0].note == synth::vocal::KeyNoteOfWord(kSa) && events[0].velocity == synth::vocal::KeyVelocityOfWord(kSa)) ||
                          (events[1].note == synth::vocal::KeyNoteOfWord(kSa) && events[1].velocity == synth::vocal::KeyVelocityOfWord(kSa));
    assert(keyThere && sequencer.StepNoteEvents(1, 2, events) == 2);
    std::ofstream(enginePath) << engines;
    assert(app.LoadProject("VOCAL SONG", settings, message));
    app.Ui().Restore(settings, "VOCAL SONG");
    assert(app.EngineKind(1) == synth::SynthEngineKind::Vocal && sequencer.StepWord(1, 0) == kSa && sequencer.TrackWords(1) == 13);
    vocal = synth::VocalSynthEngine::From(app.Engine(1));
    assert(vocal != nullptr && vocal->PackFileName() == "Test Voice.vocal" && vocal->LyricLength() == 2);
  }

  // Back to a Juno, as the tests around this one expect; nothing is left sounding. The steps' words
  // go with the singer (another engine would play their keys as very low notes), the notes stay.
  h.Wait(100);
  heard();
  assert(app.SwitchEngine(1, synth::SynthEngineKind::Juno, error) && sequencer.TrackWords(1) == 0);
  {
    const auto state = sequencer.CaptureState();
    const std::size_t loaded = sequencer.ActivePattern(1);
    std::size_t notes = 0;
    for (const auto& note : state->tracks[1].patterns[loaded].steps[0].notes) notes += note.active;
    assert(notes == 1 && sequencer.StepNoteEvents(1, 0, events) == 1 && sequencer.StepNoteEvents(1, 2, events) == 1 && events[0].note == 48);
    (void)sequencer.ClearPatternEvents(1, loaded);
  }
  std::filesystem::remove(projectPath);
  std::filesystem::remove(enginePath);
  std::filesystem::remove_all(synth::storage::VoiceDirectory());
  std::filesystem::create_directories(synth::storage::VoiceDirectory());
  GoToScene(h, 1);
  h.Chord(kTab, Grid(synth::kDefaultActiveTrack));
}

// The chop engine on a track: the picker offers it, its pages and pads, the slice the pads pick is the
// one its SLICE page edits, EVEN, eight slices played as a kit, its own SEQ view (the NOTE lane moves a
// held slice to the next one), its notes ending, a take recorded on it, and a project keeping all of it
// (the chop in the engine file, the sampler on the same file for older firmware).
void TestChop(Harness& h)
{
  auto& app = h.App();
  using Kind = synth::SynthEngineKind;
  namespace fs = std::filesystem;
  const std::size_t track = 1;
  // The pads: sixteen slices a 4 x 4 block in the middle, eight a column each.
  std::size_t slice = 0;
  assert(groove::ChopPadSlice(16, 0, 3, slice) && slice == 0 && groove::ChopPadSlice(16, 3, 6, slice) && slice == 15);
  assert(!groove::ChopPadSlice(16, 0, 1, slice) && !groove::ChopPadSlice(16, 0, 7, slice) && !groove::ChopPadSlice(16, 0, 9, slice));
  assert(groove::ChopPadSlice(8, 3, 1, slice) && slice == 0 && groove::ChopPadSlice(8, 0, 8, slice) && slice == 7);
  assert(groove::EngineShortName(Kind::Chop) == "CHOP" && groove::EngineCode(Kind::Chop) == "CHP");

  // Nothing else plays meanwhile (a slice cuts the one before it): FN + ESC stops the sequencer and
  // every arpeggiator (one left holding on this track by an earlier test).
  h.Chord(kFn, kEsc);
  h.Wait(1200);
  // Heard: the tests before may leave tracks muted or soloed.
  for (std::size_t other = 0; other < groove::kTrackCount; ++other)
  {
    app.SetTrackMuted(other, false);
    app.SetTrackSoloed(other, false);
  }
  // The picker's eighth tile, the last on the GRID's second row (the tiles in kind order: FM7 HERA SAMPLE
  // DRUMS / MACRO VOCAL WAVE CHOP / SFONT).
  h.Chord(kTab, Grid(track));
  GoToInstrumentPage(h, "VOICE");
  h.Tap(Grid(0));
  assert(h.Modal() != nullptr && h.Modal()->kind == ModalKind::EnginePicker && h.Modal()->items.size() == 9);
  assert(h.Modal()->items[7].label == "CHOP");
  h.Render();
  h.Tap(Grid(7));
  if (h.Modal() != nullptr && h.Modal()->kind == ModalKind::Confirm) h.Tap(kEnter);
  assert(app.EngineKind(track) == Kind::Chop && h.Modal() == nullptr);
  const auto& ui = app.Ui();
  assert(ui.PageCount(Scene::Instrument) == 4);
  assert(ui.PageTab(Scene::Instrument, 1) == "SAMPLE" && ui.PageTab(Scene::Instrument, 2) == "SLICE" && ui.PageTab(Scene::Instrument, 3) == "FX");
  h.Render();

  // A sample from the card, through SAMPLE's FILE.
  WriteChopWav("CHOPTEST.wav", 32000);
  GoToInstrumentPage(h, "SAMPLE");
  h.Render();  // NO SAMPLE
  h.Tap(Grid(0));
  assert(h.Modal() != nullptr && h.Modal()->kind == ModalKind::SampleBrowser);
  for (int tries = 0; tries < 64 && h.Modal()->items[h.Modal()->cursor].id != "CHOPTEST.wav"; ++tries) h.Tap(kSub);
  h.Tap(kEnter);
  assert(h.Modal() == nullptr && app.Sampler().BuildUiState(track).sampleFileName == "CHOPTEST.wav");
  std::array<std::uint8_t, 64> peaks{};
  assert(app.Sampler().WaveformPeaks(track, 0, 32000, peaks.data(), peaks.size()) && peaks[0] > 60 && peaks[2] == 0);
  h.Render();

  // A pad plays its slice and picks it; its note-off only says nobody holds it (a one-shot).
  std::array<std::int16_t, 256> block{};
  // What the engine switch and the sample sent the audio side first (a block takes events for a while
  // only).
  for (int render = 0; render < 32; ++render) synth::audio::RenderFrames(block.data(), block.size());
  h.Down(Key{0, 4});
  synth::audio::RenderFrames(block.data(), block.size());
  assert(ui.ChopSlice() == 1 && (synth::audio::HeldNotes(track)[1] & (1u << (37 - 32))) != 0);
  h.Up(Key{0, 4});
  synth::audio::RenderFrames(block.data(), block.size());
  assert(synth::audio::HeldNotes(track)[1] == 0);
  // The SLICE page edits that slice; ADD moves its start a pixel of the waveform (the window around
  // the slice), the time shown where it is in the sample.
  GoToInstrumentPage(h, "SLICE");
  assert(ui.EngineParameterId("slice.start") == "slice.02.start" && ui.EngineParameterId("arp.mode") == "arp.mode");
  h.Tap(Grid(0));
  const int before = ParameterValue(app, track, "slice.02.start");
  h.Tap(kAdd);
  h.Frames();
  const int after = ParameterValue(app, track, "slice.02.start");
  const groove::ChopWindow window = ui.ChopView();
  assert(window.slice == 1 && window.first <= before && window.last >= after);
  assert(after - before == std::max(1, (window.last - window.first) / groove::kChopWaveformWidth));
  synth::SynthParameterInfo info;
  std::string text;
  assert(ui.SlotValue(ui.CurrentInstrumentPage()->slots[0], info, text) && text.back() == 'S' && text.find('.') != std::string::npos);
  // The cell picker sets the picked slice's value too.
  h.Down(Grid(4));
  h.Wait(250);
  assert(ui.CellPickerActive());
  h.Tap(Key{0, 3});  // MUTE: the pads are its nine values (OFF, G1 .. G8)
  h.Up(Grid(4));
  assert(ParameterValue(app, track, "slice.02.mute") == 2);
  // The pads light the slice the page edits.
  std::array<std::uint8_t, groove::kKeyCount> levels{};
  ui.ComputeLeds(levels);
  assert(levels[groove::KeyIndex(0, 4)] == groove::kLedFull && levels[groove::KeyIndex(0, 3)] == groove::kLedHalf && levels[groove::KeyIndex(0, 1)] == groove::kLedOff);
  h.Render();
  // EVEN (FN menu, confirmed): equal slices from the first start to the last end.
  assert(app.Engine(track)->SetParameterValue("slice.01.start", 2000));
  h.Chord(kFn, Grid(9));
  assert(h.Modal() != nullptr && h.Modal()->kind == ModalKind::Confirm);
  h.Render();
  h.Tap(kEnter);
  assert(ParameterValue(app, track, "slice.01.start") == 2000 && ParameterValue(app, track, "slice.02.start") == 2500 &&
         ParameterValue(app, track, "slice.16.end") == synth::kChopPositionMax);

  // The preset browser plays the picked slice when it rests.
  GoToInstrumentPage(h, "VOICE");
  h.Tap(Grid(1));
  assert(h.Modal() != nullptr && h.Modal()->kind == ModalKind::PresetBrowser);
  h.Tap(kSub);
  h.Wait(200);
  assert(h.State().presetAudition.note == synth::ChopSliceNote(ui.ChopSlice()));
  h.Render();
  h.Tap(kEsc);
  h.Wait(700);
  assert(h.Modal() == nullptr && app.Engine(track)->CurrentPresetId() == "chop.16" && ParameterValue(app, track, "slice.01.start") == 2000);

  // Eight slices: a column each, the rows how hard, as on a drum track; in SEQ a pad held and a step
  // tapped puts the slice in at its row's velocity. A chop's SEQ page is a row per slice (STEP).
  assert(app.Engine(track)->SetParameterValue(synth::kChopSlicesId, 0));
  h.Frames(2);
  GoToScene(h, 2);
  while (ui.CurrentPage() != 0) h.Tap(kCtrl);
  assert(ui.View() == groove::SeqView::Step && ui.PageTab(Scene::Sequence, 0) == "SLICES");
  (void)app.Sequencer().ClearPatternEvents(track, h.Seq().tracks[track].activePattern);
  h.Down(Key{0, 3});
  h.Tap(Grid(0));
  h.Up(Key{0, 3});
  std::array<synth::SynthSequencer::StepNoteView, 8> notes{};
  assert(app.Sequencer().StepNoteEvents(track, 0, notes) == 1 && notes[0].note == 38 && notes[0].velocity == groove::kDrumRowVelocity[0]);
  assert(ui.ChopSlice() == 2);
  h.Render();
  // The NOTE lane does not move whole steps' slices to notes that are none ...
  h.Tap(Grid(0));
  assert(h.Seq().hasHeldSteps && h.Seq().editLane == synth::SequencerEditLane::Note);
  h.Tap(kAdd);
  assert(app.Sequencer().StepNoteEvents(track, 0, notes) == 1 && notes[0].note == 38);
  // ... but a held slice moves to the next one in play, its velocity kept; held, it is not taken out.
  h.Down(Key{0, 3});
  h.Tap(kAdd);
  h.Up(Key{0, 3});
  assert(app.Sequencer().StepNoteEvents(track, 0, notes) == 1 && notes[0].note == 39 && notes[0].velocity == groove::kDrumRowVelocity[0]);
  assert(ui.ChopSlice() == 3 && h.State().hud.label == "SLICE" && h.State().hud.value == "S4");
  h.Render();
  h.Tap(kEsc);
  // Pasted from a melodic track, only slices come over.
  {
    std::array<std::uint8_t, 2> melodic{{60, 40}};
    (void)app.Sequencer().ClearPatternEvents(2, h.Seq().tracks[2].activePattern);
    assert(app.Sequencer().SetStepNotes(2, 3, melodic.data(), melodic.size(), 100));
    h.Chord(kTab, Grid(2));
    h.Chord(kFn, Key{3, 5});  // C: copy the pattern
    h.Chord(kTab, Grid(track));
    h.Chord(kFn, Key{3, 6});  // V: paste over the chop's pattern
    if (h.Modal() != nullptr && h.Modal()->kind == ModalKind::Confirm) h.Tap(kEnter);
    assert(app.Sequencer().StepNoteEvents(track, 3, notes) == 1 && notes[0].note == 40);
    assert(h.State().toast.text.find("1 NOT SLICES") != std::string::npos);
    (void)app.Sequencer().ClearPatternEvents(track, h.Seq().tracks[track].activePattern);
    (void)app.Sequencer().ClearPatternEvents(2, h.Seq().tracks[2].activePattern);
    std::array<std::uint8_t, 1> slice2{{38}};
    assert(app.Sequencer().SetStepNotes(track, 0, slice2.data(), slice2.size(), 100));
  }
  h.Tap(kEnter);  // OK: the roll
  assert(ui.View() == groove::SeqView::Roll && ui.PageTab(Scene::Sequence, 0) == "ROLL");
  h.Render();
  h.Tap(kEnter);
  // Played, its slices end when their steps do; nothing is left for the safety net.
  const std::uint32_t orphans = app.EndedOrphanNotes();
  h.Tap(kPlay);
  for (int frame = 0; frame < 120; ++frame)
  {
    h.Frames(1);
    synth::audio::RenderFrames(block.data(), block.size());
  }
  h.Render();
  // Stopped, with the audio running as it does on the device (the note-offs reach the voices at the
  // next block; a wait without rendering left the safety net looking at notes still held, 2026-12-01).
  h.Tap(kPlay);
  for (int frame = 0; frame < 60; ++frame)
  {
    h.Frames(1);
    synth::audio::RenderFrames(block.data(), block.size());
  }
  assert(app.EndedOrphanNotes() == orphans);

  // A project keeps the engine, its sample and its slices: the engine file holds the chop, the
  // .ccproj the sampler on the same file, which firmware without the chop (0.2.1, 0.2.2) opens.
  groove::ProjectUiSettings settings = ui.Settings();
  std::string message;
  assert(app.SaveProject("CHOP TEST", true, settings, message) == groove::SaveResult::Ok);
  const fs::path projects(synth::storage::ProjectDirectory());
  assert(fs::exists(projects / "CHOP TEST.ccx"));
  {
    std::ifstream file(projects / "CHOP TEST.ccproj");
    const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    assert(text.find("\nTRACK 1 3 \"sampler.empty\" \"sampler.empty\" \"16 Slices\" \"CHOPTEST.wav\"\nPARAM 0\n") != std::string::npos);
  }
  std::string error;
  assert(app.SwitchEngine(track, Kind::Juno, error));
  assert(app.LoadProject("CHOP TEST", settings, message));
  assert(app.EngineKind(track) == Kind::Chop && app.Sampler().BuildUiState(track).sampleFileName == "CHOPTEST.wav");
  assert(ParameterValue(app, track, "slice.01.start") == 2000 && ParameterValue(app, track, synth::kChopSlicesId) == 0 &&
         ParameterValue(app, track, "slice.02.mute") == 2);
  // Without its engine file (as a firmware without the chop reads it): the sampler on the same file.
  fs::rename(projects / "CHOP TEST.ccx", projects / "CHOP TEST.ccx.away");
  assert(app.LoadProject("CHOP TEST", settings, message));
  assert(app.EngineKind(track) == Kind::Sampler && app.Sampler().BuildUiState(track).sampleFileName == "CHOPTEST.wav");
  fs::rename(projects / "CHOP TEST.ccx.away", projects / "CHOP TEST.ccx");
  assert(app.LoadProject("CHOP TEST", settings, message) && app.EngineKind(track) == Kind::Chop);
  h.Chord(kTab, Grid(track));

  // REC on SAMPLE: a take recorded on the chop track. Before it ADD / SUB set the microphone's gain;
  // the take has no START and END (kept whole: ADD / SUB do nothing, PLAY previews all of it, ENTER
  // keeps it), and it becomes the file the slices cut.
  {
    namespace sim = CardenzaSim::Input;
    sim::SetMicrophonePresent(true);
    GoToInstrumentPage(h, "SAMPLE");
    h.Render();
    h.Tap(Grid(1));
    assert(h.Modal() != nullptr && h.Modal()->kind == ModalKind::SampleRecord);
    assert(ui.AdjustKeysMean() == groove::AdjustMeaning::Value);
    const int gain = app.Sampler().RecordGainDb();
    h.Tap(kAdd);
    assert(app.Sampler().RecordGainDb() == gain + 1);
    h.Tap(kSub);
    h.Tap(kEnter);
    assert(app.Sampler().BuildUiState(track).recording);
    for (int frame = 0; frame < 20; ++frame)
    {
      sim::FeedMicrophone(735);
      h.Frames();
    }
    h.Tap(kEnter);
    auto take = app.Sampler().BuildUiState(track);
    assert(!take.recording && take.hasDraft && take.frameCount == 20 * 735);
    h.Render();
    assert(ui.AdjustKeysMean() == groove::AdjustMeaning::None);
    const int startBefore = ParameterValue(app, track, "slice.01.start");
    h.Tap(kAdd);
    assert(ParameterValue(app, track, "slice.01.start") == startBefore && h.Modal() != nullptr);
    ui.ComputeLeds(levels);
    assert(levels[groove::KeyIndex(0, 9)] == groove::kLedOff && levels[groove::KeyIndex(0, 10)] == groove::kLedOff &&
           levels[groove::KeyIndex(0, 11)] == groove::kLedHalf && levels[groove::KeyIndex(0, 12)] == groove::kLedHalf &&
           levels[groove::KeyIndex(0, 13)] == groove::kLedOff && levels[groove::KeyIndex(1, 13)] == groove::kLedOff);
    // PLAY: the whole take, not a slice of it. The take plays from its file on the card: its first block
    // comes from the stream's worker thread, which a busy host may run late. The audio renders while it
    // waits, as on the device (at most 2 s; the preview's end follows the app's clock, which does not
    // move meanwhile). Two blocks alone failed a run in four with eight test runs at once.
    h.Tap(kPlay);
    synth::audio::RenderFrames(block.data(), block.size());
    synth::audio::RenderFrames(block.data(), block.size());
    for (int waited = 0; waited < 1000 && synth::audio::ChopPlayhead(track) < 0; ++waited)
    {
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
      synth::audio::RenderFrames(block.data(), block.size());
    }
    assert(app.Sampler().BuildUiState(track).previewing && synth::audio::ChopPlayhead(track) >= 0 &&
           (synth::audio::HeldNotes(track)[synth::kChopWholeFileNote / 32] & (1u << (synth::kChopWholeFileNote % 32))) != 0);
    h.Tap(kEnter);
    h.Frames(3);
    synth::audio::RenderFrames(block.data(), block.size());
    take = app.Sampler().BuildUiState(track);
    assert(h.Modal() == nullptr && take.hasSample && !take.hasDraft && take.frameCount == 20 * 735 && take.sampleFileName != "CHOPTEST.wav");
    assert(ParameterValue(app, track, "slice.01.start") == 2000);
    assert(synth::audio::HeldNotes(track)[synth::kChopWholeFileNote / 32] == 0);
    // The pages draw the take now, not the file before it (CHOPTEST's slices are silent between their
    // bursts, the microphone's sawtooth is loud throughout).
    assert(app.Sampler().WaveformPeaks(track, 0, take.frameCount, peaks.data(), peaks.size()));
    assert(std::all_of(peaks.begin(), peaks.end(), [](std::uint8_t peak) { return peak >= 100; }));
    GoToInstrumentPage(h, "VOICE");
    h.Render();
    sim::SetMicrophonePresent(false);
  }
  assert(app.SwitchEngine(track, Kind::Juno, error));
  h.Chord(kTab, Grid(synth::kDefaultActiveTrack));
}

// WAVE: picked from the engine picker, its pages (graphics drawn in every theme), the cell picker,
// LEDs, the preset browser's audition, playing without leftovers, and a project with its engine file
// (the .ccproj holding the HERA pad older firmware opens).
void TestWave(Harness& h)
{
  auto& app = h.App();
  using Kind = synth::SynthEngineKind;
  namespace fs = std::filesystem;
  const std::size_t track = 1;
  assert(groove::EngineShortName(Kind::Wave) == "WAVE" && groove::EngineCode(Kind::Wave) == "WAV");
  h.Chord(kFn, kEsc);
  h.Wait(1200);
  for (std::size_t other = 0; other < groove::kTrackCount; ++other)
  {
    app.SetTrackMuted(other, false);
    app.SetTrackSoloed(other, false);
  }
  std::array<std::int16_t, 256> block{};
  const auto heard = [&](int blocks) {
    for (int index = 0; index < blocks; ++index)
    {
      h.Frames(1);
      synth::audio::RenderFrames(block.data(), block.size());
    }
  };

  // The picker's seventh tile (in kind order: after MACRO and VOCAL, before CHOP and SFONT), the third on
  // the GRID's second row.
  h.Chord(kTab, Grid(track));
  GoToInstrumentPage(h, "VOICE");
  h.Tap(Grid(0));
  assert(h.Modal() != nullptr && h.Modal()->kind == ModalKind::EnginePicker && h.Modal()->items.size() == 9);
  assert(h.Modal()->items[4].label == "MACRO" && h.Modal()->items[5].label == "VOCAL" && h.Modal()->items[6].label == "WAVE" &&
         h.Modal()->items[7].label == "CHOP" && h.Modal()->items[8].label == "SFONT");
  h.Tap(Grid(6));
  if (h.Modal() != nullptr && h.Modal()->kind == ModalKind::Confirm) h.Tap(kEnter);
  assert(app.EngineKind(track) == Kind::Wave && h.Modal() == nullptr);
  assert(app.Engine(track)->CurrentPresetId() == "wave.ppg" && app.Engine(track)->CurrentPresetName() == "PPG Sweep");
  const auto& ui = app.Ui();
  const std::array<const char*, 10> tabs{{"VOICE", "CHORD", "ARP", "OSC1", "OSC2", "VCF", "ENV", "ENV2", "LFO", "FX"}};
  assert(ui.PageCount(Scene::Instrument) == tabs.size());
  for (std::size_t page = 0; page < tabs.size(); ++page) assert(ui.PageTab(Scene::Instrument, page) == tabs[page]);
  assert(ui.PageName(Scene::Instrument, 3) == "WAVE 1" && ui.PageName(Scene::Instrument, 7) == "MOD EG" && ui.PageName(Scene::Instrument, 8) == "MOD LFO");
  // Every page draws, in every theme.
  for (const os::storage::Theme theme : {os::storage::Theme::Dark, os::storage::Theme::Light, os::storage::Theme::Retro})
  {
    app.SetScreenTheme(theme);
    for (std::size_t page = 0; page < tabs.size(); ++page)
    {
      GoToInstrumentPage(h, tabs[page]);
      h.Render();
    }
  }
  app.SetScreenTheme(os::storage::Theme::Dark);

  // OSC1 (WAVE focused): ADD steps the wave, ENTER steps a choice, FN + ENTER resets it to its default
  // (a saw).
  GoToInstrumentPage(h, "OSC1");
  // (A first press on a cell only focuses it: the page may keep another focus from earlier tests.)
  if (h.State().instrumentFocus[3] != 0) h.Tap(Grid(0));
  assert(h.State().instrumentFocus[3] == 0 && ParameterValue(app, track, "osc1.wave") == synth::wave::kTablePpg);
  h.Tap(kAdd);
  assert(ParameterValue(app, track, "osc1.wave") == synth::wave::kTableSineSaw && app.Engine(track)->DescribeParameterValue("osc1.wave") == "SIN-SAW");
  h.Tap(kEnter);
  assert(ParameterValue(app, track, "osc1.wave") == synth::wave::kTableViral);
  h.Chord(kFn, kEnter);
  assert(ParameterValue(app, track, "osc1.wave") == synth::wave::kSaw && app.Engine(track)->HasEdits());
  h.Render();
  // The cell picker: POS held, the pads are its values.
  h.Down(Grid(1));
  h.Wait(250);
  assert(ui.CellPickerActive());
  h.Tap(Key{0, 1});
  assert(ParameterValue(app, track, "osc1.position") == 0 && h.State().hud.label == "POS");
  h.Tap(Key{3, 8});
  assert(ParameterValue(app, track, "osc1.position") == 127);
  h.Render();
  h.Up(Grid(1));
  // LEDs: the focused cell full, the other parameters half, an empty cell off; the pads a keyboard.
  std::array<std::uint8_t, groove::kKeyCount> levels{};
  ui.ComputeLeds(levels);
  assert(levels[groove::KeyIndex(0, 10)] == groove::kLedFull && levels[groove::KeyIndex(0, 9)] == groove::kLedHalf &&
         levels[groove::KeyIndex(1, 11)] == groove::kLedHalf && levels[groove::KeyIndex(1, 12)] == groove::kLedOff);
  assert(levels[groove::KeyIndex(3, 1)] == groove::kLedHalf);
  // UNISON up to seven copies, no further.
  h.Tap(Grid(5));
  for (int press = 0; press < 9; ++press) h.Tap(kAdd);
  assert(ParameterValue(app, track, "osc1.unison") == synth::wave::kMaxUnison);
  h.Render();
  // OSC2 OFF draws as such; the filter's four types.
  GoToInstrumentPage(h, "OSC2");
  assert(app.Engine(track)->SetParameterValue("osc2.wave", 0));
  h.Render();
  GoToInstrumentPage(h, "VCF");
  if (h.State().instrumentFocus[5] != 0) h.Tap(Grid(0));
  assert(h.State().instrumentFocus[5] == 0 && app.Engine(track)->DescribeParameterValue("vcf.type") == "LP24");
  for (const char* type : {"LP12", "BP", "HP"})
  {
    h.Tap(kAdd);
    assert(app.Engine(track)->DescribeParameterValue("vcf.type") == type);
    h.Render();
  }
  h.Chord(kFn, kEnter);

  // The pads play the track's voices; let go, nothing is held.
  int padNote = 0;
  assert(groove::PadNote(h.State().keyboard, Kind::Wave, 3, 1, padNote));
  heard(32);
  h.Down(Key{3, 1});
  heard(2);
  assert((synth::audio::HeldNotes(track)[static_cast<std::size_t>(padNote) / 32] & (1u << (padNote % 32))) != 0);
  h.Up(Key{3, 1});
  heard(2);
  const synth::audio::NoteSet released = synth::audio::HeldNotes(track);
  assert(std::all_of(released.begin(), released.end(), [](std::uint32_t word) { return word == 0; }));

  // The preset browser tries a sound when it rests, the bottom-left pad's note, and ESC gives the
  // track its own back, edits and all.
  GoToInstrumentPage(h, "VOICE");
  h.Tap(Grid(1));
  // Its sixteen sounds, and the user sounds the key storm (TestNoStuckNotes) may have saved.
  assert(h.Modal() != nullptr && h.Modal()->kind == ModalKind::PresetBrowser && h.Modal()->Count() >= synth::wave::kFactoryPresets.size());
  h.Tap(kSub);
  h.Wait(200);
  assert(h.State().presetAudition.note == padNote && app.Engine(track)->CurrentPresetId() != "wave.ppg");
  h.Render();
  h.Tap(kEsc);
  h.Wait(700);
  assert(h.Modal() == nullptr && app.Engine(track)->CurrentPresetId() == "wave.ppg" && ParameterValue(app, track, "osc1.unison") == synth::wave::kMaxUnison);

  // Played as a pattern of chords and stopped: nothing is left for the safety net.
  (void)app.Sequencer().ClearPatternEvents(track, h.Seq().tracks[track].activePattern);
  const std::array<std::uint8_t, 4> chord{{48, 52, 55, 59}};
  for (std::size_t step = 0; step < 16; step += 2) assert(app.Sequencer().SetStepNotes(track, step, chord.data(), chord.size(), 100));
  const std::uint32_t orphans = app.EndedOrphanNotes();
  h.Tap(kPlay);
  heard(120);
  h.Tap(kPlay);
  heard(60);
  assert(app.EndedOrphanNotes() == orphans);
  const synth::audio::NoteSet held = synth::audio::HeldNotes(track);
  assert(std::all_of(held.begin(), held.end(), [](std::uint32_t word) { return word == 0; }));

  // A project: the engine file holds the WAVE track, the .ccproj a HERA pad with the sound's name.
  groove::ProjectUiSettings settings = ui.Settings();
  std::string message;
  assert(app.SaveProject("WAVE TEST", true, settings, message) == groove::SaveResult::Ok);
  const fs::path projects(synth::storage::ProjectDirectory());
  assert(fs::exists(projects / "WAVE TEST.ccx"));
  {
    std::ifstream file(projects / "WAVE TEST.ccproj");
    const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    assert(text.find("\nTRACK 1 2 \"juno.a11\" \"juno.a11\" \"PPG Sweep\" \"\"\nPARAM 0\n") != std::string::npos);
    std::ifstream engines(projects / "WAVE TEST.ccx");
    const std::string entries((std::istreambuf_iterator<char>(engines)), std::istreambuf_iterator<char>());
    assert(entries.rfind("CARDENZA_ENGINES 1\nTRACK 1 7 \"wave.ppg\" \"wave.ppg\" \"PPG Sweep\" \"\" ", 0) == 0);
  }
  std::string error;
  assert(app.SwitchEngine(track, Kind::Dx7, error));
  assert(app.LoadProject("WAVE TEST", settings, message));
  assert(app.EngineKind(track) == Kind::Wave && app.Engine(track)->CurrentPresetId() == "wave.ppg");
  assert(ParameterValue(app, track, "osc1.unison") == synth::wave::kMaxUnison && ParameterValue(app, track, "osc1.position") == 127 &&
         ParameterValue(app, track, "osc2.wave") == 0 && ParameterValue(app, track, "osc1.wave") == synth::wave::kSaw);
  // Without its engine file (as 0.2.1 / 0.2.2 read it): the HERA pad.
  fs::rename(projects / "WAVE TEST.ccx", projects / "WAVE TEST.ccx.away");
  assert(app.LoadProject("WAVE TEST", settings, message));
  assert(app.EngineKind(track) == Kind::Juno && app.Engine(track)->CurrentPresetId() == "juno.a11");
  fs::rename(projects / "WAVE TEST.ccx.away", projects / "WAVE TEST.ccx");
  assert(app.LoadProject("WAVE TEST", settings, message) && app.EngineKind(track) == Kind::Wave);
  (void)app.Sequencer().ClearPatternEvents(track, h.Seq().tracks[track].activePattern);
  assert(app.SwitchEngine(track, Kind::Juno, error));
  h.Chord(kTab, Grid(synth::kDefaultActiveTrack));
}

// A note held while anything else happens ends when its key does, whatever happened in between.
void TestHeldNotesEnd(Harness& h)
{
  std::array<std::int16_t, 256> block{};
  const auto settle = [&]() { for (int frame = 0; frame < 6; ++frame) { h.Frames(1); synth::audio::RenderFrames(block.data(), block.size()); } };
  const auto silent = [&]() {
    for (std::size_t track = 0; track < synth::kSynthTrackCount; ++track)
    {
      const synth::audio::NoteSet held = synth::audio::HeldNotes(track);
      if (!std::all_of(held.begin(), held.end(), [](std::uint32_t word) { return word == 0; })) return false;
    }
    return true;
  };
  const Key pad{3, 1};
  const auto holdThrough = [&](const char* what, const auto& action) {
    GoToScene(h, 1);
    h.Chord(kTab, Grid(1));
    settle();
    assert(silent());
    h.Down(pad);
    settle();
    assert(!silent());
    action();
    settle();
    h.Up(pad);
    settle();
    if (!silent())
    {
      std::cerr << "note left sounding after: " << what << "\n";
      std::abort();
    }
    while (h.Modal() != nullptr) h.Tap(kEsc);
  };
  holdThrough("a scene change", [&]() { h.Tap(kEsc); h.Tap(kEsc); });
  holdThrough("the scene map", [&]() { h.Chord(kEsc, Grid(1)); });
  holdThrough("a track change", [&]() { h.Tap(kTab); });
  holdThrough("the track map", [&]() { h.Chord(kTab, Grid(3)); });
  holdThrough("a page change", [&]() { h.Tap(kCtrl); });
  holdThrough("the FN menu", [&]() { h.Tap(kFn); h.Tap(kFn); });
  holdThrough("a preset change", [&]() { h.Tap(kAdd); h.Tap(kSub); });
  holdThrough("the preset browser", [&]() { h.Tap(Grid(1)); h.Tap(kAdd); h.Tap(kEnter); });
  holdThrough("an engine change", [&]() { h.Tap(Grid(0)); h.Tap(kAdd); h.Tap(kEnter); h.Tap(Grid(0)); h.Tap(kSub); h.Tap(kEnter); });
  holdThrough("transport", [&]() { h.Tap(kPlay); h.Wait(100); h.Tap(kPlay); });
  holdThrough("an octave change", [&]() {
    GoToSetupPage(h, groove::kSetupKeys);
    h.Tap(Grid(3));
    h.Tap(kAdd);
    h.Tap(kSub);
    h.Tap(kEsc);
  });
  holdThrough("a project change", [&]() {
    GoToSetupPage(h, groove::kSetupProject);
    h.Tap(Grid(2));
    if (h.Modal() != nullptr) h.Tap(kEnter);
    h.Tap(kEsc);
  });
  GoToScene(h, 1);
}

// DEMO-2 as a user's board saved it under the 0.1.0 release (format 6), unchanged.
constexpr const char* kReleaseProject = R"FIXTURE(CARDENZA_PROJECT 6
BUILD CardenzaSynth 1
UI 0 -1 4 0 1 15
MASTER 100
MIX 0 100 0 0
MIX 1 100 0 0
MIX 2 100 0 0
MIX 3 100 0 0
SYSTEM 180
FX 12 7 56 72 100 76 52 36 100 0 64 64 0
KEYS 0 110
PLAYFX 0 0 0 0 3 1 50 0
PLAYFX 1 0 0 0 3 1 50 0
PLAYFX 2 0 0 0 3 1 50 0
PLAYFX 3 0 0 0 3 1 50 0
TRACK 0 4 "drums.808" "drums.808" "808 Kit" ""
PARAM 16
"clap.level" 100
"closed_hat.level" 100
"cowbell.level" 100
"fx.chorus" 2
"fx.crush" 0
"fx.delay" 0
"fx.drive" 12
"fx.filter" 64
"fx.resonance" 20
"fx.reverb" 40
"kick.level" 127
"maraca.level" 100
"master.level" 100
"open_hat.level" 100
"snare.level" 100
"tom.level" 100
TRACK 1 2 "juno.a68" "juno.a68" "Synth Pad" ""
PARAM 29
"dco.lfo" 5
"dco.noise" 0
"dco.pulse" 1
"dco.pwm" 43
"dco.pwm_mode" 0
"dco.range" 1
"dco.saw" 0
"dco.sub" 37
"env.attack" 0
"env.decay" 65
"env.release" 70
"env.sustain" 22
"fx.chorus" 2
"fx.crush" 0
"fx.delay" 0
"fx.drive" 0
"fx.filter" 64
"fx.resonance" 20
"fx.reverb" 0
"lfo.delay" 0
"lfo.rate" 56
"vca.level" 127
"vca.mode" 0
"vcf.cutoff" 37
"vcf.env" 84
"vcf.keyboard" 127
"vcf.lfo" 0
"vcf.polarity" 0
"vcf.resonance" 0
TRACK 2 2 "juno.b78" "juno.b78" "Brassy Organ" ""
PARAM 29
"dco.lfo" 0
"dco.noise" 0
"dco.pulse" 1
"dco.pwm" 68
"dco.pwm_mode" 0
"dco.range" 0
"dco.saw" 1
"dco.sub" 56
"env.attack" 0
"env.decay" 36
"env.release" 0
"env.sustain" 109
"fx.chorus" 1
"fx.crush" 0
"fx.delay" 0
"fx.drive" 0
"fx.filter" 64
"fx.resonance" 20
"fx.reverb" 0
"lfo.delay" 0
"lfo.rate" 16
"vca.level" 127
"vca.mode" 0
"vcf.cutoff" 8
"vcf.env" 87
"vcf.keyboard" 52
"vcf.lfo" 0
"vcf.polarity" 0
"vcf.resonance" 0
TRACK 3 3 "sampler.empty" "sampler.empty" "Empty Slot" ""
PARAM 18
"amp.level" 96
"env.attack" 4
"env.release" 18
"filter.cutoff" 96
"filter.resonance" 18
"fx.chorus" 0
"fx.crush" 0
"fx.delay" 0
"fx.drive" 0
"fx.filter" 64
"fx.resonance" 20
"fx.reverb" 0
"sample.end" 127
"sample.gain" 96
"sample.loop" 0
"sample.root" 60
"sample.start" 0
"sample.tune" 0
SEQ 100 50
T 3 2 110 24 1 0 16
NOTES 14
0 0 36 127 96 0
0 4 42 110 28 0
0 10 36 110 31 2
0 12 42 110 24 0
1 0 36 110 20 1
1 1 36 110 22 2
1 6 39 110 25 2
1 8 36 110 24 0
1 12 42 110 24 0
2 0 36 110 24 0
2 4 39 110 24 0
2 8 36 110 24 0
2 10 36 110 24 0
2 12 39 110 24 0
T 4 2 110 24 1 0 16
NOTES 28
0 0 73 110 72 0
0 2 80 110 24 0
0 4 76 110 24 0
0 6 73 110 24 0
0 10 75 110 24 0
0 12 76 110 24 0
0 14 68 110 36 0
1 0 69 110 72 0
1 2 80 110 24 0
1 4 76 110 24 0
1 6 73 110 24 0
1 10 76 110 24 0
1 12 78 110 24 0
1 14 73 110 36 0
2 0 66 110 72 0
2 2 80 110 24 0
2 4 76 110 24 0
2 6 73 110 24 0
2 10 78 110 24 0
2 12 80 110 24 0
2 14 73 110 36 0
3 0 74 110 72 0
3 2 78 110 24 0
3 4 81 110 24 0
3 6 83 110 24 0
3 10 78 110 24 0
3 12 81 110 24 0
3 14 83 110 36 0
T 1 0 110 24 1 0 16
NOTES 0
T 1 0 110 24 1 0 16
NOTES 0
SONG 4 1
R 2 0 0 0 2
R 2 1 0 0 2
R 2 2 0 0 2
R 2 3 0 0 2
END
)FIXTURE";

// The 0.1.0 release kept its projects and samples in <card>/CardenzaSynth/{Projects,Samples} (storage
// protocol 2), which moves as it is into <card>/Apps/CardenzaSynth at the start (os::storage): they are
// listed and load as they are. Its session handover file is not read or changed.
void TestReleaseProjects(Harness& h)
{
  namespace fs = std::filesystem;
  auto& app = h.App();
  const fs::path release = fs::path(Device::Storage::AppPath());
  const fs::path ours = fs::path(synth::storage::ProjectDirectory());
  assert(fs::equivalent(ours, release / "Projects"));
  const auto write = [](const fs::path& path, const std::string& text) {
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << text;
  };
  const auto read = [](const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(file), {});
  };
  const auto listed = [&](const std::string& name) {
    const auto projects = app.ListProjects();
    return std::find(projects.begin(), projects.end(), name) != projects.end();
  };
  for (const char* name : {"DEMO-1", "DEMO-2", "DRUM SET", "SONG1995"}) write(ours / (std::string(name) + ".ccproj"), kReleaseProject);
  write(release / "Session" / "session.cfg", "pending=1");
  for (const char* name : {"DEMO-1", "DEMO-2", "DRUM SET", "SONG1995"}) assert(listed(name));
  // Loading it from FILES: the notes are there, on the track they were on.
  GoToSetupPage(h, groove::kSetupFiles);
  const auto& projects = h.State().projects;
  const std::size_t index = static_cast<std::size_t>(std::find(projects.begin(), projects.end(), "DEMO-1") - projects.begin());
  assert(index < projects.size());
  while (h.State().fileCursor < index) h.Tap(kSub);
  while (h.State().fileCursor > index) h.Tap(kAdd);
  assert(h.State().fileCursor == index);
  h.Tap(kEnter);
  if (h.Modal() != nullptr) h.Tap(kEnter);
  assert(h.State().projectName == "DEMO-1");
  // All four tracks as they were: the sounds with their changes, the patterns, the notes.
  assert(app.EngineKind(0) == synth::SynthEngineKind::Drums && app.EngineKind(1) == synth::SynthEngineKind::Juno);
  assert(app.EngineKind(2) == synth::SynthEngineKind::Juno && app.EngineKind(3) == synth::SynthEngineKind::Sampler);
  const auto parameter = [&](std::size_t track, const char* id) {
    synth::SynthParameterInfo info;
    assert(app.Engine(track)->GetParameterInfo(id, info));
    return info.value;
  };
  assert(parameter(1, "env.sustain") == 22 && parameter(1, "env.release") == 70 && parameter(1, "vca.level") == 127);
  assert(parameter(1, "fx.chorus") == 2 && parameter(1, "dco.saw") == 0 && parameter(1, "dco.sub") == 37);
  assert(h.Seq().bpm == 100);
  assert(app.Sequencer().ActivePattern(0) == 2 && app.Sequencer().ActivePattern(1) == 2);
  std::array<synth::SynthSequencer::StepNoteView, 8> notes{};
  assert(app.Sequencer().StepNoteEvents(1, 0, notes) == 1 && notes[0].note == 66 && notes[0].lengthPulses == 72);
  assert(app.Sequencer().StepNoteEvents(0, 4, notes) == 1 && notes[0].note == 39);
  // Saving it writes it in place, in the current format, and the list shows it once.
  h.Chord(kFn, Key{2, 3});  // S
  assert(read(ours / "DEMO-1.ccproj").rfind("CARDENZA_PROJECT 8\n", 0) == 0);
  { const auto all = app.ListProjects(); assert(std::count(all.begin(), all.end(), std::string("DEMO-1")) == 1); }
  assert(read(ours / "DEMO-2.ccproj") == kReleaseProject);
  // A new project goes there too.
  GoToSetupPage(h, groove::kSetupProject);
  h.Tap(Grid(2));  // NEW
  if (h.Modal() != nullptr) h.Tap(kEnter);
  h.Chord(kFn, Key{2, 3});  // S
  assert(fs::exists(ours / (h.State().projectName + ".ccproj")));
  // The release's samples are the samples.
  assert(fs::equivalent(fs::path(synth::storage::SampleDirectory()), release / "Samples"));
  write(release / "Samples" / "OLD-KICK.wav", "riff");
  { const auto all = app.ListSamples(); assert(std::count(all.begin(), all.end(), std::string("OLD-KICK.wav")) == 1); }
  // The release's session file is left alone.
  assert(read(release / "Session" / "session.cfg") == "pending=1");
  for (const char* name : {"DEMO-2", "DRUM SET", "SONG1995"}) fs::remove(ours / (std::string(name) + ".ccproj"));
  fs::remove(release / "Samples" / "OLD-KICK.wav");
  fs::remove(release / "Session" / "session.cfg");
  GoToScene(h, 1);
}

// The device heap is small (no PSRAM, about 40 KB free while it plays): loading a project or NEW once
// built all four new engines beside the four playing and ran out, which ended the program (a user's
// DEMO-2 from 0.1.0, 2026-11-03). With too little room both say so and change nothing.
std::size_t gHeapFree = 0, gHeapLargest = 0;
void FakeHeap(std::size_t& freeBytes, std::size_t& largestBlock)
{
  freeBytes = gHeapFree;
  largestBlock = gHeapLargest;
}

void TestLoadWithoutMemory(Harness& h)
{
  namespace fs = std::filesystem;
  auto& app = h.App();
  const fs::path release = fs::path(synth::storage::ProjectDirectory());
  fs::create_directories(release);
  std::ofstream(release / "DEMO-2.ccproj", std::ios::binary) << kReleaseProject;
  GoToSetupPage(h, groove::kSetupProject);
  h.Tap(Grid(2));  // NEW: the default kinds, one of them a DX7
  if (h.Modal() != nullptr) h.Tap(kEnter);
  const std::string name = h.State().projectName;
  const auto kinds = [&] {
    std::array<synth::SynthEngineKind, synth::kSynthTrackCount> result{};
    for (std::size_t track = 0; track < result.size(); ++track) result[track] = app.EngineKind(track);
    return result;
  };
  const auto before = kinds();
  assert(before[2] == synth::SynthEngineKind::Dx7);
  const auto load = [&] {
    GoToSetupPage(h, groove::kSetupFiles);
    const auto& projects = h.State().projects;
    const std::size_t index = static_cast<std::size_t>(std::find(projects.begin(), projects.end(), "DEMO-2") - projects.begin());
    assert(index < projects.size());
    while (h.State().fileCursor < index) h.Tap(kSub);
    while (h.State().fileCursor > index) h.Tap(kAdd);
    h.Tap(kEnter);
    if (h.Modal() != nullptr) h.Tap(kEnter);
  };
  // A note of the current project: a load that fails after making room for itself (its patterns
  // wait in the autosave) brings it back.
  const std::uint8_t note = 64;
  assert(app.Sequencer().SetStepNotes(1, 5, &note, 1, 100));
  const auto hasNote = [&] {
    std::array<synth::SynthSequencer::StepNoteView, 8> notes{};
    return app.Sequencer().StepNoteEvents(1, 5, notes) == 1 && notes[0].note == note;
  };
  // Too little: NO MEMORY, and the session is as it was.
  gHeapFree = gHeapLargest = 18 * 1024;
  app.UseHeapProbe(&FakeHeap);
  load();
  assert(h.State().toast.text == "NO MEMORY");
  assert(h.State().projectName == name && kinds() == before && hasNote());
  GoToSetupPage(h, groove::kSetupProject);
  h.Tap(Grid(2));
  if (h.Modal() != nullptr) h.Tap(kEnter);
  assert(h.State().toast.text == "NO MEMORY" && kinds() == before && hasNote());
  // A free heap broken into blocks too small for the largest piece of an engine.
  gHeapFree = 200 * 1024;
  gHeapLargest = 1024;
  h.Tap(Grid(2));
  if (h.Modal() != nullptr) h.Tap(kEnter);
  assert(h.State().toast.text == "NO MEMORY" && kinds() == before);
  // Enough: DEMO-2 loads as it was saved.
  gHeapFree = 64 * 1024;
  gHeapLargest = 32 * 1024;
  load();
  assert(h.State().projectName == "DEMO-2");
  assert(app.EngineKind(0) == synth::SynthEngineKind::Drums && app.EngineKind(1) == synth::SynthEngineKind::Juno);
  assert(app.EngineKind(2) == synth::SynthEngineKind::Juno && app.EngineKind(3) == synth::SynthEngineKind::Sampler);
  assert(ParameterValue(app, 1, "env.sustain") == 22 && ParameterValue(app, 2, "vcf.cutoff") == 8);
  app.UseHeapProbe(nullptr);
  fs::remove(release / "DEMO-2.ccproj");
  GoToScene(h, 1);
}

void TestRenderSmoke(Harness& h)
{
  // Every scene and page renders; the left strips and header are always drawn.
  for (int scene = 1; scene <= 3; ++scene)
  {
    GoToScene(h, scene);
    const std::size_t pages = h.App().Ui().PageCount(h.State().scene);
    for (std::size_t page = 0; page < pages; ++page)
    {
      h.Wait(200);
      h.Render();
      const auto frame = Device::Display::CurrentFrameBuffer();
      bool content = false;
      for (int y = groove::theme::kContentY; y < groove::theme::kContentBottom && !content; ++y)
        for (int x = groove::theme::kContentX; x < groove::theme::kContentRight; ++x)
          if (frame.pixels[static_cast<std::size_t>(y) * frame.width + x] != 0) { content = true; break; }
      assert(content);
      h.Tap(kCtrl);
    }
  }
  h.Down(kEsc);
  h.Wait(300);
  h.Render();
  h.Up(kEsc);

  // Informational: render cost of a steady frame versus a scene-slide frame (both scenes drawn).
  using Clock = std::chrono::steady_clock;
  auto timeFrames = [&](int frames) {
    const auto start = Clock::now();
    for (int index = 0; index < frames; ++index) h.Render();
    return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count() / frames;
  };
  GoToScene(h, 2);
  h.Wait(400);
  const auto steady = timeFrames(200);
  h.Chord(kEsc, Digit(3));
  gNow -= 32;  // stay inside the 260 ms slide while timing it
  const auto sliding = timeFrames(200);
  std::cout << "render us: steady " << steady << ", scene slide " << sliding << "\n";
}

}  // namespace

// A computer on USB: MIDI channels 1-4 play tracks 1-4 and those notes have an owner (the safety net
// leaves them alone); a disconnect ends them; what the device plays goes back out, track n on channel n.
void TestComputerMidi(Harness& h)
{
  auto& app = h.App();
  std::array<std::int16_t, 256> block{};
  const auto settle = [&](int frames) {
    for (int frame = 0; frame < frames; ++frame)
    {
      h.Frames(1);
      synth::audio::RenderFrames(block.data(), block.size());
    }
  };
  const auto held = [](std::size_t track, std::uint8_t note) {
    return (synth::audio::HeldNotes(track)[note / 32] & (1u << (note % 32))) != 0;
  };
  std::uint8_t packet[4];
  while (CardenzaSim::Input::TakeDeviceMidi(packet)) {}
  std::string error;
  assert(app.EngineKind(1) == synth::SynthEngineKind::Juno || app.SwitchEngine(1, synth::SynthEngineKind::Juno, error));
  // A solo left by an earlier test would keep track 2 quiet.
  for (std::size_t track = 0; track < synth::kSynthTrackCount; ++track)
  {
    app.SetTrackSoloed(track, false);
    app.SetTrackMuted(track, false);
  }
  settle(4);
  const std::uint32_t orphansBefore = app.EndedOrphanNotes();
  CardenzaSim::Input::SetComputerConnected(true);
  const std::uint8_t on[4] = {0x09, 0x91, 64, 100};  // channel 2: track 2
  CardenzaSim::Input::SendComputerMidi(on);
  settle(80);  // longer than the safety net takes to confirm
  assert(held(1, 64) && app.EndedOrphanNotes() == orphansBefore);
  const std::uint8_t off[4] = {0x08, 0x81, 64, 0};
  CardenzaSim::Input::SendComputerMidi(off);
  settle(4);
  assert(!held(1, 64));
  CardenzaSim::Input::SendComputerMidi(on);
  settle(4);
  assert(held(1, 64));
  CardenzaSim::Input::SetComputerConnected(false);
  settle(4);
  assert(!held(1, 64) && app.EndedOrphanNotes() == orphansBefore);
  // The pads go out on the current track's channel.
  CardenzaSim::Input::SetComputerConnected(true);
  GoToScene(h, 1);
  h.Chord(kTab, Key{0, 10});  // track 2
  h.Down(Key{3, 1});  // C3
  h.Up(Key{3, 1});
  bool noteOn = false, noteOff = false;
  while (CardenzaSim::Input::TakeDeviceMidi(packet))
  {
    noteOn = noteOn || packet[1] == 0x91;
    noteOff = noteOff || packet[1] == 0x81;
  }
  assert(noteOn && noteOff);
  CardenzaSim::Input::SetComputerConnected(false);
  settle(4);
}

// SETUP LINK: in step with devices nearby. The radio only starts while nothing plays; then PLAY, STOP and the tempo are
// everyone's, OWN keeps this device's start to itself, and a lesson or OFF ends it.
void TestLink(Harness& h)
{
  using namespace CardenzaSim::Input;
  auto& app = h.App();
  auto& ui = app.Ui();
  auto& sequencer = app.Sequencer();
  const auto run = [&](int ms) {
    for (int past = 0; past < ms; past += 10)
    {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
      h.Frames(1);
    }
  };
  sequencer.Stop();
  app.SetLink(false);  // an earlier test turned every setting
  h.Frames(2);
  assert(!app.LinkOn() && !sequencer.Playing());
  GoToScene(h, 0);
  h.Chord(kCtrl, Key{1, 9});  // the fifth page
  assert(ui.PageTab(groove::Scene::Setup, ui.CurrentPage()) == "LINK");
  SetLinkNeighbour("SYNTH E5BC", -60, false);

  // Turned on while it plays: the radio waits for the STOP.
  h.Tap(kPlay);
  assert(sequencer.Playing());
  if (ui.State().settingsFocus[2] != 0) h.Tap(Key{0, 9});
  h.Tap(kEnter);
  assert(app.LinkOn());
  run(100);
  assert(!app.QueryLink().status.running && app.QueryLink().waiting == groove::LinkWait::Playing && sequencer.Playing());
  // It comes on once the keys have rested, on every screen.
  const auto rested = [&] {
    run(2100);
    return app.QueryLink().status.running;
  };
  h.Tap(kPlay);
  run(60);
  assert(!app.QueryLink().status.running && app.QueryLink().waiting == groove::LinkWait::Starting);
  assert(rested() && app.QueryLink().status.members == 0 && !sequencer.Playing());

  // By itself PLAY and STOP are as ever, at once, and the radio is off while it plays.
  h.Tap(kPlay);
  assert(sequencer.Playing());
  run(30);
  assert(sequencer.Playing() && !app.QueryLink().status.running && app.QueryLink().waiting == groove::LinkWait::Playing);
  run(2100);
  assert(sequencer.Playing() && !app.QueryLink().status.running);
  h.Tap(kPlay);
  run(30);
  assert(!sequencer.Playing());
  assert(rested());
  // Something that does not fit gets its memory, only from a device that is in no group.
  assert(memory::AskForRoom() && !app.QueryLink().status.running && !memory::AskForRoom());
  assert(rested());

  // Linked: the other one's PLAY, STOP and tempo; a changed tempo is a change of the project.
  // Nothing links by itself. Laid on this device: a question, and an ENTER in the moment it appears is no answer.
  const auto screen = [&](groove::LinkStage stage) {
    return h.Modal() != nullptr && h.Modal()->kind == ModalKind::Link && h.Modal()->linkStage == stage;
  };
  const auto asked = [&] { return screen(groove::LinkStage::Asked); };
  const auto waits = [&] { return screen(groove::LinkStage::Waiting); };
  const auto members = [&] { return app.QueryLink().status.members; };
  SetLinkNeighbour("SYNTH E5BC", -25, false);
  run(30);
  assert(!asked());
  SetLinkNeighbour("SYNTH E5BC", -2, false);
  run(30);
  assert(asked() && h.Modal()->title == "SYNTH E5BC" && members() == 0);
  h.Tap(kEnter);
  assert(asked() && members() == 0);
  h.Tap(kEsc);
  run(30);
  assert(!asked() && members() == 0 && app.QueryLink().status.waiting == 0);
  // Yes here waits for the yes there.
  SetLinkNeighbour("SYNTH E5BC", -60, false);
  SetLinkNeighbour("SYNTH E5BC", -2, false);
  run(700);
  h.Tap(kEnter);
  run(30);
  assert(waits() && members() == 0 && app.QueryLink().status.waiting != 0);
  Settle(h);
  assert(Led(h, kEnter) == kOff && Led(h, kAdd) == kOff && Led(h, kSub) == kOff && Led(h, kEsc) != kOff);
  // It is the other one's turn: ENTER says nothing more. Its no stands for a moment, then the screen is back.
  h.Tap(kEnter);
  assert(waits());
  NeighbourAnswers("SYNTH E5BC", false);
  run(30);
  assert(members() == 0 && screen(groove::LinkStage::SaidNo));
  run(1700);
  assert(h.Modal() == nullptr);
  // From the list: its GRID key asks, on the same screen, and ESC takes it back. A second device does not move the
  // first one's key.
  SetLinkNeighbour("SYNTH E5BC", -60, false);
  SetLinkNeighbour("SYNTH E3FC", -70, false);
  run(30);
  h.Tap(Key{2, 9});
  run(30);
  assert(app.QueryLink().status.waiting == app.QueryLink().status.peers[0].id && waits() && h.Modal()->title == "SYNTH E5BC");
  h.Tap(kEsc);
  run(30);
  assert(app.QueryLink().status.waiting == 0 && members() == 0 && h.Modal() == nullptr);
  // No answer will come from one that is gone: it says so, and any key puts it away.
  h.Tap(Key{2, 9});
  run(30);
  assert(waits());
  SetLinkNeighbour("", 0, false);
  run(30);
  assert(screen(groove::LinkStage::NoAnswer) && app.QueryLink().status.waiting == 0);
  h.Tap(kEnter);
  assert(h.Modal() == nullptr && members() == 0);
  SetLinkNeighbour("SYNTH E5BC", -60, false);
  SetLinkNeighbour("SYNTH E3FC", -70, false);
  run(30);
  h.Tap(Key{3, 12});  // no device there
  assert(app.QueryLink().status.waiting == 0 && h.Modal() == nullptr);
  // Asked by the other one, on any screen; it changes its mind: the question goes. Never over a pop-up.
  NeighbourAnswers("SYNTH E5BC", true);
  run(30);
  assert(asked());
  Settle(h);
  assert(Led(h, kAdd) == kOff && Led(h, kSub) == kOff);
  NeighbourAnswers("SYNTH E5BC", false);
  run(30);
  assert(!asked());
  h.Tap(kFn);
  assert(ui.State().modals.size() == 1);
  NeighbourAnswers("SYNTH E5BC", true);
  run(30);
  assert(ui.State().modals.size() == 1 && !asked());
  h.Tap(kFn);
  run(30);
  assert(asked());
  run(700);
  h.Tap(kEnter);
  run(30);
  assert(members() == 2 && h.Modal() == nullptr && ui.State().linkedAt != 0 && ui.State().linkedWith == "SYNTH E5BC");
  // From here on the radio comes first: neither PLAY nor whoever needs memory takes it.
  assert(!memory::AskForRoom() && app.QueryLink().status.running && members() == 2);
  NeighbourPlays(true);
  run(30);
  assert(sequencer.Playing());
  NeighbourTempo(97000);
  run(30);
  assert(sequencer.Tempo() == 97 && ui.State().dirty);
  NeighbourPlays(false);
  run(30);
  assert(!sequencer.Playing());
  h.Tap(kPlay);
  run(2100);
  assert(sequencer.Playing() && app.QueryLink().status.playing && members() == 2);
  sequencer.SetTempo(120);
  run(30);
  assert(app.QueryLink().status.milliBpm == 120000);
  // Everything silenced here is a STOP for all.
  h.Chord(kFn, kEsc);
  run(30);
  assert(!sequencer.Playing() && !app.QueryLink().status.playing);

  // OWN: the others' STOP and PLAY pass by; this device starts on the shared bar line.
  app.SetLinkPlay(os::storage::LinkPlay::Own);
  NeighbourPlays(true);
  run(30);
  assert(!sequencer.Playing());
  h.Tap(kPlay);
  run(30);
  assert(sequencer.Playing());
  NeighbourPlays(false);
  run(30);
  assert(sequencer.Playing());
  h.Tap(kPlay);
  run(30);
  assert(!sequencer.Playing());
  app.SetLinkPlay(os::storage::LinkPlay::Shared);

  // LEAVE (the FN menu), then OFF: this device's own clock again.
  h.Chord(kFn, Key{0, 10});
  run(30);
  assert(app.QueryLink().status.running && app.QueryLink().status.members == 0);
  app.SetLink(false);
  run(30);
  assert(!app.QueryLink().status.running && app.QueryLink().waiting == groove::LinkWait::None);
  h.Tap(kPlay);
  run(30);
  assert(sequencer.Playing());
  h.Tap(kPlay);
  SetLinkNeighbour("", 0, false);
  // No radio: said so, nothing else happens.
  SetLinkRadio(false);
  app.SetLink(true);
  run(2100);
  assert(app.QueryLink().waiting == groove::LinkWait::NoRadio);
  SetLinkRadio(true);
  app.SetLink(false);
  run(30);
  GoToScene(h, 1);
}

// The guide: a lesson page sets the working state aside in a practice project, drives the device,
// follows its keys and state, and the working state comes back however the lesson ends.
void TestGuide(Harness& h)
{
  auto& app = h.App();
  auto& ui = app.Ui();
  std::vector<std::string> heard;
  const auto listen = [&]() {
    std::string message;
    while (CardenzaSim::Input::TakeDeviceApp(message)) heard.push_back(message);
  };
  const auto send = [&](const std::string& text) {
    CardenzaSim::Input::SendComputerApp(text);
    h.Frames(2);
    listen();
  };
  const auto sent = [&](const std::string& text) { return std::find(heard.begin(), heard.end(), text) != heard.end(); };
  // The last state, and one field of it ('n' is the page tab: not a number).
  const auto state = [&]() {
    for (auto it = heard.rbegin(); it != heard.rend(); ++it)
      if (it->rfind("GS", 0) == 0) return it->substr(2);
    return std::string();
  };
  const auto field = [&](char name) {
    const std::string text = state();
    const std::size_t at = text.find(name);
    assert(at != std::string::npos);
    return std::atoi(text.c_str() + at + 1);
  };
  const auto hits = [&](std::size_t track) {
    std::size_t count = 0;
    std::array<synth::SynthSequencer::StepNoteView, 8> notes{};
    for (std::size_t step = 0; step < 16; ++step) count += app.Sequencer().StepNoteEvents(track, step, notes) > 0 ? 1 : 0;
    return count;
  };
  listen();
  heard.clear();
  // The user's keyboard is CHROMA (every pad a semitone): the lessons play with it.
  const auto setLayout = [&](groove::KeyboardLayout layout, Key step) {
    GoToSetupPage(h, groove::kSetupKeys);
    h.Tap(Grid(0));  // LAYOUT
    for (int tries = 0; tries < 4 && h.State().keyboard.layout != layout; ++tries) h.Tap(step);
    assert(h.State().keyboard.layout == layout);
    h.Tap(kEsc);
  };
  setLayout(groove::KeyboardLayout::Chromatic, kAdd);
  // The working state: SEQ, T1 with one hit on step 3.
  GoToScene(h, 2);
  h.Chord(kTab, Grid(0));
  const std::uint8_t kick = 36;
  // One pattern, whatever the tests before left on T1 (the key storm makes some).
  app.Sequencer().SetActiveTrack(0);
  (void)app.Sequencer().SelectOrCreatePattern(0);
  while (app.Sequencer().PatternCount(0) > 1) assert(app.Sequencer().DeletePattern(app.Sequencer().PatternCount(0) - 1));
  for (std::size_t step = 0; step < 16; ++step) (void)app.Sequencer().SetStepNotes(0, step, &kick, 0, 100);
  assert(app.Sequencer().SetStepNotes(0, 2, &kick, 1, 100));
  assert(hits(0) == 1);

  send("G?");
  assert(sent("G!1 g0"));
  // Keys are not reported, nor do the guide's commands work, before it starts.
  send("GLs3");
  assert(h.State().scene == Scene::Sequence);
  send("GE");
  assert(sent("GE1") && ui.Guide());
  // A fresh practice project on INSTR VOICE, T1.
  assert(field('s') == 1 && field('p') == 0 && field('t') == 0 && field('h') == 0 && hits(0) == 0);
  assert(state().find("nVOICE") != std::string::npos);
  h.Render();

  // The practice project has the user's keyboard; f1 gives a lesson a new project's (PIANO). Its pages are
  // those of a new start: SETUP opens on PROJECT, though the user left it on KEYS.
  assert(field('z') == 2);
  send("GLs0");
  assert(field('s') == 0 && field('p') == 0);
  // Every pad of the hint lights, all 32 in two messages (one holds 29: kAppMessageSize), and none the
  // keyboard leaves silent: PIANO's gaps stay dark.
  const auto hex = [](std::size_t key) { return std::string(1, "0123456789abcdef"[key / 16]) + "0123456789abcdef"[key % 16]; };
  std::string first = "GH", rest = "G+";
  std::size_t listed = 0;
  for (std::size_t row = 0; row < 4; ++row)
    for (std::size_t column = 1; column <= 8; ++column) (listed++ < 29 ? first : rest) += hex(groove::KeyIndex(row, column));
  assert(first.size() <= Device::USB::kAppMessageSize);
  const auto padsFull = [&]() {
    groove::LedFrame frame{};
    ui.ComputeLeds(frame);
    std::uint64_t full = 0;
    for (std::size_t row = 0; row < 4; ++row)
      for (std::size_t column = 1; column <= 8; ++column)
        if (frame[groove::KeyIndex(row, column)].level == groove::kLedFull) full |= std::uint64_t{1} << groove::KeyIndex(row, column);
    return full;
  };
  send("GLs1p0t2");
  send(first);
  send(rest);
  assert(std::bitset<64>(padsFull()).count() == 32);
  send("GLr1f1s1p0t2");
  assert(field('z') == 0 && h.State().track == 1);
  send(first);
  send(rest);
  const std::uint64_t lit = padsFull();
  assert(std::bitset<64>(lit).count() == 26);
  for (const std::size_t row : {0u, 2u})
    for (const std::size_t column : {1u, 4u, 8u}) assert(((lit >> groove::KeyIndex(row, column)) & 1u) == 0);
  assert(((lit >> groove::KeyIndex(3, 8)) & 1u) != 0);  // from G+
  send("GLr1s1p0t1");
  assert(field('z') == 2 && field('t') == 0);
  send("GH");

  // The hint, as the lesson page shows it: ESC and ADD full, every other key no brighter than half; on
  // the device the two edge keys go full too (otherwise held to the dimmest glow). While the step waits
  // (GH) they blink slowly; once it is learned (GT) they stay lit. Only while the guide runs.
  const auto settle = [&]() {
    for (int frame = 0; frame < 20; ++frame)
    {
      h.Frames(1);
      app.UpdateLeds();
    }
  };
  const auto hintIs = [&](groove::LedEffect effect) {
    groove::LedFrame frame{};
    ui.ComputeLeds(frame);
    for (std::size_t index = 0; index < groove::kKeyCount; ++index)
    {
      const bool hinted = index == 0 || index == 13;
      assert(!hinted || frame[index].effect == effect);
      assert(hinted ? frame[index].level == groove::kLedFull : frame[index].level <= groove::kLedHalf);
    }
  };
  send("GH000d");
  hintIs(groove::LedEffect::Hint);
  settle();
  // Blinking: lit and dark in turn, half a second each, ADD with ESC; the other edge keys stay dim.
  bool seenLit = false, seenDark = false;
  for (int look = 0; look < 12; ++look)
  {
    h.Wait(130);
    app.UpdateLeds();
    const std::uint8_t esc = Device::LED::Brightness(0, 0);
    seenLit = seenLit || esc == groove::kLedFull;
    seenDark = seenDark || esc == 0;
    assert(Device::LED::Brightness(1, 0) <= groove::kLedEdgeMax);
  }
  assert(seenLit && seenDark);
  send("GT000d");
  hintIs(groove::LedEffect::Steady);
  settle();
  for (int look = 0; look < 6; ++look)
  {
    h.Wait(130);
    app.UpdateLeds();
    assert(Device::LED::Brightness(0, 0) == groove::kLedFull && Device::LED::Brightness(0, 13) == groove::kLedFull);
  }
  send("GH");
  settle();
  assert(ui.GuideHint() == 0 && Device::LED::Brightness(0, 0) <= groove::kLedEdgeMax);

  // Keys the user presses go to the page; keys the page presses do not come back.
  heard.clear();
  h.Tap(kTab);
  listen();
  assert(sent("GK0e1") && sent("GK0e0"));
  h.Frames(4);
  listen();
  assert(field('t') == 1);
  heard.clear();
  send("GK0e1");
  send("GK0e0");
  h.Frames(4);
  listen();
  assert(!sent("GK0e1") && field('t') == 2);

  // A lesson start: SEQ on T1, where hits written by the page's keys count.
  send("GLs2p0t1");
  assert(field('s') == 2 && field('t') == 0 && h.State().track == 0);
  const std::string pad = "GK" + std::string(1, "0123456789abcdef"[groove::KeyIndex(3, 2) / 16]) + "0123456789abcdef"[groove::KeyIndex(3, 2) % 16];
  send(pad + "1");
  send("GK091");
  send("GK090");
  send(pad + "0");
  h.Frames(4);
  listen();
  assert(field('h') == 1 && hits(0) == 1);
  // The song lessons' song so far: the beat (d1), its busier copy that T1 stays on (d2), the chords
  // on T3 (d3), the tune on T2 (d4).
  send("GLd1s2p0t1");
  assert(field('s') == 2 && field('q') == 1 && field('h') == 8 && field('g') == 0);
  send("GLd4s3p1t1");
  assert(field('s') == 3 && field('p') == 1 && field('q') == 2 && field('w') == 1 && field('h') == 8 && field('g') == 0);
  {
    std::array<synth::SynthSequencer::StepNoteView, 8> chord{};
    assert(app.Sequencer().StepNoteEvents(0, 0, chord) == 2 && app.Sequencer().StepNoteEvents(2, 0, chord) == 3 &&
           app.Sequencer().StepNoteEvents(1, 14, chord) == 1 && chord[0].note == 60);
  }

  // The end: the working state is back, where the user left it.
  send("GX");
  assert(sent("GX") && !ui.Guide());
  // The user's pages are theirs again: SETUP where they left it.
  assert(h.State().page[static_cast<std::size_t>(Scene::Setup)] == groove::kSetupKeys);
  assert(h.State().scene == Scene::Sequence && h.State().track == 0 && hits(0) == 1);
  std::array<synth::SynthSequencer::StepNoteView, 8> notes{};
  assert(app.Sequencer().StepNoteEvents(0, 2, notes) == 1 && app.Sequencer().PatternCount(0) == 1);
  assert(ui.GuideHint() == 0);

  // A page that goes quiet ends the guide by itself.
  send("GE");
  assert(ui.Guide() && hits(0) == 0);
  heard.clear();
  h.Wait(31000);
  listen();
  assert(!ui.Guide() && sent("GX") && hits(0) == 1);
  // While nothing runs, messages without G are ignored, and a guide message after the end is too.
  send("GH000d");
  assert(ui.GuideHint() == 0);
  setLayout(groove::KeyboardLayout::Piano, kSub);
}

// Every cell of every page of every scene, on every engine, stopped and playing: moved both ways, in
// big steps to both ends, ENTER, picked from the pads; then every parameter of every engine at both ends,
// and every preset. Whatever falls over here shows as an assertion or under ASan. Running out of memory
// does not show on a host: see the on-board sweep in Applications/Synth/StressTest.cpp.
// MACRO (the Plaits engine) through the UI: the picker's fifth tile (the first of the GRID's second row),
// its pages and their graphics in every case they draw, the cell picker over its 24 models, a note
// played and ended, its preset list, and a project keeping it (the engine file holds MACRO, the .ccproj a
// HERA pad of the same name, which firmware without MACRO opens).
void TestMacro(Harness& h)
{
  auto& app = h.App();
  using Kind = synth::SynthEngineKind;
  namespace fs = std::filesystem;
  const std::size_t track = 1;
  assert(groove::EngineShortName(Kind::Plaits) == "MACRO" && groove::EngineCode(Kind::Plaits) == "MAC");
  std::array<std::int16_t, 256> block{};
  const auto loudest = [&](int blocks) {
    int peak = 0;
    for (int index = 0; index < blocks; ++index)
    {
      h.Frames(1);
      synth::audio::RenderFrames(block.data(), block.size());
      for (const std::int16_t sample : block) peak = std::max(peak, std::abs(static_cast<int>(sample)));
    }
    return peak;
  };
  const auto padKey = [](std::size_t pad) { return Key{pad / groove::kPadColumns, groove::kPadFirstColumn + pad % groove::kPadColumns}; };
  h.Chord(kFn, kEsc);
  (void)loudest(60);
  for (std::size_t other = 0; other < groove::kTrackCount; ++other)
  {
    app.SetTrackMuted(other, false);
    app.SetTrackSoloed(other, false);
  }
  app.SetTrackLevel(track, 100);
  std::string error;
  assert(app.EngineKind(track) == Kind::Juno || app.SwitchEngine(track, Kind::Juno, error));

  // The picker: nine tiles, MACRO under FM7.
  h.Chord(kTab, Grid(track));
  GoToInstrumentPage(h, "VOICE");
  h.Tap(Grid(0));
  assert(h.Modal() != nullptr && h.Modal()->kind == ModalKind::EnginePicker && h.Modal()->items.size() == 9);
  assert(h.Modal()->items[4].label == "MACRO" && h.Modal()->items[5].label == "VOCAL" && h.Modal()->items[6].label == "WAVE" &&
         h.Modal()->items[7].label == "CHOP" && h.Modal()->items[8].label == "SFONT");
  h.Render();
  h.Tap(Grid(4));
  if (h.Modal() != nullptr && h.Modal()->kind == ModalKind::Confirm) h.Tap(kEnter);
  assert(app.EngineKind(track) == Kind::Plaits && h.Modal() == nullptr);
  // A new MACRO track starts on the pair of analog waves, with its voices (two) once the audio side set it up.
  assert(app.Engine(track)->CurrentPresetId() == "plaits.analog" && app.Engine(track)->DescribeParameterValue("osc.model") == "ANALOG");
  (void)loudest(2);
  assert(app.PlaitsVoices(track) == static_cast<int>(synth::audio::PlaitsTrack::kMaxVoices) && app.PlaitsVoices(0) == 0);
  const auto& ui = app.Ui();
  assert(ui.PageCount(Scene::Instrument) == 7);
  const std::array<const char*, 7> tabs{{"VOICE", "CHORD", "ARP", "OSC", "LPG", "MOD", "FX"}};
  for (std::size_t page = 0; page < tabs.size(); ++page) assert(ui.PageTab(Scene::Instrument, page) == tabs[page]);
  h.Render();

  // OSC: HARM is the second cell, ADD and SUB move it; the MODEL cell held lays the 24 models on the pads.
  GoToInstrumentPage(h, "OSC");
  assert(ui.CurrentInstrumentPage()->graphic == groove::PageGraphic::PlaitsOsc);
  h.Render();
  h.Tap(Grid(1));
  const int harmonics = ParameterValue(app, track, "osc.harmonics");
  h.Tap(kAdd);
  assert(ParameterValue(app, track, "osc.harmonics") == harmonics + 1);
  h.Tap(kSub);
  assert(ParameterValue(app, track, "osc.harmonics") == harmonics);
  h.Hold(Grid(0), 300);
  assert(ui.CellPickerActive());
  std::array<std::uint8_t, groove::kKeyCount> leds{};
  ui.ComputeLeds(leds);
  for (std::size_t pad = 0; pad < 32; ++pad)
  {
    const std::uint8_t led = leds[groove::KeyIndex(pad / groove::kPadColumns, groove::kPadFirstColumn + pad % groove::kPadColumns)];
    assert(led == (pad == 8 ? groove::kLedFull : pad < synth::kPlaitsModelCount ? groove::kLedHalf : groove::kLedOff));
  }
  h.Tap(padKey(20));
  assert(ParameterValue(app, track, "osc.model") == 20 && h.State().hud.label == "MODEL" && h.State().hud.value == "MODAL");
  h.Up(Grid(0));
  assert(!ui.CellPickerActive());
  h.Render();
  // Every model's page draws (and plays a note there), the no-memory and the voice-count corners too.
  for (int model = 0; model < static_cast<int>(synth::kPlaitsModelCount); ++model)
  {
    assert(app.Engine(track)->SetParameterValue("osc.model", model));
    h.Frames(1);
    h.Render();
  }
  assert(app.Engine(track)->SetParameterValue("osc.model", 8));
  // AUX shows as OUT / AUX at its ends.
  assert(app.Engine(track)->SetParameterValue("osc.aux", 127) && app.Engine(track)->DescribeParameterValue("osc.aux") == "AUX");
  assert(app.Engine(track)->SetParameterValue("osc.aux", 0) && app.Engine(track)->DescribeParameterValue("osc.aux") == "OUT");

  // LPG: ENV switches GATE / PING (a second tap on the focused cell, at its release); a model with its
  // own envelope draws what it does instead.
  GoToInstrumentPage(h, "LPG");
  assert(ui.CurrentInstrumentPage()->graphic == groove::PageGraphic::PlaitsGate);
  h.Render();
  h.Tap(Grid(0));
  const int mode = ParameterValue(app, track, "lpg.mode");
  h.Tap(Grid(0));
  assert(ParameterValue(app, track, "lpg.mode") == 1 - mode);
  h.Render();
  h.Tap(Grid(0));
  assert(ParameterValue(app, track, "lpg.mode") == mode);
  for (const int model : {2, 7, 20, 21})
    for (const int envelope : {synth::kPlaitsEnvelopeGate, synth::kPlaitsEnvelopePing})
    {
      assert(app.Engine(track)->SetParameterValue("osc.model", model) && app.Engine(track)->SetParameterValue("lpg.mode", envelope));
      h.Render();
    }
  assert(app.Engine(track)->SetParameterValue("osc.model", 8) && app.Engine(track)->SetParameterValue("lpg.mode", synth::kPlaitsEnvelopeGate));

  // MOD: bipolar amounts, signed on screen; FN + ADD a big step.
  GoToInstrumentPage(h, "MOD");
  assert(ui.CurrentInstrumentPage()->graphic == groove::PageGraphic::PlaitsMod);
  h.Tap(Grid(1));
  h.Tap(kAdd);
  assert(ParameterValue(app, track, "mod.timbre") == 1 && app.Engine(track)->DescribeParameterValue("mod.timbre") == "+1");
  h.Chord(kFn, kSub);
  assert(ParameterValue(app, track, "mod.timbre") < 0 && app.Engine(track)->DescribeParameterValue("mod.timbre")[0] == '-');
  for (const int model : {7, 15, 8})
  {
    assert(app.Engine(track)->SetParameterValue("osc.model", model));
    h.Render();
  }
  h.Chord(kFn, kEnter);  // FN + ENTER: back to its default
  assert(ParameterValue(app, track, "mod.timbre") == 0);

  // A pad plays it, the track holds the note while the pad is down and ends it after.
  GoToInstrumentPage(h, "VOICE");
  (void)loudest(4);
  h.Down(Key{3, 1});
  assert(loudest(12) > 500);
  const synth::audio::NoteSet heldNow = synth::audio::HeldNotes(track);
  assert(std::any_of(heldNow.begin(), heldNow.end(), [](std::uint32_t word) { return word != 0; }));
  h.Render();
  h.Up(Key{3, 1});
  (void)loudest(8);
  const synth::audio::NoteSet held = synth::audio::HeldNotes(track);
  assert(std::all_of(held.begin(), held.end(), [](std::uint32_t word) { return word == 0; }));

  // Its presets: every model has one.
  h.Tap(Grid(1));
  assert(h.Modal() != nullptr && h.Modal()->kind == ModalKind::PresetBrowser && h.Modal()->Count() >= synth::kPlaitsModelCount);
  h.Render();
  h.Tap(kEsc);
  (void)loudest(30);

  // A project: MACRO in the engine file, a HERA pad of the same name in the .ccproj.
  assert(app.Engine(track)->LoadPreset("plaits.modal") && app.Engine(track)->SetParameterValue("osc.harmonics", 33));
  groove::ProjectUiSettings settings = ui.Settings();
  std::string message;
  assert(app.SaveProject("MACRO TEST", true, settings, message) == groove::SaveResult::Ok);
  const fs::path projects(synth::storage::ProjectDirectory());
  assert(fs::exists(projects / "MACRO TEST.ccx"));
  {
    std::ifstream file(projects / "MACRO TEST.ccproj");
    const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    assert(text.find("\nTRACK 1 2 \"juno.a11\" \"juno.a11\" \"Modal Bell\" \"\"\nPARAM 0\n") != std::string::npos);
    std::ifstream engines(projects / "MACRO TEST.ccx");
    const std::string entry((std::istreambuf_iterator<char>(engines)), std::istreambuf_iterator<char>());
    assert(entry.find("\nTRACK 1 5 \"plaits.modal\" ") != std::string::npos && entry.find("\"osc.harmonics\" 33\n") != std::string::npos);
  }
  assert(app.SwitchEngine(track, Kind::Juno, error));
  assert(app.LoadProject("MACRO TEST", settings, message));
  assert(app.EngineKind(track) == Kind::Plaits && app.Engine(track)->CurrentPresetName() == "Modal Bell" &&
         ParameterValue(app, track, "osc.harmonics") == 33 && ParameterValue(app, track, "osc.model") == 20);
  (void)loudest(2);
  assert(app.PlaitsVoices(track) == static_cast<int>(synth::audio::PlaitsTrack::kMaxVoices));
  // Without its engine file (as a firmware without MACRO reads it): a HERA pad named as the sound was.
  fs::rename(projects / "MACRO TEST.ccx", projects / "MACRO TEST.ccx.away");
  assert(app.LoadProject("MACRO TEST", settings, message));
  assert(app.EngineKind(track) == Kind::Juno && app.Engine(track)->CurrentPresetId() == "juno.a11" && app.PlaitsVoices(track) == 0);
  fs::rename(projects / "MACRO TEST.ccx.away", projects / "MACRO TEST.ccx");
  assert(app.LoadProject("MACRO TEST", settings, message) && app.EngineKind(track) == Kind::Plaits);

  // Back to HERA: its voices go with it.
  h.Chord(kTab, Grid(track));
  GoToInstrumentPage(h, "VOICE");
  h.Tap(Grid(0));
  h.Tap(Grid(1));
  if (h.Modal() != nullptr && h.Modal()->kind == ModalKind::Confirm) h.Tap(kEnter);
  (void)loudest(4);
  assert(app.EngineKind(track) == Kind::Juno && app.PlaitsVoices(track) == 0 && synth::audio::PlaitsVoiceCount(track) == 0);
  h.Chord(kTab, Grid(synth::kDefaultActiveTrack));
}

void TestEveryParameter(Harness& h)
{
  using Kind = synth::SynthEngineKind;
  auto& app = h.App();
  std::array<std::int16_t, 256> block{};
  const auto heard = [&]() { synth::audio::RenderFrames(block.data(), block.size()); };
  const auto closeModals = [&]() { for (int i = 0; i < 6 && h.Modal() != nullptr; ++i) h.Tap(kEsc); };
  const auto setKinds = [&](const std::array<Kind, 4>& kinds) {
    for (std::size_t track = 0; track < kinds.size(); ++track)
    {
      std::string error;
      assert(app.EngineKind(track) == kinds[track] || app.SwitchEngine(track, kinds[track], error));
    }
  };
  const auto addNotes = [&]() {
    for (std::size_t step = 0; step < 16; step += 2)
    {
      const std::uint8_t notes[4] = {static_cast<std::uint8_t>(36 + step % 5), 64, 67, 71};
      for (std::size_t track = 0; track < 4; ++track) (void)app.Sequencer().SetStepNotes(track, step, notes, 1 + track, 110);
    }
  };
  // A SoundFont track needs its file on the card.
  PutTestFont();
  const std::array<std::array<Kind, 4>, 7> rack{{{{Kind::Drums, Kind::Juno, Kind::Dx7, Kind::Sampler}},
                                                 {{Kind::Juno, Kind::Dx7, Kind::Sampler, Kind::Drums}},
                                                 {{Kind::Chop, Kind::Juno, Kind::Chop, Kind::Drums}},
                                                 {{Kind::Plaits, Kind::Drums, Kind::Plaits, Kind::Juno}},
                                                 {{Kind::SoundFont, Kind::Dx7, Kind::SoundFont, Kind::Drums}},
                                                 {{Kind::Wave, Kind::Wave, Kind::Drums, Kind::Wave}},
                                                 {{Kind::Vocal, Kind::Drums, Kind::Juno, Kind::Vocal}}}};
  struct Walk { groove::Scene scene; std::size_t track; };
  const std::array<Walk, 10> walks{{{groove::Scene::Tape, 0},
                                    {groove::Scene::Instrument, 0}, {groove::Scene::Instrument, 1},
                                    {groove::Scene::Instrument, 2}, {groove::Scene::Instrument, 3},
                                    {groove::Scene::Sequence, 0}, {groove::Scene::Sequence, 1},
                                    {groove::Scene::Sequence, 2}, {groove::Scene::Sequence, 3},
                                    {groove::Scene::Setup, 0}}};
  for (std::size_t pass = 0; pass < rack.size(); ++pass)
  {
    closeModals();
    setKinds(rack[pass]);
    addNotes();
    for (const Walk& walk : walks)
    {
      closeModals();
      h.Chord(kEsc, Key{0, 9 + static_cast<std::size_t>(walk.scene)});
      h.Chord(kTab, Key{0, 9 + walk.track});
      closeModals();
      assert(h.State().scene == walk.scene && h.State().track == walk.track);
      for (std::size_t page = 0; page < app.Ui().PageCount(walk.scene); ++page)
      {
        for (std::size_t cell = 0; cell < 16; ++cell)
        {
          // The cell before may have gone anywhere.
          closeModals();
          if (h.State().scene != walk.scene) h.Chord(kEsc, Key{0, 9 + static_cast<std::size_t>(walk.scene)});
          closeModals();
          if (h.State().track != walk.track) h.Chord(kTab, Key{0, 9 + walk.track});
          closeModals();
          if (app.Ui().CurrentPage() != page) h.Chord(kCtrl, Grid(page));
          closeModals();
          assert(app.Ui().CurrentPage() == page);
          if (app.Sequencer().Playing() != (pass >= 1)) app.Sequencer().TogglePlayback();
          h.Tap(Grid(cell));
          closeModals();
          for (const auto& [modifier, key] : std::array<std::pair<bool, Key>, 7>{{{false, kAdd}, {true, kAdd}, {true, kAdd}, {false, kSub}, {true, kSub}, {true, kSub}, {true, kSub}}})
          {
            if (modifier) h.Chord(kFn, key); else h.Tap(key);
            closeModals();
            heard();
          }
          h.Tap(kEnter);
          closeModals();
          h.Down(Grid(cell));
          h.Wait(250);
          h.Tap(Key{0, 1});
          h.Tap(Key{3, 8});
          h.Up(Grid(cell));
          closeModals();
          heard();
          h.Render();
        }
      }
    }
    // Everything the engines have, also what is on no page.
    app.Sequencer().Play();
    for (std::size_t track = 0; track < 4; ++track)
    {
      synth::ISynthEngine* engine = app.Engine(track);
      synth::SynthPageRequest request;
      request.limit = 1;
      for (request.offset = 0;; ++request.offset)
      {
        const synth::SynthParameterPage parameters = engine->ListParameters(request);
        if (parameters.items.empty()) break;
        const synth::SynthParameterInfo& parameter = parameters.items[0];
        for (const int value : {parameter.minValue, parameter.maxValue, parameter.defaultValue})
        {
          (void)engine->SetParameterValue(parameter.id, value);
          (void)engine->DescribeParameterValue(parameter.id);
          h.Frames();
          heard();
        }
      }
      for (request.offset = 0;; ++request.offset)
      {
        const synth::SynthPresetPage presets = engine->ListPresets(request);
        if (presets.items.empty()) break;
        (void)engine->LoadPreset(presets.items[0].id);
        h.Frames();
        heard();
      }
    }
    h.Render();
    app.Sequencer().Stop();
  }
  setKinds(rack[0]);
  closeModals();
}


// The SoundFont engine through the app: chosen in the picker, a file from the card, its patches as
// the track's presets (browsed with an audition), the TONE page, a project that keeps the track in
// its engine file (the .ccproj holding a HERA pad), and what happens without the file, with a patch
// too big for the memory, and with patches read in the background (docs/sf2-engine-design.md).
void TestSoundFont(Harness& h)
{
  using namespace sf2test;
  namespace sf2 = synth::audio::sf2;
  using Kind = synth::SynthEngineKind;
  auto& app = h.App();
  const std::size_t track = 1;
  std::array<std::int16_t, 256> block{};
  const auto render = [&](int blocks) {
    int peak = 0;
    for (int index = 0; index < blocks; ++index)
    {
      synth::audio::RenderFrames(block.data(), block.size());
      for (const std::int16_t value : block) peak = (std::max)(peak, std::abs(static_cast<int>(value)));
    }
    return peak;
  };
  const auto holds = [&](unsigned note) { return (synth::audio::HeldNotes(track)[note / 32] & (1u << (note % 32))) != 0; };
  assert(groove::EngineShortName(Kind::SoundFont) == "SFONT" && groove::EngineCode(Kind::SoundFont) == "SF2");
  h.Chord(kFn, kEsc);
  h.Wait(1200);
  for (std::size_t index = 0; index < groove::kTrackCount; ++index)
  {
    app.SetTrackSoloed(index, false);
    app.SetTrackMuted(index, false);
  }
  std::string error;
  std::string message;
  const std::string folder = synth::storage::SoundFontDirectory();
  std::filesystem::remove_all(folder);
  std::filesystem::create_directories(folder);

  // The ninth engine of the picker (the tiles in kind order: FM7 HERA SAMPLE DRUMS / MACRO VOCAL WAVE
  // CHOP / SFONT), alone on the GRID's third row, on the key under it. With no file on the card the track
  // is silent and says where the files go.
  assert(app.EngineKind(track) == Kind::Juno || app.SwitchEngine(track, Kind::Juno, error));
  h.Chord(kTab, Grid(track));
  GoToInstrumentPage(h, "VOICE");
  h.Tap(Grid(0));
  assert(h.Modal() != nullptr && h.Modal()->kind == ModalKind::EnginePicker && h.Modal()->items.size() == 9 && h.Modal()->items[8].label == "SFONT");
  h.Render();
  app.UpdateLeds();
  assert(Device::LED::Brightness(1, 12) != 0 && Device::LED::Brightness(2, 9) != 0 && Device::LED::Brightness(2, 10) == 0 &&
         Device::LED::Brightness(3, 9) == 0);
  h.Tap(Grid(8));
  if (h.Modal() != nullptr && h.Modal()->kind == ModalKind::Confirm) h.Tap(kEnter);
  assert(app.EngineKind(track) == Kind::SoundFont && h.Modal() == nullptr);
  auto* font = synth::SoundFontSynthEngine::From(app.Engine(track));
  assert(font != nullptr && !font->HasFont() && !font->Loaded() && font->CurrentPresetName() == "No Sound");
  const auto& ui = app.Ui();
  assert(ui.PageCount(Scene::Instrument) == 5 && ui.PageTab(Scene::Instrument, 1) == "CHORD" && ui.PageTab(Scene::Instrument, 3) == "TONE" &&
         ui.PageTab(Scene::Instrument, 4) == "FX");
  h.Render();
  app.NoteOn(track, 60, 100);
  h.Frames(2);
  render(3);
  assert(!holds(60));
  app.NoteOff(track, 60);
  h.Frames(2);
  GoToInstrumentPage(h, "VOICE");
  h.Tap(Grid(2));
  assert(h.Modal() == nullptr && h.State().toast.text == "NO .SF2 IN SOUNDFONTS FOLDER");

  // Files on the card: the test font, one whose only patch is larger than a track may take, a damaged
  // one, and something that is no font.
  const std::vector<std::uint8_t> bytes = TestFontBytes();
  WriteFile(folder + "/Test Font.sf2", bytes, bytes.size());
  WriteFile(folder + "/Broken.sf2", bytes, 200);
  {
    FontSpec big;
    SampleSpec huge;
    huge.name = "huge";
    huge.frames = Constant(1000, 300000);  // 600 KB
    big.samples.push_back(huge);
    big.instruments.push_back({"Huge", {{G(sf2::kSampleId, 0)}}});
    big.presets.push_back({"Huge", 0, 0, {{G(sf2::kInstrument, 0)}}});
    const std::vector<std::uint8_t> bigBytes = big.Build();
    WriteFile(folder + "/Zz Big.sf2", bigBytes, bigBytes.size());
  }
  std::ofstream(folder + "/notes.txt") << "not a font";
  const auto fonts = app.ListSoundFonts();
  assert(fonts.size() == 3 && fonts[0] == "Broken.sf2" && fonts[1] == "Test Font.sf2" && fonts[2] == "Zz Big.sf2");

  // FONT on VOICE lists them (FN + the menu's FONT the same). A damaged file is refused and nothing
  // changes.
  h.Tap(Grid(2));
  assert(h.Modal() != nullptr && h.Modal()->kind == ModalKind::FontBrowser && h.Modal()->items.size() == 3 && h.Modal()->items[0].label == "BROKEN");
  assert(ui.AdjustKeysMean() == groove::AdjustMeaning::List);
  h.Render();
  h.Tap(kEnter);
  assert(h.Modal() == nullptr && h.State().toast.text == "BAD FONT FILE" && !font->HasFont());
  // A good one: the track plays its first patch (bank 0, program 0) at once.
  h.Chord(kFn, Grid(8));
  assert(h.Modal() != nullptr && h.Modal()->kind == ModalKind::FontBrowser);
  while (h.Modal()->items[h.Modal()->cursor].id != "Test Font.sf2") h.Tap(kSub);
  h.Tap(kEnter);
  assert(h.Modal() == nullptr && h.State().toast.text == "FONT TEST FONT");
  assert(font->HasFont() && font->FontFileName() == "Test Font.sf2" && font->Loaded() && font->LoadedBytes() > 2000);
  assert(font->CurrentPresetId() == "sf.0.0" && font->CurrentPresetName() == "Sine Lead" && h.State().dirty);
  h.Render();
  // Its patches are the presets, in bank and program order whatever the file's; the silent preset
  // comes after them.
  {
    const synth::SynthPresetPage page = app.Engine(track)->ListPresets({0, 10});
    assert(page.totalCount == 4 && page.items.size() == 4);
    assert(page.items[0].name == "000:000 Sine Lead" && page.items[0].active && page.items[1].name == "000:005 Short" && page.items[2].name == "128:000 Kit");
    assert(page.items[3].id == "sf.none" && !page.items[3].active);
  }
  // A key sounds, is held, and ends when it goes up.
  app.NoteOn(track, 69, 100);
  h.Frames(2);
  assert(render(4) > 100 && holds(69));
  app.NoteOff(track, 69);
  h.Frames(2);
  render(8);
  assert(!holds(69));

  // SUB on VOICE is the next patch. A sample that plays once ends by itself under a held key.
  GoToInstrumentPage(h, "VOICE");
  h.Tap(kSub);
  assert(font->CurrentPresetId() == "sf.0.5" && font->CurrentPresetName() == "Short" && font->Loaded());
  app.NoteOn(track, 60, 100);
  h.Frames(2);
  render(2);
  assert(holds(60));
  render(16);
  assert(!holds(60));
  app.NoteOff(track, 60);
  h.Frames(2);

  // TONE is what the track adds to the patch; its values are the preset's edits. The cell picker
  // sets them as on every page.
  assert(!app.Engine(track)->HasEdits() && ParameterValue(app, track, "tone.cutoff") == 127 && app.Engine(track)->DescribeParameterValue("tone.cutoff") == "OPEN");
  assert(app.Engine(track)->SetParameterValue("tone.cutoff", 60) && app.Engine(track)->SetParameterValue("tune.coarse", 12) && app.Engine(track)->HasEdits());
  assert(app.Engine(track)->DescribeParameterValue("tune.coarse") == "+12");
  GoToInstrumentPage(h, "TONE");
  h.Down(Grid(7));
  h.Wait(250);
  assert(ui.CellPickerActive());
  h.Tap(Key{0, 1});  // VELO's lowest value, on the first pad
  assert(ParameterValue(app, track, "amp.velocity") == 0 && h.State().hud.label == "VELO");
  h.Tap(Key{3, 8});  // and its highest, on the last
  h.Up(Grid(7));
  assert(ParameterValue(app, track, "amp.velocity") == 127);
  h.Render();
  app.NoteOn(track, 60, 100);
  h.Frames(2);
  assert(render(2) > 20 && holds(60));
  app.NoteOff(track, 60);
  h.Frames(2);
  render(16);

  // A project keeps the track in its engine file: the .ccproj holds a HERA pad older firmware opens,
  // the .ccx the SoundFont track with its file, its patch and its TONE settings.
  assert(app.SaveProject("FONT SONG", true, app.Ui().Settings(), message) == groove::SaveResult::Ok);
  {
    const std::string text = ReadText(synth::storage::ProjectDirectory() + "/FONT SONG.ccproj");
    assert(text.find("TRACK 1 2 \"juno.a11\" \"juno.a11\" \"Short\" \"\"\nPARAM 0\n") != std::string::npos);
    assert(text.find("sf.") == std::string::npos && text.find(".sf2") == std::string::npos);
    const std::string engines = ReadText(synth::storage::ProjectDirectory() + "/FONT SONG.ccx");
    assert(engines.find("TRACK 1 9 \"sf.0.5\" \"sf.0.5\" \"Short\" \"Test Font.sf2\" ") != std::string::npos);
    assert(engines.find("\"tone.cutoff\" 60\n") != std::string::npos && engines.find("\"tune.coarse\" 12\n") != std::string::npos);
  }
  assert(app.SwitchEngine(track, Kind::Juno, error));
  groove::ProjectUiSettings settings;
  assert(app.LoadProject("FONT SONG", settings, message));
  app.Ui().Restore(settings, "FONT SONG");
  font = synth::SoundFontSynthEngine::From(app.Engine(track));
  assert(font != nullptr && font->FontFileName() == "Test Font.sf2" && font->CurrentPresetId() == "sf.0.5" && font->Loaded());
  assert(ParameterValue(app, track, "tone.cutoff") == 60 && ParameterValue(app, track, "tune.coarse") == 12);
  app.NoteOn(track, 60, 100);
  h.Frames(2);
  render(2);
  assert(holds(60));
  app.NoteOff(track, 60);
  h.Frames(2);
  render(16);
  // Loaded again over itself: the patch the track plays is the one the new engine takes (nothing read
  // twice, no second copy in memory).
  {
    const std::size_t before = font->LoadedBytes();
    assert(app.LoadProject("FONT SONG", settings, message));
    app.Ui().Restore(settings, "FONT SONG");
    font = synth::SoundFontSynthEngine::From(app.Engine(track));
    assert(font != nullptr && font->Loaded() && font->LoadedBytes() == before);
  }
  // Without its engine file the project is what older firmware sees: a HERA pad named after the patch.
  std::filesystem::rename(synth::storage::ProjectDirectory() + "/FONT SONG.ccx", synth::storage::ProjectDirectory() + "/FONT SONG.keep");
  assert(app.LoadProject("FONT SONG", settings, message));
  assert(app.EngineKind(track) == Kind::Juno && app.Engine(track)->CurrentPresetId() == "juno.a11");
  std::filesystem::rename(synth::storage::ProjectDirectory() + "/FONT SONG.keep", synth::storage::ProjectDirectory() + "/FONT SONG.ccx");

  // A project whose file is not on the card does not load, and nothing changes: FILES says which file
  // of which track is missing.
  std::filesystem::rename(folder + "/Test Font.sf2", folder + "/Away.sf2");
  groove::MissingProjectFiles missing;
  assert(!app.LoadProject("FONT SONG", settings, message, &missing) && message == "FONT MISSING" && app.EngineKind(track) == Kind::Juno);
  assert(missing[track] == "Test Font.sf2" && missing[0].empty() && missing[2].empty() && missing[3].empty());
  {
    app.Ui().Restore(settings, "FONT SONG");
    GoToSetupPage(h, groove::kSetupFiles);
    const auto& projects = h.State().projects;
    const auto found = std::find(projects.begin(), projects.end(), "FONT SONG");
    assert(found != projects.end());
    const auto index = static_cast<std::size_t>(found - projects.begin());
    while (h.State().fileCursor < index) h.Tap(kSub);
    while (h.State().fileCursor > index) h.Tap(kAdd);
    h.Tap(kEnter);
    if (h.Modal() != nullptr && h.Modal()->kind == ModalKind::Confirm && h.Modal()->confirmPurpose != groove::ConfirmPurpose::Notice) h.Tap(kEnter);
    const auto* notice = h.Modal();
    assert(notice != nullptr && notice->confirmPurpose == groove::ConfirmPurpose::Notice && notice->title == "MISSING FILES");
    assert(notice->items.size() == 1 && notice->items[0].id == "T2" && notice->items[0].label == "Test Font.sf2");
    assert(app.EngineKind(track) == Kind::Juno);
    h.Render();
    h.Tap(kEsc);
    assert(h.Modal() == nullptr);
  }
  std::filesystem::rename(folder + "/Away.sf2", folder + "/Test Font.sf2");
  assert(app.LoadProject("FONT SONG", settings, message));
  app.Ui().Restore(settings, "FONT SONG");
  font = synth::SoundFontSynthEngine::From(app.Engine(track));
  assert(font != nullptr && font->Loaded());

  // A patch too big for a track: the file is chosen, the track is silent and says why and how much
  // it would take; the TONE settings stay. Another file plays again.
  assert(!app.SetSoundFont(track, "Zz Big.sf2", message) && message.rfind("PATCH TOO BIG ", 0) == 0 && message.back() == 'K');
  assert(font->HasFont() && font->FontFileName() == "Zz Big.sf2" && !font->Loaded() && font->LoadMessage() == message);
  assert(ParameterValue(app, track, "tone.cutoff") == 60);
  h.Chord(kTab, Grid(track));
  GoToInstrumentPage(h, "VOICE");
  h.Render();
  app.NoteOn(track, 60, 100);
  h.Frames(2);
  render(3);
  assert(!holds(60));
  app.NoteOff(track, 60);
  h.Frames(2);
  assert(app.SetSoundFont(track, "Test Font.sf2", message) && font->Loaded() && font->CurrentPresetId() == "sf.0.0" && font->LoadMessage().empty());
  // The same instrument of another file when it has one there: a track on 0:5 stays on 0:5.
  assert(font->LoadPatch(0, 5) && app.SetSoundFont(track, "Test Font.sf2", message) && font->CurrentPresetId() == "sf.0.5");

  // A state that names a patch of a file that is not there is taken all the same: the engine keeps
  // the patch's name for when the file is back (the autosave restored without its card).
  {
    const synth::SynthEngineState saved = font->CaptureState();
    synth::SoundFontSynthEngine lone;
    assert(lone.CanRestore(saved) && lone.RestoreState(saved) && lone.PatchWaits() && lone.LoadMessage() == "FONT MISSING");
    assert(lone.CaptureState().basePresetId == "sf.0.5" && lone.CurrentPresetName() == "Short" && lone.CurrentPresetId() == "sf.none");
    lone.SetFont(font->SharedFont(), "Test Font.sf2");
    (void)lone.RetryPatch();
    assert(!lone.PatchWaits() && lone.CurrentPresetId() == "sf.0.5" && lone.CaptureState().values.at("tone.cutoff") == 60);
  }

  // Where patches are read in the background (the board's background task; here the test runs it):
  // the preset changes at once, the patch before plays on and VOICE says LOADING until the new one is
  // there.
  const auto choose = [&](Key key) {
    h.Tap(key);
    if (h.Modal() != nullptr && h.Modal()->kind == ModalKind::Confirm) h.Tap(kEnter);
  };
  synth::DeferSoundFontLoadsForTests(true);
  GoToInstrumentPage(h, "VOICE");
  assert(font->CurrentPresetId() == "sf.0.5" && !font->Loading());
  choose(kAdd);
  assert(font->CurrentPresetId() == "sf.0.0" && font->CurrentPresetName() == "Sine Lead");
  assert(font->Loading() && font->Loaded());
  h.Render();
  // The one-shot of the patch before still plays, and ends under the held key.
  app.NoteOn(track, 60, 100);
  h.Frames(2);
  render(18);
  assert(!holds(60));
  app.NoteOff(track, 60);
  h.Frames(2);
  synth::RunDeferredSoundFontLoads();
  h.Frames(2);
  assert(!font->Loading() && font->CurrentPresetId() == "sf.0.0" && font->Loaded() && font->LoadMessage().empty());
  // Now the looped sine: still held after as long.
  app.NoteOn(track, 69, 100);
  h.Frames(2);
  render(18);
  assert(holds(69));
  app.NoteOff(track, 69);
  h.Frames(2);
  render(8);
  // Chosen and then the one that plays chosen again before it was read: the read is dropped.
  choose(kSub);
  assert(font->Loading() && font->CurrentPresetId() == "sf.0.5");
  choose(kAdd);
  assert(!font->Loading() && font->CurrentPresetId() == "sf.0.0");
  synth::RunDeferredSoundFontLoads();
  h.Frames(2);
  assert(!font->Loading() && font->CurrentPresetId() == "sf.0.0" && font->Loaded());
  // A patch that cannot be read (its file went away meanwhile): the patch before comes back, the
  // screen says why, and the autosave, which named the one that did not load, is written again
  // without a key.
  choose(kSub);
  assert(font->Loading() && font->CurrentPresetId() == "sf.0.5");
  const auto autosavedPatch = [&]() {
    synth::SessionInfo info;
    synth::ProjectData project;
    assert(synth::SessionStore::ReadInfo(info) && synth::SessionStore::Load(info, project));
    return project.engines[track].basePresetId;
  };
  app.FlushSession();
  assert(autosavedPatch() == "sf.0.5");
  std::filesystem::rename(folder + "/Test Font.sf2", folder + "/Away.sf2");
  synth::RunDeferredSoundFontLoads();
  h.Frames(2);
  assert(!font->Loading() && font->CurrentPresetId() == "sf.0.0" && font->Loaded() && font->LoadMessage() == "FONT MISSING");
  assert(h.State().toast.text == "T2 FONT MISSING");
  h.Frames(140);  // no key: the change itself is due
  assert(autosavedPatch() == "sf.0.0");
  std::filesystem::rename(folder + "/Away.sf2", folder + "/Test Font.sf2");

  // The preset browser auditions a patch once it is read: the note waits for it, the list says
  // LOADING meanwhile, and ESC puts the track's own patch back (read in the background too).
  GoToInstrumentPage(h, "VOICE");
  h.Tap(kEnter);
  assert(h.Modal() != nullptr && h.Modal()->kind == ModalKind::PresetBrowser && h.Modal()->items[h.Modal()->cursor].id == "sf.0.0");
  h.Tap(kSub);
  h.Wait(600);
  assert(font->Loading() && font->CurrentPresetId() == "sf.0.5" && app.Ui().PresetHeard().empty());
  h.Render();
  synth::RunDeferredSoundFontLoads();
  h.Frames(3);
  assert(!font->Loading() && app.Ui().PresetHeard() == "sf.0.5");
  render(2);
  assert(holds(app.Ui().State().presetAudition.note));
  h.Tap(kEsc);
  assert(h.Modal() == nullptr && font->CurrentPresetId() == "sf.0.0" && font->Loading());
  synth::RunDeferredSoundFontLoads();
  h.Frames(2);
  assert(!font->Loading() && font->Loaded() && font->CurrentPresetId() == "sf.0.0");
  // ENTER while the preset on trial is still being read waits for it (LOADING PATCH, the browser
  // stays): kept then, a read that failed would leave the track on neither its own sound nor that one.
  h.Tap(kEnter);
  assert(h.Modal() != nullptr && h.Modal()->kind == ModalKind::PresetBrowser);
  h.Tap(kSub);
  h.Wait(600);
  assert(font->Loading() && font->CurrentPresetId() == "sf.0.5");
  h.Tap(kEnter);
  assert(h.Modal() != nullptr && h.Modal()->kind == ModalKind::PresetBrowser && h.State().toast.text == "LOADING PATCH" && font->Loading());
  synth::RunDeferredSoundFontLoads();
  h.Frames(3);
  h.Tap(kEnter);
  if (h.Modal() != nullptr && h.Modal()->kind == ModalKind::Confirm) h.Tap(kEnter);
  assert(h.Modal() == nullptr && !font->Loading() && font->CurrentPresetId() == "sf.0.5" && font->Loaded());
  // ENTER on a row the cursor only passed (not tried yet): it is read first, then ENTER keeps it.
  h.Tap(kEnter);
  assert(h.Modal() != nullptr && h.Modal()->kind == ModalKind::PresetBrowser && h.Modal()->items[h.Modal()->cursor].id == "sf.0.5");
  h.Tap(kAdd);
  h.Tap(kEnter);
  assert(h.Modal() != nullptr && h.Modal()->kind == ModalKind::PresetBrowser && h.State().toast.text == "LOADING PATCH" && font->Loading() &&
         font->CurrentPresetId() == "sf.0.0");
  synth::RunDeferredSoundFontLoads();
  h.Frames(3);
  h.Tap(kEnter);
  if (h.Modal() != nullptr && h.Modal()->kind == ModalKind::Confirm) h.Tap(kEnter);
  assert(h.Modal() == nullptr && !font->Loading() && font->CurrentPresetId() == "sf.0.0" && font->Loaded());
  render(16);
  synth::DeferSoundFontLoadsForTests(false);

  // A note right behind a patch change waits for the old patch's notes to fade, then plays the new
  // one in the next block.
  app.NoteOn(track, 69, 100);
  h.Frames(2);
  render(2);
  assert(holds(69));
  const synth::audio::GivenUpVoices lostBefore = synth::audio::GivenUpVoiceCounts();
  assert(app.Engine(track)->LoadPreset("sf.0.5") && font->Loaded() && !font->Loading());
  app.NoteOn(track, 60, 100);
  h.Frames(2);
  render(1);
  assert(!holds(69));
  render(1);
  assert(holds(60));
  const synth::audio::GivenUpVoices lostAfter = synth::audio::GivenUpVoiceCounts();
  assert(lostAfter.unheard == lostBefore.unheard && lostAfter.held == lostBefore.held);
  app.NoteOff(track, 69);
  app.NoteOff(track, 60);
  h.Frames(2);
  render(16);
  assert(!holds(60));

  // Requests: a newer one replaces one not read yet, and an engine that goes away takes its own with
  // it (the font goes too once nothing holds it).
  render(8);
  synth::DeferSoundFontLoadsForTests(true);
  {
    auto file = font->SharedFont();
    const auto old = file->LoadLater(track, 0, synth::soundfont::kTrackBudgetBytes);
    const auto latest = file->LoadLater(track, 1, synth::soundfont::kTrackBudgetBytes);
    assert(old && latest && old != latest);
    file->CancelLoad(old);
    synth::RunDeferredSoundFontLoads();
    std::shared_ptr<const sf2::Program> loaded;
    assert(!file->TakeLoaded(track, old, loaded, message));
    assert(file->TakeLoaded(track, latest, loaded, message) && loaded);
  }
  std::weak_ptr<synth::soundfont::Font> departing = font->SharedFont();
  assert(font->LoadPatch(0, 0) && font->Loading());
  synth::RunDeferredSoundFontLoads();  // read, not taken yet
  assert(app.SwitchEngine(track, Kind::Juno, error));
  h.Frames(2);
  assert(departing.expired());
  synth::DeferSoundFontLoadsForTests(false);
  render(4);
  std::filesystem::remove(synth::storage::ProjectDirectory() + "/FONT SONG.ccproj");
  std::filesystem::remove(synth::storage::ProjectDirectory() + "/FONT SONG.ccx");
  std::filesystem::remove_all(folder);
  std::filesystem::create_directories(folder);
  GoToScene(h, 1);
  h.Chord(kTab, Grid(synth::kDefaultActiveTrack));
}

// A held key acts on the screen it went down on (W1, W4, U8, U2): ESC, CTRL or TAB tapped while it is
// down, a pop-up closing or the held steps let go end what it does.
void TestHeldKeysStayOnTheirScreen(Harness& h)
{
  auto& app = h.App();
  auto& sequencer = app.Sequencer();
  constexpr std::size_t track = 1;
  if (sequencer.Playing()) sequencer.Stop();
  h.Frames(2);

  // FN + ADD held on a held step: once the step lets go, the repeat stops; it never goes on to switch
  // patterns (FN + ADD with no step selected).
  GoToScene(h, 2);
  while (app.Ui().CurrentPage() != 0) h.Tap(kCtrl);
  h.Chord(kTab, Grid(track));
  const std::size_t patterns = sequencer.PatternCount(track);
  if (patterns < 2) assert(sequencer.SelectOrCreatePattern(patterns));
  assert(sequencer.SelectOrCreatePattern(0) && sequencer.ActivePattern(track) == 0);
  h.Frames(2);
  h.Down(Grid(0));
  h.Down(kFn);
  h.Down(kAdd);
  h.Up(Grid(0));
  assert(!h.Seq().hasHeldSteps);
  const std::size_t firstView = h.Seq().firstViewStep;
  h.Wait(1500);
  assert(sequencer.ActivePattern(track) == 0 && h.Seq().tracks[track].queuedPattern == synth::kSequencerMaxPatternCount);
  assert(h.Seq().firstViewStep == firstView && !h.State().repeat.down);
  h.Up(kAdd);
  h.Up(kFn);
  h.Wait(300);
  while (sequencer.PatternCount(track) > patterns) assert(sequencer.DeletePattern(sequencer.PatternCount(track) - 1));

  // OK down on the note page and ESC tapped: neither its tap (the view) nor its hold (RECORD) acts on
  // the scene it ends up on.
  const groove::SeqView view = h.State().record.noteView;
  h.Down(kEnter);
  h.Tap(kEsc);
  assert(h.State().scene == Scene::Tape);
  h.Up(kEnter);
  assert(h.State().record.noteView == view && h.Modal() == nullptr);
  GoToScene(h, 2);
  h.Down(kEnter);
  h.Tap(kEsc);
  h.Wait(600);
  assert(h.Modal() == nullptr && h.State().scene == Scene::Tape);
  h.Up(kEnter);
  assert(h.State().record.noteView == view && h.Modal() == nullptr);

  // A MIX cell held: its values on the pads, and on its screen only. Pressed from another track it
  // selects its own first, and still picks. CTRL tapped meanwhile: SENDS has T1's FILTER in that
  // place, and the pads must not set it.
  while (app.Ui().CurrentPage() != groove::kTapeMix) h.Tap(kCtrl);
  h.Chord(kTab, Grid(2));
  h.Down(Grid(0));
  h.Wait(300);
  assert(h.State().track == 0 && app.Ui().CellPickerActive());
  const std::uint8_t level = app.TrackLevel(0);
  h.Tap(kCtrl);
  h.Wait(300);
  assert(app.Ui().CurrentPage() == groove::kTapeMix + 1 && !app.Ui().CellPickerActive());
  const int filter = ParameterValue(app, 0, "fx.filter");
  h.Tap(Key{0, 1});
  assert(ParameterValue(app, 0, "fx.filter") == filter);
  h.Up(Grid(0));
  assert(app.TrackLevel(0) == level && ParameterValue(app, 0, "fx.filter") == filter && h.Modal() == nullptr);
  // ESC tapped meanwhile: no picker on the scene it goes to either.
  while (app.Ui().CurrentPage() != groove::kTapeMix) h.Tap(kCtrl);
  h.Down(Grid(0));
  h.Wait(300);
  assert(app.Ui().CellPickerActive());
  h.Tap(kEsc);
  h.Wait(300);
  assert(h.State().scene == Scene::Instrument && !app.Ui().CellPickerActive());
  h.Up(Grid(0));
  assert(app.TrackLevel(0) == level);

  // SUB held in the preset browser and ESC tapped: the browser's repeat does not go on loading
  // presets on VOICE.
  GoToInstrumentPage(h, "VOICE");
  h.Chord(kTab, Grid(track));
  while (app.Ui().CurrentPage() != 0) h.Tap(kCtrl);
  const std::string own = app.Engine(track)->CurrentPresetId();
  h.Tap(Grid(1));
  assert(h.Modal() != nullptr && h.Modal()->kind == ModalKind::PresetBrowser);
  h.Down(kSub);
  h.Wait(200);
  h.Tap(kEsc);
  assert(h.Modal() == nullptr && app.Engine(track)->CurrentPresetId() == own);
  h.Wait(1200);
  assert(h.Modal() == nullptr && app.Engine(track)->CurrentPresetId() == own && !h.State().repeat.down);
  h.Up(kSub);

  // ADD held on MIX and TAB tapped: the repeat stays with the track it started on.
  GoToScene(h, 3);
  while (app.Ui().CurrentPage() != groove::kTapeMix) h.Tap(kCtrl);
  h.Tap(Grid(0));
  const std::uint8_t level0 = app.TrackLevel(0), level1 = app.TrackLevel(1);
  const std::uint8_t pan0 = app.TrackPan(0), pan1 = app.TrackPan(1);
  h.Down(kSub);
  h.Wait(600);
  h.Tap(kTab);
  assert(h.State().track == 1);
  h.Wait(600);
  assert(app.TrackLevel(1) == level1 && app.TrackPan(1) == pan1 && !h.State().repeat.down);
  h.Up(kSub);
  app.SetTrackLevel(0, level0);
  app.SetTrackPan(0, pan0);

  // TAB held over a pop-up: no track map (the GRID and ADD / SUB stay the pop-up's), no track switch.
  GoToInstrumentPage(h, "VOICE");
  h.Tap(Grid(1));
  assert(h.Modal() != nullptr && h.Modal()->kind == ModalKind::PresetBrowser);
  h.Hold(kTab, 300);
  assert(!app.Ui().TabOverlay());
  h.Up(kTab);
  assert(h.State().track == 1 && h.Modal() != nullptr && h.Modal()->kind == ModalKind::PresetBrowser);
  h.Tap(kEsc);
  h.Wait(300);
  assert(h.Modal() == nullptr);
}

// FN + 6 / Y, 7 / U, 8 / I work on input screens too (U1): the preset browser plays a note at every
// stop, and its volume must come down there. The rise limit holds as everywhere.
void TestQuickControlsInInputScreens(Harness& h)
{
  auto& app = h.App();
  GoToInstrumentPage(h, "VOICE");
  h.Chord(kTab, Grid(2));  // T3: a long list of presets
  h.Tap(Grid(1));
  assert(h.Modal() != nullptr && h.Modal()->kind == ModalKind::PresetBrowser);
  const std::size_t cursor = h.Modal()->cursor;
  const auto before = app.MasterVolume();
  app.SetMasterVolume(30);
  const auto volume = app.MasterVolume();
  const auto bpm = app.Sequencer().Tempo();
  h.Down(kFn);
  std::array<std::uint8_t, groove::kKeyCount> levels{};
  app.Ui().ComputeLeds(levels);
  assert(levels[groove::KeyIndex(0, 7)] == kHalf && levels[groove::KeyIndex(1, 7)] == kHalf && levels[groove::KeyIndex(2, 11)] == kHalf);
  h.Tap(Key{1, 7});
  assert(app.MasterVolume() == std::max(0, volume - 1) && h.State().hud.label.rfind("VOLUME -", 0) == 0);
  h.Tap(Key{0, 7});
  assert(app.MasterVolume() == volume);
  h.Tap(Key{0, 6});
  assert(app.Sequencer().Tempo() == bpm + 1);
  h.Tap(Key{1, 6});
  assert(app.Sequencer().Tempo() == bpm);
  // Held from quiet: fast to the default, then a level at most every kVolumeRiseMs.
  app.SetMasterVolume(10);
  h.Down(Key{0, 7});
  h.Wait(2000);
  app.Ui().ComputeLeds(levels);
  assert(app.MasterVolume() >= 43 && levels[groove::KeyIndex(0, 7)] == kFull);
  h.Wait(3000);
  h.Up(Key{0, 7});
  const int held = app.MasterVolume();
  assert(held > 43 && held - 43 <= static_cast<int>(5000 / groove::kVolumeRiseMs) + 1);
  app.SetMasterVolume(volume);
  h.Up(kFn);
  assert(h.Modal() != nullptr && h.Modal()->kind == ModalKind::PresetBrowser && h.Modal()->cursor == cursor && h.Modal()->search.empty());
  // FN + ADD there is a page of the list: as many rows as it shows (U9).
  h.Down(kFn);
  h.Tap(kAdd);
  h.Up(kFn);
  assert(cursor >= groove::kListVisibleRows && h.Modal()->cursor == cursor - groove::kListVisibleRows);
  h.Tap(kEsc);
  h.Wait(300);
  assert(h.Modal() == nullptr);

  // Typing a name: FN + U is the volume, not a U in the name.
  GoToSetupPage(h, groove::kSetupProject);
  h.Chord(kFn, Grid(2));
  assert(h.Modal() != nullptr && h.Modal()->kind == ModalKind::TextEntry);
  const std::string text = h.Modal()->text;
  h.Down(kFn);
  h.Tap(Key{1, 7});
  assert(app.MasterVolume() == std::max(0, volume - 1) && h.Modal()->text == text);
  h.Tap(Key{0, 7});
  h.Up(kFn);
  assert(app.MasterVolume() == volume && h.Modal()->text == text);
  h.Tap(kEsc);
  if (h.Modal() != nullptr) h.Tap(kEsc);
  assert(h.Modal() == nullptr);
  app.SetMasterVolume(before);
  GoToScene(h, 1);
}

// A take that comes back (a card put back in) makes its track the current one as TAB would, the
// sequencer's too (W2); under a pop-up it only says so and waits.
void TestTakeBack(Harness& h)
{
  auto& app = h.App();
  auto& sequencer = app.Sequencer();
  constexpr std::size_t take = 3;
  const std::uint8_t note = 64;
  GoToScene(h, 1);
  h.Chord(kTab, Grid(1));
  assert(sequencer.SetStepNotes(take, 2, &note, 1, 100));
  app.Ui().ResumeTake(take);
  h.Frames(2);
  std::array<std::uint8_t, 8> notes{};
  assert(h.State().track == take && sequencer.StepNotes(2, notes) == 1 && notes[0] == note);
  assert(h.Modal() != nullptr && h.Modal()->kind == ModalKind::SampleRecord && h.State().toast.text == "UNSAVED TAKE IS BACK");
  h.Tap(kEsc);
  h.Wait(300);
  assert(h.Modal() == nullptr);
  std::uint8_t none = 0;
  assert(sequencer.SetStepNotes(take, 2, &none, 0, 100));

  // Under the open FN menu: the track stays, the menu stays, the toast says which track.
  h.Chord(kTab, Grid(1));
  h.Tap(kFn);
  assert(h.Modal() != nullptr && h.Modal()->kind == ModalKind::Menu);
  app.Ui().ResumeTake(take);
  h.Frames(2);
  assert(h.State().track == 1 && h.Modal() != nullptr && h.Modal()->kind == ModalKind::Menu && h.State().toast.text == "T4 UNSAVED TAKE IS BACK");
  // Closed: there is no take on T4 after all (none was recorded here), so nothing opens.
  h.Tap(kFn);
  h.Wait(300);
  assert(h.Modal() == nullptr && h.State().track == 1);
}

// A copied song row follows its patterns when one is deleted (W3), and a row that cannot go in says
// why.
void TestSongClipboardFollowsDelete(Harness& h)
{
  auto& app = h.App();
  auto& sequencer = app.Sequencer();
  constexpr std::size_t track = 1;
  constexpr Key c{3, 5}, v{3, 6}, x{3, 4}, d{2, 4};
  if (sequencer.Playing()) sequencer.Stop();
  std::vector<synth::SongRow> song;
  for (std::size_t row = 0; row < sequencer.SongLength(); ++row) song.push_back(sequencer.SongRowAt(row));
  while (sequencer.SongLength() > 0) assert(sequencer.DeleteSongRow(0));

  GoToScene(h, 2);
  while (app.Ui().CurrentPage() != 0) h.Tap(kCtrl);
  h.Chord(kTab, Grid(track));
  // Three new empty patterns after the track's own: base, base + 1, base + 2.
  const std::size_t base = sequencer.PatternCount(track);
  assert(base + 3 <= synth::kSequencerMaxPatternCount);
  for (std::size_t pattern = base; pattern < base + 3; ++pattern) assert(sequencer.SelectOrCreatePattern(pattern));
  synth::SongRow row;
  for (std::size_t t = 0; t < groove::kTrackCount; ++t) row.patterns[t] = -1;
  row.patterns[track] = static_cast<std::int8_t>(base + 2);
  assert(sequencer.InsertSongRow(0, row));

  GoToScene(h, 3);
  while (app.Ui().CurrentPage() != groove::kTapeSong) h.Tap(kCtrl);
  h.Tap(Grid(4 + 0));
  assert(h.State().songRow == 0);
  h.Chord(kFn, c);
  assert(h.State().songClipboardValid && h.State().songClipboard.patterns[track] == static_cast<std::int8_t>(base + 2));

  // base + 1 deleted: the copied row's base + 2 is base + 1 now.
  const auto deleteActive = [&](std::size_t pattern) {
    GoToScene(h, 2);
    assert(sequencer.SelectOrCreatePattern(pattern) && sequencer.ActivePattern(track) == pattern);
    h.Chord(kFn, x);
    assert(h.Modal() != nullptr && h.Modal()->kind == ModalKind::Confirm);
    h.Tap(kEnter);
    h.Wait(300);
    assert(h.Modal() == nullptr);
  };
  deleteActive(base + 1);
  assert(sequencer.PatternCount(track) == base + 2 && h.State().songClipboard.patterns[track] == static_cast<std::int8_t>(base + 1));
  assert(sequencer.SongRowAt(0).patterns[track] == static_cast<std::int8_t>(base + 1));
  // And the one it named deleted: silent on this track.
  deleteActive(base + 1);
  assert(h.State().songClipboard.patterns[track] == -1);
  deleteActive(base);
  assert(sequencer.PatternCount(track) == base);

  // A full song: DUP and PASTE say so (the menu does not claim it worked).
  GoToScene(h, 3);
  row.patterns[track] = -1;
  while (sequencer.SongLength() < synth::kSongMaxRows) assert(sequencer.InsertSongRow(sequencer.SongLength(), row));
  h.Chord(kFn, d);
  assert(sequencer.SongLength() == synth::kSongMaxRows && h.State().toast.text == "SONG FULL: 64 ROWS");
  h.Wait(3000);
  assert(h.State().toast.text.empty());
  h.Chord(kFn, v);
  assert(sequencer.SongLength() == synth::kSongMaxRows && h.State().toast.text == "SONG FULL: 64 ROWS");

  while (sequencer.SongLength() > 0) assert(sequencer.DeleteSongRow(0));
  for (std::size_t index = 0; index < song.size(); ++index) assert(sequencer.InsertSongRow(index, song[index]));
  GoToScene(h, 1);
}

int main()
{
  // Projects and samples go to a scratch card under the test's working directory.
  const auto root = std::filesystem::temp_directory_path() / ("cardenza-groove-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::remove_all(root);
  std::filesystem::create_directories(root);
  std::filesystem::current_path(root);

  // The workflows start from an empty project, not the first-run demo an empty card gets
  // (app_lifecycle_test.cpp --first-run tests that).
  assert(os::system::Begin({{apps::GrooveApp::kNoFirstRunDemoArg}}));
  auto* app = dynamic_cast<apps::GrooveApp*>(os::system::ActiveApplication());
  assert(app != nullptr);
  // Before the first Tick starts the boot animation, no working-keyboard frame may flash onto the
  // LEDs. Repeated publication must also remain dark.
  for (int frame = 0; frame < 3; ++frame)
  {
    app->UpdateLeds();
    for (std::size_t row = 0; row < groove::kRows; ++row)
      for (std::size_t column = 0; column < groove::kColumns; ++column)
        assert(Device::LED::Brightness(row, column) == 0);
  }
  app->UseClock(&FakeClock);
  Harness h(*app);
  h.Frames(4);

  // Another seed (CARDENZA_FUZZ_SEED, rounds CARDENZA_FUZZ_ROUNDS) runs the key storm alone: the workflows
  // after it expect what the default seed's storm leaves (views, the recording gain, user presets).
  if (std::getenv("CARDENZA_FUZZ_SEED") != nullptr)
  {
    TestNoStuckNotes(h);
    std::filesystem::current_path(std::filesystem::temp_directory_path());
    std::filesystem::remove_all(root);
    std::cout << "Key storm passed\n";
    return 0;
  }

  TestPresetBrowsers(h);
  TestBoot(h);
  TestNavigation(h);
  TestStepEditing(h);
  TestPatterns(h);
  TestTransport(h);
  TestInstrument(h);
  TestPresetEdits(h);
  TestPresetPreview(h);
  TestTape(h);
  TestMix(h);
  TestSendsAndFx(h);
  TestProject(h);
  TestQuickSaveReleasesFn(h);
  TestLeds(h);
  TestLedMotion(h);
  TestPlayFeatures(h);
  TestFnQuick(h);
  TestSession(h);
  TestPlayModeEverywhere(h);
  TestRecording(h);
  TestSelectMode(h);
  TestLongCapture(h);
  TestHeldPadEdits(h);
  TestLongPatternUi(h);
  TestSampleRecording(h);
  TestDrumMachine(h);
  TestRenderSmoke(h);
  TestReleaseProjects(h);
  TestLoadWithoutMemory(h);
  TestAdjustIcons(h);
  TestDrumPads(h);
  TestCellPicker(h);
  TestHeldNotesEnd(h);
  TestNoStuckNotes(h);
  TestChop(h);
  TestMacro(h);
  TestSoundFont(h);
  TestWave(h);
  TestVocal(h);
  TestComputerMidi(h);
  TestLink(h);
  TestGuide(h);
  TestEveryParameter(h);
  TestClearDeletesEmptyPattern(h);
  TestPasteAcrossTracks(h);
  TestHeldKeysStayOnTheirScreen(h);
  TestQuickControlsInInputScreens(h);
  TestTakeBack(h);
  TestSongClipboardFollowsDelete(h);
  // Last: it runs every item of the SEQ menu, which changes the pattern.
  TestMenuFeedback(h);

  std::filesystem::current_path(std::filesystem::temp_directory_path());
  std::filesystem::remove_all(root);
  std::cout << "Groovebox UI workflows passed\n";
  return 0;
}
