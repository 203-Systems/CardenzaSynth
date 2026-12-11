#include "Library/Synth/Core/PagedSynthEngine.h"

#include <algorithm>
#include <cassert>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iomanip>
#include <sstream>

#include "Devices/DeviceAudio.h"
#include "Library/Synth/Audio/SynthAudioRuntime.h"
#include "Library/Synth/Audio/SynthFx.h"
#include "Library/Synth/Core/SynthStorage.h"
#include "OS/Framework/Midi/MidiPort.h"

namespace synth {

namespace {

constexpr std::size_t kMaxMidiMessagesPerFrame = 24;
constexpr std::size_t kMaxUserPresets = 32;
// Without PSRAM: reading one more user preset needs its values as a map for a moment (about 5 KB for
// a DX7) in internal RAM.
constexpr std::size_t kUserPresetHeapFloorBytes = 24 * 1024;
// With PSRAM: what reading a bank leaves there for patterns and samples.
constexpr std::size_t kUserPresetSlowReserveBytes = 128 * 1024;

bool IsUserPresetId(const std::string& id)
{
  return id.size() > 5 && id.size() <= 16 && id.compare(0, 5, "user.") == 0 &&
         std::all_of(id.begin() + 5, id.end(), [](unsigned char c) { return c >= '0' && c <= '9'; });
}

std::string PresetBankPath(const SynthDescriptor& descriptor)
{
  return storage::PresetDirectory(descriptor.displayName) + "/user.ccpreset";
}

bool ReadQuoted(std::istream& file, std::string& value, std::size_t limit)
{
  file >> std::ws;
  if (file.get() != '"') return false;
  value.clear();
  char character;
  while (file.get(character))
  {
    if (character == '"') return true;
    if (character == '\\' && !file.get(character)) return false;
    if (value.size() >= limit) return false;
    value.push_back(character);
  }
  return false;
}

int ClampToParameterRange(const SynthParameterInfo& parameter, int value)
{
  return std::clamp(value, parameter.minValue, parameter.maxValue);
}

std::string NormalizePresetName(std::string_view name)
{
  std::string normalized;
  normalized.reserve(name.size());

  bool lastWasSpace = true;
  for (char character : name)
  {
    if (std::isspace(static_cast<unsigned char>(character)) != 0)
    {
      if (!lastWasSpace)
      {
        normalized.push_back(' ');
        lastWasSpace = true;
      }
      continue;
    }

    normalized.push_back(character);
    lastWasSpace = false;
  }

  if (!normalized.empty() && normalized.back() == ' ')
  {
    normalized.pop_back();
  }

  return normalized;
}

// The folded names of the factory presets are sorted in one block; it leaves this much PSRAM.
constexpr std::size_t kFoldedNamesSlowReserveBytes = 128 * 1024;

std::string FoldAscii(std::string_view text)
{
  std::string folded;
  folded.reserve(text.size());
  for (char character : text)
  {
    folded.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(character))));
  }
  return folded;
}

}  // namespace

PagedSynthEngine::PagedSynthEngine(SynthDescriptor descriptor)
    : descriptor_(std::move(descriptor)) {}

PagedSynthEngine::~PagedSynthEngine() = default;

bool PagedSynthEngine::Init(const SynthEngineInit& init)
{
  (void)RefreshPresetCatalog();
  engineIndex_ = init.engineIndex;
  const std::string portName = init.portName.empty() ? "SynthTrack" + std::to_string(init.engineIndex + 1) : init.portName;
  port_ = std::make_unique<midi::MidiPort>(portName, init.portId, 128);
  if (!port_ || port_->Id() == midi::MIDI_PORT_INVALID)
  {
    port_.reset();
    engineIndex_ = static_cast<std::size_t>(-1);
    lastEvent_ = "port offline";
    audioBackendName_ = "none";
    audioConnected_ = false;
    audioHasNativeOutput_ = false;
    return false;
  }

  audio::EnsureEngine(engineIndex_, descriptor_.kind);
  device::SetSynthAudioRenderProvider({audio::kSampleRate, audio::RenderStereoFrames});
  SyncRuntimeState();
  audio::WarmUp();
  const device::SynthAudioPipelineBinding audioBinding = device::ConnectSynthAudioPipeline(init.engineIndex);
  audioBackendName_ = audioBinding.backendName;
  audioConnected_ = audioBinding.connected;
  audioHasNativeOutput_ = audioBinding.hasNativeOutput;
  lastEvent_ = audioBinding.connected ? "ready" : "ready (audio pending)";
  return true;
}

