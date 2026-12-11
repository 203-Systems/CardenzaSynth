// App lifecycle on the real system, storage on the SD card only (protocol 2, docs/app-storage-protocol.md):
// boot on a card the 0.1.0 release wrote, change device settings, play settings and the session in the
// groovebox, keep the working state on the card through power cuts, card trouble and app switches, and
// check where everything was stored. `--no-card`: a start without a card, which touches no card for the
// whole run and says so. `--first-run`: a new device's empty card, which opens the demo project.
#include <algorithm>
#include <array>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "Applications/Application.h"
#include "Applications/Synth/GrooveApp.h"
#include "Library/Synth/Core/Engines/Vocal/VocalBuiltinPack.h"
#include "Library/Synth/Core/Engines/Vocal/VocalSynthEngine.h"
#include "Applications/Synth/Runtime/FirstRunDemo.h"
#include "Applications/Synth/Runtime/ProjectStorage.h"
#include "Library/Synth/Core/Engines/SoundFont/SoundFontSynthEngine.h"
#include "Applications/Synth/Runtime/Sampler/SamplerWav.h"
#include "Applications/Synth/UI/Groove/Render/Animator.h"
#include "Devices/CardenzaSim/SimulatorInput.h"
#include "Devices/Device.h"
#include "Library/Synth/Audio/SynthAudioRuntime.h"
#include "OS/Storage/DeviceSettings.h"
#include "OS/Storage/Settings.h"
#include "OS/Storage/Storage.h"
#include "OS/System/Log.h"
#include "OS/System/System.h"

namespace fs = std::filesystem;

