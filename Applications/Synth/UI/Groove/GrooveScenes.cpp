#include "Applications/Synth/UI/Groove/GrooveController.h"
#include "Applications/Synth/Runtime/Vocal/VoicePacks.h"
#include "Library/Synth/Core/Engines/Chop/ChopSynthEngine.h"
#include "Library/Synth/Core/Engines/SoundFont/SoundFontSynthEngine.h"
#include "Applications/Synth/Runtime/SoundFont/SoundFonts.h"
#include "Library/Synth/Core/Engines/Vocal/VocalSynthEngine.h"
#include "OS/Storage/DeviceSettings.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace groove {

namespace {

constexpr std::size_t kProjectSave = 0;
constexpr std::size_t kProjectLoad = 1;
constexpr std::size_t kProjectNew = 2;
constexpr std::size_t kProjectBpm = 4;
constexpr std::size_t kProjectSwing = 5;
constexpr std::size_t kProjectTap = 6;
constexpr std::size_t kProjectMode = 7;

constexpr std::size_t kTrackSeq = 0;
constexpr std::size_t kTrackSteps = 1;
constexpr std::size_t kTrackSwing = 2;
constexpr std::size_t kTrackBpm = 3;

bool StartsWith(const char* text, const char* prefix)
{
  return text != nullptr && std::strncmp(text, prefix, std::strlen(prefix)) == 0;
}

std::string PatternLabel(std::size_t index)
{
  char text[16];
  std::snprintf(text, sizeof(text), "P%02u", static_cast<unsigned>(index + 1));
  return text;
}

// "T1 P02": a pattern of a track, as copy and paste name it.
std::string TrackPatternLabel(std::size_t track, std::size_t pattern)
{
  return "T" + std::to_string(track + 1) + " " + PatternLabel(pattern);
}

// The sound's name with the first number no other sound has.
std::string FreePresetName(const synth::ISynthEngine& engine)
{
  std::vector<std::string> taken;
  constexpr std::size_t kPage = 32;
  for (std::size_t offset = 0;; offset += kPage)
  {
    const auto page = engine.ListPresets({offset, kPage});
    for (const auto& preset : page.items) taken.push_back(preset.name);
    if (page.items.empty() || offset + kPage >= page.totalCount) break;
  }
  // A name is at most 48 characters (PagedSynthEngine refuses longer ones): a long name is cut to
  // leave room for its number.
  constexpr std::size_t kMaxName = 48;
  const std::string base = engine.CurrentPresetName();
  for (int number = 2; number < 100; ++number)
  {
    const std::string suffix = " " + std::to_string(number);
    std::string name = base.substr(0, kMaxName - suffix.size());
    while (!name.empty() && name.back() == ' ') name.pop_back();
    name += suffix;
    if (std::find(taken.begin(), taken.end(), name) == taken.end()) return name;
  }
  return base.substr(0, kMaxName);
}

}  // namespace

// ---------------------------------------------------------------------------------------------
// Shared slot presentation

bool Controller::SlotHasValue(const Slot& slot) const
{
  return slot.IsParameter();
}

bool Controller::SlotValue(const Slot& slot, synth::SynthParameterInfo& info, std::string& text) const
{
  if (!slot.IsParameter()) return false;
  if (SettingValue(slot.id, info, text)) return true;
  const synth::ISynthEngine* engine = ActiveEngine();
  const std::string id = EngineParameterId(slot.id);
  if (engine == nullptr || !engine->GetParameterInfo(id, info)) return false;
  text = engine->DescribeParameterValue(id);
  // A chop's point says where it is in the sample, when there is one.
  synth::ChopField field = synth::ChopField::Start;
  std::size_t slice = 0;
  if (!ChopTrack() || !synth::ParseChopParameterId(id, slice, field) || (field != synth::ChopField::Start && field != synth::ChopField::End)) return true;
  const auto sample = host_.Sampler().BuildUiState(state_.track);
  if (sample.hasSample && sample.sampleRate > 0)
  {
    const auto frame = static_cast<long long>(sample.frameCount) * info.value / synth::kChopPositionMax;
    const long long millis = frame * 1000 / sample.sampleRate;
    char seconds[24];
    std::snprintf(seconds, sizeof(seconds), "%lld.%03lldS", millis / 1000, millis % 1000);
    text = seconds;
  }
  return true;
}

std::string Controller::EngineParameterId(const char* id) const
{
  synth::ChopField field = synth::ChopField::Start;
  if (id != nullptr && ChopTrack() && synth::ParseChopFieldAlias(id, field)) return synth::ChopParameterId(ChopSlice(), field);
  return id != nullptr ? std::string(id) : std::string();
}

// ---------------------------------------------------------------------------------------------
// Settings: the keyboard for every track, the current track's chord and arpeggiator, the project and
// the system.

namespace {

bool IsSetting(const char* id)
{
  return StartsWith(id, "keys.") || StartsWith(id, "chord.") || StartsWith(id, "arp.") || StartsWith(id, "proj.") || StartsWith(id, "sys.");
}

bool Is(const char* id, const char* name)
{
  return std::strcmp(id, name) == 0;
}

}  // namespace

bool Controller::SettingValue(const char* id, synth::SynthParameterInfo& info, std::string& text) const
{
  if (id == nullptr || !IsSetting(id)) return false;
  const KeyboardSettings& keys = state_.keyboard;
  const ChordSettings& shape = state_.chords[state_.track];
  const synth::ArpSettings arp = host_.Sequencer().GetArpSettings(state_.track);
  info = synth::SynthParameterInfo{};
  info.id = id;
  info.kind = synth::SynthParameterKind::Choice;
  info.minValue = 0;
  auto choice = [&](int value, int count, int fallback, const char* name) {
    info.maxValue = count - 1;
    info.value = std::clamp(value, 0, count - 1);
    info.defaultValue = fallback;
    text = name;
  };
  auto number = [&](int value, int minimum, int maximum, int fallback, const std::string& shown) {
    info.kind = synth::SynthParameterKind::Continuous;
    info.minValue = minimum;
    info.maxValue = maximum;
    info.value = value;
    info.defaultValue = fallback;
    text = shown;
  };
  if (Is(id, "keys.layout")) choice(static_cast<int>(keys.layout), 3, 0, kLayoutNames[static_cast<std::size_t>(keys.layout)]);
  else if (Is(id, "keys.scale")) choice(static_cast<int>(keys.scale), static_cast<int>(kScales.size()), 0, kScales[std::min(keys.scale, kScales.size() - 1)].label);
  else if (Is(id, "keys.root")) choice(keys.root, 12, 0, kNoteNames[static_cast<std::size_t>(std::clamp(keys.root, 0, 11))]);
  else if (Is(id, "keys.octave")) number(keys.octave, -3, 3, 0, (keys.octave > 0 ? "+" : "") + std::to_string(keys.octave));
  else if (Is(id, "chord.type")) choice(static_cast<int>(shape.chord), static_cast<int>(kChordTypeCount), 0, kChordNames[static_cast<std::size_t>(shape.chord)]);
  else if (Is(id, "chord.voicing")) choice(shape.voicing, static_cast<int>(kVoicingNames.size()), 0, kVoicingNames[std::min<std::size_t>(shape.voicing, 3)]);
  else if (Is(id, "keys.lock")) choice(static_cast<int>(keys.lock), 3, 0, kScaleLockNames[static_cast<std::size_t>(keys.lock)]);
  else if (Is(id, "keys.velocity")) number(keys.velocity, 1, 127, 110, std::to_string(keys.velocity));
  else if (Is(id, "keys.select")) choice(keys.multiSelect ? 1 : 0, 2, 0, keys.multiSelect ? "MULTI" : "ONE");
  else if (Is(id, "arp.mode")) choice(static_cast<int>(arp.mode), static_cast<int>(synth::kArpModeCount), 0, synth::kArpModeNames[static_cast<std::size_t>(arp.mode)]);
  else if (Is(id, "arp.rate")) choice(arp.rate, static_cast<int>(synth::kArpRateCount), 3, synth::kArpRateNames[std::min<std::size_t>(arp.rate, synth::kArpRateCount - 1)]);
  else if (Is(id, "arp.octaves")) number(arp.octaves, 1, 4, 1, std::to_string(arp.octaves) + " OCT");
  else if (Is(id, "arp.gate")) number(arp.gate, 10, 100, 50, std::to_string(arp.gate) + "%");
  else if (Is(id, "arp.latch"))
  {
    choice(arp.latch ? 1 : 0, 2, 0, arp.latch ? "ON" : "OFF");
    info.kind = synth::SynthParameterKind::Toggle;
  }
  else if (StartsWith(id, "proj."))
  {
    // Project settings live in the sequencer and are saved with the project.
    const auto& sequencer = host_.Sequencer();
    if (Is(id, "proj.bpm")) number(sequencer.Tempo(), 30, 300, 120, std::to_string(sequencer.Tempo()));
    else if (Is(id, "proj.swing")) number(sequencer.Swing(), 50, 75, 50, std::to_string(sequencer.Swing()) + "%");
    else if (Is(id, "proj.mode")) choice(PlaysSong() ? 1 : 0, 2, 0, PlaysSong() ? "SONG" : "LOOP");
    else if (Is(id, "proj.steps"))
      number(static_cast<int>(sequencer.TrackStepCount(state_.track)), 1, static_cast<int>(synth::kSequencerMaxSteps), static_cast<int>(synth::kSequencerStepCount),
             "T" + std::to_string(state_.track + 1) + " " + std::to_string(sequencer.TrackStepCount(state_.track)));
    else if (Is(id, "proj.rec"))
    {
      choice(sequencer.RecordArmed() ? 1 : 0, 2, 0, sequencer.RecordArmed() ? "ARMED" : "OFF");
      info.kind = synth::SynthParameterKind::Toggle;
    }
    else return false;
  }
  else if (Is(id, "sys.volume"))
    number(host_.MasterVolume(), 0, os::storage::kMaxOutputVolume, os::storage::kDefaultOutputVolume, std::to_string(host_.MasterVolume()));
  else if (Is(id, "sys.log"))
  {
    choice(host_.Logging() ? 1 : 0, 2, os::storage::kDefaultLogEnabled ? 1 : 0, host_.Logging() ? "ON" : "OFF");
    info.kind = synth::SynthParameterKind::Toggle;
  }
  else if (Is(id, "sys.theme"))
  {
    static constexpr std::array<const char*, os::storage::kThemeCount> kThemeNames{{"DARK", "LIGHT", "RETRO"}};
    const auto theme = std::min(static_cast<std::size_t>(host_.ScreenTheme()), os::storage::kThemeCount - 1);
    choice(static_cast<int>(theme), static_cast<int>(os::storage::kThemeCount), static_cast<int>(os::storage::kDefaultTheme), kThemeNames[theme]);
  }
  else if (Is(id, "sys.output"))
  {
    static constexpr std::array<const char*, os::storage::kAudioOutputCount> kOutputNames{{"STEREO", "MONO"}};
    const auto output = std::min(static_cast<std::size_t>(host_.OutputChannels()), os::storage::kAudioOutputCount - 1);
    choice(static_cast<int>(output), static_cast<int>(os::storage::kAudioOutputCount), static_cast<int>(os::storage::kDefaultAudioOutput),
           kOutputNames[output]);
  }
  else if (Is(id, "sys.link"))
  {
    choice(host_.LinkOn() ? 1 : 0, 2, os::storage::kDefaultLinkEnabled ? 1 : 0, host_.LinkOn() ? "ON" : "OFF");
    info.kind = synth::SynthParameterKind::Toggle;
  }
  else if (Is(id, "sys.link.play"))
  {
    // Whose PLAY and STOP are: every linked device's, or this one's alone, on the shared bar line.
    static constexpr std::array<const char*, os::storage::kLinkPlayCount> kPlayNames{{"SHARED", "OWN"}};
    const auto play = std::min(static_cast<std::size_t>(host_.LinkPlayMode()), os::storage::kLinkPlayCount - 1);
    choice(static_cast<int>(play), static_cast<int>(os::storage::kLinkPlayCount), static_cast<int>(os::storage::kDefaultLinkPlay), kPlayNames[play]);
  }
  else return false;
  return true;
}

void Controller::AdjustSetting(const char* id, int delta)
{
  synth::SynthParameterInfo info;
  std::string text;
  if (delta == 0 || !SettingValue(id, info, text)) return;
  const int value = Is(id, "keys.root") ? ((info.value + delta) % 12 + 12) % 12 : std::clamp(info.value + delta, info.minValue, info.maxValue);
  if (value == info.value) return;
  KeyboardSettings& keys = state_.keyboard;
  ChordSettings& shape = state_.chords[state_.track];
  auto& sequencer = host_.Sequencer();
  synth::ArpSettings arp = sequencer.GetArpSettings(state_.track);
  if (Is(id, "keys.layout")) keys.layout = static_cast<KeyboardLayout>(value);
  else if (Is(id, "keys.scale")) keys.scale = static_cast<std::size_t>(value);
  else if (Is(id, "keys.root")) keys.root = value;
  else if (Is(id, "keys.octave")) keys.octave = value;
  else if (Is(id, "chord.type")) shape.chord = static_cast<ChordType>(value);
  else if (Is(id, "chord.voicing")) shape.voicing = static_cast<std::uint8_t>(value);
  else if (Is(id, "keys.lock")) keys.lock = static_cast<ScaleLock>(value);
  else if (Is(id, "keys.select")) keys.multiSelect = value != 0;
  else if (Is(id, "keys.velocity")) keys.velocity = static_cast<std::uint8_t>(value);
  else if (StartsWith(id, "arp."))
  {
    if (Is(id, "arp.mode")) arp.mode = static_cast<synth::ArpMode>(value);
    else if (Is(id, "arp.rate")) arp.rate = static_cast<std::uint8_t>(value);
    else if (Is(id, "arp.octaves")) arp.octaves = static_cast<std::uint8_t>(value);
    else if (Is(id, "arp.gate")) arp.gate = static_cast<std::uint8_t>(value);
    else if (Is(id, "arp.latch")) arp.latch = value != 0;
    sequencer.SetArpSettings(state_.track, arp);
  }
  else if (Is(id, "proj.bpm")) sequencer.SetTempo(static_cast<std::uint16_t>(value));
  else if (Is(id, "proj.swing")) sequencer.SetSwing(static_cast<std::uint8_t>(value));
  else if (Is(id, "proj.mode")) sequencer.SetSongMode(value != 0 && sequencer.SongLength() > 0);
  else if (Is(id, "proj.steps")) sequencer.SetTrackStepCount(state_.track, static_cast<std::size_t>(value));
  else if (Is(id, "proj.rec")) sequencer.SetRecordArmed(value != 0);
  else if (Is(id, "sys.volume")) (void)SetBoardVolume(value);
  else if (Is(id, "sys.log")) host_.SetLogging(value != 0);
  else if (Is(id, "sys.theme")) host_.SetScreenTheme(static_cast<os::storage::Theme>(value));
  else if (Is(id, "sys.output")) host_.SetOutputChannels(static_cast<os::storage::AudioOutput>(value));
  else if (Is(id, "sys.link")) host_.SetLink(value != 0);
  else if (Is(id, "sys.link.play")) host_.SetLinkPlay(static_cast<os::storage::LinkPlay>(value));
  // The key range moves under held pads: let them go before they map to other notes.
  if (Is(id, "keys.layout") || Is(id, "keys.octave")) ReleaseAllPads();
  // Only project data makes the project unsaved: the keyboard, the tracks' chords and arpeggiators,
  // tempo, swing and steps. SELECT is an app setting, the rest are performance or device settings.
  if ((StartsWith(id, "keys.") && !Is(id, "keys.select")) || StartsWith(id, "chord.") || StartsWith(id, "arp.") || Is(id, "proj.bpm") ||
      Is(id, "proj.swing") || Is(id, "proj.steps"))
    MarkDirty();
}