uint16_t PagedSynthEngine::PortId() const
{
  return port_ ? port_->Id() : static_cast<uint16_t>(midi::MIDI_PORT_INVALID);
}

void PagedSynthEngine::DispatchPendingMessages()
{
  if (!port_)
  {
    return;
  }

  midi::MidiPacket packet;
  std::size_t processed = 0;
  while (processed < kMaxMidiMessagesPerFrame && port_->Get(&packet))
  {
    ProcessMidi(packet);
    ++processed;
  }
}

const SynthDescriptor& PagedSynthEngine::Descriptor() const
{
  return descriptor_;
}

SynthParameterPage PagedSynthEngine::ListParameters(const SynthPageRequest& request) const
{
  SynthParameterPage page;
  page.totalCount = parameters_.size();
  if (request.offset >= parameters_.size() || request.limit == 0)
  {
    return page;
  }

  const std::size_t end = std::min(parameters_.size(), request.offset + request.limit);
  page.items.reserve(end - request.offset);
  for (std::size_t index = request.offset; index < end; ++index)
  {
    page.items.push_back(parameters_[index]);
  }
  return page;
}

SynthPresetPage PagedSynthEngine::ListPresets(const SynthPageRequest& request) const
{
  SynthPresetPage page;
  // Indexed factory catalog first, then registered presets and user presets.
  page.totalCount = factoryOrder_.size() + presets_.size();
  if (request.offset >= page.totalCount || request.limit == 0)
  {
    return page;
  }

  const std::size_t end = std::min(page.totalCount, request.offset + request.limit);
  page.items.reserve(end - request.offset);
  for (std::size_t index = request.offset; index < end; ++index)
  {
    if (index < factoryOrder_.size())
    {
      const std::size_t factory = factoryOrder_[index];
      page.items.push_back({std::string(FactoryPresetId(factory)), FactoryPresetDisplayName(factory), false, false});
    }
    else
    {
      page.items.push_back(presets_[index - factoryOrder_.size()].info);
    }
    page.items.back().active = (page.items.back().id == currentPresetId_);
  }
  return page;
}

bool PagedSynthEngine::GetParameterInfo(const std::string& parameterId, SynthParameterInfo& parameter) const
{
  const SynthParameterInfo* match = FindParameter(parameterId);
  if (match == nullptr)
  {
    return false;
  }

  parameter = *match;
  return true;
}

void PagedSynthEngine::ProcessMidi(const midi::MidiPacket& packet)
{
  switch (packet.status)
  {
    case midi::MidiStatus::NoteOn:
      if (packet.data[2] == 0)
      {
        if (activeNotes_ > 0)
        {
          --activeNotes_;
        }
        audio::NoteOff(engineIndex_, packet.data[1]);
        lastEvent_ = "note off " + std::to_string(packet.data[1]);
      }
      else
      {
        ++activeNotes_;
        audio::NoteOn(engineIndex_, packet.data[1], packet.data[2]);
        lastEvent_ = "note on " + std::to_string(packet.data[1]) + " vel " + std::to_string(packet.data[2]);
      }
      break;
    case midi::MidiStatus::NoteOff:
      if (activeNotes_ > 0)
      {
        --activeNotes_;
      }
      audio::NoteOff(engineIndex_, packet.data[1]);
      lastEvent_ = "note off " + std::to_string(packet.data[1]);
      break;
    case midi::MidiStatus::ControlChange:
      if (packet.data[1] == 120 || packet.data[1] == 123)
      {
        audio::AllNotesOff(engineIndex_);
        activeNotes_ = 0;
      }
      lastEvent_ = "cc " + std::to_string(packet.data[1]) + "=" + std::to_string(packet.data[2]);
      break;
    case midi::MidiStatus::ProgramChange:
      lastEvent_ = "program " + std::to_string(packet.data[1]);
      break;
    default:
      lastEvent_ = "midi 0x" + std::to_string(static_cast<int>(packet.data[0]));
      break;
  }
}

bool PagedSynthEngine::SetParameterValue(const std::string& parameterId, int value)
{
  SynthParameterInfo* parameter = FindParameterMutable(parameterId);
  if (parameter == nullptr)
  {
    return false;
  }

  parameter->value = ClampToParameterRange(*parameter, value);
  lastEvent_ = parameter->id + "=" + std::to_string(parameter->value);
  OnParameterChanged(*parameter);
  return true;
}

bool PagedSynthEngine::AdjustParameterValue(const std::string& parameterId, int delta)
{
  const SynthParameterInfo* parameter = FindParameter(parameterId);
  if (parameter == nullptr)
  {
    return false;
  }

  const int step = std::max(1, parameter->step);
  return SetParameterValue(parameterId, parameter->value + delta * step);
}