namespace {

std::uint32_t gNow = 10000;
std::uint32_t FakeClock() { return gNow; }

std::string ReadText(const fs::path& path)
{
  std::ifstream input(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(input), {}};
}

void WriteText(const fs::path& path, const std::string& text)
{
  fs::create_directories(path.parent_path());
  std::ofstream file(path, std::ios::binary | std::ios::trunc);
  file << text;
}

bool Contains(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

// What a power cut would leave on the card right now, and that state being what the next start finds.
void CopyFolder(const fs::path& from, const fs::path& to)
{
  fs::remove_all(to);
  fs::create_directories(to.parent_path());
  fs::copy(from, to, fs::copy_options::recursive);
}

// When each file in a folder was last written.
std::map<std::string, fs::file_time_type> WriteTimes(const fs::path& folder)
{
  std::map<std::string, fs::file_time_type> times;
  for (const auto& entry : fs::directory_iterator(folder)) times[entry.path().filename().string()] = entry.last_write_time();
  return times;
}

// Every file below a folder with what it holds.
std::map<std::string, std::string> Snapshot(const fs::path& folder)
{
  std::map<std::string, std::string> files;
  if (!fs::exists(folder)) return files;
  for (const auto& entry : fs::recursive_directory_iterator(folder))
    files[fs::relative(entry.path(), folder).generic_string()] = entry.is_regular_file() ? ReadText(entry.path()) : std::string("<dir>");
  return files;
}

void Frames(int count = 1)
{
  for (int index = 0; index < count; ++index)
  {
    gNow += 16;
    os::system::RunFrame();
  }
}

void Key(std::size_t row, std::size_t column, bool pressed)
{
  CardenzaSim::Input::SetMatrixKey(row, column, pressed);
  Frames();
}

void Tap(std::size_t row, std::size_t column)
{
  Key(row, column, true);
  Key(row, column, false);
}

apps::GrooveApp& Groove()
{
  auto* groove = dynamic_cast<apps::GrooveApp*>(os::system::ActiveApplication());
  assert(groove != nullptr);
  groove->UseClock(&FakeClock);
  return *groove;
}

// A second app to switch to; a system app, so it is never remembered as the boot app.
class BlankApp : public app::Application {
public:
  void Setup(const std::vector<std::string>&) override {}
  void Tick() override {}
  void RenderFrame() override {}
};

constexpr const char* kBlankId = "Test/Blank";

void RegisterBlankApp()
{
  app::ApplicationInfo blank;
  blank.id = kBlankId;
  blank.name = "Blank";
  blank.author = "Test";
  blank.isSystem = true;
  blank.factory = &app::MakeApplication<BlankApp>;
  assert(app::RegisterApplication(blank));
}

void SwitchTo(const std::string& id)
{
  assert(os::system::SwitchApplication(id));
  Frames();
  assert(os::system::ActiveApplicationId() == id);
}

// FN + S: the project saved under its name, or the first free SONG n.
void QuickSave()
{
  Key(2, 0, true);
  Tap(2, 3);
  Key(2, 0, false);
}

// The first-run demo (synth::demo): what the groovebox holds after a start, LOFI RAIN as it is in the image.
bool IsDemo(apps::GrooveApp& groove)
{
  using Kind = synth::SynthEngineKind;
  const std::array<Kind, 4> kinds{{Kind::Drums, Kind::Juno, Kind::Dx7, Kind::Dx7}};
  const std::array<const char*, 4> presets{{"drums.808", "juno.a55", "dx7.rom1a.11", "dx7.rom1a.21"}};
  for (std::size_t track = 0; track < kinds.size(); ++track)
    if (groove.EngineKind(track) != kinds[track] || groove.Engine(track)->CurrentPresetId() != presets[track] ||
        groove.Sequencer().ActivePattern(track) != 0)
      return false;
  return groove.Ui().State().projectName == "LOFI RAIN" && groove.Sequencer().Swing() == 62 && !groove.Sequencer().SongMode() &&
         groove.Ui().State().track == 0 && groove.TrackLevel(0) == 58 && groove.TrackLevel(3) == 46;
}

// PLAY plays it: every track sounds within the first bar (the sequencer's clock runs in real time).
void PlayDemo(apps::GrooveApp& groove)
{
  assert(!groove.Sequencer().Playing());
  const std::uint32_t orphans = groove.EndedOrphanNotes();
  std::array<std::int16_t, 256> block{};
  // Frames with the audio they would have on the device (the notes reach the engines as blocks render).
  const auto play = [&]() {
    Frames();
    synth::audio::RenderFrames(block.data(), block.size());
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  };
  Tap(3, 13);  // PLAY
  assert(groove.Sequencer().Playing());
  std::array<bool, 4> heard{};
  int peak = 0;
  const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(4);
  while (std::chrono::steady_clock::now() < until && !(heard[0] && heard[1] && heard[2] && heard[3] && peak > 3000))
  {
    play();
    for (const std::int16_t sample : block) peak = std::max(peak, std::abs(static_cast<int>(sample)));
    for (std::size_t track = 0; track < heard.size(); ++track) heard[track] = heard[track] || groove.TrackActivity(track) > 0.0f;
  }
  assert(heard[0] && heard[1] && heard[2] && heard[3] && peak > 3000);
  Tap(3, 13);
  assert(!groove.Sequencer().Playing());
  // Stopped, every note ends with it (the safety net for notes nobody owns had nothing to do).
  for (int frame = 0; frame < 40; ++frame) play();
  for (std::size_t track = 0; track < synth::kSynthTrackCount; ++track)
  {
    const synth::audio::NoteSet held = synth::audio::HeldNotes(track);
    assert(std::all_of(held.begin(), held.end(), [](std::uint32_t word) { return word == 0; }));
  }
  assert(groove.EndedOrphanNotes() == orphans);
}

// A start that finds nothing of the groovebox on the card opens the demo and copies it to Projects once;
// the autosave takes over from there. A card with anything of the app on it keeps its behaviour.
void TestFirstRun(const fs::path& root)
{
  const fs::path card = root / "sdcard";
  const fs::path product = card / "Apps" / "CardenzaSynth";
  const fs::path copy = product / "Projects" / "LOFI RAIN.ccproj";
  const fs::path sessionFolder = product / "Session";
  const fs::path autosave = sessionFolder / "autosave.ccproj";
  const std::string demo(synth::demo::ProjectText());
  // The image carries the bundled file as it is, and it reads as a project of this firmware.
  assert(demo.rfind("CARDENZA_PROJECT 7\n", 0) == 0 && demo.size() > 6000 && demo.back() == '\n');
  {
    synth::ProjectData project;
    assert(synth::demo::Load(project) == synth::ProjectResult::Ok && project.sequence->bpm == 82 && project.sequence->songLength == 9);
  }

  // A new device: an empty card.
  RegisterBlankApp();
  os::system::UseClock(&FakeClock);
  assert(os::system::Begin());
  auto* groove = &Groove();
  assert(IsDemo(*groove) && groove->Sequencer().Tempo() == 82 && !groove->Ui().State().dirty);
  assert(groove->Ui().TopModal() == nullptr && groove->Ui().State().scene == groove::Scene::Instrument);
  // In FILES, as it is in the image.
  assert(ReadText(copy) == demo && !fs::exists(fs::path(copy).concat(".bak")));
  const auto projects = groove->ListProjects();
  assert(projects.size() == 1 && projects[0] == "LOFI RAIN");
  const auto copied = fs::last_write_time(copy);
  PlayDemo(*groove);

  // Untouched, it is in the autosave a moment later: the next start goes on with it.
  const fs::path cut = root / "power-cut";
  const auto restart = [&](bool powerCut) {
    // The switch stands in for the restart. A power cut: the card is put back to what it held before
    // (the switch itself writes the autosave, as Suspend does).
    if (powerCut) CopyFolder(sessionFolder, cut);
    SwitchTo(kBlankId);
    if (powerCut) CopyFolder(cut, sessionFolder);
    SwitchTo("Cardenza/Synth");
    groove = &Groove();
    Frames();
  };
  gNow += 2000;
  Frames(4);
  assert(Contains(ReadText(autosave), "\nSEQ 82 62\n") && Contains(ReadText(sessionFolder / "autosave.txt"), "name=LOFI RAIN\n"));
  // Worked on, then the power goes: the next start restores the autosave, not the demo again.
  Key(2, 0, true);
  Tap(0, 6);  // FN + 6: BPM + 1
  Key(2, 0, false);
  assert(groove->Sequencer().Tempo() == 83 && groove->Ui().State().dirty);
  Frames(140);
  assert(Contains(ReadText(autosave), "\nSEQ 83 62\n"));
  restart(true);
  assert(groove->Ui().State().projectName == "LOFI RAIN" && groove->Sequencer().Tempo() == 83 && groove->Ui().State().dirty);
  // The copy was made once: the starts after the first one leave it alone.
  assert(ReadText(copy) == demo && fs::last_write_time(copy) == copied);
  // NEW is the empty project, as ever.
  {
    groove::ProjectUiSettings ui;
    std::string message;
    assert(groove->NewProject(ui, message));
    for (std::size_t track = 0; track < synth::kSynthTrackCount; ++track) assert(groove->EngineKind(track) == apps::GrooveApp::kDefaultKinds[track]);
    groove->Ui().Restore(ui, "");
  }

  // Anything of the app on the card is not a first start: no demo, no copy, the working state as before.
  const auto startWith = [&](const std::map<std::string, std::string>& files) {
    SwitchTo(kBlankId);
    for (const char* folder : {"Projects", "Presets", "Session"}) fs::remove_all(product / folder);
    fs::remove(product / "Settings" / "synth.cfg");
    for (const auto& [path, text] : files) WriteText(product / path, text);
    SwitchTo("Cardenza/Synth");
    groove = &Groove();
    Frames();
  };
  const auto emptyProject = [&]() {
    for (std::size_t track = 0; track < synth::kSynthTrackCount; ++track)
      if (groove->EngineKind(track) != apps::GrooveApp::kDefaultKinds[track]) return false;
    return groove->Ui().State().projectName.empty() && !fs::exists(copy);
  };
  // Empty again (a new card): the demo again. A lesson sets it aside and brings it back like any other
  // working state.
  startWith({});
  assert(IsDemo(*groove) && ReadText(copy) == demo);
  CardenzaSim::Input::SendComputerApp("GE");
  Frames(2);
  std::string reply, said;
  while (CardenzaSim::Input::TakeDeviceApp(said)) reply += said + "|";
  assert(Contains(reply, "GE1") && groove->Ui().State().projectName.empty() && groove->EngineKind(3) == synth::SynthEngineKind::Sampler);
  CardenzaSim::Input::SendComputerApp("GX");
  Frames(2);
  assert(IsDemo(*groove));
  // An autosave alone (the demo's copy deleted): restored.
  Frames(140);
  const std::string kept = ReadText(autosave);
  const std::string keptInfo = ReadText(sessionFolder / "autosave.txt");
  assert(Contains(kept, "\nSEQ 82 62\n"));
  startWith({{"Session/autosave.ccproj", kept}, {"Session/autosave.txt", keptInfo}});
  assert(IsDemo(*groove) && !fs::exists(copy));
  // A sound a newer firmware wrote (a parameter this one does not have, a value past its range): the
  // working state keeps the rest of it, the preset and its other edits.
  {
    std::string newer = kept;
    const auto track = newer.find("\nTRACK 1 ");
    const auto param = newer.find("\nPARAM ", track);
    const auto lineEnd = newer.find('\n', param + 1);
    assert(track != std::string::npos && param != std::string::npos && lineEnd != std::string::npos);
    const int count = std::stoi(newer.substr(param + 7, lineEnd - param - 7));
    newer.replace(param, lineEnd - param, "\nPARAM " + std::to_string(count + 1) + "\n\"zz.future\" 5");
    const auto drive = newer.find("\"fx.drive\" ", param);
    assert(drive != std::string::npos && drive < newer.find("\nTRACK 2 ", param));
    newer.replace(drive, newer.find('\n', drive) - drive, "\"fx.drive\" 900");
    startWith({{"Session/autosave.ccproj", newer}, {"Session/autosave.txt", keptInfo}});
    synth::SynthParameterInfo info;
    assert(IsDemo(*groove) && groove->Engine(1)->GetParameterInfo("fx.drive", info) && info.value == info.maxValue);
  }
  // The app's settings alone, a project alone, a preset alone, a sample take alone: an empty project.
  startWith({{"Settings/synth.cfg", "keys.select=1\n"}});
  assert(emptyProject() && groove->Ui().Settings().keyboard.multiSelect);
  startWith({{"Projects/MINE.ccproj", "CARDENZA_PROJECT 4\n"}});
  assert(emptyProject() && ReadText(product / "Projects" / "MINE.ccproj") == "CARDENZA_PROJECT 4\n");
  startWith({{"Presets/DX7/user.ccpreset", "x"}});
  assert(emptyProject());
  // A user preset bank a newer firmware wrote (a parameter this one does not have, a value past its
  // range) with an entry this one cannot use: the others are listed, and the first save keeps the
  // bank as it was beside the new one, once.
  {
    const std::string bank = "CARDENZA_PRESETS 1 \"dx7\"\n"
                             "\"user.1\" \"NEWER\" \"dx7.rom1a.11\" 2\n\"zz.future\" 3\n\"fx.drive\" 900\n"
                             "\"user.2\" \"GONE\" \"dx7.nowhere\" 0\n"
                             "\"user.3\" \"PLAIN\" \"dx7.rom1a.11\" 0\n";
    startWith({{"Presets/DX7/user.ccpreset", bank}});
    synth::ISynthEngine* fm = groove->Engine(2);
    assert(fm != nullptr && fm->Descriptor().kind == synth::SynthEngineKind::Dx7 && fm->RefreshPresetCatalog());
    const auto userNames = [&]() {
      std::vector<std::string> names;
      for (const auto& preset : fm->ListPresets({0, 4096}).items)
        if (preset.writable) names.push_back(preset.name);
      return names;
    };
    assert((userNames() == std::vector<std::string>{"NEWER", "PLAIN"}));
    assert(fm->LoadPreset("user.1"));
    synth::SynthParameterInfo info;
    assert(fm->GetParameterInfo("fx.drive", info) && info.value == info.maxValue);
    const fs::path bankPath = product / "Presets" / "DX7" / "user.ccpreset";
    assert(fm->SavePreset("", "MINE"));
    assert(ReadText(fs::path(bankPath.string() + ".old")) == bank && !fs::exists(bankPath.string() + ".bak"));
    assert((userNames() == std::vector<std::string>{"NEWER", "PLAIN", "MINE"}));
    const std::string saved = ReadText(bankPath);
    assert(!Contains(saved, "zz.future") && !Contains(saved, "GONE") && Contains(saved, "\"fx.drive\" " + std::to_string(info.maxValue)));
    // The bank reads whole now: a second save keeps no other copy.
    assert(fm->SavePreset("", "MORE"));
    assert(ReadText(fs::path(bankPath.string() + ".old")) == bank && !fs::exists(bankPath.string() + ".bak"));
    assert(userNames().size() == 4);
  }
  startWith({{"Session/take-2.wav", "RIFF not really a wave"}});
  assert(emptyProject());
  // A file of that name is never replaced.
  WriteText(copy, "mine\n");
  assert(!synth::demo::CopyToProjects() && ReadText(copy) == "mine\n");
  fs::remove(copy);
  assert(synth::demo::CopyToProjects() && ReadText(copy) == demo);

  os::system::Shutdown();
  std::cout << "First-run lifecycle passed\n";
}

// No card at the start: the whole run makes no card operation, even after a card goes in, and the
// screen says that nothing will be saved.
void TestNoCardBoot(const fs::path& root)
{
  const fs::path card = root / "sdcard";
  const fs::path product = card / "CardenzaSynth";
  // A card with settings, a project and an autosave: none of it may be read or changed.
  WriteText(product / "Settings" / "system.cfg", "protocol=2\nsys.volume=47\nsys.volume.rev=2\nsys.led=5\nboot.app=Cardenza/Synth\n");
  WriteText(product / "Settings" / "synth.cfg", "keys.select=1\n");
  WriteText(product / "Projects" / "ON CARD.ccproj", "CARDENZA_PROJECT 4\n");
  WriteText(product / "Session" / "autosave.txt", "generation=3\nname=ON CARD\ndirty=0\n");
  WriteText(product / "Session" / "autosave.ccproj", "CARDENZA_PROJECT 7\n");
  const auto before = Snapshot(card);

  CardenzaSim::Input::SetCardInserted(false);
  RegisterBlankApp();
  os::system::UseClock(&FakeClock);
  assert(os::system::Begin());
  assert(os::storage::CardMissingThisRun() && !os::storage::CardPresent() && !os::storage::CardMounted());
  auto* groove = &Groove();
  // The defaults, not the card's (the volume is the board's: never the card's 47).
  assert(groove->MasterVolume() != 47 && groove->ScreenTheme() == os::storage::kDefaultTheme);
  assert(!groove->Ui().Settings().keyboard.multiSelect);
  // Nothing to restore: every start without a card is a first one, with the demo (copied nowhere).
  assert(IsDemo(*groove) && groove->Sequencer().Tempo() == 82 && !groove->Ui().State().dirty);
  assert(!groove->QuerySystem().storageReady);

  // The notice is there at the start and still there after the boot animation, until ENTER.
  const auto notice = [&]() {
    const groove::Modal* modal = groove->Ui().TopModal();
    return modal != nullptr && modal->kind == groove::ModalKind::Confirm && modal->confirmPurpose == groove::ConfirmPurpose::Notice &&
           modal->title == "NO SD CARD" && Contains(modal->detail, "NOTHING WILL BE SAVED");
  };
  assert(notice());
  Frames(static_cast<int>(groove::kBootMs / 16) + 120);
  assert(notice());

  // A card put in now changes nothing until the next start.
  CardenzaSim::Input::SetCardInserted(true);
  Frames(700);
  assert(!os::storage::CardPresent() && !os::storage::CardMounted() && !groove->QuerySystem().storageReady);
  assert(notice());
  Tap(2, 13);  // ENTER: read
  assert(groove->Ui().TopModal() == nullptr);

  // Nothing on the card is listed or loaded, and saving says why it cannot.
  assert(groove->ListProjects().empty() && groove->ListSamples().empty());
  std::string message;
  groove::ProjectUiSettings ui;
  assert(!groove->LoadProject("ON CARD", ui, message) && message == "NO SD CARD");
  QuickSave();
  assert(groove->Ui().State().toast.text == "NO SD CARD" && groove->Ui().State().projectName == "LOFI RAIN");
  // The guide has nowhere to keep the working state.
  CardenzaSim::Input::SendComputerApp("GE");
  Frames(2);
  std::string reply, said;
  while (CardenzaSim::Input::TakeDeviceApp(said)) reply += said + "|";
  assert(Contains(reply, "GE0 card"));

  // Work as usual: settings and the session stay in RAM, nothing is written, no log either.
  groove->SetMasterVolume(70);
  groove->SetScreenTheme(os::storage::Theme::Light);
  groove->Sequencer().SetTempo(133);
  for (int beat = 0; beat < 10; ++beat)
  {
    Tap(1, 1);
    Frames(20);
  }
  Device::Log::Write("test: no card");
  gNow += 70000;
  Frames(400);
  groove->FlushSession();
  assert(os::storage::AnySettingsDirty() && !os::log::Flush());
  assert(groove->MasterVolume() == 70 && groove->ScreenTheme() == os::storage::Theme::Light && groove->Sequencer().Tempo() == 133);
  // An app switch and back keeps the settings in RAM; the working state has nowhere to wait.
  SwitchTo(kBlankId);
  SwitchTo("Cardenza/Synth");
  groove = &Groove();
  assert(groove->MasterVolume() == 70 && groove->ScreenTheme() == os::storage::Theme::Light && os::storage::AnySettingsDirty());
  assert(notice());
  groove->SetScreenTheme(os::storage::kDefaultTheme);
  os::system::Shutdown();
  assert(os::system::ActiveApplication() == nullptr);

  assert(Snapshot(card) == before && !fs::exists(root / "internal"));
  std::cout << "No-card lifecycle passed\n";
}

}  // namespace

int main(int argc, char** argv)
{
  const auto root = fs::temp_directory_path() /
                    ("cardenza-lifecycle-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  fs::create_directories(root);
  fs::current_path(root);
  if (!fs::equivalent(fs::path(Device::Storage::RootPath()).parent_path(), root))
  {
    std::cerr << "Lifecycle tests require an isolated card under their temporary working directory\n";
    return 1;
  }
  if (argc == 2 && std::string(argv[1]) == "--first-run")
  {
    TestFirstRun(root);
    fs::current_path(fs::temp_directory_path());
    fs::remove_all(root);
    return 0;
  }
  if (argc == 2 && std::string(argv[1]) == "--no-card")
  {
    TestNoCardBoot(root);
    fs::current_path(fs::temp_directory_path());
    fs::remove_all(root);
    return 0;
  }
  assert(argc == 1);
  const fs::path card = root / "sdcard";
  // This firmware's folder in CardenzaHAL's layout; firmware up to 0.2.2 (and the 0.1.0 release) kept
  // everything in <card>/CardenzaSynth, which moves there at the start.
  const fs::path legacy = card / "CardenzaSynth";
  const fs::path product = card / "Apps" / "CardenzaSynth";
  const fs::path systemSettings = product / "Settings" / "system.cfg";
  const fs::path synthSettings = product / "Settings" / "synth.cfg";
  const fs::path sessionFolder = product / "Session";

  // A card the 0.1.0 release wrote: its files move as they are and are read there.
  WriteText(legacy / "Samples" / "kick.wav", "RIFF not really a wave");
  WriteText(legacy / "Projects" / "OLD SONG.ccproj", "CARDENZA_PROJECT 4\n");
  // Its volume and key lights: the board's settings now (the HOME menu's), so these stay unread.
  WriteText(legacy / "Settings" / "system.cfg", "protocol=2\nsys.volume=85\nsys.led=9\nfuture.system=keep\n");
  WriteText(legacy / "Settings" / "synth.cfg", "keys.select=1\nfuture.synth=keep\n");
  // What development builds wrote in between (protocol 1, Cardenza/): neither read nor changed.
  const fs::path between = card / "Cardenza";
  WriteText(between / "System" / "settings.cfg", "protocol=1\nsys.led=3\n");
  WriteText(between / "Apps" / "Cardenza" / "Synth" / "Projects" / "BETWEEN.ccproj", "CARDENZA_PROJECT 7\n");
  const auto betweenFiles = Snapshot(between);

  RegisterBlankApp();
  os::system::UseClock(&FakeClock);
  assert(os::system::Begin());
  assert(!os::storage::CardMissingThisRun() && os::storage::CardMounted());
  assert(os::system::ActiveApplicationId() == "Cardenza/Synth");
  auto* groove = &Groove();
  assert(!fs::exists(legacy) && fs::is_regular_file(product / "Projects" / "OLD SONG.ccproj"));
  assert(groove->Ui().TopModal() == nullptr);  // no notice with a card
  // The card of an older firmware (moved into the app's folder first) is not a first start: no demo.
  assert(groove->Ui().State().projectName.empty() && groove->EngineKind(3) == synth::SynthEngineKind::Sampler);
  assert(!fs::exists(product / "Projects" / "LOFI RAIN.ccproj"));
  assert(groove->MasterVolume() != 85 && Device::LED::GlobalBrightness() != 9 && os::storage::kDefaultOutputVolume == 43);
  // The volume is a level of CardenzaHAL's table (the simulator builds the HAL's settings logic): 43 is -42 dB,
  // 127 0 dB; a project's MASTER keeps the nearest value on the old 0-100 curve (70 for level 107, -10 dB).
  assert(Device::Audio::OutputVolumeDb(43) == -42.0f && Device::Audio::OutputVolumeDb(127) == 0.0f &&
         Device::Audio::OutputVolumeDb(1) == -78.0f);
  assert(Device::Audio::LegacyOutputVolume(107) == 70 && Device::Audio::LegacyOutputVolume(127) == 100 &&
         Device::Audio::LegacyOutputVolume(0) == 0);
  // The simulators' speaker: the default at unity, quieter levels dB for dB, louder ones at unity, 0 silent.
  {
    const std::uint8_t before = Device::Audio::OutputVolume();
    Device::Audio::SetOutputVolume(43);
    assert(CardenzaSim::Input::OutputGain() == 1.0f);
    Device::Audio::SetOutputVolume(127);
    assert(CardenzaSim::Input::OutputGain() == 1.0f);
    Device::Audio::SetOutputVolume(31);  // 6 dB under the default: half
    assert(std::fabs(CardenzaSim::Input::OutputGain() - 0.5f) < 0.002f);
    Device::Audio::SetOutputVolume(0);
    assert(CardenzaSim::Input::OutputGain() == 0.0f);
    Device::Audio::SetOutputVolume(before);
  }
  assert(groove->Ui().Settings().keyboard.multiSelect);

  // The release's project and sample are there; the folders in between are not read.
  const auto projects = groove->ListProjects();
  assert(std::find(projects.begin(), projects.end(), "OLD SONG") != projects.end());
  assert(std::find(projects.begin(), projects.end(), "BETWEEN") == projects.end());
  const auto samples = groove->ListSamples();
  assert(std::find(samples.begin(), samples.end(), "kick.wav") != samples.end());
  std::string text = ReadText(systemSettings);
  assert(Contains(text, "protocol=2\n") && Contains(text, "future.system=keep\n") && Contains(text, "boot.app=Cardenza/Synth\n"));
  for (const char* folder : {"Settings", "Samples", "Projects", "Presets/DX7", "Presets/Drums", "Session"}) assert(fs::is_directory(product / folder));
  assert(!fs::exists(product / "Apps") && !fs::exists(root / "internal"));

  // The console log (OS/System/Log.h): on by default, written to CardenzaSynth/Logs every few seconds.
  const fs::path logFile = product / "Logs" / "log.txt";
  assert(os::storage::LogEnabled() && os::log::FilePath() == logFile.generic_string());
  gNow += os::log::kWriteIntervalMs;
  Frames(1);
  Device::Log::Write("test: first line");
  Frames(1);
  assert(!Contains(ReadText(logFile), "test: first line"));  // not every frame
  gNow += os::log::kWriteIntervalMs;
  Frames(1);
  assert(Contains(ReadText(logFile), "test: first line\n") && Device::Log::Pending() == 0);
  // Off: nothing goes to the card, the newest lines wait in the ring and come when it is on again.
  groove->SetLogging(false);
  assert(!os::storage::LogEnabled());
  Device::Log::Write("test: while off");
  gNow += os::log::kWriteIntervalMs;
  Frames(1);
  assert(!Contains(ReadText(logFile), "while off") && !os::log::Flush());
  groove->SetLogging(true);
  assert(os::log::Flush() && Contains(ReadText(logFile), "test: while off\n"));
  // More than the ring holds before a write: the file says what is missing.
  for (int line = 0; line < 2000; ++line) Device::Log::Write(std::string(60, 'x'));
  assert(os::log::Flush() && Contains(ReadText(logFile), "bytes lost here]"));
  // Past its size the file becomes log.1.txt and a new one starts.
  for (int round = 0; round < 12 && !fs::exists(product / "Logs" / "log.1.txt"); ++round)
  {
    for (int line = 0; line < 900; ++line) Device::Log::Write(std::string(60, 'y'));
    // One write takes a bounded amount: the rest waits for the next.
    while (Device::Log::Pending() > 0) assert(os::log::Flush());
  }
  assert(fs::exists(product / "Logs" / "log.1.txt") && fs::file_size(product / "Logs" / "log.1.txt") > static_cast<std::uintmax_t>(os::log::kMaxFileBytes));
  Device::Log::Write("test: after the rotation");
  assert(os::log::Flush() && Contains(ReadText(logFile), "after the rotation") &&
         fs::file_size(logFile) < static_cast<std::uintmax_t>(os::log::kMaxFileBytes));

  // The board's volume, play settings and the session.
  groove->SetMasterVolume(60);
  assert(Device::Audio::OutputVolume() == 60);
  groove->Sequencer().SetTempo(133);
  const std::uint8_t note = 64;
  groove->Sequencer().PressStep(3, &note, 1);
  groove->Sequencer().ReleaseStep(3);
  synth::ArpSettings arp;
  arp.mode = synth::ArpMode::Up;
  arp.rate = 2;
  arp.gate = 70;
  groove->Sequencer().SetArpSettings(synth::kDefaultActiveTrack, arp);  // T1's arpeggiator
  Key(0, 0, true);  // ESC + GRID column 1: SETUP
  Tap(0, 9);
  Key(0, 0, false);
  assert(groove->Ui().State().scene == groove::Scene::Setup);
  while (groove->Ui().CurrentPage() != groove::kSetupKeys) Tap(3, 0);  // CTRL to KEYS
  Tap(0, 12);  // OCTAVE
  Tap(0, 13);  // ADD
  Tap(0, 0);   // ESC: back
  assert(groove->Ui().State().keyboard.octave == 1 && groove->Ui().State().scene != groove::Scene::Setup);
  // Fn + S on an unnamed project saves it right away as the first free SONG n (no name field).
  QuickSave();
  assert(groove->Ui().State().projectName == "SONG 01");
  assert(fs::is_regular_file(product / "Projects" / "SONG 01.ccproj"));
  // Changes after the save live only in the session.
  groove->SetTrackLevel(1, 42);

  // Settings are written a second after the last change; the volume is not one of them (the board's).
  Frames(70);
  text = ReadText(systemSettings);
  assert(Contains(text, "sys.volume=85\n") && !Contains(text, "sys.volume=60") && Contains(text, "future.system=keep\n"));
  // The play settings are project data (since format 6): the keyboard and each track's chord and arp.
  text = ReadText(synthSettings);
  assert(Contains(text, "future.synth=keep\n") && !Contains(text, "arp.") && !Contains(text, "keys.octave"));
  text = ReadText(product / "Projects" / "SONG 01.ccproj");
  assert(text.find("CARDENZA_PROJECT 8\n") == 0 && Contains(text, "\nUI 0 1 0 0 0 ") && Contains(text, "\nKEYS 0 110\n"));
  assert(Contains(text, "\nPLAYFX 0 0 0 1 2 1 70 0\n") && Contains(text, "\nPLAYFX 1 0 0 0 3 1 50 0\n"));

  // A short HOME press does nothing in the groovebox: the key is unassigned for now.
  const std::uint32_t panic = groove->Ui().State().panicAt;
  CardenzaSim::Input::SetHomeButton(true);
  Frames();
  CardenzaSim::Input::SetHomeButton(false);
  Frames();
  assert(os::system::ActiveApplicationId() == "Cardenza/Synth" && groove->Ui().State().panicAt == panic);

  // Holding HOME stays with the app: this firmware has no launcher of its own.
  CardenzaSim::Input::SetHomeButton(true);
  Frames(80);
  CardenzaSim::Input::SetHomeButton(false);
  Frames();
  assert(os::system::ActiveApplicationId() == "Cardenza/Synth");
  groove = &Groove();

  // Another app: the groovebox is suspended (the autosave written) and destroyed.
  SwitchTo(kBlankId);
  const fs::path autosave = sessionFolder / "autosave.ccproj";
  const fs::path autosaveInfo = sessionFolder / "autosave.txt";
  assert(Contains(ReadText(autosaveInfo), "name=SONG 01\n") && Contains(ReadText(autosave), "\nSEQ 133 "));
  // A system app does not change the boot app.
  assert(Contains(ReadText(systemSettings), "boot.app=Cardenza/Synth\n"));

  // Back to the groovebox, as it was.
  SwitchTo("Cardenza/Synth");
  groove = &Groove();
  assert(groove->Sequencer().Tempo() == 133 && groove->Sequencer().BuildUiState(synth::kDefaultActiveTrack).steps[3].hasEvents);
  assert(groove->TrackLevel(1) == 42 && groove->Ui().State().projectName == "SONG 01");
  assert(groove->MasterVolume() == 60);
  assert(groove->Ui().State().keyboard.octave == 1 && groove->Sequencer().GetArpSettings(synth::kDefaultActiveTrack) == arp);
  assert(groove->Sequencer().GetArpSettings(1) == synth::ArpSettings{});
  assert(!fs::exists(sessionFolder / "restoring.txt"));

  // The power can go at any moment. Nothing tells the app: what counts is what is on the card then.
  const fs::path cut = root / "power-cut";
  const auto powerCut = [&]() { CopyFolder(sessionFolder, cut / "session"); };
  const auto restart = [&]() {
    // The switch stands in for the restart; the card is put back to what the cut left.
    SwitchTo(kBlankId);
    CopyFolder(cut / "session", sessionFolder);
    SwitchTo("Cardenza/Synth");
    groove = &Groove();
    Frames();
  };
  const auto keepWorking = [&](std::uint16_t tempo) {
    groove->Sequencer().SetTempo(tempo);
    Tap(1, 1);  // any key: it may have changed something
  };
  const auto autosaved = [&](std::uint16_t tempo) { return Contains(ReadText(autosave), "\nSEQ " + std::to_string(tempo) + " "); };
  // A moment after the last key the work is kept, as the unsaved state it is.
  keepWorking(141);
  Frames(140);
  assert(autosaved(141));
  powerCut();
  // This one is too recent: the cut takes it.
  keepWorking(97);
  Frames(3);
  assert(!autosaved(97));
  restart();
  assert(groove->Sequencer().Tempo() == 141 && groove->TrackLevel(1) == 42);
  assert(groove->Ui().State().projectName == "SONG 01");
  // Again right after the start, before anything else happened: nothing was used up.
  powerCut();
  restart();
  assert(groove->Sequencer().Tempo() == 141 && groove->Ui().State().projectName == "SONG 01");
  // FlushSession (the web page closing) writes a change at once, without waiting for it to settle.
  keepWorking(133);
  Frames(3);
  groove->FlushSession();
  powerCut();
  restart();
  assert(groove->Sequencer().Tempo() == 133);
  keepWorking(141);
  groove->FlushSession();
  std::cout << "Autosave: " << fs::file_size(autosave) << " bytes" << std::endl;

  // A key that changes nothing writes nothing.
  {
    Tap(1, 1);
    Frames(140);
    const auto before = WriteTimes(sessionFolder);
    Tap(1, 1);
    Frames(140);
    assert(WriteTimes(sessionFolder) == before);
    assert(groove->Sequencer().InsertNote(1, 0, 5, 0, 72, 100, 24));
    Tap(1, 1);
    Frames(140);
    assert(WriteTimes(sessionFolder) != before && Contains(ReadText(autosave), "\n0 5 72 100 24 0 1\n"));
    assert(groove->Sequencer().ClearPatternEvents(1, 0));
    Tap(1, 1);
    Frames(140);
  }

  // FN + X deletes an empty pattern once ENTER says yes (SEQ): a key like every edit, so the autosave
  // keeps it gone across a power cut, as the unsaved change it is.
  {
    const std::size_t track = groove->Ui().State().track;
    const std::size_t before = groove->Sequencer().PatternCount(track);
    assert(groove->Sequencer().SelectOrCreatePattern(before));
    Tap(1, 1);
    Frames(140);
    Key(0, 0, true);  // ESC map: SEQ
    Tap(0, 11);
    Key(0, 0, false);
    Frames(30);
    assert(groove->Ui().State().scene == groove::Scene::Sequence);
    Key(2, 0, true);  // FN + X
    Tap(3, 4);
    Key(2, 0, false);
    assert(groove->Ui().TopModal() != nullptr && groove->Ui().TopModal()->confirmPurpose == groove::ConfirmPurpose::DeletePattern);
    Tap(2, 13);  // ENTER
    assert(groove->Sequencer().PatternCount(track) == before && groove->Ui().State().dirty);
    Frames(140);
    powerCut();
    restart();
    assert(groove->Sequencer().PatternCount(track) == before && groove->Ui().State().dirty);
  }

  // Playing or not: the card is written on the device's background task, so the music does not wait.
  {
    groove->Sequencer().Play();
    keepWorking(150);
    Frames(140);
    assert(autosaved(150));
    // Keys in a row put it off, also with the transport stopped...
    groove->Sequencer().Stop();
    keepWorking(151);
    for (int beat = 0; beat < 20; ++beat)
    {
      Tap(1, 1);
      Frames(20);
    }
    assert(!autosaved(151));
    // ...but a minute at most after the first change it does not have.
    for (int second = 0; second < 61; ++second)
    {
      gNow += 1000;
      Tap(1, 1);
    }
    assert(autosaved(151));
    Frames(140);
  }

  // A write that fails is tried again, and says so once. The wait does not start over: keys that never
  // stop do not keep a failed autosave from the card for good.
  {
    const fs::path obstacle = sessionFolder / "autosave.ccproj.tmp";
    fs::create_directory(obstacle);  // the project's temporary file cannot be made
    keepWorking(152);
    Frames(140);
    assert(!autosaved(152) && groove->Ui().State().toast.text == "AUTOSAVE FAILED: SD CARD ERROR");
    fs::remove(obstacle);
    Frames(200);  // the next try, two seconds later
    assert(autosaved(152) && os::storage::CardMounted());
    fs::create_directory(obstacle);
    keepWorking(153);
    // A key every second: never settled, so only the longest wait brings the first try, and it fails.
    for (int second = 0; second < 60; ++second)
    {
      gNow += 1000;
      Tap(1, 1);
    }
    assert(!autosaved(153) && groove->Ui().State().toast.text == "AUTOSAVE FAILED: SD CARD ERROR");
    fs::remove(obstacle);
    for (int second = 0; second < 10; ++second)
    {
      gNow += 1000;
      Tap(1, 1);
    }
    assert(autosaved(153));
    Frames(140);
  }

  // The card out: the changes wait for it (and the screen says so once), then go to it.
  {
    CardenzaSim::Input::SetCardInserted(false);
    Frames(140);
    keepWorking(154);
    Frames(140);
    assert(!autosaved(154) && groove->Ui().State().toast.text == "AUTOSAVE FAILED: NO SD CARD");
    assert(!groove->QuerySystem().storageReady);
    CardenzaSim::Input::SetCardInserted(true);
    Frames(400);
    assert(autosaved(154) && groove->QuerySystem().storageReady);
  }

  // A sample the autosave names that is not there (the card was swapped, say) is kept as a name and
  // comes back when the card does.
  {
    const std::string tiny = (product / "Samples" / "tiny.wav").string();
    const std::array<std::int16_t, 64> frames{{1000, -1000}};
    assert(synth::sampler::WriteMono16Wav(tiny, frames.data(), frames.size(), 44100));
    assert(groove->Sampler().SelectBrowserSample(3, "tiny.wav"));
    Tap(1, 1);
    Frames(140);
    assert(Contains(ReadText(autosave), "\"tiny.wav\""));
    fs::rename(tiny, tiny + ".out");
    powerCut();
    restart();
    assert(groove->Sampler().BuildUiState(3).sampleFileName.empty());
    // Saved again meanwhile, it still names the sample.
    keepWorking(145);
    Frames(140);
    assert(autosaved(145) && Contains(ReadText(autosave), "\"tiny.wav\""));
    CardenzaSim::Input::SetCardInserted(false);
    Frames(140);
    fs::rename(tiny + ".out", tiny);
    CardenzaSim::Input::SetCardInserted(true);
    Frames(140);
    assert(groove->Sampler().BuildUiState(3).sampleFileName == "tiny.wav");
    Tap(1, 1);
    Frames(140);
    fs::remove(tiny);
    powerCut();
    restart();
  }

  // A chop track (an engine 0.2.2 does not have) comes back from the autosave as it was: the
  // autosave's .ccproj holds the sampler on the same file, its engine file (autosave.ccx) the chop.
  {
    const std::string chopFile = (product / "Samples" / "chopped.wav").string();
    std::vector<std::int16_t> frames(8000);
    for (std::size_t frame = 0; frame < frames.size(); ++frame) frames[frame] = static_cast<std::int16_t>((frame % 100) * 200 - 10000);
    assert(synth::sampler::WriteMono16Wav(chopFile, frames.data(), frames.size(), 44100));
    std::string error;
    assert(groove->SwitchEngine(2, synth::SynthEngineKind::Chop, error));
    assert(groove->Sampler().SelectBrowserSample(2, "chopped.wav"));
    assert(groove->Engine(2)->SetParameterValue("slice.03.start", 1500) && groove->Engine(2)->SetParameterValue("chop.voices", 2));
    Tap(1, 1);
    Frames(140);
    const fs::path chopEngines = sessionFolder / "autosave.ccx";
    assert(fs::exists(chopEngines) && Contains(ReadText(chopEngines), "\nTRACK 2 8 \"chop.16\""));
    assert(Contains(ReadText(autosave), "\nTRACK 2 3 \"sampler.empty\" \"sampler.empty\" \"16 Slices\" \"chopped.wav\"\nPARAM 0\n"));
    powerCut();
    restart();
    assert(groove->EngineKind(2) == synth::SynthEngineKind::Chop && groove->Sampler().BuildUiState(2).sampleFileName == "chopped.wav");
    synth::SynthParameterInfo info;
    assert(groove->Engine(2)->GetParameterInfo("slice.03.start", info) && info.value == 1500);
    assert(groove->Engine(2)->GetParameterInfo("chop.voices", info) && info.value == 2);
    // Back to the sampler: the stale engine file goes with the next autosave.
    assert(groove->SwitchEngine(2, synth::SynthEngineKind::Dx7, error));
    Tap(1, 1);
    Frames(140);
    assert(!fs::exists(chopEngines));
    fs::remove(chopFile);
  }

  // A WAVE track the same: the autosave's .ccproj holds a HERA pad with the sound's name, its engine file
  // the WAVE track and its edits.
  {
    std::string error;
    assert(groove->SwitchEngine(1, synth::SynthEngineKind::Wave, error));
    assert(groove->Engine(1)->SetParameterValue("osc1.unison", 6) && groove->Engine(1)->SetParameterValue("vcf.type", 3));
    Tap(1, 1);
    Frames(140);
    const fs::path waveEngines = sessionFolder / "autosave.ccx";
    assert(fs::exists(waveEngines) && Contains(ReadText(waveEngines), "\nTRACK 1 7 \"wave.ppg\" \"wave.ppg\" \"PPG Sweep\" \"\" "));
    assert(Contains(ReadText(autosave), "\nTRACK 1 2 \"juno.a11\" \"juno.a11\" \"PPG Sweep\" \"\"\nPARAM 0\n"));
    powerCut();
    restart();
    assert(groove->EngineKind(1) == synth::SynthEngineKind::Wave && groove->Engine(1)->CurrentPresetId() == "wave.ppg");
    synth::SynthParameterInfo info;
    assert(groove->Engine(1)->GetParameterInfo("osc1.unison", info) && info.value == 6);
    assert(groove->Engine(1)->GetParameterInfo("vcf.type", info) && info.value == 3);
    assert(groove->SwitchEngine(1, synth::SynthEngineKind::Juno, error));
    Tap(1, 1);
    Frames(140);
    assert(!fs::exists(waveEngines));
  }
  // A vocal track (kind 6) comes back from the autosave as it was: its singer from Voices/, its word,
  // its lyric and its steps' words; the autosave's .ccproj holds a HERA pad without a file. A singer not
  // on the card waits for it: the built-in voice sings until the card comes back.
  {
    const fs::path voices = product / "Voices";
    fs::create_directories(voices);
    const fs::path packFile = voices / "Choir Girl.vocal";
    {
      std::ofstream pack(packFile, std::ios::binary);
      pack.write(reinterpret_cast<const char*>(synth::vocal::kBuiltinPack.data()), static_cast<std::streamsize>(synth::vocal::kBuiltinPack.size()));
    }
    std::string error;
    assert(groove->SwitchEngine(2, synth::SynthEngineKind::Vocal, error));
    std::string message;
    assert(groove->SetVoicePack(2, "Choir Girl.vocal", message) && groove->Sequencer().TrackWords(2) == 13);
    auto* vocal = synth::VocalSynthEngine::From(groove->Engine(2));
    assert(vocal != nullptr && !vocal->BuiltinPack());
    vocal->SetWord(9);
    assert(vocal->AppendLyricWord(12) && vocal->AppendLyricWord(8));
    groove->Sequencer().SetActiveTrack(2);
    const std::uint8_t pitch = 60;
    assert(groove->Sequencer().SetStepNotes(2, 0, &pitch, 1, 100));
    groove->Sequencer().SetStepSelected(0, true);
    groove->Sequencer().SetEditLane(synth::SequencerEditLane::Word);
    assert(groove->Sequencer().SetWordOnSelectedSteps(10));
    groove->Sequencer().ClearSelectedSteps();
    groove->Sequencer().SetActiveTrack(synth::kDefaultActiveTrack);
    Tap(1, 1);
    Frames(140);
    const fs::path vocalEngines = sessionFolder / "autosave.ccx";
    assert(fs::exists(vocalEngines) && Contains(ReadText(vocalEngines), "\nTRACK 2 6 \"vocal.plain\" \"vocal.plain\" \"Plain\" \"Choir Girl.vocal\" "));
    assert(Contains(ReadText(autosave), "\nTRACK 2 2 \"juno.a11\" \"juno.a11\" \"Plain\" \"\"\nPARAM 0\n") && !Contains(ReadText(autosave), ".vocal"));
    powerCut();
    restart();
    vocal = synth::VocalSynthEngine::From(groove->Engine(2));
    assert(vocal != nullptr && vocal->PackFileName() == "Choir Girl.vocal" && vocal->Word() == 9 && vocal->LyricLength() == 2 &&
           vocal->LyricWord(1) == 8 && groove->Sequencer().StepWord(2, 0) == 10 && groove->Sequencer().TrackWords(2) == 13);
    // The pack not on the card at the start: the built-in voice, the name kept, and the pack again once
    // the card holds it.
    fs::rename(packFile, packFile.string() + ".out");
    powerCut();
    restart();
    vocal = synth::VocalSynthEngine::From(groove->Engine(2));
    assert(vocal != nullptr && vocal->BuiltinPack() && vocal->Word() == 9 && groove->Sequencer().StepWord(2, 0) == 10);
    keepWorking(146);
    Frames(140);
    assert(autosaved(146) && Contains(ReadText(vocalEngines), "\"Choir Girl.vocal\""));
    CardenzaSim::Input::SetCardInserted(false);
    Frames(140);
    fs::rename(packFile.string() + ".out", packFile);
    CardenzaSim::Input::SetCardInserted(true);
    Frames(140);
    vocal = synth::VocalSynthEngine::From(groove->Engine(2));
    assert(vocal != nullptr && vocal->PackFileName() == "Choir Girl.vocal" && vocal->Word() == 9);
    // Another engine: the words leave the steps, and the stale engine file goes with the next autosave.
    assert(groove->SwitchEngine(2, synth::SynthEngineKind::Dx7, error) && groove->Sequencer().TrackWords(2) == 0);
    std::array<synth::SynthSequencer::StepNoteView, 8> notes{};
    assert(groove->Sequencer().StepNoteEvents(2, 0, notes) == 1 && notes[0].note == pitch);
    Tap(1, 1);
    Frames(140);
    assert(!fs::exists(vocalEngines));
    fs::remove(packFile);
  }

  // A large project is kept whole: every pattern of every track.
  {
    auto& sequencer = groove->Sequencer();
    for (std::size_t track = 0; track < 4; ++track)
      for (std::size_t pattern = 0; pattern < 16; ++pattern)
      {
        assert(sequencer.QueuePattern(track, pattern));
        for (std::size_t step = 0; step < 64; ++step) assert(sequencer.InsertNote(track, pattern, step, 0, 60 + step % 12, 100, 24));
      }
    for (std::size_t track = 0; track < 4; ++track) assert(sequencer.QueuePattern(track, 0));
    Tap(1, 1);
    Frames(140);
    powerCut();
    restart();
    for (std::size_t track = 0; track < 4; ++track)
      for (std::size_t pattern = 0; pattern < 16; ++pattern) assert(groove->Sequencer().PatternStepMask(track, pattern) != 0);
    groove::ProjectUiSettings fresh;
    std::string message;
    assert(groove->NewProject(fresh, message));
    groove->Sequencer().SetTempo(133);
    Tap(1, 1);
    Frames(140);
  }

  // An autosave that does not make sense: a clean start, no crash.
  powerCut();
  WriteText(cut / "session" / "autosave.ccproj", "CARDENZA_PROJECT 7\nnonsense\n");
  restart();
  assert(groove->Sequencer().Tempo() == 120);
  // It is kept as a project before the next autosave could write over it, and the screen says so.
  const fs::path recovered = sessionFolder.parent_path() / "Projects" / "RECOVERED 1.ccproj";
  assert(fs::exists(recovered) && ReadText(recovered) == "CARDENZA_PROJECT 7\nnonsense\n");
  assert(groove->Ui().TopModal() != nullptr && groove->Ui().TopModal()->title == "AUTOSAVE NOT OPENED");
  Tap(2, 13);  // ENTER: seen
  assert(groove->Ui().TopModal() == nullptr);
  // A state that keeps crashing the start is not tried forever: two starts that did not finish are
  // tried once more, three are skipped, and the count goes.
  groove->Sequencer().SetTempo(146);
  Tap(1, 1);
  Frames(140);
  powerCut();
  WriteText(cut / "session" / "restoring.txt", "starts=2\n");
  restart();
  assert(groove->Sequencer().Tempo() == 146 && !fs::exists(sessionFolder / "restoring.txt"));
  WriteText(cut / "session" / "restoring.txt", "starts=3\n");
  restart();
  assert(groove->Sequencer().Tempo() == 120 && !fs::exists(sessionFolder / "restoring.txt"));
  // Skipped, it is kept too: the state that crashed the start opens again only when asked for.
  synth::ProjectData kept;
  assert(synth::LoadProjectFile("RECOVERED 2", kept) == synth::ProjectResult::Ok && kept.sequence && kept.sequence->bpm == 146);
  assert(!fs::exists(sessionFolder / "autosave.ccproj"));
  Tap(2, 13);
  groove->Sequencer().SetTempo(133);

  // A sample recording survives too: at most the last second is gone, and its screen comes back.
  CardenzaSim::Input::SetMicrophonePresent(true);
  const auto startRecording = [&]() {
    // T4, the sampler: FN + GRID opens its record screen, ENTER starts.
    Key(1, 0, true);
    Tap(0, 12);
    Key(1, 0, false);
    Key(2, 0, true);
    Tap(2, 10);
    Key(2, 0, false);
    assert(groove->Ui().TopModal() != nullptr && groove->Ui().TopModal()->kind == groove::ModalKind::SampleRecord);
    Tap(2, 13);
    assert(groove->Sampler().RecordingTrack() == 3);
  };
  startRecording();
  CardenzaSim::Input::FeedMicrophone(60000);
  Frames(2);
  assert(groove->Sampler().RecordingTrack() == 3);
  Frames();
  powerCut();
  assert(fs::is_regular_file(cut / "session" / "take-4.wav"));
  restart();
  {
    const auto take = groove->Sampler().BuildUiState(3);
    assert(take.hasDraft && !take.recording && take.frameCount >= 44100 && take.frameCount <= 60000);
    assert(groove->Ui().TopModal() != nullptr && groove->Ui().TopModal()->kind == groove::ModalKind::SampleRecord && groove->Ui().State().track == 3);
    // Discarded for good.
    Tap(0, 0);
    Tap(2, 13);
    assert(!groove->Sampler().BuildUiState(3).hasDraft && groove->Ui().TopModal() == nullptr);
    assert(!fs::exists(sessionFolder / "take-4.wav"));
  }
  // An app switch finishes the recording into a take: nothing is cut off.
  startRecording();
  CardenzaSim::Input::FeedMicrophone(50000);
  Frames(2);
  SwitchTo(kBlankId);
  SwitchTo("Cardenza/Synth");
  groove = &Groove();
  Frames();
  assert(groove->Sampler().BuildUiState(3).hasDraft && groove->Sampler().BuildUiState(3).frameCount == 50000);
  Tap(0, 0);
  Tap(2, 13);
  CardenzaSim::Input::SetMicrophonePresent(false);
  Key(1, 0, true);  // back to T2
  Tap(0, 10);
  Key(1, 0, false);

  // Loading a project brings back its play settings; device settings stay. NEW starts from the
  // default play settings.
  std::string message;
  groove::ProjectUiSettings ui;
  groove->Sequencer().SetArpSettings(synth::kDefaultActiveTrack, synth::ArpSettings{});
  assert(groove->LoadProject("SONG 01", ui, message));
  assert(ui.keyboard.octave == 1 && groove->TrackLevel(1) == 100 && groove->Sequencer().Tempo() == 133);
  assert(groove->MasterVolume() == 60);
  assert(groove->Sequencer().GetArpSettings(synth::kDefaultActiveTrack) == arp);
  assert(groove->NewProject(ui, message));
  assert(ui.keyboard.octave == 0 && ui.activeTrack == synth::kDefaultActiveTrack && groove->MasterVolume() == 60);
  assert(groove->Sequencer().GetArpSettings(synth::kDefaultActiveTrack) == synth::ArpSettings{});

  assert(!os::system::SwitchApplication("Nobody/Here"));

  // Card out: edited device settings stay in RAM (nothing in internal flash) until the card is back.
  CardenzaSim::Input::SetCardInserted(false);
  groove->SetScreenTheme(os::storage::Theme::Retro);
  Frames(70);
  assert(!groove->QuerySystem().storageReady && os::storage::AnySettingsDirty());
  assert(!fs::exists(root / "internal") && !Contains(ReadText(systemSettings), "sys.theme=retro"));
  // A card edited on a computer meanwhile: its other settings are kept.
  WriteText(systemSettings, ReadText(systemSettings) + "future.computer=kept\n");
  CardenzaSim::Input::SetCardInserted(true);
  gNow += 6000;
  Frames(70);
  assert(groove->QuerySystem().storageReady && !os::storage::AnySettingsDirty());
  text = ReadText(systemSettings);
  assert(Contains(text, "sys.theme=retro\n") && Contains(text, "future.computer=kept\n") && !fs::exists(root / "internal"));

  // While nothing happens nothing is written, however long the device stays on.
  {
    Frames(300);
    const auto snapshot = [&]() {
      std::map<std::string, fs::file_time_type> times;
      for (const auto& entry : fs::recursive_directory_iterator(product))
        if (entry.is_regular_file()) times[entry.path().string()] = entry.last_write_time();
      return times;
    };
    const auto before = snapshot();
    Frames(4000);
    assert(snapshot() == before);
  }

  // An autosave whose files are not on the card (a SoundFont track's .sf2, a chop's and a sampler's
  // samples): the start restores the rest and says which, in a notice still there after the boot
  // animation. The tracks keep the names, so a save keeps them, until the files come back or the
  // tracks get others.
  SwitchTo(kBlankId);
  assert(fs::is_regular_file(autosave) && fs::is_regular_file(autosaveInfo));
  {
    synth::ProjectData recovered;
    assert(synth::LoadProjectFileAt(autosave.string(), recovered) == synth::ProjectResult::Ok);
    recovered.kinds[1] = synth::SynthEngineKind::SoundFont;
    recovered.engines[1] = {"sf.0.5", "sf.0.5", "Short", {}};
    recovered.samples[1] = "Lost Font.sf2";
    recovered.kinds[2] = synth::SynthEngineKind::Chop;
    recovered.engines[2] = {"chop.16", "chop.16", "16 Slices", {}};
    recovered.samples[2] = "Lost Break.wav";
    recovered.kinds[3] = synth::SynthEngineKind::Sampler;
    recovered.engines[3] = {"sampler.empty", "sampler.empty", "Empty Slot", {}};
    recovered.samples[3] = "Lost Take.wav";
    assert(synth::SaveProjectFileAt(autosave.string(), recovered) == synth::ProjectResult::Ok);
    // The SoundFont track and the chop are in the engine file beside it.
    assert(fs::is_regular_file(sessionFolder / "autosave.ccx"));
    SwitchTo("Cardenza/Synth");
    groove = &Groove();
    Frames(static_cast<int>(groove::kBootMs / 16) + 120);
    const groove::Modal* notice = groove->Ui().TopModal();
    assert(notice != nullptr && notice->confirmPurpose == groove::ConfirmPurpose::Notice && notice->title == "MISSING FILES");
    assert(notice->items.size() == 3);
    for (std::size_t row = 0; row < 3; ++row)
      assert(notice->items[row].id == "T" + std::to_string(row + 2) && notice->items[row].label == recovered.samples[row + 1]);
    assert(groove->EngineKind(1) == synth::SynthEngineKind::SoundFont && groove->EngineKind(2) == synth::SynthEngineKind::Chop);
    Tap(2, 13);  // ENTER
    assert(groove->Ui().TopModal() == nullptr);
    // Seen: the autosave keeps that, and the next start with the same files missing shows no notice
    // (VOICE still says why the SoundFont track is silent).
    Frames(140);
    assert(Contains(ReadText(autosaveInfo), "\nmissing.seen="));
    SwitchTo(kBlankId);
    SwitchTo("Cardenza/Synth");
    groove = &Groove();
    Frames(static_cast<int>(groove::kBootMs / 16) + 120);
    assert(groove->Ui().TopModal() == nullptr && groove->EngineKind(1) == synth::SynthEngineKind::SoundFont);
    assert(synth::SoundFontSynthEngine::From(groove->Engine(1))->LoadMessage() == "FONT MISSING");
    // The card out and back with the files still not there: nothing is lost.
    CardenzaSim::Input::SetCardInserted(false);
    Frames(140);
    CardenzaSim::Input::SetCardInserted(true);
    gNow += 6000;
    Frames(140);
    const auto saveCopy = [&]() {
      assert(groove->SaveProject("RECOVERED", true, groove->Ui().Settings(), message) == groove::SaveResult::Ok);
      synth::ProjectData saved;
      assert(synth::LoadProjectFile("RECOVERED", saved) == synth::ProjectResult::Ok);
      return saved;
    };
    const auto copy = saveCopy();
    assert(copy.samples == recovered.samples && copy.engines[1].basePresetId == "sf.0.5" && copy.kinds[1] == synth::SynthEngineKind::SoundFont);
    // Another engine on the SoundFont track: its file is not waited for any more.
    assert(groove->SwitchEngine(1, synth::SynthEngineKind::Juno, message));
    const auto replaced = saveCopy();
    assert(replaced.samples[1].empty() && replaced.samples[2] == "Lost Break.wav" && replaced.samples[3] == "Lost Take.wav");
    fs::remove(product / "Projects" / "RECOVERED.ccproj");
    fs::remove(product / "Projects" / "RECOVERED.ccx");
    // Another set missing (T2's file is not waited for any more): the next start shows it again.
    SwitchTo(kBlankId);
    SwitchTo("Cardenza/Synth");
    groove = &Groove();
    Frames(static_cast<int>(groove::kBootMs / 16) + 120);
    notice = groove->Ui().TopModal();
    assert(notice != nullptr && notice->title == "MISSING FILES" && notice->items.size() == 2 && notice->items[0].id == "T3" && notice->items[1].id == "T4");
    Tap(0, 0);  // ESC closes it too, and it counts as seen
    Frames(140);
    SwitchTo(kBlankId);
    SwitchTo("Cardenza/Synth");
    groove = &Groove();
    Frames(static_cast<int>(groove::kBootMs / 16) + 120);
    assert(groove->Ui().TopModal() == nullptr);
  }

  // An orderly shutdown suspends the app: the session is waiting for the next start.
  os::system::Shutdown();
  assert(os::system::ActiveApplication() == nullptr);
  assert(fs::is_regular_file(autosave) && fs::is_regular_file(autosaveInfo));
  // Nothing went anywhere else: not the folders of the builds in between, not internal flash.
  assert(Snapshot(between) == betweenFiles && !fs::exists(root / "internal"));

  fs::current_path(fs::temp_directory_path());
  fs::remove_all(root);
  std::cout << "App lifecycle passed\n";
  return 0;
}