void Controller::StepSetting(const char* id)
{
  synth::SynthParameterInfo info;
  std::string text;
  if (!SettingValue(id, info, text) || info.kind == synth::SynthParameterKind::Continuous) return;
  AdjustSetting(id, info.value >= info.maxValue ? info.minValue - info.value : 1);
}

void Controller::ResetSetting(const char* id)
{
  synth::SynthParameterInfo info;
  std::string text;
  if (!SettingValue(id, info, text)) return;
  AdjustSetting(id, info.defaultValue - info.value);
}

void Controller::ShowHud(const std::string& label, const std::string& value, float fraction, bool bipolar)
{
  state_.hud.label = label;
  state_.hud.value = value;
  state_.hud.fraction = fraction;
  state_.hud.bipolar = bipolar;
  state_.hud.at = state_.now == 0 ? 1 : state_.now;
}

void Controller::ShowSettingHud(const char* id, const char* label)
{
  synth::SynthParameterInfo info;
  std::string text;
  if (!SettingValue(id, info, text)) return;
  const float span = static_cast<float>(std::max(1, info.maxValue - info.minValue));
  const bool bipolar = info.minValue < 0;
  const float fraction = bipolar ? static_cast<float>(info.value) / static_cast<float>(info.maxValue)
                                 : static_cast<float>(info.value - info.minValue) / span;
  // The volume: its level large, what that is in dB beside the name (as the HOME menu shows it).
  if (Is(id, "sys.volume")) ShowHud(std::string(label) + " " + VolumeDbText(host_.MasterVolume(), host_.MasterVolumeDb()), text, fraction);
  else ShowHud(label, text, fraction, bipolar);
}

bool Controller::SetBoardVolume(int wanted)
{
  const int now = host_.MasterVolume();
  const int top = os::storage::kMaxOutputVolume, comfortable = os::storage::kDefaultOutputVolume;
  int next = std::clamp(wanted, 0, top);
  if (next > now)
  {
    if (now < comfortable) next = std::min(next, comfortable);  // fast up to the default, no further
    else
    {
      if (state_.volumeRiseAt != 0 && state_.now - state_.volumeRiseAt < kVolumeRiseMs) return false;
      next = now + 1;
      state_.volumeRiseAt = state_.now == 0 ? 1 : state_.now;
    }
  }
  if (next == now) return false;
  host_.SetMasterVolume(static_cast<std::uint8_t>(next));
  return true;
}

// ---------------------------------------------------------------------------------------------
// SETUP settings pages (KEYS, CHORD, ARP, SYSTEM): the GRID picks a setting, ADD / SUB change it,
// ENTER steps a choice, FN + ENTER restores the default. Pads keep playing, so every change can be
// heard at once.

const InstrumentPage* Controller::SettingsPageShown() const
{
  if (state_.scene != Scene::Setup || CurrentPage() < kSetupKeys) return nullptr;
  return &SettingsPage(CurrentPage() - kSetupKeys);
}

std::uint8_t Controller::SettingsFocus() const
{
  if (state_.scene != Scene::Setup || CurrentPage() < kSetupKeys) return 0;
  return state_.settingsFocus[(CurrentPage() - kSetupKeys) % kSettingsPageCount];
}

void Controller::SettingsGrid(std::size_t index)
{
  const InstrumentPage* page = SettingsPageShown();
  if (page == nullptr || index >= kGridCount) return;
  if (CurrentPage() == kSetupLink && index >= kLinkFirstCell) return LinkGrid(index);
  const Slot& slot = page->slots[index];
  if (!slot.IsParameter()) return;
  auto& focus = state_.settingsFocus[(CurrentPage() - kSetupKeys) % kSettingsPageCount];
  // A second press steps a choice or flips a switch, like ENTER. When it was a tap: held, the pads pick.
  if (focus == index) state_.cellPress.stepOnRelease = true;
  focus = static_cast<std::uint8_t>(index);
}

void Controller::LinkGrid(std::size_t index)
{
  const LinkInfo info = host_.QueryLink();
  const std::size_t row = index - kLinkFirstCell;
  if (!info.status.running || row >= info.status.peerCount) return;
  const Device::Link::Peer& peer = info.status.peers[row];
  if (peer.linked) return ShowToast(std::string(peer.name) + " IS LINKED");
  host_.AnswerLink(peer.id, true);
  if (host_.QueryLink().status.waiting != peer.id) return;  // linked at once: it had asked
  linkWaiting_ = peer.id;
  OpenLink(peer, LinkStage::Waiting);
}

void Controller::SettingsAdjust(int delta, bool coarse)
{
  const InstrumentPage* page = SettingsPageShown();
  if (page == nullptr) return;
  const Slot& slot = page->slots[SettingsFocus()];
  if (slot.IsParameter()) AdjustSetting(slot.id, delta * (coarse ? 5 : 1));
}

void Controller::SettingsEnter()
{
  const InstrumentPage* page = SettingsPageShown();
  if (page == nullptr) return;
  const Slot& slot = page->slots[SettingsFocus()];
  if (slot.IsParameter()) StepSetting(slot.id);
}

void Controller::SettingsReset()
{
  const InstrumentPage* page = SettingsPageShown();
  if (page == nullptr) return;
  const Slot& slot = page->slots[SettingsFocus()];
  if (!slot.IsParameter()) return;
  ResetSetting(slot.id);
  ShowSettingHud(slot.id, slot.label);
}

void Controller::SettingsArrow(int step)
{
  const InstrumentPage* page = SettingsPageShown();
  if (page == nullptr) return;
  int focus = SettingsFocus();
  for (std::size_t attempt = 0; attempt < kGridCount; ++attempt)
  {
    focus = (focus + step + static_cast<int>(kGridCount)) % static_cast<int>(kGridCount);
    if (page->slots[static_cast<std::size_t>(focus)].IsParameter()) break;
  }
  if (page->slots[static_cast<std::size_t>(focus)].IsParameter())
    state_.settingsFocus[(CurrentPage() - kSetupKeys) % kSettingsPageCount] = static_cast<std::uint8_t>(focus);
}

// ---------------------------------------------------------------------------------------------
// SETUP PROJECT and FILES

void Controller::ProjectGrid(std::size_t index)
{
  const std::size_t page = CurrentPage();
  if (page == kSetupProject)
  {
    switch (index)
    {
      case kProjectSave: SaveProject(false); break;
      case kProjectLoad: SetPage(kSetupFiles); break;
      case kProjectNew:
        if (state_.dirty) OpenConfirm(ConfirmPurpose::NewProject, "NEW PROJECT?", "UNSAVED CHANGES WILL BE LOST", true);
        else NewProject();
        break;
      case kProjectBpm:
      case kProjectSwing:
        state_.projectFocus = static_cast<std::uint8_t>(index);
        break;
      case kProjectTap:
        state_.projectFocus = static_cast<std::uint8_t>(index);
        TapTempo();
        break;
      case kProjectMode: TogglePlayMode(); break;
      default: break;
    }
  }
}

void Controller::ProjectAdjust(int delta, bool coarse)
{
  auto& sequencer = host_.Sequencer();
  switch (CurrentPage())
  {
    case kSetupProject:
    {
      const auto ui = sequencer.BuildUiState(state_.track);
      if (state_.projectFocus == kProjectBpm)
      {
        sequencer.SetTempo(static_cast<std::uint16_t>(std::clamp(static_cast<int>(ui.bpm) + delta * (coarse ? 10 : 1), 30, 300)));
        MarkDirty();
      }
      else if (state_.projectFocus == kProjectSwing)
      {
        sequencer.SetSwing(static_cast<std::uint8_t>(std::clamp(static_cast<int>(ui.swing) + delta * (coarse ? 5 : 1), 50, 75)));
        MarkDirty();
      }
      break;
    }
    case kSetupFiles:
    {
      if (state_.projects.empty()) break;
      const int count = static_cast<int>(state_.projects.size());
      const int next = std::clamp(static_cast<int>(state_.fileCursor) - delta * (coarse ? 8 : 1), 0, count - 1);
      state_.fileCursor = static_cast<std::size_t>(next);
      break;
    }
    default: break;
  }
}

void Controller::ProjectEnter()
{
  const std::size_t page = CurrentPage();
  if (page == kSetupProject && state_.projectFocus == kProjectTap) TapTempo();
  else if (page == kSetupProject) SaveProject(false);
  else if (page == kSetupFiles && state_.fileCursor < state_.projects.size())
  {
    OpenProject(state_.projects[state_.fileCursor]);
  }
}

void Controller::OpenProject(std::string name)
{
  RefreshProjects();
  if (state_.dirty) OpenConfirm(ConfirmPurpose::LoadProject, "LOAD " + name + "?", "UNSAVED CHANGES WILL BE LOST", true, name);
  else LoadProjectNamed(name);
}

void Controller::SaveProject(bool saveAs)
{
  if (saveAs)
  {
    OpenTextEntry(TextPurpose::ProjectSaveAs, state_.projectName.empty() ? "SONG" : state_.projectName, 24);
    return;
  }
  if (state_.projectName.empty())
  {
    // A quick save never asks for a name: the first free SONG n. SAVE AS (SETUP PROJECT) renames.
    const std::vector<std::string> existing = host_.ListProjects();
    std::string name;
    for (int number = 1; number < 1000 && name.empty(); ++number)
    {
      const std::string candidate = "SONG " + std::string(number < 10 ? "0" : "") + std::to_string(number);
      if (std::find(existing.begin(), existing.end(), candidate) == existing.end()) name = candidate;
    }
    SaveProjectNamed(name.empty() ? "SONG" : name, false);
    return;
  }
  SaveProjectNamed(state_.projectName, true);
}

void Controller::SaveProjectNamed(const std::string& name, bool overwrite)
{
  std::string message;
  switch (host_.SaveProject(name, overwrite, Settings(), message))
  {
    case SaveResult::Ok:
      state_.projectName = name;
      state_.dirty = false;
      ShowToast("SAVED " + name, ToastKind::Ok);
      break;
    case SaveResult::Exists:
      OpenConfirm(ConfirmPurpose::OverwriteProject, "OVERWRITE " + name + "?", "THE SAVED PROJECT WILL BE REPLACED", true, name);
      break;
    case SaveResult::Failed:
    default:
      ShowToast(message.empty() ? "SAVE FAILED" : message, ToastKind::Error);
      break;
  }
}

void Controller::RenameProject()
{
  std::string name = state_.projectName;
  if (CurrentPage() == kSetupFiles)
  {
    if (state_.projects.empty()) return;
    name = state_.projects[std::min(state_.fileCursor, state_.projects.size() - 1)];
  }
  if (name.empty())
  {
    // Never saved: renaming it is naming it, which saves it.
    OpenTextEntry(TextPurpose::ProjectSaveAs, "SONG", 24);
    return;
  }
  OpenTextEntry(TextPurpose::ProjectRename, name, 24);
  Top()->payload = name;
}

void Controller::RenameProjectNamed(const std::string& from, const std::string& to)
{
  if (to == from) return;
  std::string message;
  switch (host_.RenameProject(from, to, message))
  {
    case SaveResult::Ok:
      // The open project keeps its state (saved or not) under the new name.
      if (state_.projectName == from) state_.projectName = to;
      RefreshProjects();
      // On FILES the cursor stays on the project just renamed.
      if (CurrentPage() == kSetupFiles)
        if (const auto at = std::find(state_.projects.begin(), state_.projects.end(), to); at != state_.projects.end())
          state_.fileCursor = static_cast<std::size_t>(at - state_.projects.begin());
      ShowToast("RENAMED " + to, ToastKind::Ok);
      break;
    case SaveResult::Exists:
      ShowToast(to + " IS TAKEN", ToastKind::Error);
      break;
    case SaveResult::Failed:
    default:
      ShowToast(message.empty() ? "RENAME FAILED" : message, ToastKind::Error);
      break;
  }
}

void Controller::LoadProjectNamed(const std::string& name)
{
  ProjectUiSettings settings;
  std::string message;
  ReleaseAllPads();
  MissingProjectFiles missing;
  if (!host_.LoadProject(name, settings, message, &missing))
  {
    // Files the project names that the card does not have: which, by track (nothing changed).
    if (ShowMissingFiles(missing, false)) return;
    ShowToast(message.empty() ? "LOAD FAILED" : message, ToastKind::Error);
    return;
  }
  Restore(settings, name);
  ShowToast("LOADED " + name, ToastKind::Ok);
}

void Controller::NewProject()
{
  ProjectUiSettings settings;
  std::string message;
  ReleaseAllPads();
  if (!host_.NewProject(settings, message))
  {
    ShowToast(message.empty() ? "NEW FAILED" : message, ToastKind::Error);
    return;
  }
  Restore(settings, "");
  ShowToast("NEW PROJECT", ToastKind::Ok);
}

void Controller::RefreshProjects()
{
  state_.projects = host_.ListProjects();
  std::sort(state_.projects.begin(), state_.projects.end());
  const auto current = std::find(state_.projects.begin(), state_.projects.end(), state_.projectName);
  if (current != state_.projects.end()) state_.fileCursor = static_cast<std::size_t>(current - state_.projects.begin());
  if (state_.fileCursor >= state_.projects.size()) state_.fileCursor = state_.projects.empty() ? 0 : state_.projects.size() - 1;
}

// ---------------------------------------------------------------------------------------------
// INSTR

void Controller::InstrumentGrid(std::size_t index)
{
  const InstrumentPage* page = CurrentInstrumentPage();
  if (page->graphic == PageGraphic::Lyric)
  {
    LyricGrid(index);
    return;
  }
  const Slot& slot = page->slots[index];
  if (slot.Empty()) return;
  if (slot.IsAction())
  {
    RunSlotAction(slot.action);
    return;
  }
  auto& focus = state_.instrumentFocus[std::min<std::size_t>(CurrentPage(), state_.instrumentFocus.size() - 1)];
  // SING's WORD cell: held, the pads show the singer's pronunciations, from the page with this one.
  if (const synth::VocalSynthEngine* vocal = ActiveVocal(); vocal != nullptr && slot.IsParameter() && std::strcmp(slot.id, "voice.word") == 0)
    state_.wordPickPage = static_cast<std::uint8_t>(static_cast<std::size_t>(std::max(0, vocal->Word())) / kWordPickPadCount);
  synth::SynthParameterInfo info;
  std::string text;
  // A second press on a focused switch flips it and steps a choice (wrapping), like ENTER; HOLD flips
  // on the first, it is played rather than set. When the press was a tap: held, the pads pick instead.
  const bool performanceSwitch = std::strcmp(slot.id, "arp.latch") == 0;
  if ((focus == index || performanceSwitch) && SlotValue(slot, info, text) && info.kind != synth::SynthParameterKind::Continuous)
    state_.cellPress.stepOnRelease = true;
  focus = static_cast<std::uint8_t>(index);
}

// ---------------------------------------------------------------------------------------------
// Vocal tracks: words (Library/Synth/Audio/SynthVocal.h)

const synth::VocalSynthEngine* Controller::ActiveVocal() const
{
  return synth::VocalSynthEngine::From(ActiveEngine());
}

synth::VocalSynthEngine* Controller::ActiveVocal()
{
  return synth::VocalSynthEngine::From(ActiveEngine());
}

bool Controller::WordCellPickerActive() const
{
  if (state_.scene != Scene::Instrument || ActiveVocal() == nullptr || !CellPickerActive()) return false;
  const Slot& slot = CurrentInstrumentPage()->slots[state_.cellPress.index];
  return slot.IsParameter() && std::strcmp(slot.id, "voice.word") == 0;
}

bool Controller::StepWordPickerActive() const
{
  if (state_.scene != Scene::Sequence || CurrentPage() != 0 || TopModal() != nullptr || ActiveVocal() == nullptr) return false;
  // While a left key is held the GRID chooses and the pads are silent.
  for (const auto& left : state_.left)
    if (left.down) return false;
  const auto& sequencer = host_.Sequencer();
  return sequencer.HasHeldSteps() && sequencer.EditLane() == synth::SequencerEditLane::Word;
}