std::string PagedSynthEngine::DescribeParameterValue(const std::string& parameterId) const
{
  const SynthParameterInfo* parameter = FindParameter(parameterId);
  if (parameter == nullptr)
  {
    return "--";
  }

  return FormatParameterValue(*parameter);
}

bool PagedSynthEngine::LoadPreset(const std::string& presetId)
{
  const auto iterator = std::find_if(presets_.begin(), presets_.end(), [&](const PresetState& preset) {
    return preset.info.id == presetId;
  });
  const PresetState* stored = iterator == presets_.end() ? nullptr : &*iterator;
  const std::size_t factory = stored ? kNoFactoryPreset : FindFactoryPreset(presetId);
  if (!stored && factory == kNoFactoryPreset)
  {
    return false;
  }

  for (std::size_t index = 0; index < parameters_.size(); ++index)
  {
    SynthParameterInfo& parameter = parameters_[index];
    if (!PresetCarries(parameter)) continue;
    const PresetValue* value = stored ? FindPresetValue(*stored, index) : nullptr;
    parameter.value = value ? ClampToParameterRange(parameter, value->value) : FactoryParameterValue(stored ? stored->basePresetId : presetId, parameter);
  }

  currentPresetId_ = presetId;
  basePresetId_ = stored ? stored->basePresetId : presetId;
  currentPresetName_ = stored ? stored->info.name : FactoryPresetDisplayName(factory);
  lastEvent_ = "preset " + currentPresetName_;
  OnPresetLoaded(currentPresetId_);
  return true;
}

bool PagedSynthEngine::SavePreset(const std::string& presetId, const std::string& presetName)
{
  if ((!presetId.empty() && !IsUserPresetId(presetId)) || !storage::EnsureLayout())
  {
    return false;
  }
  // Refresh the shared bank before selecting an ID; other tracks can save the same engine kind.
  if (!ReadUserPresets()) return false;
  const std::string resolvedId = presetId.empty() ? NextUserPresetId() : presetId;
  auto iterator = std::find_if(presets_.begin(), presets_.end(), [&](const PresetState& preset) {
    return preset.info.id == resolvedId;
  });

  const std::size_t userCount = std::count_if(presets_.begin(), presets_.end(), [](const PresetState& p) { return p.info.writable; });
  if (iterator == presets_.end() && userCount >= kMaxUserPresets)
  {
    return false;
  }
  SynthEngineState saved = CaptureState();
  for (const auto& parameter : parameters_)
    if (!PresetCarries(parameter)) saved.values.erase(parameter.id);
  saved.presetId = resolvedId;
  saved.presetName = NormalizePresetName(presetName.empty() ? currentPresetName_ : presetName);
  if (!ValidState(saved))
  {
    return false;
  }

  const std::string path = PresetBankPath(descriptor_);
  const std::string temporary = path + ".tmp";
  const std::string backup = path + ".bak";
  std::ofstream file(temporary, std::ios::trunc | std::ios::binary);
  if (!file) return false;
  file << "CARDENZA_PRESETS 1 " << std::quoted(descriptor_.id) << '\n';
  const auto write = [&](const SynthEngineState& state) {
    file << std::quoted(state.presetId) << ' ' << std::quoted(state.presetName) << ' '
         << std::quoted(state.basePresetId) << ' ' << state.values.size() << '\n';
    for (const auto& value : state.values) file << std::quoted(value.first) << ' ' << value.second << '\n';
  };
  for (const PresetState& preset : presets_)
  {
    if (!preset.info.writable || preset.info.id == resolvedId) continue;
    file << std::quoted(preset.info.id) << ' ' << std::quoted(preset.info.name) << ' ' << std::quoted(preset.basePresetId) << ' '
         << preset.values.size() << '\n';
    for (const PresetValue& value : preset.values) file << std::quoted(parameters_[value.parameter].id) << ' ' << value.value << '\n';
  }
  write(saved);
  file.flush();
  const bool written = file.good();
  file.close();
  if (!written || file.fail()) { std::remove(temporary.c_str()); return false; }

  const bool exists = std::ifstream(path, std::ios::binary).good();
  if (exists)
  {
    std::remove(backup.c_str());
    if (std::rename(path.c_str(), backup.c_str()) != 0) { std::remove(temporary.c_str()); return false; }
  }
  if (std::rename(temporary.c_str(), path.c_str()) != 0)
  {
    if (exists) std::rename(backup.c_str(), path.c_str());
    std::remove(temporary.c_str());
    return false;
  }
  // A bank some entries of which were left out is kept as it was beside the new one (once: an older
  // copy is not written over), so nothing on the card is lost by saving.
  const std::string kept = path + ".old";
  if (exists && userBankPartial_ && !std::ifstream(kept, std::ios::binary).good() && std::rename(backup.c_str(), kept.c_str()) == 0)
    std::printf("presets: %s bank kept as it was in %s\n", descriptor_.id.c_str(), kept.c_str());
  else if (exists) std::remove(backup.c_str());
  (void)ReadUserPresets();
  currentPresetId_ = saved.presetId;
  currentPresetName_ = saved.presetName;
  lastEvent_ = "saved " + currentPresetName_;
  return true;
}