bool Controller::LyricPageActive() const
{
  if (state_.scene != Scene::Instrument || ActiveVocal() == nullptr || TopModal() != nullptr) return false;
  if (CurrentInstrumentPage()->graphic != PageGraphic::Lyric) return false;
  // While a left key is held the GRID chooses and the pads are silent.
  for (const auto& left : state_.left)
    if (left.down) return false;
  return true;
}

int Controller::LyricPlaceHeld() const
{
  // A word's key held on this track's LYRIC (not one held over from another track or page).
  if (!LyricPageActive() || !state_.cellPress.down || state_.cellPress.place != HeldPlaceNow()) return -1;
  const std::size_t place = state_.cellPress.index;
  return place < ActiveVocal()->LyricLength() ? static_cast<int>(place) : -1;
}

std::size_t Controller::LyricNext() const
{
  const synth::VocalSynthEngine* vocal = ActiveVocal();
  const std::size_t length = vocal != nullptr ? vocal->LyricLength() : 0;
  return length == 0 ? 0 : state_.lyricNext[state_.track] % length;
}

int Controller::WordPickCurrent() const
{
  const synth::VocalSynthEngine* vocal = ActiveVocal();
  if (vocal == nullptr) return -1;
  // LYRIC: the word of the key held (none: the pads add, nothing is chosen).
  if (LyricPageActive())
  {
    const int place = LyricPlaceHeld();
    return place < 0 ? -1 : vocal->LyricWord(static_cast<std::size_t>(place));
  }
  if (!StepWordPickerActive()) return vocal->Word();
  const auto& sequencer = host_.Sequencer();
  return sequencer.StepWord(state_.track, sequencer.BuildUiState(state_.track).primaryHeldStep);
}

std::size_t Controller::WordPickPage() const
{
  // The steps' table and a lyric word's key held show the page their word is on; otherwise the page
  // is flipped by hand.
  const bool followsWord = StepWordPickerActive() || LyricPlaceHeld() >= 0;
  const std::size_t page = followsWord ? static_cast<std::size_t>(std::max(0, WordPickCurrent())) / kWordPickPadCount : state_.wordPickPage;
  return std::min<std::size_t>(page, WordPickPageCount() - 1);
}

std::size_t Controller::WordPickPageCount() const
{
  const synth::VocalSynthEngine* vocal = ActiveVocal();
  return vocal == nullptr ? 1 : (vocal->Pack().EntryCount() + kWordPickPadCount - 1) / kWordPickPadCount;
}

void Controller::PickWord(std::size_t row, std::size_t column)
{
  synth::VocalSynthEngine* vocal = ActiveVocal();
  if (vocal == nullptr) return;
  const bool steps = StepWordPickerActive();
  const std::size_t pad = row * kPadColumns + (column - kPadFirstColumn);
  const std::size_t word = WordPickPage() * kWordPickPadCount + pad;
  if (WordCellPickerActive()) state_.cellPress.picked = true;
  if (pad >= state_.padNote.size() || word >= vocal->Pack().EntryCount()) return;
  auto& sequencer = host_.Sequencer();
  // What the word is heard on: the step's lowest note, or a note in the middle of the keyboard.
  int note = std::clamp(60 + state_.keyboard.octave * 12, 36, 96);
  // What it changed is on the screen the table is on (its title, the lyric's cells, the footer): no
  // pop-up over the table.
  if (steps)
  {
    const auto ui = sequencer.BuildUiState(state_.track);
    if (sequencer.SetWordOnSelectedSteps(static_cast<int>(word))) MarkDirty();
    if (sequencer.Playing()) return;  // the pattern is what is heard
    if (ui.primaryLowestNote >= 0) note = ui.primaryLowestNote;
  }
  else if (LyricPageActive())
  {
    // LYRIC: the word of the GRID key held changes; otherwise the word goes on the end.
    const int place = LyricPlaceHeld();
    if (place >= 0)
    {
      if (vocal->SetLyricWord(static_cast<std::size_t>(place), static_cast<int>(word))) MarkDirty();
    }
    else if (vocal->AppendLyricWord(static_cast<int>(word))) MarkDirty();
    else ShowToast("LYRIC FULL - " + std::to_string(synth::kLyricLength) + " WORDS", ToastKind::Error);
  }
  else if (vocal->Word() != static_cast<int>(word))
  {
    vocal->SetWord(static_cast<int>(word));
    MarkDirty();
  }
  // Sung as it is chosen, for as long as the pad is down: the word's key, then the note.
  if (state_.padNote[pad] != kNoNote) return;
  const std::uint8_t key = synth::vocal::KeyNoteOfWord(static_cast<int>(word));
  host_.NoteOn(state_.track, key, synth::vocal::KeyVelocityOfWord(static_cast<int>(word)));
  host_.NoteOff(state_.track, key);
  state_.padNote[pad] = static_cast<std::uint8_t>(note);
  state_.padChord[pad] = {};
  state_.padChord[pad][0] = static_cast<std::uint8_t>(note);
  state_.padChordCount[pad] = 1;
  state_.padTrack[pad] = static_cast<std::uint8_t>(state_.track);
  state_.padVelocity[pad] = state_.keyboard.velocity;
  state_.padArp[pad] = false;
  state_.padEdit[pad] = PadEdit{};
  state_.padPreview[pad] = true;
  state_.lastTrackNoteAt[state_.track] = state_.now;
  SoundPad(pad, true, false);
}

void Controller::SingNextLyricWord()
{
  const synth::VocalSynthEngine* vocal = ActiveVocal();
  if (vocal == nullptr) return;
  const std::size_t length = vocal->LyricLength();
  if (length == 0) return;
  const std::size_t place = LyricNext();
  state_.lyricNext[state_.track] = static_cast<std::uint8_t>((place + 1) % length);
  const int word = vocal->LyricWord(place);
  // A word this singer does not have (the lyric was written for another): the track's word instead.
  if (word < 0 || word >= static_cast<int>(vocal->Pack().EntryCount())) return;
  const std::uint8_t key = synth::vocal::KeyNoteOfWord(word);
  host_.NoteOn(state_.track, key, synth::vocal::KeyVelocityOfWord(word));
  host_.NoteOff(state_.track, key);
}

void Controller::RestartLyric()
{
  state_.lyricNext[state_.track] = 0;
  if (const synth::VocalSynthEngine* vocal = ActiveVocal(); vocal != nullptr && vocal->LyricLength() > 0)
    ShowHud("NEXT 1", vocal->WordName(vocal->LyricWord(0)));
}

// LYRIC's GRID: a word's key makes it the next one sung (and, held, the one the pads change); the "+"
// after the last word says where the pads add.
void Controller::LyricGrid(std::size_t index)
{
  const synth::VocalSynthEngine* vocal = ActiveVocal();
  if (vocal == nullptr) return;
  const std::size_t length = vocal->LyricLength();
  if (index < length)
  {
    // The green frame goes there (the screen and the GRID's light say it).
    state_.lyricNext[state_.track] = static_cast<std::uint8_t>(index);
    // Its page of the word table, so the pads show the word it would change.
    state_.wordPickPage = static_cast<std::uint8_t>(static_cast<std::size_t>(std::max(0, vocal->LyricWord(index))) / kWordPickPadCount);
  }
  else if (index == length) ShowToast(length >= synth::kLyricLength ? "LYRIC FULL" : "PADS ADD WORDS");
}

void Controller::DeleteLyricWord()
{
  synth::VocalSynthEngine* vocal = ActiveVocal();
  if (vocal == nullptr) return;
  const std::size_t length = vocal->LyricLength();
  if (length == 0) return;
  const std::string word = vocal->WordName(vocal->LyricWord(length - 1));
  if (!vocal->RemoveLyricWord(length - 1)) return;
  MarkDirty();
  ShowHud("DELETE", word + "  " + std::to_string(length - 1) + " LEFT");
}

void Controller::ClearLyric()
{
  synth::VocalSynthEngine* vocal = ActiveVocal();
  state_.lyricNext[state_.track] = 0;
  if (vocal == nullptr || !vocal->ClearLyric()) return;
  MarkDirty();
  ShowToast("LYRIC CLEARED", ToastKind::Ok);
}

void Controller::ShowStepWordHud()
{
  const synth::VocalSynthEngine* vocal = ActiveVocal();
  // The word table on screen says it in its title (and the footer): no pop-up over its pads.
  if (vocal == nullptr || StepWordPickerActive()) return;
  const auto& sequencer = host_.Sequencer();
  const int word = sequencer.StepWord(state_.track, sequencer.BuildUiState(state_.track).primaryHeldStep);
  // A step without a word of its own sings the track's.
  if (word < 0) ShowHud("WORD", "TRACK'S " + vocal->WordName(vocal->Word()));
  else ShowHud("WORD " + std::to_string(word + 1), vocal->WordName(word),
               static_cast<float>(word) / static_cast<float>(std::max(1u, vocal->Pack().EntryCount() - 1)));
}

void Controller::StepCell(std::size_t index)
{
  if (state_.scene == Scene::Instrument) InstrumentEnter();
  else if (state_.scene == Scene::Setup)
  {
    const InstrumentPage* page = SettingsPageShown();
    if (page != nullptr && index < kGridCount && page->slots[index].IsParameter()) StepSetting(page->slots[index].id);
  }
  else if (state_.scene == Scene::Tape && CurrentPage() == kTapeSends) SendsEnter();
  else if (state_.scene == Scene::Tape && CurrentPage() == kTapeMix) MixToggleLane();
}

bool Controller::CellParameter(std::size_t index, std::string& label, synth::SynthParameterInfo& info, std::string& text) const
{
  if (index >= kGridCount) return false;
  const Slot* slot = nullptr;
  if (state_.scene == Scene::Instrument) slot = &CurrentInstrumentPage()->slots[index];
  else if (state_.scene == Scene::Setup)
  {
    if (const InstrumentPage* page = SettingsPageShown()) slot = &page->slots[index];
  }
  if (slot != nullptr)
  {
    if (!slot->IsParameter() || !SlotValue(*slot, info, text)) return false;
    label = slot->label;
    return true;
  }
  if (state_.scene == Scene::Setup && CurrentPage() == kSetupProject && (index == kProjectBpm || index == kProjectSwing))
  {
    label = index == kProjectBpm ? "BPM" : "SWING";
    return SettingValue(index == kProjectBpm ? "proj.bpm" : "proj.swing", info, text);
  }
  if (state_.scene != Scene::Tape) return false;
  const std::size_t row = index / kGridColumns;
  const std::size_t track = index % kGridColumns;
  if (CurrentPage() == kTapeSends)
  {
    const synth::ISynthEngine* engine = host_.Engine(track);
    if (engine == nullptr || !engine->GetParameterInfo(kSendIds[row], info)) return false;
    text = engine->DescribeParameterValue(kSendIds[row]);
    label = "T" + std::to_string(track + 1) + " " + info.label;
    return true;
  }
  if (CurrentPage() == kTapeFx)
  {
    if (index >= synth::fx::kMasterParamCount) return false;
    const auto& master = synth::fx::kMasterParams[index];
    info = synth::SynthParameterInfo{};
    info.kind = synth::SynthParameterKind::Continuous;
    info.minValue = master.minValue;
    info.maxValue = master.maxValue;
    info.value = host_.MasterFx(index);
    text = std::to_string(info.value);
    label = master.label;
    return true;
  }
  if (CurrentPage() == kTapeMix && row == 0)
  {
    info = synth::SynthParameterInfo{};
    info.kind = synth::SynthParameterKind::Continuous;
    if (state_.mixLane == kMixPan)
    {
      info.minValue = kPanLeft;
      info.maxValue = kPanRight;
      info.defaultValue = kPanCenter;
      info.value = host_.TrackPan(track);
      text = PanText(info.value);
      label = "T" + std::to_string(track + 1) + " PAN";
      return true;
    }
    info.minValue = 0;
    info.maxValue = 100;
    info.defaultValue = 100;
    info.value = host_.TrackLevel(track);
    text = std::to_string(info.value) + "%";
    label = "T" + std::to_string(track + 1) + " LEVEL";
    return true;
  }
  return false;
}

void Controller::SetCellParameter(std::size_t index, int value)
{
  std::string label, text;
  synth::SynthParameterInfo info;
  if (!CellParameter(index, label, info, text) || value == info.value) return;
  const Slot* slot = nullptr;
  if (state_.scene == Scene::Instrument) slot = &CurrentInstrumentPage()->slots[index];
  else if (state_.scene == Scene::Setup)
  {
    const InstrumentPage* page = SettingsPageShown();
    if (page == nullptr)
    {
      AdjustSetting(index == kProjectBpm ? "proj.bpm" : "proj.swing", value - info.value);
      return;
    }
    slot = &page->slots[index];
  }
  if (slot != nullptr)
  {
    if (IsSetting(slot->id)) AdjustSetting(slot->id, value - info.value);
    else if (synth::ISynthEngine* engine = ActiveEngine(); engine != nullptr && engine->SetParameterValue(EngineParameterId(slot->id), value)) MarkDirty();
    return;
  }
  const std::size_t track = index % kGridColumns;
  if (CurrentPage() == kTapeSends)
  {
    if (synth::ISynthEngine* engine = host_.Engine(track); engine != nullptr && engine->SetParameterValue(kSendIds[index / kGridColumns], value)) MarkDirty();
  }
  else if (CurrentPage() == kTapeFx) host_.SetMasterFx(index, value), MarkDirty();
  else if (CurrentPage() == kTapeMix && state_.mixLane == kMixPan) host_.SetTrackPan(track, value), MarkDirty();
  else if (CurrentPage() == kTapeMix) host_.SetTrackLevel(track, static_cast<std::uint8_t>(value)), MarkDirty();
}

bool Controller::CellPickerActive() const
{
  const CellPress& press = state_.cellPress;
  // Only on the screen it was pressed on: held through ESC, CTRL or TAB it would hand the pads the
  // cell in its place on another page or track, a parameter the user never touched.
  if (!press.down || TopModal() != nullptr || press.place != HeldPlaceNow()) return false;
  for (const auto& left : state_.left)
    if (left.down) return false;
  if (!press.picked && state_.now - press.at < kCellPickMs) return false;
  std::string label, text;
  synth::SynthParameterInfo info;
  return CellParameter(press.index, label, info, text);
}

void Controller::PickCellValue(std::size_t row, std::size_t column)
{
  std::string label, text;
  synth::SynthParameterInfo info;
  CellPress& press = state_.cellPress;
  if (WordCellPickerActive())
  {
    PickWord(row, column);
    return;
  }
  if (!CellParameter(press.index, label, info, text)) return;
  const std::size_t pad = row * kPadColumns + (column - kPadFirstColumn);
  if (pad >= CellPickCount(info)) return;
  SetCellParameter(press.index, CellPickValue(info, pad));
  press.picked = true;
  ShowCellHud();
}

void Controller::ShowCellHud()
{
  std::string label, text;
  synth::SynthParameterInfo info;
  // The word table is its own display (the pads' pronunciations fill the screen).
  if (WordCellPickerActive()) return;
  if (!CellParameter(state_.cellPress.index, label, info, text)) return;
  // Up for as long as the cell is held: it pops in once, then stays at this age.
  constexpr std::uint32_t kSettledMs = 200;
  const std::uint32_t age = state_.hud.at != 0 && state_.hud.label == label ? state_.now - state_.hud.at : 0;
  const int range = info.maxValue - info.minValue;
  ShowHud(label, text, range > 0 ? static_cast<float>(info.value - info.minValue) / static_cast<float>(range) : -1.0f);
  state_.hud.at = state_.now - std::min(age, kSettledMs);
  if (state_.hud.at == 0) state_.hud.at = 1;
}

void Controller::InstrumentAdjust(int delta, bool coarse)
{
  const InstrumentPage* page = CurrentInstrumentPage();
  if (page->graphic == PageGraphic::Voice)
  {
    // ADD is the upper key: up the list, as in the preset browser.
    StepPreset(-delta * (coarse ? 10 : 1));
    return;
  }
  const Slot& slot = page->slots[InstrumentFocus()];
  if (!slot.IsParameter()) return;
  if (IsSetting(slot.id))
  {
    AdjustSetting(slot.id, delta * (coarse ? 3 : 1));
    return;
  }
  synth::ISynthEngine* engine = ActiveEngine();
  synth::SynthParameterInfo info;
  const std::string id = EngineParameterId(slot.id);
  if (engine == nullptr || !engine->GetParameterInfo(id, info)) return;
  int scaled = delta;
  if (coarse) scaled *= info.maxValue - info.minValue >= 40 ? 10 : 3;
  // A chop's point moves a pixel of the waveform on its page at a time, however far it is magnified.
  synth::ChopField field = synth::ChopField::Start;
  std::size_t slice = 0;
  if (ChopTrack() && synth::ParseChopParameterId(id, slice, field) && (field == synth::ChopField::Start || field == synth::ChopField::End))
  {
    const ChopWindow& window = ChopView();
    scaled *= std::max(1, (window.last - window.first) / kChopWaveformWidth);
  }
  if (engine->AdjustParameterValue(id, scaled)) MarkDirty();
}

void Controller::KeepChopWindow()
{
  if (!ChopTrack()) return;
  const synth::ISynthEngine* engine = ActiveEngine();
  synth::SynthParameterInfo start, end;
  const std::size_t slice = ChopSlice();
  if (engine == nullptr || !engine->GetParameterInfo(synth::ChopParameterId(slice, synth::ChopField::Start), start) ||
      !engine->GetParameterInfo(synth::ChopParameterId(slice, synth::ChopField::End), end))
    return;
  ChopWindow& window = state_.chopWindow[state_.track];
  const int length = end.value - start.value;
  if (window.slice != static_cast<int>(slice) || window.last <= window.first)
  {
    // The slice with as much again around it, at least a sixty-fourth of the file.
    const int span = std::clamp(length * 2, synth::kChopPositionMax / 64, synth::kChopPositionMax);
    window.first = std::clamp((start.value + end.value - span) / 2, 0, synth::kChopPositionMax - span);
    window.last = window.first + span;
    window.slice = static_cast<int>(slice);
    return;
  }
  // A point near an edge takes the window along, as it is.
  const int span = window.last - window.first;
  const int margin = span / 20;
  const int low = std::min(start.value, end.value);
  const int high = std::max(start.value, end.value);
  if (high - low > span - 2 * margin)
  {
    // The slice outgrew it: fitted again.
    window.slice = -1;
    KeepChopWindow();
    return;
  }
  int shift = 0;
  if (low < window.first + margin) shift = low - margin - window.first;
  else if (high > window.last - margin) shift = high + margin - window.last;
  window.first = std::clamp(window.first + shift, 0, synth::kChopPositionMax - span);
  window.last = window.first + span;
}

// Equal slices from the first slice's start to the last one's end: the quick way to cut a bar of a
// longer file evenly.
void Controller::ChopEven()
{
  synth::ISynthEngine* engine = ActiveEngine();
  if (engine == nullptr || !ChopTrack()) return;
  const std::size_t slices = ChopSliceCount();
  synth::SynthParameterInfo first, last;
  if (!engine->GetParameterInfo(synth::ChopParameterId(0, synth::ChopField::Start), first) ||
      !engine->GetParameterInfo(synth::ChopParameterId(slices - 1, synth::ChopField::End), last))
    return;
  const synth::ChopPoints points = synth::ChopEvenPoints(first.value, last.value, slices);
  // In order: each point lands at or past the one before, so none carries another away.
  for (std::size_t index = 0; index < points.size(); ++index)
    (void)engine->SetParameterValue(synth::ChopParameterId(index / 2, index % 2 == 0 ? synth::ChopField::Start : synth::ChopField::End), points[index]);
  state_.chopWindow[state_.track].slice = -1;
  MarkDirty();
  ShowToast(std::to_string(slices) + " EVEN SLICES", ToastKind::Ok);
}

void Controller::InstrumentEnter()
{
  const InstrumentPage* page = CurrentInstrumentPage();
  if (page->graphic == PageGraphic::Voice)
  {
    OpenPresetBrowser();
    return;
  }
  const Slot& slot = page->slots[InstrumentFocus()];
  synth::SynthParameterInfo info;
  std::string text;
  if (!SlotValue(slot, info, text)) return;
  // ENTER steps switches and choices; continuous values stay on SUB / ADD.
  if (info.kind == synth::SynthParameterKind::Toggle) InstrumentAdjust(info.value == info.maxValue ? -1 : 1, false);
  else if (info.kind == synth::SynthParameterKind::Choice)
  {
    // A vocal track's word ends with its singer's list, not with the parameter's range.
    int last = info.maxValue;
    if (const synth::VocalSynthEngine* vocal = ActiveVocal(); vocal != nullptr && slot.IsParameter() && std::strcmp(slot.id, "voice.word") == 0)
      last = static_cast<int>(vocal->Pack().EntryCount()) - 1;
    if (info.value >= last)
    {
      if (IsSetting(slot.id)) StepSetting(slot.id);
      else if (synth::ISynthEngine* engine = ActiveEngine(); engine != nullptr && engine->SetParameterValue(EngineParameterId(slot.id), info.minValue))
        MarkDirty();
    }
    else InstrumentAdjust(1, false);
  }
}

void Controller::InstrumentReset()
{
  const InstrumentPage* page = CurrentInstrumentPage();
  const Slot& slot = page->slots[InstrumentFocus()];
  if (!slot.IsParameter()) return;
  if (IsSetting(slot.id))
  {
    ResetSetting(slot.id);
    return;
  }
  synth::ISynthEngine* engine = ActiveEngine();
  synth::SynthParameterInfo info;
  const std::string id = EngineParameterId(slot.id);
  if (engine != nullptr && engine->GetParameterInfo(id, info) && engine->SetParameterValue(id, info.defaultValue))
  {
    MarkDirty();
    ShowToast(std::string(slot.label) + " DEFAULT");
  }
}

void Controller::StepPreset(int delta)
{
  synth::ISynthEngine* engine = ActiveEngine();
  if (engine == nullptr || delta == 0) return;
  constexpr std::size_t kPage = 8;  // Each page is one block of memory.
  std::size_t total = 0;
  std::size_t current = 0;
  bool found = false;
  for (std::size_t offset = 0;; offset += kPage)
  {
    const auto page = engine->ListPresets({offset, kPage});
    total = page.totalCount;
    for (std::size_t index = 0; index < page.items.size() && !found; ++index)
      if (page.items[index].active) { current = offset + index; found = true; }
    if (found || page.items.empty() || offset + kPage >= total) break;
  }
  if (total == 0) return;
  const int next = (static_cast<int>(current) + delta % static_cast<int>(total) + static_cast<int>(total)) % static_cast<int>(total);
  const auto target = engine->ListPresets({static_cast<std::size_t>(next), 1});
  if (target.items.empty()) return;
  const synth::SynthPresetInfo& preset = target.items.front();
  if (ConfirmLosingEdits(ConfirmPurpose::ChangePreset, "LOAD " + preset.name + "?", preset.id)) return;
  ApplyPreset(preset.id);
}

void Controller::RunSlotAction(SlotAction action)
{
  synth::ISynthEngine* engine = ActiveEngine();
  switch (action)
  {
    case SlotAction::Engine: OpenEnginePicker(); break;
    case SlotAction::Preset: OpenPresetBrowser(); break;
    case SlotAction::SavePreset:
    {
      if (engine == nullptr) break;
      const std::string id = engine->CurrentPresetId();
      if (id.rfind("user.", 0) != 0)
      {
        // A factory sound becomes a new user sound without asking for a name: SAVE AS, right next
        // to it in the menu, is the one that asks.
        const std::string name = FreePresetName(*engine);
        if (engine->SavePreset("", name)) ShowToast("SAVED " + name, ToastKind::Ok);
        else ShowToast("PRESET SAVE FAILED", ToastKind::Error);
        break;
      }
      if (engine->SavePreset(id, engine->CurrentPresetName())) ShowToast("PRESET SAVED", ToastKind::Ok);
      else ShowToast("PRESET SAVE FAILED", ToastKind::Error);
      break;
    }
    case SlotAction::SavePresetAs:
      if (engine != nullptr) OpenTextEntry(TextPurpose::PresetSaveAs, engine->CurrentPresetName(), 18);
      break;
    case SlotAction::SampleFile: OpenSampleBrowser(); break;
    case SlotAction::SampleRecord:
    {
      const auto sampler = host_.Sampler().BuildUiState(state_.track);
      if (sampler.hasDraft && !sampler.recording)
        OpenConfirm(ConfirmPurpose::ReplaceTake, "RECORD AGAIN?", "THE UNSAVED TAKE WILL BE REPLACED", true);
      else OpenSampleRecord();
      break;
    }
    case SlotAction::SamplePreview: host_.PreviewSample(state_.track); break;
    case SlotAction::SoundFont: OpenFontBrowser(); break;
    case SlotAction::VoicePack: OpenVoiceBrowser(); break;
    case SlotAction::None:
    default: break;
  }
}

// ---------------------------------------------------------------------------------------------
// SEQ

// A pad while steps are selected (held or tapped) edits them (PadEdit), its notes (its chord) as one.
// When no selected step holds any of them they go in at once, a new note at `velocity` (a drum pad's
// row; 0: the track's new-note velocity). A lit pad (a selected step holds any of them) waits for its
// release: let go untouched, a step that holds any of them loses them all and gains none (and one that
// holds none gains them all); held, ADD / SUB edit them alone (AdjustHeldPadNotes). False when no step
// is selected.
bool Controller::PadForSequence(std::size_t pad, int key, const std::uint8_t* notes, std::size_t count, std::uint8_t velocity)
{
  state_.padEdit[pad] = PadEdit{};
  if (count == 0) return false;
  auto& sequencer = host_.Sequencer();
  if (!sequencer.HasHeldSteps()) return false;
  PadEdit& edit = state_.padEdit[pad];
  edit.active = true;
  edit.root = static_cast<std::uint8_t>(DrumTrack() || ChopTrack() ? key : SnapToScale(state_.keyboard, key));
  edit.velocity = velocity;
  edit.count = static_cast<std::uint8_t>(std::min(count, edit.notes.size()));
  std::copy(notes, notes + edit.count, edit.notes.begin());
  edit.removeOnRelease = sequencer.SelectedStepsHoldAny(notes, count);
  if (!edit.removeOnRelease && sequencer.ToggleNotesOnSelectedSteps(notes, count, velocity)) MarkDirty();
  return true;
}

bool Controller::PadEditHeld() const
{
  if (state_.scene != Scene::Sequence || CurrentPage() != 0 || TopModal() != nullptr) return false;
  for (std::size_t pad = 0; pad < state_.padEdit.size(); ++pad)
    if (state_.padEdit[pad].active && state_.padNote[pad] != kNoNote && state_.padTrack[pad] == state_.track) return true;
  return false;
}

void Controller::UsePadEdits()
{
  for (PadEdit& edit : state_.padEdit) edit.used = edit.used || edit.active;
}

// ADD / SUB with lit pads held on the note page (PadEdit): the current edit lane (OK cycles it), for
// their notes only, on the selected steps that hold them. One rule for every lane: NOTE moves them
// (MovePadNotes; on a drum track only from drum to drum), and every other lane goes to the sequencer's
// lane edit (AdjustNotesOnSelectedSteps), the same one ADD / SUB use on whole steps; a new lane needs
// nothing here.
bool Controller::AdjustHeldPadNotes(int delta, bool coarse)
{
  if (delta == 0 || !PadEditHeld()) return false;
  std::array<std::size_t, kRows * kPadColumns> pads{};
  std::size_t padCount = 0;
  for (std::size_t pad = 0; pad < state_.padEdit.size(); ++pad)
    if (state_.padEdit[pad].active && state_.padNote[pad] != kNoNote && state_.padTrack[pad] == state_.track) pads[padCount++] = pad;
  // The keys belong to the pads until they let go (also while ADD / SUB repeat), and the pads keep
  // their notes when they do.
  state_.repeat.padMove = true;
  UsePadEdits();
  auto& sequencer = host_.Sequencer();
  const synth::SequencerEditLane lane = sequencer.EditLane();
  const auto name = [&](std::uint8_t note) { return DrumTrack() ? std::string(DrumName(note)) : ChopTrack() ? "S" + SliceName(note) : NoteName(note); };
  if (lane == synth::SequencerEditLane::Note)
  {
    MovePadNotes(pads.data(), padCount, delta, coarse);
    return true;
  }
  if (lane == synth::SequencerEditLane::Word)
  {
    // The word belongs to the step, not to one of its notes: a held pad changes nothing about that.
    if (sequencer.AdjustSelectedSteps(delta, coarse)) MarkDirty();
    ShowStepWordHud();
    return true;
  }
  // The held pads' notes together, each once.
  std::array<std::uint8_t, kRows * kPadColumns * kMaxPadNotes> notes{};
  std::size_t count = 0;
  std::string names;
  for (std::size_t order = 0; order < padCount; ++order)
  {
    const PadEdit& edit = state_.padEdit[pads[order]];
    for (std::size_t voice = 0; voice < edit.count; ++voice)
    {
      if (std::find(notes.begin(), notes.begin() + static_cast<std::ptrdiff_t>(count), edit.notes[voice]) != notes.begin() + static_cast<std::ptrdiff_t>(count)) continue;
      notes[count++] = edit.notes[voice];
      names += " " + name(edit.notes[voice]);
    }
  }
  if (sequencer.AdjustNotesOnSelectedSteps(notes.data(), count, delta, coarse)) MarkDirty();
  const std::string value = sequencer.NotesLaneValue(notes.data(), count);
  ShowHud(synth::SequencerEditLaneLabel(lane) + names, value.empty() ? "--" : value);
  return true;
}