SynthEngineState PagedSynthEngine::CaptureState() const
{
  SynthEngineState state{basePresetId_, currentPresetId_, currentPresetName_, {}};
  for (const auto& parameter : parameters_) state.values.emplace(parameter.id, parameter.value);
  return state;
}

SynthEngineState PagedSynthEngine::CaptureChanges() const
{
  SynthEngineState state{basePresetId_, currentPresetId_, currentPresetName_, {}};
  for (const auto& parameter : parameters_)
    if (parameter.value != FactoryParameterValue(basePresetId_, parameter)) state.values.emplace(parameter.id, parameter.value);
  return state;
}

bool PagedSynthEngine::HasEdits() const
{
  // What LoadPreset(currentPresetId_) sets (the same lookup): a stored preset's values over its base,
  // or the factory preset's.
  const auto iterator = std::find_if(presets_.begin(), presets_.end(), [&](const PresetState& preset) {
    return preset.info.id == currentPresetId_;
  });
  const PresetState* stored = iterator == presets_.end() ? nullptr : &*iterator;
  for (std::size_t index = 0; index < parameters_.size(); ++index)
  {
    const SynthParameterInfo& parameter = parameters_[index];
    if (!PresetCarries(parameter)) continue;
    const PresetValue* value = stored ? FindPresetValue(*stored, index) : nullptr;
    const int loaded = value ? ClampToParameterRange(parameter, value->value)
                             : FactoryParameterValue(stored ? stored->basePresetId : currentPresetId_, parameter);
    if (parameter.value != loaded) return true;
  }
  return false;
}

bool PagedSynthEngine::ValidState(const SynthEngineState& state) const
{
  if (state.presetName.empty() || state.presetName.size() > 48 || state.presetId.size() > 64 ||
      state.values.size() > parameters_.size() ||
      std::any_of(state.presetName.begin(), state.presetName.end(), [](unsigned char c) { return c < 32 || c == 127; })) return false;
  const bool registeredBase = std::any_of(presets_.begin(), presets_.end(), [&](const PresetState& preset) {
    return !preset.info.writable && preset.info.id == state.basePresetId;
  });
  if ((!registeredBase && FindFactoryPreset(state.basePresetId) == kNoFactoryPreset) ||
      (state.presetId != state.basePresetId && !IsUserPresetId(state.presetId))) return false;
  for (const auto& entry : state.values)
  {
    const auto* parameter = FindParameter(entry.first);
    if (!parameter || entry.second < parameter->minValue || entry.second > parameter->maxValue) return false;
  }
  return true;
}

bool PagedSynthEngine::CanRestore(const SynthEngineState& state) const
{
  return ValidState(state);
}

bool PagedSynthEngine::RestoreState(const SynthEngineState& state)
{
  if (!ValidState(state)) return false;
  // States saved before a parameter existed take the base preset's value for it.
  for (auto& parameter : parameters_)
  {
    const auto value = state.values.find(parameter.id);
    parameter.value = value != state.values.end() ? value->second : FactoryParameterValue(state.basePresetId, parameter);
  }
  basePresetId_ = state.basePresetId;
  currentPresetId_ = state.presetId;
  currentPresetName_ = state.presetName;
  lastEvent_ = "restored " + currentPresetName_;
  SyncRuntimeState();
  return true;
}

bool PagedSynthEngine::HasBinding() const
{
  return port_ && port_->Id() != midi::MIDI_PORT_INVALID && engineIndex_ < kSynthTrackCount;
}

bool PagedSynthEngine::CanReplace(const ISynthEngine& previous) const
{
  return !port_ && !currentPresetId_.empty() && previous.HasBinding();
}