// The NOTE lane for held pads: each one's notes move a key of the keyboard at a time
// (NextKeyboardNote: a semitone, the next scale note on SCALE or with the scale lock on; FN: an
// octave), past notes those steps already hold. A chord pad's notes become the next key's chord. On a
// drum track a hit moves to the next drum of the kit in pad order (kDrumNotes; FN the same), past the
// drums those steps already hold, and never off the kit; on a chop to the next slice in play (FN the
// same), never off them. Stopped, the pad sounds where its notes went; it keeps moving the same notes
// while it is down.
void Controller::MovePadNotes(const std::size_t* heldPads, std::size_t padCount, int delta, bool coarse)
{
  std::array<std::size_t, kRows * kPadColumns> pads{};
  padCount = std::min(padCount, pads.size());
  std::copy(heldPads, heldPads + padCount, pads.begin());
  const int direction = delta > 0 ? 1 : -1;
  const bool drums = DrumTrack();
  const bool chop = ChopTrack();
  const bool lanes = drums || chop;
  const int laneCount = drums ? static_cast<int>(kDrumNotes.size()) : static_cast<int>(ChopSliceCount());
  const auto laneNote = [&](int lane) { return drums ? static_cast<int>(kDrumNotes[static_cast<std::size_t>(lane)]) : synth::ChopSliceNote(static_cast<std::size_t>(lane)); };
  // Where a note is on the way: its pitch, or a drum's pad, a chop's slice (-1: none in play).
  const auto rank = [&](int note) {
    if (!lanes) return note;
    for (int lane = 0; lane < laneCount; ++lane)
      if (laneNote(lane) == note) return lane;
    return -1;
  };
  // Up from the highest pad, down from the lowest: held pads never land on each other.
  std::sort(pads.begin(), pads.begin() + static_cast<std::ptrdiff_t>(padCount), [&](std::size_t left, std::size_t right) {
    const int a = rank(state_.padEdit[left].root), b = rank(state_.padEdit[right].root);
    return direction > 0 ? a > b : a < b;
  });
  auto& sequencer = host_.Sequencer();
  const auto kind = ActiveKind();
  std::string names;
  for (std::size_t order = 0; order < padCount; ++order)
  {
    const std::size_t pad = pads[order];
    PadEdit& edit = state_.padEdit[pad];
    std::array<bool, 128> taken{};
    if (sequencer.SelectedStepsHoldAny(edit.notes.data(), edit.count, &taken))
    {
      int root = edit.root;
      std::array<std::uint8_t, kMaxPadNotes> moved = edit.notes;
      for (int keys = 0; keys < std::abs(delta); ++keys)
      {
        // The next key whose notes land on none the steps already hold.
        int next = root;
        std::array<std::uint8_t, kMaxPadNotes> notes{};
        bool found = false;
        while (!found)
        {
          if (lanes)
          {
            const int lane = rank(next) + direction;
            if (rank(next) < 0 || lane < 0 || lane >= laneCount) break;
            next = laneNote(lane);
          }
          else next = coarse ? next + 12 * direction : NextKeyboardNote(state_.keyboard, next, direction);
          if (next < 0 || next > 127) break;
          if (PadNotes(state_.keyboard, state_.chords[state_.track], kind, next, notes) != edit.count) continue;
          found = std::none_of(notes.begin(), notes.begin() + edit.count, [&](std::uint8_t note) { return taken[note]; });
        }
        if (!found) break;
        root = next;
        moved = notes;
      }
      if (root != edit.root && sequencer.MoveNotesOnSelectedSteps(edit.notes.data(), moved.data(), edit.count))
      {
        MarkDirty();
        // Stopped, the pad sounds (and the screen shows it held) where its notes went.
        if (state_.padChordCount[pad] != 0)
        {
          SoundPad(pad, false);
          std::copy(moved.begin(), moved.begin() + edit.count, state_.padChord[pad].begin());
          state_.padChordCount[pad] = edit.count;
          SoundPad(pad, true, false);
        }
        edit.root = static_cast<std::uint8_t>(root);
        edit.notes = moved;
        state_.padNote[pad] = edit.root;
        // The STEP view's GRID shows the row the note went to.
        if (drums) state_.drumLane[state_.track] = static_cast<std::uint8_t>(rank(root));
        else if (chop) state_.chopSlice[state_.track] = static_cast<std::uint8_t>(rank(root));
        else state_.noteLane[state_.track] = edit.root;
      }
    }
    for (std::size_t voice = 0; voice < edit.count; ++voice)
      names += (names.empty() ? "" : " ") +
               (drums ? std::string(DrumName(edit.notes[voice])) : chop ? "S" + SliceName(edit.notes[voice]) : NoteName(edit.notes[voice]));
  }
  ShowHud(drums ? "DRUM" : chop ? "SLICE" : "NOTE", names);
}

// The note page's step keys, as MatrixOS's sequencer has them: a step is selected while its key is
// down, so the pads (its notes), ADD / SUB and OK (its values) edit it, and steps held together are
// edited together. Pads held and a step pressed: their notes go in (or come out). Beyond MatrixOS,
// a tap keeps the step selected, to edit it with the hands free; a tap on the step selected alone
// lets it go (with SELECT MULTI a tap adds a step, and a tap on a selected one lets that one go).
// The drum machine takes the same keys: its pads are the notes, a drum hit as hard as its pad's row.
void Controller::StepKeyPress(std::size_t index)
{
  auto& sequencer = host_.Sequencer();
  const auto ui = sequencer.BuildUiState(state_.track);
  const std::size_t step = ui.firstViewStep + index;
  if (index >= kGridCount || step >= ui.tracks[state_.track].stepCount) return;
  StepKey& key = state_.stepKeys[index];
  key = StepKey{};
  key.down = true;
  key.step = step;
  key.at = state_.now;
  std::array<std::uint8_t, kRows * kPadColumns> notes{};
  const std::size_t count = CollectHeldNotes(notes);
  if (count > 0)
  {
    key.wrote = true;
    // Drums (and a chop's eight slices) go in as hard as the row of the pad that holds them; melodic
    // notes at the track's new-note velocity.
    std::array<std::uint8_t, kRows * kPadColumns> velocities{};
    const bool drums = ActiveKind() == synth::SynthEngineKind::Drums || (ChopTrack() && ChopRowVelocity(ChopSliceCount()));
    for (std::size_t held = 0; drums && held < count; ++held)
      for (std::size_t pad = 0; pad < state_.padNote.size(); ++pad)
        if (state_.padNote[pad] == notes[held] && state_.padTrack[pad] == state_.track)
          velocities[held] = std::max(velocities[held], state_.padVelocity[pad]);
    if (sequencer.ToggleStepNotes(state_.track, step, notes.data(), count, drums ? velocities.data() : nullptr)) MarkDirty();
    return;
  }
  key.wasSelected = ui.steps[index].held;
  key.wasOnly = key.wasSelected && ui.heldStepCount == 1;
  // On the WORD lane the pads are the word table: going from step to step stays on it, so a line is
  // written step, word, step, word (an emptied selection goes back to NOTE).
  const bool wordLane = ui.hasHeldSteps && ui.editLane == synth::SequencerEditLane::Word;
  // Another step key down (KeyEvent made it a hold): this step joins it.
  bool joining = false;
  for (std::size_t other = 0; other < kGridCount; ++other)
    joining = joining || (other != index && state_.stepKeys[other].down && !state_.stepKeys[other].wrote);
  if (joining) key.used = true;
  else if (!state_.keyboard.multiSelect && !key.wasOnly) sequencer.ClearSelectedSteps();
  sequencer.SetStepSelected(step, true);
  if (wordLane) sequencer.SetEditLane(synth::SequencerEditLane::Word);
  AuditionStep(index, step);
}

void Controller::StepKeyRelease(std::size_t index)
{
  if (index >= kGridCount || !state_.stepKeys[index].down) return;
  const StepKey key = state_.stepKeys[index];
  state_.stepKeys[index] = StepKey{};
  if (static_cast<std::size_t>(state_.stepAudition.key) == index) StopStepAudition();
  if (key.wrote) return;
  auto& sequencer = host_.Sequencer();
  if (!key.used && state_.now - key.at < kHoldMs)
  {
    if (state_.keyboard.multiSelect ? key.wasSelected : key.wasOnly) sequencer.SetStepSelected(key.step, false);
    return;
  }
  // Held: selected for as long as the key was down.
  if (!key.wasSelected) sequencer.SetStepSelected(key.step, false);
}

void Controller::UseStepKeys()
{
  for (StepKey& key : state_.stepKeys)
    if (key.down) key.used = true;
}

// Stopped, a step sounds while its key is down, as MatrixOS does: you hear what you are on.
void Controller::AuditionStep(std::size_t index, std::size_t step)
{
  StopStepAudition();
  auto& sequencer = host_.Sequencer();
  if (sequencer.Playing()) return;
  std::array<synth::SynthSequencer::StepNoteView, 8> notes{};
  const std::size_t count = sequencer.StepNoteEvents(state_.track, step, notes);
  StepAudition& audition = state_.stepAudition;
  audition.track = static_cast<std::uint8_t>(state_.track);
  audition.key = static_cast<std::uint8_t>(index);
  // A vocal track's step sings its word: the word's key first (it is never held).
  if (const int word = sequencer.StepWord(state_.track, step); word >= 0 && count > 0)
  {
    host_.NoteOn(state_.track, synth::vocal::KeyNoteOfWord(word), synth::vocal::KeyVelocityOfWord(word));
    host_.NoteOff(state_.track, synth::vocal::KeyNoteOfWord(word));
  }
  for (std::size_t slot = 0; slot < count; ++slot)
  {
    host_.NoteOn(state_.track, notes[slot].note, notes[slot].velocity);
    audition.notes[audition.count++] = notes[slot].note;
  }
}

void Controller::StopStepAudition()
{
  StepAudition& audition = state_.stepAudition;
  for (std::size_t slot = 0; slot < audition.count; ++slot)
  {
    // A pad sounding the same note itself keeps it: its own release ends it.
    bool held = false;
    for (std::size_t pad = 0; pad < state_.padNote.size() && !held; ++pad)
      for (std::size_t voice = 0; voice < state_.padChordCount[pad] && !held; ++voice)
        held = state_.padTrack[pad] == audition.track && !state_.padArp[pad] && state_.padChord[pad][voice] == audition.notes[slot];
    if (!held) host_.NoteOff(audition.track, audition.notes[slot]);
  }
  audition = StepAudition{};
}

bool Controller::DrumTrack() const
{
  return ActiveKind() == synth::SynthEngineKind::Drums;
}

bool Controller::ChopTrack() const
{
  return ActiveKind() == synth::SynthEngineKind::Chop;
}

std::size_t Controller::ChopSliceCount() const
{
  synth::SynthParameterInfo info;
  const synth::ISynthEngine* engine = ActiveEngine();
  return engine != nullptr && engine->GetParameterInfo(synth::kChopSlicesId, info) && info.value == 0 ? synth::kChopFewSlices : synth::kChopSliceCount;
}

std::size_t Controller::ChopSlice() const
{
  return std::min<std::size_t>(state_.chopSlice[state_.track], ChopSliceCount() - 1);
}

bool Controller::DrumLayout() const
{
  return DrumTrack() && state_.record.drumView == SeqView::Step;
}

void Controller::SequenceGrid(std::size_t index)
{
  auto& sequencer = host_.Sequencer();
  switch (CurrentPage())
  {
    case 0:
      // ROLL, STEP and the drum machine alike: the GRID is one page of the pattern's steps.
      StepKeyPress(index);
      break;
    case 1:
    {
      const auto ui = sequencer.BuildUiState(state_.track);
      const auto& track = ui.tracks[state_.track];
      if (index > track.patternCount) return;
      const bool creating = index == track.patternCount;
      if (sequencer.QueuePattern(state_.track, index))
      {
        if (creating) MarkDirty();
        if (sequencer.Playing() && index != track.activePattern) ShowToast("NEXT " + PatternLabel(index));
      }
      break;
    }
    case 2:
      if (index == kTrackSeq)
      {
        sequencer.SetTrackEnabled(state_.track, !sequencer.TrackEnabled(state_.track));
        MarkDirty();
      }
      if (index <= kTrackBpm) state_.seqTrackFocus = static_cast<std::uint8_t>(index);
      break;
    default: break;
  }
}

void Controller::FlipStepPage(int delta)
{
  auto& sequencer = host_.Sequencer();
  const auto ui = sequencer.BuildUiState(state_.track);
  const int count = static_cast<int>(ui.viewPageCount);
  const int page = (static_cast<int>(ui.viewPage) + delta % count + count) % count;
  if (count > 1) sequencer.SetViewPage(state_.track, static_cast<std::size_t>(page));
  // A selection out of sight would take the pads for nothing visible.
  if (!state_.keyboard.multiSelect) sequencer.ClearSelectedSteps();
  ShowHud("PAGE", std::to_string(page + 1) + "/" + std::to_string(count), static_cast<float>(page) / static_cast<float>(std::max(1, count - 1)));
}

// The length of the current pattern. A big step lands on the page boundaries (and 1, 2, 4, 8).
void Controller::AdjustPatternLength(int delta, bool coarse)
{
  auto& sequencer = host_.Sequencer();
  const int page = static_cast<int>(kGridCount);
  const int current = static_cast<int>(sequencer.TrackStepCount(state_.track));
  int next = current + delta;
  if (coarse)
  {
    if (delta > 0) next = current < page ? std::min(page, current < 4 ? current * 2 : (current < 8 ? 8 : page)) : (current / page + 1) * page;
    else next = current <= page ? std::max(1, current <= 8 ? (current + 1) / 2 : 8) : (current - 1) / page * page;
  }
  next = std::clamp(next, 1, static_cast<int>(synth::kSequencerMaxSteps));
  sequencer.SetTrackStepCount(state_.track, static_cast<std::size_t>(next));
  MarkDirty();
  ShowHud("LENGTH", std::to_string(next) + " STEPS", static_cast<float>(next - 1) / static_cast<float>(synth::kSequencerMaxSteps - 1));
}

void Controller::SequenceAdjust(int delta, bool coarse)
{
  auto& sequencer = host_.Sequencer();
  const auto ui = sequencer.BuildUiState(state_.track);
  switch (CurrentPage())
  {
    case 0:
      // Selected steps: the value of the edit lane (OK chooses it), only for the notes of a lit pad
      // held. Nothing selected: ADD / SUB flip the GRID's page, FN + ADD / SUB go to the next /
      // previous pattern.
      if (AdjustHeldPadNotes(delta, coarse)) return;
      // The pad let go while ADD / SUB repeat: they stay its keys until they let go too.
      if (state_.repeat.down && state_.repeat.padMove) return;
      if (ui.hasHeldSteps)
      {
        // On a drum track the pads pick the drum, on a chop the slice: the NOTE lane does not move
        // hits to pitches that are none (OK goes on to the length, velocity, timing and hits).
        if ((DrumTrack() || ChopTrack()) && ui.editLane == synth::SequencerEditLane::Note)
        {
          ShowHud("NOTE", DrumTrack() ? "PADS PICK DRUMS" : "PADS PICK SLICES");
          return;
        }
        if (sequencer.AdjustSelectedSteps(delta, coarse)) MarkDirty();
        if (ui.editLane == synth::SequencerEditLane::Word) ShowStepWordHud();
        return;
      }
      if (!coarse)
      {
        FlipStepPage(delta);
        return;
      }
      [[fallthrough]];
    case 1:
    {
      const auto& track = ui.tracks[state_.track];
      const std::size_t base = track.queuedPattern < synth::kSequencerMaxPatternCount ? track.queuedPattern : track.activePattern;
      const int count = static_cast<int>(track.patternCount);
      const int next = (static_cast<int>(base) + (delta > 0 ? 1 : -1) + count) % count;
      sequencer.QueuePattern(state_.track, static_cast<std::size_t>(next));
      // Say where to: while playing the switch waits for the loop's end.
      const bool waits = sequencer.Playing() && static_cast<std::size_t>(next) != track.activePattern;
      ShowHud(std::string(waits ? "NEXT PATTERN " : "PATTERN ") + std::to_string(next + 1) + "/" + std::to_string(count),
              PatternLabel(static_cast<std::size_t>(next)), count > 1 ? static_cast<float>(next) / static_cast<float>(count - 1) : -1.0f);
      break;
    }
    case 2:
      switch (state_.seqTrackFocus)
      {
        case kTrackSeq:
          sequencer.SetTrackEnabled(state_.track, delta > 0);
          break;
        case kTrackSteps:
          AdjustPatternLength(delta, coarse);
          break;
        case kTrackSwing:
          sequencer.SetSwing(static_cast<std::uint8_t>(std::clamp(static_cast<int>(ui.swing) + delta * (coarse ? 5 : 1), 50, 75)));
          break;
        case kTrackBpm:
        default:
          sequencer.SetTempo(static_cast<std::uint16_t>(std::clamp(static_cast<int>(ui.bpm) + delta * (coarse ? 10 : 1), 30, 300)));
          break;
      }
      MarkDirty();
      break;
    default: break;
  }
}

void Controller::SequenceEnter()
{
  auto& sequencer = host_.Sequencer();
  switch (CurrentPage())
  {
    case 0:
      if (sequencer.BuildUiState(state_.track).hasHeldSteps) sequencer.CycleEditLane();
      break;
    case 1:
      SetPage(0);
      break;
    case 2:
      if (state_.seqTrackFocus == kTrackSeq)
      {
        sequencer.SetTrackEnabled(state_.track, !sequencer.TrackEnabled(state_.track));
        MarkDirty();
      }
      break;
    default: break;
  }
}

// ---------------------------------------------------------------------------------------------
// TAPE: song arrangement. GRID columns are four consecutive song rows (left to right in time),
// GRID rows are the four tracks.

void Controller::SongGrid(std::size_t index)
{
  auto& sequencer = host_.Sequencer();
  const std::size_t track = index / kGridColumns;
  const std::size_t row = state_.songScroll + index % kGridColumns;
  const std::size_t length = sequencer.SongLength();
  if (row > length) return;
  if (row >= synth::kSongMaxRows)
  {
    SongRowRefused();
    return;
  }
  if (row == length)
  {
    // The first empty column appends a row: a copy of the last row, or every track on its active pattern.
    synth::SongRow fresh{};
    if (length > 0) fresh = sequencer.SongRowAt(length - 1);
    else
      for (std::size_t t = 0; t < kTrackCount; ++t) fresh.patterns[t] = static_cast<std::int8_t>(sequencer.ActivePattern(t));
    if (!sequencer.InsertSongRow(length, fresh))
    {
      SongRowRefused();
      return;
    }
    MarkDirty();
    ShowToast("ROW " + std::to_string(row + 1) + " ADDED");
  }
  // A second tap on the focused cell switches between editing its pattern and the row length.
  if (row == state_.songRow && track == state_.songTrack && row < length)
  {
    state_.songLane = static_cast<std::uint8_t>(state_.songLane ^ 1u);
    ShowHud("EDIT", state_.songLane == 0 ? "PATTERN" : "BARS");
  }
  state_.songRow = row;
  state_.songTrack = track;
}

// A song row that could not go in says why: the song has all its rows, or the row names a pattern a
// track does not have (InsertSongRow checks every one).
void Controller::SongRowRefused()
{
  if (host_.Sequencer().SongLength() >= synth::kSongMaxRows) ShowToast("SONG FULL: " + std::to_string(synth::kSongMaxRows) + " ROWS", ToastKind::Error);
  else ShowToast("ROW HAS MISSING PATTERNS", ToastKind::Error);
}

void Controller::SongAdjust(int delta, bool coarse)
{
  auto& sequencer = host_.Sequencer();
  if (state_.songRow >= sequencer.SongLength()) return;
  const auto row = sequencer.SongRowAt(state_.songRow);
  if (coarse || state_.songLane == 1)
  {
    // The BARS lane changes how many bars the row lasts.
    const int repeats = std::clamp(static_cast<int>(row.repeats) + (delta > 0 ? 1 : -1), 1, 16);
    if (sequencer.SetSongRepeats(state_.songRow, static_cast<std::uint8_t>(repeats))) MarkDirty();
    return;
  }
  // Step through "silent" (-1) and the track's patterns.
  const int count = static_cast<int>(sequencer.PatternCount(state_.songTrack));
  const int current = row.patterns[state_.songTrack];
  const int next = ((current + 1 + delta) % (count + 1) + count + 1) % (count + 1) - 1;
  if (sequencer.SetSongPattern(state_.songRow, state_.songTrack, next)) MarkDirty();
}

void Controller::SongEnter()
{
  auto& sequencer = host_.Sequencer();
  if (state_.songRow >= sequencer.SongLength()) return;
  sequencer.CueSongRow(state_.songRow);
  if (!sequencer.SongMode())
  {
    sequencer.SetSongMode(true);
    ShowToast("SONG MODE");
  }
  else if (sequencer.Playing()) ShowToast("JUMP TO ROW " + std::to_string(state_.songRow + 1));
  else ShowToast("START AT ROW " + std::to_string(state_.songRow + 1));
}

bool Controller::PlaysSong() const
{
  const auto& sequencer = host_.Sequencer();
  return sequencer.SongMode() && sequencer.SongLength() > 0;
}

void Controller::TogglePlayMode()
{
  auto& sequencer = host_.Sequencer();
  if (!PlaysSong() && sequencer.SongLength() == 0)
  {
    // Nothing to play as a song. A switch an earlier song left on goes off too (a new project keeps
    // it), so the first row added later does not turn SONG on unasked.
    sequencer.SetSongMode(false);
    ShowToast("SONG IS EMPTY: ADD ROWS IN TAPE", ToastKind::Error);
    return;
  }
  sequencer.SetSongMode(!PlaysSong());
  ShowSettingHud("proj.mode", "PLAY");
}

void Controller::SongArrow(int horizontal, int vertical)
{
  const std::size_t length = host_.Sequencer().SongLength();
  if (horizontal != 0)
  {
    const int next = std::clamp(static_cast<int>(state_.songRow) + horizontal, 0, static_cast<int>(length));
    state_.songRow = static_cast<std::size_t>(next);
  }
  if (vertical != 0)
    state_.songTrack = static_cast<std::size_t>((static_cast<int>(state_.songTrack) + vertical + static_cast<int>(kTrackCount)) % static_cast<int>(kTrackCount));
  // Keep the cursor inside the four visible columns.
  if (state_.songRow < state_.songScroll) state_.songScroll = state_.songRow;
  if (state_.songRow >= state_.songScroll + kGridColumns) state_.songScroll = state_.songRow - kGridColumns + 1;
}

// ---------------------------------------------------------------------------------------------
// SESSION: a clip grid. GRID columns are the tracks (as on MIX), rows are pattern slots from the
// scroll position down. A tap launches that pattern on that track: at once when stopped, at the
// track's loop end while playing. ENTER launches the whole row (a scene), Fn + ENTER captures what
// plays now as a new SONG row, ADD / SUB move through the patterns.

void Controller::SessionGrid(std::size_t index)
{
  if (index >= kGridCount) return;
  auto& sequencer = host_.Sequencer();
  const std::size_t track = index % kGridColumns;
  const std::size_t pattern = state_.sessionScroll + index / kGridColumns;
  state_.sessionTrack = track;
  state_.sessionPattern = std::min(pattern, synth::kSequencerMaxPatternCount - 1);
  const std::size_t count = sequencer.PatternCount(track);
  if (pattern > count || pattern >= synth::kSequencerMaxPatternCount) return;
  // Launching takes the track out of the arrangement, like playing a clip in a session.
  if (sequencer.SongMode())
  {
    sequencer.SetSongMode(false);
    ShowHud("SESSION", "LOOP MODE");
  }
  const bool creating = pattern == count;
  if (!sequencer.QueuePattern(track, pattern)) return;
  if (creating) MarkDirty();
  SelectTrack(track);
  ShowHud("T" + std::to_string(track + 1) + (creating ? " NEW" : sequencer.Playing() ? " NEXT" : ""), PatternLabel(pattern));
}

void Controller::SessionAdjust(int delta)
{
  const int last = static_cast<int>(synth::kSequencerMaxPatternCount) - 1;
  state_.sessionPattern = static_cast<std::size_t>(std::clamp(static_cast<int>(state_.sessionPattern) + delta, 0, last));
  // Keep the cursor row on screen.
  if (state_.sessionPattern < state_.sessionScroll) state_.sessionScroll = state_.sessionPattern;
  if (state_.sessionPattern >= state_.sessionScroll + kRows) state_.sessionScroll = state_.sessionPattern - (kRows - 1);
}

void Controller::SessionLaunchRow()
{
  auto& sequencer = host_.Sequencer();
  if (sequencer.SongMode()) sequencer.SetSongMode(false);
  std::size_t launched = 0;
  for (std::size_t track = 0; track < kTrackCount; ++track)
    if (state_.sessionPattern < sequencer.PatternCount(track) && sequencer.QueuePattern(track, state_.sessionPattern)) ++launched;
  ShowHud(sequencer.Playing() ? "NEXT ROW" : "ROW", PatternLabel(state_.sessionPattern) + "  " + std::to_string(launched) + "/4 TRACKS");
}

void Controller::SessionCapture()
{
  // What every track plays right now (or has queued) becomes the next SONG row.
  auto& sequencer = host_.Sequencer();
  const auto ui = sequencer.BuildUiState(state_.track);
  synth::SongRow row{};
  for (std::size_t track = 0; track < kTrackCount; ++track)
  {
    const auto& summary = ui.tracks[track];
    const std::size_t pattern = summary.queuedPattern < summary.patternCount ? summary.queuedPattern : summary.activePattern;
    row.patterns[track] = static_cast<std::int8_t>(pattern);
    // The row lasts as long as its longest pattern (a bar is 16 steps).
    const std::size_t steps = sequencer.PatternStepCount(track, pattern);
    row.repeats = std::max(row.repeats, static_cast<std::uint8_t>(std::min<std::size_t>((steps + synth::kSongBarSteps - 1) / synth::kSongBarSteps, synth::kSongMaxRepeats)));
  }
  const std::size_t at = sequencer.SongLength();
  if (!sequencer.InsertSongRow(at, row))
  {
    ShowHud("SONG", "FULL", 1.0f);
    return;
  }
  MarkDirty();
  ShowHud("CAPTURED", "SONG ROW " + std::to_string(at + 1));
}

// ---------------------------------------------------------------------------------------------
// MIX

void Controller::MixGrid(std::size_t index)
{
  const std::size_t row = index / kGridColumns;
  const std::size_t track = index % kGridColumns;
  auto& sequencer = host_.Sequencer();
  switch (row)
  {
    case 0:
      state_.mixFocus = static_cast<std::uint8_t>(track);
      SelectTrack(track);
      break;
    case 1:
      ToggleMute(track);
      break;
    case 2:
      host_.SetTrackSoloed(track, !host_.TrackSoloed(track));
      MarkDirty();
      break;
    case 3:
      sequencer.SetTrackEnabled(track, !sequencer.TrackEnabled(track));
      MarkDirty();
      break;
    default: break;
  }
}

void Controller::MixPageGrid(std::size_t index)
{
  if (index / kGridColumns == 0 && state_.mixFocus == index % kGridColumns)
  {
    state_.cellPress.stepOnRelease = true;
    return;
  }
  MixGrid(index);
}

void Controller::MixToggleLane()
{
  if (state_.mixFocus >= kTrackCount) return;
  state_.mixLane = state_.mixLane == kMixPan ? kMixLevel : kMixPan;
  const std::size_t track = state_.mixFocus;
  if (state_.mixLane == kMixPan) ShowPanHud(track);
  else ShowHud("T" + std::to_string(track + 1) + " LEVEL", std::to_string(host_.TrackLevel(track)) + "%", static_cast<float>(host_.TrackLevel(track)) / 100.0f);
}

void Controller::ShowPanHud(std::size_t track)
{
  const int pan = host_.TrackPan(track);
  ShowHud("T" + std::to_string(track + 1) + " PAN", PanText(pan),
          static_cast<float>(pan - kPanLeft) / static_cast<float>(kPanRight - kPanLeft), true);
}

void Controller::MixAdjust(int delta, bool coarse)
{
  const int step = delta * (coarse ? 10 : 1);
  if (state_.mixFocus >= kTrackCount)
  {
    (void)SetBoardVolume(static_cast<int>(host_.MasterVolume()) + step);
    return;
  }
  const std::size_t track = state_.mixFocus;
  if (state_.mixLane == kMixPan)
  {
    // FN: a quarter of the way at a time (centre, half, hard).
    const int panStep = delta * (coarse ? 16 : 1);
    host_.SetTrackPan(track, std::clamp(host_.TrackPan(track) + panStep, kPanLeft, kPanRight));
    ShowPanHud(track);
    MarkDirty();
    return;
  }
  host_.SetTrackLevel(track, static_cast<std::uint8_t>(std::clamp(static_cast<int>(host_.TrackLevel(track)) + step, 0, 100)));
  MarkDirty();
}

void Controller::MixEnter()
{
  state_.mixFocus = state_.mixFocus >= kTrackCount ? static_cast<std::uint8_t>(state_.track) : static_cast<std::uint8_t>(kTrackCount);
}

void Controller::MixReset()
{
  if (state_.mixFocus >= kTrackCount) return;
  const std::size_t track = state_.mixFocus;
  if (state_.mixLane == kMixPan)
  {
    host_.SetTrackPan(track, kPanCenter);
    ShowPanHud(track);
  }
  else
  {
    host_.SetTrackLevel(track, 100);
    ShowHud("T" + std::to_string(track + 1) + " LEVEL", "100%", 1.0f);
  }
  MarkDirty();
}

// ---------------------------------------------------------------------------------------------
// SENDS: GRID rows are the track effects (filter, chorus, delay send, reverb send), columns the
// tracks. The values are the "fx.*" parameters of each track's engine.

void Controller::SetSendValue(std::size_t track, const char* id, int value)
{
  synth::ISynthEngine* engine = host_.Engine(track);
  if (engine != nullptr && engine->SetParameterValue(id, value)) MarkDirty();
}

void Controller::SendsGrid(std::size_t index)
{
  if (index >= kGridCount) return;
  const std::size_t track = index % kGridColumns;
  // A second press on a focused chorus cell steps its mode, like a switch on an INSTR page.
  if (state_.sendsFocus == index && index / kGridColumns == 1)
  {
    state_.cellPress.stepOnRelease = true;
    return;
  }
  state_.sendsFocus = static_cast<std::uint8_t>(index);
  SelectTrack(track);
}

void Controller::SendsAdjust(int delta, bool coarse)
{
  const std::size_t track = state_.sendsFocus % kGridColumns;
  const char* id = kSendIds[state_.sendsFocus / kGridColumns];
  synth::ISynthEngine* engine = host_.Engine(track);
  synth::SynthParameterInfo info;
  if (engine == nullptr || !engine->GetParameterInfo(id, info)) return;
  const int scale = coarse && info.kind == synth::SynthParameterKind::Continuous ? 10 : 1;
  if (engine->AdjustParameterValue(id, delta * scale)) MarkDirty();
}

void Controller::SendsEnter()
{
  // ENTER steps the chorus mode and switches a filter or send off and back on.
  const std::size_t track = state_.sendsFocus % kGridColumns;
  const std::size_t row = state_.sendsFocus / kGridColumns;
  const char* id = kSendIds[row];
  synth::ISynthEngine* engine = host_.Engine(track);
  synth::SynthParameterInfo info;
  if (engine == nullptr || !engine->GetParameterInfo(id, info)) return;
  if (info.kind == synth::SynthParameterKind::Choice)
  {
    SetSendValue(track, id, info.value >= info.maxValue ? info.minValue : info.value + 1);
    return;
  }
  // The memory holds value + 1; 0 means nothing was switched off yet.
  auto& memory = state_.sendsMemory[state_.sendsFocus];
  if (info.value != info.defaultValue)
  {
    memory = static_cast<std::uint8_t>(info.value + 1);
    SetSendValue(track, id, info.defaultValue);
  }
  else if (memory != 0) SetSendValue(track, id, memory - 1);
}

void Controller::SendsReset()
{
  const std::size_t track = state_.sendsFocus % kGridColumns;
  const char* id = kSendIds[state_.sendsFocus / kGridColumns];
  synth::ISynthEngine* engine = host_.Engine(track);
  synth::SynthParameterInfo info;
  if (engine == nullptr || !engine->GetParameterInfo(id, info)) return;
  SetSendValue(track, id, info.defaultValue);
  ShowToast("T" + std::to_string(track + 1) + " " + kSendTags[state_.sendsFocus / kGridColumns] + " DEFAULT");
}

// ---------------------------------------------------------------------------------------------
// FX: the master bus. GRID rows: delay, reverb, master; values are project settings.

void Controller::FxGrid(std::size_t index)
{
  if (index < synth::fx::kMasterParamCount) state_.fxFocus = static_cast<std::uint8_t>(index);
}

void Controller::FxAdjust(int delta, bool coarse)
{
  const std::size_t param = state_.fxFocus;
  if (param >= synth::fx::kMasterParamCount) return;
  const auto& info = synth::fx::kMasterParams[param];
  const int scale = coarse && info.maxValue - info.minValue >= 40 ? 10 : 1;
  const int value = std::clamp(host_.MasterFx(param) + delta * scale, info.minValue, info.maxValue);
  if (value == host_.MasterFx(param)) return;
  host_.SetMasterFx(param, value);
  MarkDirty();
}

void Controller::FxEnter()
{
  // The delay time is a list of note divisions; ENTER walks it.
  if (state_.fxFocus != static_cast<std::uint8_t>(synth::fx::MasterParam::DelayTime)) return;
  const auto& info = synth::fx::kMasterParams[state_.fxFocus];
  const int value = host_.MasterFx(state_.fxFocus);
  host_.SetMasterFx(state_.fxFocus, value >= info.maxValue ? info.minValue : value + 1);
  MarkDirty();
}