ISynthEngine::RuntimeBinding PagedSynthEngine::TakeBinding()
{
  RuntimeBinding binding{std::move(port_), engineIndex_, std::move(audioBackendName_), audioConnected_, audioHasNativeOutput_};
  engineIndex_ = static_cast<std::size_t>(-1);
  audioConnected_ = false;
  audioHasNativeOutput_ = false;
  return binding;
}

void PagedSynthEngine::ReplaceBinding(ISynthEngine& previous)
{
  assert(CanReplace(previous));
  RuntimeBinding binding = previous.TakeBinding();
  port_ = std::move(binding.port);
  engineIndex_ = binding.engineIndex;
  audioBackendName_ = std::move(binding.backendName);
  audioConnected_ = binding.connected;
  audioHasNativeOutput_ = binding.nativeOutput;
  // Discard stale queued notes from the previous project before the new patch is activated.
  midi::MidiPacket discarded;
  while (port_->Get(&discarded)) {}
  activeNotes_ = 0;
  SyncRuntimeState();
  audio::WarmUp();
}

bool PagedSynthEngine::ReadUserPresets()
{
  const std::string path = PresetBankPath(descriptor_);
  std::ifstream file(path, std::ios::binary | std::ios::ate);
  if (!file) { file.clear(); file.open(path + ".bak", std::ios::binary | std::ios::ate); }
  if (!file) return true; // No saved bank yet.
  if (file.tellg() < 0 || file.tellg() > 256 * 1024) return false;
  file.seekg(0);
  std::string magic, engineId;
  int version = 0;
  if (!(file >> std::setw(16) >> magic >> version) || !ReadQuoted(file, engineId, 16) ||
      magic != "CARDENZA_PRESETS" || version != 1 || engineId != descriptor_.id) return false;
  PresetStates loaded;
  bool partial = false;
  std::size_t dropped = 0;
  std::size_t skipped = 0;
  while (file >> std::ws && file.peek() != std::char_traits<char>::eof())
  {
    // A bank that does not fit is not read (and SavePreset, which rewrites the whole bank, refuses
    // rather than lose what it could not read). It is kept in PSRAM; without PSRAM in internal RAM,
    // where a plain allocation that fails ends the program.
    if (!memory::SlowRoom(0, kUserPresetSlowReserveBytes, kUserPresetHeapFloorBytes))
    {
      std::printf("presets: %s bank not read, no memory (%u internal, %u PSRAM free)\n", descriptor_.id.c_str(),
                  static_cast<unsigned>(memory::FastFree()), static_cast<unsigned>(memory::SlowFree()));
      return false;
    }
    SynthEngineState state;
    std::size_t count = 0;
    // A line that does not read ends the reading there; what came before stays.
    if (loaded.size() >= kMaxUserPresets || !ReadQuoted(file, state.presetId, 16) || !ReadQuoted(file, state.presetName, 48) ||
        !ReadQuoted(file, state.basePresetId, 64) || !(file >> count) || count > 1024)
    {
      partial = true;
      break;
    }
    bool readable = true;
    for (std::size_t i = 0; i < count && readable; ++i)
    {
      std::string id;
      int value;
      if (!ReadQuoted(file, id, 64) || !(file >> value))
      {
        readable = false;
        break;
      }
      // A parameter this build does not have is dropped, a value out of range clamped (a bank written
      // by a newer firmware).
      const auto* parameter = FindParameter(id);
      if (parameter == nullptr)
      {
        ++dropped;
        continue;
      }
      if (value < parameter->minValue || value > parameter->maxValue) ++dropped;
      state.values[id] = std::clamp(value, parameter->minValue, parameter->maxValue);
    }
    if (!readable)
    {
      partial = true;
      break;
    }
    // An entry that cannot be used (its base sound is gone, a bad name, a second one of an id) is
    // left out; the next one is read.
    if (!IsUserPresetId(state.presetId) || !ValidState(state) ||
        std::any_of(loaded.begin(), loaded.end(), [&](const PresetState& p) { return p.info.id == state.presetId; }))
    {
      partial = true;
      ++skipped;
      continue;
    }
    PresetState preset{{state.presetId, state.presetName, true, false}, {}, state.basePresetId};
    if (!CompactValues(state.values, preset.values)) return false;
    loaded.push_back(std::move(preset));
  }
  if (file.bad()) return false;
  if (partial || dropped != 0)
    std::printf("presets: %s bank: %u entries read, %u left out%s, %u values dropped or clamped\n", descriptor_.id.c_str(),
                static_cast<unsigned>(loaded.size()), static_cast<unsigned>(skipped), partial && skipped == 0 ? " (a line did not read)" : "",
                static_cast<unsigned>(dropped));
  userBankPartial_ = partial;
  presets_.erase(std::remove_if(presets_.begin(), presets_.end(), [](const PresetState& p) { return p.info.writable; }), presets_.end());
  for (auto& preset : loaded) presets_.push_back(std::move(preset));
  return true;
}

bool PagedSynthEngine::RefreshPresetCatalog()
{
  return ReadUserPresets();
}

std::string PagedSynthEngine::CurrentPresetId() const
{
  return currentPresetId_;
}

std::string PagedSynthEngine::CurrentPresetName() const
{
  return currentPresetName_;
}

std::string PagedSynthEngine::DebugState() const
{
  std::ostringstream stream;
  stream << descriptor_.displayName << " state: " << lastEvent_ << ", activeNotes=" << activeNotes_;
  stream << ", preset=" << currentPresetName_;
  stream << ", audio=" << audioBackendName_;
  if (!audioConnected_)
  {
    stream << ":offline";
  }
  else if (!audioHasNativeOutput_)
  {
    stream << ":logical";
  }
  return stream.str();
}

void PagedSynthEngine::ReserveParameters(std::size_t engineParameterCount)
{
  declaredParameters_ = engineParameterCount + kTrackFxParameterCount;
}

std::size_t PagedSynthEngine::ParameterIndex(const SynthParameterInfo& parameter) const
{
  for (std::size_t index = 0; index < parameters_.size(); ++index)
    if (&parameters_[index] == &parameter) return index;
  const auto found = std::find_if(parameters_.begin(), parameters_.end(), [&](const SynthParameterInfo& p) { return p.id == parameter.id; });
  return static_cast<std::size_t>(found - parameters_.begin());
}

bool PagedSynthEngine::CompactValues(const std::map<std::string, int>& values, PresetValues& compact) const
{
  compact.clear();
  compact.reserve(values.size());
  for (const auto& entry : values)
  {
    const SynthParameterInfo* parameter = FindParameter(entry.first);
    if (!parameter || entry.second < INT16_MIN || entry.second > INT16_MAX) return false;
    compact.push_back({static_cast<std::uint16_t>(ParameterIndex(*parameter)), static_cast<std::int16_t>(entry.second)});
  }
  std::sort(compact.begin(), compact.end(), [](const PresetValue& left, const PresetValue& right) { return left.parameter < right.parameter; });
  return true;
}

const PagedSynthEngine::PresetValue* PagedSynthEngine::FindPresetValue(const PresetState& preset, std::size_t parameterIndex)
{
  const auto found = std::lower_bound(preset.values.begin(), preset.values.end(), parameterIndex,
                                      [](const PresetValue& value, std::size_t index) { return value.parameter < index; });
  return found != preset.values.end() && found->parameter == parameterIndex ? &*found : nullptr;
}

void PagedSynthEngine::RegisterParameter(const SynthParameterInfo& parameter)
{
  SynthParameterInfo stored = parameter;
  stored.value = ClampToParameterRange(stored, stored.defaultValue);
  parameters_.push_back(std::move(stored));
}

void PagedSynthEngine::RegisterPreset(const std::string& presetId,
                                      const std::string& presetName,
                                      const std::map<std::string, int>& values,
                                      bool writable)
{
  PresetState preset;
  preset.info.id = presetId;
  preset.info.name = NormalizePresetName(presetName);
  preset.info.writable = writable;
  preset.basePresetId = presetId;
  // Factory presets name only parameters the engine registered before them (host tests check it; on
  // the device an unknown one is left out rather than ending the program).
  const bool known = CompactValues(values, preset.values);
#if !defined(ESP_PLATFORM)
  assert(known);
#endif
  (void)known;
  presets_.push_back(std::move(preset));
  std::stable_sort(presets_.begin(), presets_.end(), [](const PresetState& left, const PresetState& right) {
    const std::string leftName = FoldAscii(left.info.name);
    const std::string rightName = FoldAscii(right.info.name);
    if (leftName != rightName)
    {
      return leftName < rightName;
    }
    return left.info.id < right.info.id;
  });
}