void Controller::FxReset()
{
  if (state_.fxFocus >= synth::fx::kMasterParamCount) return;
  host_.SetMasterFx(state_.fxFocus, synth::fx::kMasterParams[state_.fxFocus].defaultValue);
  MarkDirty();
  ShowToast(std::string(synth::fx::kMasterParams[state_.fxFocus].label) + " DEFAULT");
}

// ---------------------------------------------------------------------------------------------
// Fn functions

bool Controller::SongPage() const
{
  return state_.scene == Scene::Tape && CurrentPage() == kTapeSong;
}

void Controller::Copy()
{
  if (SongPage())
  {
    auto& sequencer = host_.Sequencer();
    if (state_.songRow >= sequencer.SongLength()) return;
    state_.songClipboard = sequencer.SongRowAt(state_.songRow);
    state_.songClipboardValid = true;
    ShowToast("COPIED ROW " + std::to_string(state_.songRow + 1));
    return;
  }
  if (state_.scene != Scene::Sequence)
  {
    ShowToast("COPY WORKS IN SEQ AND TAPE");
    return;
  }
  const auto ui = host_.Sequencer().BuildUiState(state_.track);
  // Where it comes from: PASTE on any track takes it from there.
  state_.clipboardTrack = state_.track;
  state_.clipboardPattern = ui.tracks[state_.track].activePattern;
  state_.clipboardValid = true;
  if (CurrentPage() == 0 && ui.hasHeldSteps)
  {
    state_.clipboardIsPattern = false;
    state_.clipboardStep = ui.primaryHeldStep;
    ShowToast("COPIED " + TrackPatternLabel(state_.track, state_.clipboardPattern) + " STEP " + std::to_string(ui.primaryHeldStep + 1));
    return;
  }
  state_.clipboardIsPattern = true;
  ShowToast("COPIED " + TrackPatternLabel(state_.track, state_.clipboardPattern));
}

bool Controller::ClipboardUsable() const
{
  return state_.clipboardValid && state_.clipboardTrack < kTrackCount &&
         state_.clipboardPattern < host_.Sequencer().PatternCount(state_.clipboardTrack) &&
         (state_.clipboardIsPattern || state_.clipboardStep < synth::kSequencerMaxSteps);
}

std::string Controller::ClipboardLabel() const
{
  if (state_.clipboardIsPattern) return TrackPatternLabel(state_.clipboardTrack, state_.clipboardPattern);
  return "T" + std::to_string(state_.clipboardTrack + 1) + " S" + std::to_string(state_.clipboardStep + 1);
}

void Controller::Paste()
{
  if (SongPage())
  {
    auto& sequencer = host_.Sequencer();
    if (!state_.songClipboardValid) return;
    // Paste inserts the copied row after the cursor.
    const std::size_t at = std::min(state_.songRow + 1, sequencer.SongLength());
    if (sequencer.InsertSongRow(at, state_.songClipboard))
    {
      state_.songRow = at;
      SongArrow(0, 0);
      MarkDirty();
      ShowToast("PASTED ROW " + std::to_string(at + 1), ToastKind::Ok);
    }
    else SongRowRefused();
    return;
  }
  if (state_.scene != Scene::Sequence || !ClipboardUsable())
  {
    ShowToast("NOTHING TO PASTE");
    return;
  }
  auto& sequencer = host_.Sequencer();
  const auto ui = sequencer.BuildUiState(state_.track);
  const std::size_t pattern = ui.tracks[state_.track].activePattern;
  const std::size_t fromTrack = state_.clipboardTrack;
  const std::size_t fromPattern = state_.clipboardPattern;
  const std::string here = TrackPatternLabel(state_.track, pattern);
  if (!state_.clipboardIsPattern)
  {
    if (CurrentPage() != 0 || !ui.hasHeldSteps)
    {
      ShowToast("SELECT STEPS TO PASTE");
      return;
    }
    // A drum track sounds only its kit's pads, a chop its slices: the other notes stay out (and are
    // counted).
    std::array<std::uint8_t, synth::kChopSliceCount> keep{};
    std::string kept;
    const std::size_t keepCount = PasteKeeps(keep, kept);
    const auto report = sequencer.PasteStep(fromTrack, fromPattern, state_.clipboardStep, keepCount != 0 ? keep.data() : nullptr, keepCount);
    const std::string step = "STEP " + std::to_string(state_.clipboardStep + 1);
    if (report.noMemory)
    {
      ShowToast("MEMORY FULL - NOT PASTED", ToastKind::Error);
      return;
    }
    if (!report.pasted)
    {
      const std::string source = "T" + std::to_string(fromTrack + 1) + " " + step;
      if (report.leftOut > 0) ShowToast(source + " HAS NO " + kept, ToastKind::Error);
      else if (report.notes == 0) ShowToast(source + " IS EMPTY");
      else ShowToast("SELECT OTHER STEPS");  // only the copied step itself is selected
      return;
    }
    MarkDirty();
    if (report.leftOut > 0) ShowToast(step + " > " + here + " - " + std::to_string(report.leftOut) + " NOT " + kept);
    else ShowToast(TrackPatternLabel(fromTrack, fromPattern) + " " + step + " > " + here, ToastKind::Ok);
    return;
  }
  // The pattern onto itself: nothing to do (the menu's tile is unusable).
  if (fromTrack == state_.track && fromPattern == pattern) return;
  // A melody with none of the kit's drums is no paste for a drum track (nor one without slices for a
  // chop): said before anything is asked.
  std::array<std::uint8_t, synth::kChopSliceCount> keep{};
  std::string kept;
  const std::size_t keepCount = PasteKeeps(keep, kept);
  if (!sequencer.PastePatternPreview(fromTrack, fromPattern, pattern, keepCount != 0 ? keep.data() : nullptr, keepCount).pasted)
  {
    ShowToast(TrackPatternLabel(fromTrack, fromPattern) + " HAS NO " + kept, ToastKind::Error);
    return;
  }
  // Over notes: they would be gone, so it asks first (danger), about this source and this pattern.
  if (ui.patternHasEvents[pattern])
  {
    OpenConfirm(ConfirmPurpose::PastePattern, "PASTE " + TrackPatternLabel(fromTrack, fromPattern) + " TO " + here + "?",
                "NOTES IN " + here + " ARE REPLACED", true,
                std::to_string(fromTrack) + " " + std::to_string(fromPattern) + " " + std::to_string(state_.track) + " " +
                    std::to_string(pattern));
    return;
  }
  PastePatternNow(fromTrack, fromPattern, pattern);
}

void Controller::PastePatternNow(std::size_t fromTrack, std::size_t fromPattern, std::size_t pattern)
{
  // A drum track sounds only its kit's pads, a chop its slices: the other notes stay out (and are
  // counted).
  std::array<std::uint8_t, synth::kChopSliceCount> keep{};
  std::string kept;
  const std::size_t keepCount = PasteKeeps(keep, kept);
  const auto report = host_.Sequencer().PastePattern(fromTrack, fromPattern, pattern, keepCount != 0 ? keep.data() : nullptr, keepCount);
  const std::string from = TrackPatternLabel(fromTrack, fromPattern);
  const std::string to = TrackPatternLabel(state_.track, pattern);
  if (report.noMemory)
  {
    ShowToast("MEMORY FULL - NOT PASTED", ToastKind::Error);
    return;
  }
  if (!report.pasted)
  {
    ShowToast(report.leftOut > 0 ? from + " HAS NO " + kept : std::string("NOTHING TO PASTE"), ToastKind::Error);
    return;
  }
  MarkDirty();
  if (report.leftOut > 0) ShowToast(from + " > " + to + " - " + std::to_string(report.leftOut) + " NOT " + kept);
  else ShowToast(from + " > " + to, ToastKind::Ok);
}

std::size_t Controller::PasteKeeps(std::array<std::uint8_t, synth::kChopSliceCount>& notes, std::string& noun) const
{
  if (DrumTrack())
  {
    std::copy(kDrumNotes.begin(), kDrumNotes.end(), notes.begin());
    noun = "DRUMS";
    return kDrumNotes.size();
  }
  if (ChopTrack())
  {
    const std::size_t count = ChopSliceCount();
    for (std::size_t slice = 0; slice < count; ++slice) notes[slice] = static_cast<std::uint8_t>(synth::ChopSliceNote(slice));
    noun = "SLICES";
    return count;
  }
  noun.clear();
  return 0;
}

void Controller::Clear()
{
  if (SongPage())
  {
    auto& sequencer = host_.Sequencer();
    if (state_.songRow >= sequencer.SongLength()) return;
    if (sequencer.DeleteSongRow(state_.songRow))
    {
      MarkDirty();
      ShowToast("ROW " + std::to_string(state_.songRow + 1) + " DELETED");
      state_.songRow = std::min(state_.songRow, sequencer.SongLength());
      SongArrow(0, 0);
    }
    return;
  }
  if (state_.scene != Scene::Sequence) return;
  auto& sequencer = host_.Sequencer();
  const auto ui = sequencer.BuildUiState(state_.track);
  if (CurrentPage() == 0 && ui.hasHeldSteps)
  {
    sequencer.ClearHeldStepEvents();
    MarkDirty();
    ShowToast("STEPS CLEARED");
    return;
  }
  const auto& track = ui.tracks[state_.track];
  const std::size_t pattern = track.activePattern;
  // Notes in it: they go, the pattern stays.
  if (ui.patternHasEvents[pattern])
  {
    OpenConfirm(ConfirmPurpose::ClearPattern, "CLEAR " + PatternLabel(pattern) + "?", "ALL NOTES IN THIS PATTERN", true,
                std::to_string(pattern));
    return;
  }
  // None (cleared before, or never written): the pattern itself goes, but a track keeps one.
  if (track.patternCount <= 1)
  {
    ShowToast("ONLY PATTERN");
    return;
  }
  // The consequence that matters most: song rows on it fall silent, else the later ones renumber.
  bool inSong = false;
  for (std::size_t row = 0; row < sequencer.SongLength(); ++row)
    inSong = inSong || sequencer.SongRowAt(row).patterns[state_.track] == static_cast<std::int8_t>(pattern);
  std::string detail = "THE EMPTY PATTERN IS REMOVED";
  if (inSong) detail = "SONG ROWS ON IT BECOME --";
  else if (pattern + 2 == track.patternCount) detail = PatternLabel(pattern + 1) + " BECOMES " + PatternLabel(pattern);
  else if (pattern + 1 < track.patternCount)
    detail = PatternLabel(pattern + 1) + "-" + PatternLabel(track.patternCount - 1) + " BECOME " + PatternLabel(pattern) + "-" +
             PatternLabel(track.patternCount - 2);
  OpenConfirm(ConfirmPurpose::DeletePattern, "DELETE " + PatternLabel(pattern) + "?", detail, true, std::to_string(pattern));
}

void Controller::DeleteEmptyPattern(std::size_t pattern)
{
  auto& sequencer = host_.Sequencer();
  const auto ui = sequencer.BuildUiState(state_.track);
  const auto& track = ui.tracks[state_.track];
  if (pattern >= track.patternCount) return;
  // Notes went in while it asked (live recording): it is kept.
  if (ui.patternHasEvents[pattern])
  {
    ShowToast(PatternLabel(pattern) + " HAS NOTES - KEPT", ToastKind::Error);
    return;
  }
  if (track.patternCount <= 1)
  {
    ShowToast("ONLY PATTERN");
    return;
  }
  if (!sequencer.DeletePattern(pattern)) return;
  MarkDirty();
  // A copied pattern (or step) of this track follows its pattern's number, or goes with it.
  if (state_.clipboardValid && state_.clipboardTrack == state_.track)
  {
    if (state_.clipboardPattern == pattern) state_.clipboardValid = false;
    else if (state_.clipboardPattern > pattern) --state_.clipboardPattern;
  }
  // A copied song row follows too, as the song's own rows do: silent on this track where it named the
  // deleted pattern, the later ones a number down (it would paste the wrong patterns, or none at all).
  if (state_.songClipboardValid)
  {
    std::int8_t& copied = state_.songClipboard.patterns[state_.track];
    if (copied == static_cast<std::int8_t>(pattern)) copied = -1;
    else if (copied > static_cast<std::int8_t>(pattern)) --copied;
  }
  // What went in the footer, where the track is now as a pattern switch says it.
  ShowToast(PatternLabel(pattern) + " DELETED");
  const std::size_t count = sequencer.PatternCount(state_.track);
  const std::size_t now = sequencer.ActivePattern(state_.track);
  ShowHud("PATTERN " + std::to_string(now + 1) + "/" + std::to_string(count), PatternLabel(now),
          count > 1 ? static_cast<float>(now) / static_cast<float>(count - 1) : -1.0f);
}

void Controller::Quantize()
{
  if (state_.scene != Scene::Sequence) return;
  auto& sequencer = host_.Sequencer();
  const auto ui = sequencer.BuildUiState(state_.track);
  if (CurrentPage() == 0 && ui.hasHeldSteps) sequencer.QuantizeHeldSteps();
  else sequencer.QuantizeActivePattern();
  MarkDirty();
  ShowToast("QUANTIZED");
}

void Controller::Duplicate()
{
  auto& sequencer = host_.Sequencer();
  if (SongPage())
  {
    if (state_.songRow >= sequencer.SongLength()) return;
    if (sequencer.InsertSongRow(state_.songRow + 1, sequencer.SongRowAt(state_.songRow)))
    {
      ++state_.songRow;
      SongArrow(0, 0);
      MarkDirty();
      ShowToast("ROW DUPLICATED", ToastKind::Ok);
    }
    else SongRowRefused();
    return;
  }
  const auto ui = sequencer.BuildUiState(state_.track);
  const auto& track = ui.tracks[state_.track];
  if (track.patternCount >= synth::kSequencerMaxPatternCount)
  {
    ShowToast("16 PATTERNS MAX", ToastKind::Error);
    return;
  }
  if (sequencer.CopyPattern(track.activePattern, track.patternCount))
  {
    MarkDirty();
    ShowToast("DUPLICATED TO " + PatternLabel(track.patternCount), ToastKind::Ok);
  }
}

void Controller::TapTempo()
{
  const std::uint32_t now = state_.now;
  if (state_.tapCount > 0 && now - state_.taps[(state_.tapCount - 1) % state_.taps.size()] > 2000) state_.tapCount = 0;
  state_.taps[state_.tapCount % state_.taps.size()] = now;
  ++state_.tapCount;
  if (state_.tapCount < 2)
  {
    ShowToast("TAP");
    return;
  }
  const std::size_t samples = std::min(state_.tapCount, state_.taps.size());
  const std::uint32_t first = state_.taps[(state_.tapCount - samples) % state_.taps.size()];
  const std::uint32_t interval = (now - first) / static_cast<std::uint32_t>(samples - 1);
  if (interval == 0) return;
  const int bpm = std::clamp(static_cast<int>((60000 + interval / 2) / interval), 30, 300);
  host_.Sequencer().SetTempo(static_cast<std::uint16_t>(bpm));
  MarkDirty();
  ShowHud("TAP TEMPO", std::to_string(bpm), static_cast<float>(bpm - 30) / 270.0f);
}

void Controller::QuickSave()
{
  SaveProject(false);
}

void Controller::ToggleMute(std::size_t track, bool announce)
{
  if (track >= kTrackCount) return;
  const bool muted = !host_.TrackMuted(track);
  host_.SetTrackMuted(track, muted);
  MarkDirty();
  if (announce) ShowHud("T" + std::to_string(track + 1), muted ? "MUTED" : "ON");
}

// What FN does besides the menu: the combinations with the keys around it.
std::vector<Controller::FnEntry> Controller::FnEntries() const
{
  return {
      {"GRID", "MENU", true},
      {"6/Y", "BPM+-", true},
      {"7/U", "VOL+-", true},
      {"8/I", "OCT+-", true},
      {"+-", state_.scene == Scene::Sequence && CurrentPage() == 0 && !host_.Sequencer().HasHeldSteps() ? "PATTERN"
                 : SongPage() ? "COLUMNS" : "BIG STEP", true},
      {"CTRL", "PREV PAGE", PageCount(state_.scene) > 1},
      {"TAB", "PREV TRK", true},
      {"ESC", "STOP", true},
      {"PLAY", "REC", true},
  };
}