void PagedSynthEngine::IndexFactoryPresets()
{
  const std::size_t count = std::min<std::size_t>(FactoryPresetCount(), UINT16_MAX);
  factoryOrder_.resize(count);
  for (std::size_t index = 0; index < count; ++index)
  {
    factoryOrder_[index] = static_cast<std::uint16_t>(index);
  }
  // Same order RegisterPreset keeps: folded display name, then ID. Each name is folded once, into one
  // block (PSRAM): a SoundFont has up to 4096 presets, and folding both names in every comparison made
  // some hundred thousand small allocations on the UI thread when a font was chosen. Without the room
  // for that block the names are folded as they are compared, as before.
  std::size_t nameBytes = 0;
  for (std::size_t index = 0; index < count; ++index) nameBytes += FactoryPresetDisplayName(index).size();
  if (count > 1 && memory::SlowRoom(nameBytes + (count + 1) * sizeof(std::uint32_t), kFoldedNamesSlowReserveBytes))
  {
    std::vector<char, memory::SlowAllocator<char>> names;
    std::vector<std::uint32_t, memory::SlowAllocator<std::uint32_t>> starts;
    names.reserve(nameBytes);
    starts.reserve(count + 1);
    for (std::size_t index = 0; index < count; ++index)
    {
      starts.push_back(static_cast<std::uint32_t>(names.size()));
      for (char character : FactoryPresetDisplayName(index))
        names.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(character))));
    }
    starts.push_back(static_cast<std::uint32_t>(names.size()));
    const auto folded = [&](std::uint16_t index) {
      return std::string_view(names.data() + starts[index], starts[index + 1u] - starts[index]);
    };
    std::sort(factoryOrder_.begin(), factoryOrder_.end(), [&](std::uint16_t left, std::uint16_t right) {
      const std::string_view leftName = folded(left);
      const std::string_view rightName = folded(right);
      if (leftName != rightName) return leftName < rightName;
      return FactoryPresetId(left) < FactoryPresetId(right);
    });
    return;
  }
  std::sort(factoryOrder_.begin(), factoryOrder_.end(), [&](std::uint16_t left, std::uint16_t right) {
    const std::string leftName = FoldAscii(FactoryPresetDisplayName(left));
    const std::string rightName = FoldAscii(FactoryPresetDisplayName(right));
    if (leftName != rightName)
    {
      return leftName < rightName;
    }
    return FactoryPresetId(left) < FactoryPresetId(right);
  });
}

std::size_t PagedSynthEngine::FactoryPresetCount() const
{
  return 0;
}

std::string_view PagedSynthEngine::FactoryPresetId(std::size_t) const
{
  return {};
}

std::string PagedSynthEngine::FactoryPresetName(std::size_t) const
{
  return {};
}

std::size_t PagedSynthEngine::FindFactoryPreset(const std::string& presetId) const
{
  for (std::size_t index = 0; index < factoryOrder_.size(); ++index)
  {
    if (FactoryPresetId(index) == presetId)
    {
      return index;
    }
  }
  return kNoFactoryPreset;
}

std::string PagedSynthEngine::FactoryPresetDisplayName(std::size_t index) const
{
  return NormalizePresetName(FactoryPresetName(index));
}

SynthParameterInfo* PagedSynthEngine::FindParameterMutable(const std::string& parameterId)
{
  auto iterator = std::find_if(parameters_.begin(), parameters_.end(), [&](const SynthParameterInfo& parameter) {
    return parameter.id == parameterId;
  });
  return iterator == parameters_.end() ? nullptr : &(*iterator);
}

const SynthParameterInfo* PagedSynthEngine::FindParameter(const std::string& parameterId) const
{
  auto iterator = std::find_if(parameters_.begin(), parameters_.end(), [&](const SynthParameterInfo& parameter) {
    return parameter.id == parameterId;
  });
  return iterator == parameters_.end() ? nullptr : &(*iterator);
}

void PagedSynthEngine::RegisterTrackFxParameters()
{
  RegisterParameter({"fx.drive", "Drive", "FX", SynthParameterKind::Continuous, 0, 127, 1, 0, 0});
  RegisterParameter({"fx.crush", "Crush", "FX", SynthParameterKind::Continuous, 0, 127, 1, 0, 0});
  RegisterParameter({"fx.filter", "Filter", "FX", SynthParameterKind::Continuous, 0, 127, 1, fx::kFilterCenter, fx::kFilterCenter});
  RegisterParameter({"fx.resonance", "Resonance", "FX", SynthParameterKind::Continuous, 0, 127, 1, fx::TrackParameterDefault("fx.resonance"),
                     fx::TrackParameterDefault("fx.resonance")});
  RegisterParameter({"fx.chorus", "Chorus", "FX", SynthParameterKind::Choice, 0, 3, 1, 0, 0});
  RegisterParameter({"fx.delay", "Delay Send", "FX", SynthParameterKind::Continuous, 0, 127, 1, 0, 0});
  RegisterParameter({"fx.reverb", "Reverb Send", "FX", SynthParameterKind::Continuous, 0, 127, 1, 0, 0});
#if !defined(ESP_PLATFORM)
  // The constructor stated exactly its parameters (host tests check the count).
  assert(parameters_.size() == declaredParameters_);
#endif
}

std::string PagedSynthEngine::FormatParameterValue(const SynthParameterInfo& parameter) const
{
  if (fx::IsTrackParameter(parameter.id))
  {
    if (parameter.id == "fx.chorus") return fx::kChorusModes[static_cast<std::size_t>(std::clamp(parameter.value, 0, 3))];
    if (parameter.id == "fx.filter")
    {
      // Approximate corner frequency: low-pass 80 Hz..20 kHz below the centre, high-pass 20 Hz..8 kHz above.
      const int distance = parameter.value - fx::kFilterCenter;
      if (distance == 0) return "OFF";
      const float hz = distance < 0 ? 80.0f * std::pow(250.0f, static_cast<float>(parameter.value) / 63.0f)
                                    : 20.0f * std::pow(400.0f, static_cast<float>(distance - 1) / 62.0f);
      char text[16];
      // Whole numbers only: the cell font has no decimal point.
      const char* type = distance < 0 ? "LP" : "HP";
      if (hz >= 10000.0f) std::snprintf(text, sizeof(text), "%s%dK", type, static_cast<int>(hz / 1000.0f));
      else if (hz >= 1000.0f) std::snprintf(text, sizeof(text), "%s%d", type, static_cast<int>(hz / 10.0f) * 10);
      else std::snprintf(text, sizeof(text), "%s%d", type, static_cast<int>(hz));
      return text;
    }
    if (parameter.id != "fx.resonance" && parameter.value == 0) return "OFF";
    return std::to_string(parameter.value);
  }
  if (parameter.kind == SynthParameterKind::Toggle)
  {
    return parameter.value == 0 ? "OFF" : "ON";
  }
  return std::to_string(parameter.value);
}

void PagedSynthEngine::OnParameterChanged(const SynthParameterInfo& parameter)
{
  if (engineIndex_ == static_cast<std::size_t>(-1))
  {
    return;
  }
  if (!ShouldSyncParameterToRuntime(parameter))
  {
    return;
  }

  audio::SetEngineParameter(engineIndex_, parameter.id, parameter.value);
}

void PagedSynthEngine::OnPresetLoaded(const std::string& presetId)
{
  (void)presetId;
  SyncRuntimeState();
}

void PagedSynthEngine::SyncRuntimeState()
{
  if (engineIndex_ == static_cast<std::size_t>(-1))
  {
    return;
  }

  audio::EnsureEngine(engineIndex_, descriptor_.kind);
  audio::SetEnginePreset(engineIndex_, basePresetId_);
  for (const SynthParameterInfo& parameter : parameters_)
  {
    if (!ShouldSyncParameterOnPresetLoad(parameter))
    {
      continue;
    }
    audio::SetEngineParameter(engineIndex_, parameter.id, parameter.value);
  }
  OnRuntimeSynced();
}

bool PagedSynthEngine::PresetCarries(const SynthParameterInfo& parameter) const
{
  (void)parameter;
  return true;
}

void PagedSynthEngine::OnRuntimeSynced() {}

bool PagedSynthEngine::ShouldSyncParameterToRuntime(const SynthParameterInfo& parameter) const
{
  (void)parameter;
  return true;
}

bool PagedSynthEngine::ShouldSyncParameterOnPresetLoad(const SynthParameterInfo& parameter) const
{
  return ShouldSyncParameterToRuntime(parameter) &&
         (descriptor_.kind == SynthEngineKind::Sampler || parameter.value != FactoryParameterValue(basePresetId_, parameter));
}

int PagedSynthEngine::FactoryParameterValue(const std::string& presetId, const SynthParameterInfo& parameter) const
{
  const auto preset = std::find_if(presets_.begin(), presets_.end(), [&](const PresetState& p) { return p.info.id == presetId; });
  if (preset != presets_.end())
  {
    if (const PresetValue* value = FindPresetValue(*preset, ParameterIndex(parameter))) return value->value;
  }
  return parameter.defaultValue;
}

std::string PagedSynthEngine::NextUserPresetId() const
{
  std::size_t index = 1;
  while (true)
  {
    const std::string candidate = "user." + std::to_string(index);
    const auto iterator = std::find_if(presets_.begin(), presets_.end(), [&](const PresetState& preset) {
      return preset.info.id == candidate;
    });
    if (iterator == presets_.end())
    {
      return candidate;
    }
    ++index;
  }
}

}  // namespace synth