// ---------------------------------------------------------------------------------------------
// FN menu: what the current screen can do. Rows 0-2 belong to the page, row 3 is the same on every
// screen. An item with a key also runs on FN + that key.

void Controller::OpenMenu()
{
  Modal modal;
  modal.kind = ModalKind::Menu;
  modal.title = "MENU";
  OpenModal(std::move(modal));
}

MenuItems Controller::Menu() const
{
  MenuItems menu{};
  auto put = [&](std::size_t index, MenuAction action, const char* label, std::string detail, const char* key = nullptr, bool available = true, bool on = false) {
    menu[index] = MenuItem{action, label, std::move(detail), key, available, on};
  };
  const auto& sequencer = host_.Sequencer();
  const auto ui = sequencer.BuildUiState(state_.track);
  const std::size_t page = CurrentPage();

  switch (state_.scene)
  {
    case Scene::Instrument:
    {
      // The sound of this track: presets, the engine, and the focused value back to default.
      put(0, MenuAction::Presets, "PRESETS", "BROWSE");
      put(1, MenuAction::SavePreset, "SAVE", "PRESET");
      put(2, MenuAction::SavePresetAs, "SAVE AS", "PRESET");
      put(3, MenuAction::Engine, "ENGINE", std::string(EngineShortName(ActiveKind())));
      const InstrumentPage* instrumentPage = CurrentInstrumentPage();
      const Slot& slot = instrumentPage->slots[InstrumentFocus()];
      const bool param = instrumentPage->graphic != PageGraphic::Voice && slot.IsParameter();
      put(4, MenuAction::Default, "RESET", param ? slot.label : "", "OK", param);
      if (ActiveKind() == synth::SynthEngineKind::Sampler)
      {
        put(8, MenuAction::SampleFiles, "SAMPLES", "FILES");
        put(9, MenuAction::SampleRecord, "RECORD", "SAMPLE");
        put(10, MenuAction::SamplePreview, "PREVIEW", "SAMPLE");
      }
      if (ChopTrack())
      {
        put(8, MenuAction::SampleFiles, "SAMPLES", "FILES");
        put(9, MenuAction::ChopEven, "EVEN", "INTO " + std::to_string(ChopSliceCount()));
        put(10, MenuAction::SampleRecord, "RECORD", "SAMPLE");
      }
      // A SoundFont track's file (VOICE's FONT): the .sf2 whose patches are its presets.
      if (const auto* font = synth::SoundFontSynthEngine::From(ActiveEngine()))
        put(8, MenuAction::SoundFont, "FONT", font->HasFont() ? synth::SoundFontLabel(font->FontFileName()) : std::string("NONE"));
      // A singer: who sings, the lyric's place; on LYRIC its last word out, or all of it.
      if (const synth::VocalSynthEngine* vocal = ActiveVocal())
      {
        put(8, MenuAction::VoicePack, "SINGER", vocal->BuiltinPack() ? std::string("BUILT-IN") : synth::VoicePackLabel(vocal->PackFileName()));
        const std::size_t lyric = vocal->LyricLength();
        put(9, MenuAction::LyricRestart, "RESTART", lyric == 0 ? std::string("EMPTY") : "AT " + std::to_string(LyricNext() + 1) + "/" + std::to_string(lyric),
            nullptr, lyric > 0);
        menu[9].refusal = "NO LYRIC";
        if (instrumentPage->graphic == PageGraphic::Lyric)
        {
          put(10, MenuAction::LyricDelete, "DELETE", lyric == 0 ? std::string("EMPTY") : vocal->WordName(vocal->LyricWord(lyric - 1)), nullptr, lyric > 0);
          put(11, MenuAction::LyricClear, "CLEAR", std::to_string(lyric) + " WORDS", nullptr, lyric > 0);
          menu[10].refusal = "NO LYRIC";
          menu[11].refusal = "NO LYRIC";
        }
      }
      break;
    }
    case Scene::Sequence:
    {
      // Copy / paste / clear / quantize work on the selected steps, or else the whole pattern.
      const bool steps = page == 0 && ui.hasHeldSteps;
      const std::string target = steps ? "STEPS" : "PATTERN";
      // PASTE names what it pastes (T1 P02, T1 S5), copied on this track or another; a pattern goes
      // over the current one, a step into the selected steps.
      const bool copied = ClipboardUsable();
      const bool samePattern = copied && state_.clipboardIsPattern && state_.clipboardTrack == state_.track &&
                               state_.clipboardPattern == ui.tracks[state_.track].activePattern;
      const bool pasteable = copied && (state_.clipboardIsPattern ? !samePattern : steps);
      put(0, MenuAction::Copy, "COPY", target, "C");
      put(1, MenuAction::Paste, "PASTE", copied ? ClipboardLabel() : target, "V", pasteable);
      menu[1].refusal = !copied ? "NOTHING TO PASTE" : samePattern ? "SAME PATTERN" : "SELECT STEPS TO PASTE";
      // A pattern without notes has nothing to clear: X deletes the pattern instead (not a track's only one).
      const auto& current = ui.tracks[state_.track];
      if (!steps && !ui.patternHasEvents[current.activePattern])
      {
        put(2, MenuAction::Clear, "DELETE", PatternLabel(current.activePattern), "X", current.patternCount > 1);
        menu[2].refusal = "ONLY PATTERN";
      }
      else put(2, MenuAction::Clear, "CLEAR", target, "X");
      put(3, MenuAction::Quantize, "QUANT", target, "Q");
      put(4, MenuAction::Duplicate, "DUP", "PATTERN", "D", ui.tracks[state_.track].patternCount < synth::kSequencerMaxPatternCount);
      put(5, MenuAction::View, "VIEW", PageTab(Scene::Sequence, 0), nullptr, true, View() == SeqView::Step);
      put(6, MenuAction::RecordPanel, "RECORD", "TAKES");
      // REC beside the RECORD panel (it left the shared row for PLAY; FN + PLAY arms it everywhere).
      put(7, MenuAction::Record, "REC", sequencer.RecordArmed() ? "ARMED" : "OFF", "PLAY", true, sequencer.RecordArmed());
      // The pages of a long pattern, and how long it is.
      const std::string pages = std::to_string(ui.viewPage + 1) + "/" + std::to_string(ui.viewPageCount);
      const std::string length = std::to_string(ui.tracks[state_.track].stepCount);
      put(8, MenuAction::PagePrev, "PAGE -", pages, nullptr, page == 0 && ui.viewPageCount > 1);
      put(9, MenuAction::PageNext, "PAGE +", pages, nullptr, page == 0 && ui.viewPageCount > 1);
      put(10, MenuAction::LengthDown, "LEN -", length, nullptr, ui.tracks[state_.track].stepCount > 1);
      put(11, MenuAction::LengthUp, "LEN +", length, nullptr, ui.tracks[state_.track].stepCount < synth::kSequencerMaxSteps);
      break;
    }
    case Scene::Tape:
      if (page == kTapeSession)
      {
        put(0, MenuAction::LaunchRow, "LAUNCH", "ROW " + std::to_string(state_.sessionPattern + 1));
        put(1, MenuAction::Capture, "ADD", "TO SONG", "OK");
      }
      else if (page == kTapeSong)
      {
        const bool row = state_.songRow < ui.songLength;
        const std::string target = "ROW " + std::to_string(state_.songRow + 1);
        put(0, MenuAction::Copy, "COPY", target, "C", row);
        put(1, MenuAction::Paste, "PASTE", "AFTER", "V", state_.songClipboardValid);
        put(2, MenuAction::Clear, "DELETE", target, "X", row);
        put(3, MenuAction::Duplicate, "DUP", target, "D", row);
        // SONG / LOOP is the shared row's PLAY, which FN + ENTER also switches here.
      }
      else if (page == kTapeMix)
      {
        bool muted = false;
        bool soloed = false;
        for (std::size_t track = 0; track < kTrackCount; ++track)
        {
          muted = muted || host_.TrackMuted(track);
          soloed = soloed || host_.TrackSoloed(track);
        }
        put(0, MenuAction::UnmuteAll, "UNMUTE", "ALL", nullptr, muted);
        put(1, MenuAction::UnsoloAll, "UNSOLO", "ALL", nullptr, soloed);
        // FN + ENTER: the focused track's level (100 %) or pan (the centre).
        put(2, MenuAction::Default, "RESET", state_.mixLane == kMixPan ? "PAN" : "LEVEL", "OK", state_.mixFocus < kTrackCount);
      }
      else
      {
        put(0, MenuAction::Default, "RESET", page == kTapeSends ? kSendTags[state_.sendsFocus / kGridColumns] : "PARAM", "OK");
      }
      break;
    case Scene::Setup:
      if (page < kSetupKeys)
      {
        put(0, MenuAction::NewProject, "NEW", "PROJECT");
        put(1, MenuAction::LoadProject, "LOAD", "PROJECT");
        put(2, MenuAction::SaveProjectAs, "SAVE AS", "PROJECT");
        // FILES renames the project under the cursor, PROJECT the open one (a new one gets its first name).
        put(3, MenuAction::RenameProject, "RENAME", page == kSetupFiles ? "SELECTED" : "PROJECT", nullptr,
            page != kSetupFiles || !state_.projects.empty());
      }
      else if (const InstrumentPage* settings = SettingsPageShown())
      {
        const Slot& slot = settings->slots[SettingsFocus()];
        put(0, MenuAction::Default, "RESET", slot.IsParameter() ? slot.label : "", "OK", slot.IsParameter());
        if (page == kSetupLink)
        {
          const std::size_t members = host_.QueryLink().status.members;
          put(1, MenuAction::LeaveLink, "LEAVE", members > 1 ? std::to_string(members) + " LINKED" : "LINK", nullptr, members > 1);
          menu[1].refusal = "NOT LINKED";
        }
      }
      break;
  }

  // Row 3, the same everywhere: save the project, tap the tempo, what PLAY plays (SONG / LOOP, on =
  // SONG; FN + ENTER also switches it on SONG), and SETUP (from SETUP: back to the scene it was opened
  // from). REC is FN + PLAY on every screen and a tile on SEQ.
  put(12, MenuAction::Save, "SAVE", state_.dirty ? "UNSAVED" : "PROJECT", "S");
  put(13, MenuAction::TapTempo, "TAP", std::to_string(ui.bpm) + " BPM", "T");
  put(14, MenuAction::SongMode, "PLAY", PlaysSong() ? "SONG" : "LOOP", SongPage() ? "OK" : nullptr, true, PlaysSong());
  if (state_.scene == Scene::Setup)
  {
    const Scene back = IsMusicScene(state_.previousScene) ? state_.previousScene : Scene::Instrument;
    put(15, MenuAction::Setup, "BACK", kSceneNames[static_cast<std::size_t>(back)]);
  }
  else put(15, MenuAction::Setup, "SETUP", "GLOBAL");
  return menu;
}

void Controller::RunMenu(std::size_t index)
{
  if (index >= kGridCount) return;
  const MenuItem item = Menu()[index];
  if (item.action == MenuAction::None) return;
  if (!item.available)
  {
    ShowToast(item.refusal != nullptr ? std::string(item.refusal) : item.label + std::string(" NOT HERE"));
    return;
  }
  // The open menu closes first, so an item that opens a pop-up opens it over the screen.
  if (MenuOpen()) CloseModal();
  const std::uint32_t toastBefore = state_.toast.until;
  const std::uint32_t hudBefore = state_.hud.at;
  const Modal* modalBefore = TopModal();
  RunMenuAction(item);
  // Every item says what it did: one that showed nothing (and opened no pop-up) gets its own name and
  // new state in the footer, e.g. VIEW STEP.
  if (state_.toast.until == toastBefore && state_.hud.at == hudBefore && TopModal() == modalBefore)
  {
    const MenuItem now = Menu()[index];
    const MenuItem& shown = now.action == item.action ? now : item;
    ShowToast(shown.detail.empty() ? shown.label : shown.label + std::string(" ") + shown.detail);
  }
}

void Controller::RunMenuAction(const MenuItem& item)
{
  switch (item.action)
  {
    case MenuAction::Save: QuickSave(); break;
    case MenuAction::TapTempo: TapTempo(); break;
    case MenuAction::Record: ToggleRecord(); break;
    case MenuAction::Setup:
      if (state_.scene == Scene::Setup) Back();
      else GoToScene(Scene::Setup);
      break;
    case MenuAction::Presets: RunSlotAction(SlotAction::Preset); break;
    case MenuAction::SavePreset: RunSlotAction(SlotAction::SavePreset); break;
    case MenuAction::SavePresetAs: RunSlotAction(SlotAction::SavePresetAs); break;
    case MenuAction::Engine: RunSlotAction(SlotAction::Engine); break;
    case MenuAction::SampleFiles: RunSlotAction(SlotAction::SampleFile); break;
    case MenuAction::SampleRecord: RunSlotAction(SlotAction::SampleRecord); break;
    case MenuAction::SamplePreview: RunSlotAction(SlotAction::SamplePreview); break;
    case MenuAction::SoundFont: RunSlotAction(SlotAction::SoundFont); break;
    case MenuAction::ChopEven:
      OpenConfirm(ConfirmPurpose::ChopEven, "EVEN SLICES?", "THE SLICE POINTS ARE REPLACED", true);
      break;
    case MenuAction::VoicePack: RunSlotAction(SlotAction::VoicePack); break;
    case MenuAction::LyricRestart: RestartLyric(); break;
    case MenuAction::LyricDelete: DeleteLyricWord(); break;
    case MenuAction::LyricClear:
      OpenConfirm(ConfirmPurpose::LyricClear, "CLEAR LYRIC?", "ITS WORDS ARE TAKEN OUT", true);
      break;
    case MenuAction::Default:
    case MenuAction::Capture: FnEnter(); break;
    case MenuAction::SongMode: TogglePlayMode(); break;
    case MenuAction::Copy: Copy(); break;
    case MenuAction::Paste: Paste(); break;
    case MenuAction::Clear: Clear(); break;
    case MenuAction::Quantize: Quantize(); break;
    case MenuAction::Duplicate: Duplicate(); break;
    case MenuAction::View: ToggleSeqView(); break;
    case MenuAction::PagePrev: FlipStepPage(-1); break;
    case MenuAction::PageNext: FlipStepPage(1); break;
    case MenuAction::LengthDown: AdjustPatternLength(-1, true); break;
    case MenuAction::LengthUp: AdjustPatternLength(1, true); break;
    case MenuAction::RecordPanel:
      if (CurrentPage() != 0) SetPage(0);
      OpenRecord();
      break;
    case MenuAction::LaunchRow: SessionLaunchRow(); break;
    case MenuAction::UnmuteAll:
    case MenuAction::UnsoloAll:
      for (std::size_t track = 0; track < kTrackCount; ++track)
      {
        if (item.action == MenuAction::UnmuteAll) host_.SetTrackMuted(track, false);
        else host_.SetTrackSoloed(track, false);
      }
      MarkDirty();
      ShowHud("MIX", item.action == MenuAction::UnmuteAll ? "ALL UNMUTED" : "SOLO OFF");
      break;
    case MenuAction::NewProject:
      if (state_.dirty) OpenConfirm(ConfirmPurpose::NewProject, "NEW PROJECT?", "UNSAVED CHANGES WILL BE LOST", true);
      else NewProject();
      break;
    case MenuAction::LoadProject:
      GoToScene(Scene::Setup);
      SetPage(kSetupFiles);
      break;
    case MenuAction::SaveProjectAs: SaveProject(true); break;
    case MenuAction::RenameProject: RenameProject(); break;
    case MenuAction::LeaveLink:
      host_.LeaveLink();
      ShowToast("LEFT - LAY THEM ON AGAIN TO LINK");
      break;
    case MenuAction::None:
    default: break;
  }
}

}  // namespace groove
