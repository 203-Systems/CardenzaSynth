// Mutation fuzzing of every file format the card hands the firmware: projects (.ccproj and the engine
// file .ccx, parsed, then loaded into the running groovebox and played), SoundFonts (.sf2: opened, every
// preset built and played), voice packs (.vocal: validated, and the ones that pass sung) and samples
// (.wav). Files on a card may be truncated, corrupt, hand-edited or hostile; none of it may crash the
// device. Run under the sanitizers (AddressSanitizer, UndefinedBehaviorSanitizer) to see what a release
// build would only show as a reboot.
//
// CardenzaFormatFuzzTests [--iterations N] [--seed S] [--only project|sf2|vocal|wav|app]
// Without arguments it is the quick deterministic pass ctest runs; longer runs take a seed.
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "Applications/Application.h"
#include "Applications/Synth/GrooveApp.h"
#include "Applications/Synth/Runtime/FirstRunDemo.h"
#include "Applications/Synth/Runtime/ProjectStorage.h"
#include "Applications/Synth/Runtime/Sampler/SamplerWav.h"
#include "Devices/CardenzaSim/SimulatorInput.h"
#include "Devices/Device.h"
#include "Library/Synth/Audio/SoundFont/Sf2File.h"
#include "Library/Synth/Audio/SoundFont/Sf2Program.h"
#include "Library/Synth/Audio/SoundFont/Sf2Source.h"
#include "Library/Synth/Audio/SoundFont/Sf2Track.h"
#include "Library/Synth/Core/Engines/Vocal/VocalBuiltinPack.h"
#include "Library/Synth/Core/Engines/Vocal/VocalPack.h"
#include "Library/Synth/Core/Engines/Vocal/VocalTrack.h"
#include "OS/System/System.h"
#include "tests/sf2_font_builder.h"

namespace fs = std::filesystem;
namespace sf2 = synth::audio::sf2;
using Bytes = std::vector<std::uint8_t>;

namespace {

std::mt19937 g_random;
std::uint32_t g_now = 10000;

std::uint32_t FakeClock() { return g_now; }
std::size_t Below(std::size_t limit) { return limit == 0 ? 0 : std::uniform_int_distribution<std::size_t>(0, limit - 1)(g_random); }
bool Chance(int percent) { return static_cast<int>(Below(100)) < percent; }

constexpr std::array<std::uint32_t, 14> kInteresting{
    0u, 1u, 2u, 0x7Fu, 0x80u, 0xFFu, 0x100u, 0x7FFFu, 0x8000u, 0xFFFFu, 0x10000u, 0x7FFFFFFFu, 0x80000000u, 0xFFFFFFFFu};

// Byte-level mutations: flips, interesting values (little endian, 1/2/4 bytes), cuts, copies, inserts.
void MutateBytes(Bytes& data, std::size_t protect = 0)
{
  const int count = 1 + static_cast<int>(Below(8));
  for (int round = 0; round < count; ++round)
  {
    if (data.size() <= protect)
    {
      data.push_back(static_cast<std::uint8_t>(Below(256)));
      continue;
    }
    const std::size_t at = protect + Below(data.size() - protect);
    switch (Below(9))
    {
      case 0: data[at] ^= static_cast<std::uint8_t>(1u << Below(8)); break;
      case 1: data[at] = static_cast<std::uint8_t>(Below(256)); break;
      case 2:
      case 3: {
        const std::uint32_t value = kInteresting[Below(kInteresting.size())] + (Chance(30) ? static_cast<std::uint32_t>(Below(5)) - 2u : 0u);
        const std::size_t width = std::size_t{1} << Below(3);
        for (std::size_t byte = 0; byte < width && at + byte < data.size(); ++byte) data[at + byte] = static_cast<std::uint8_t>(value >> (8 * byte));
        break;
      }
      case 4: data.resize(at); break;  // truncate
      case 5: {
        const std::size_t length = std::min<std::size_t>(Below(64) + 1, data.size() - at);
        data.erase(data.begin() + static_cast<std::ptrdiff_t>(at), data.begin() + static_cast<std::ptrdiff_t>(at + length));
        break;
      }
      case 6: {
        const std::size_t from = protect + Below(data.size() - protect);
        const std::size_t length = std::min<std::size_t>(Below(64) + 1, data.size() - from);
        Bytes copy(data.begin() + static_cast<std::ptrdiff_t>(from), data.begin() + static_cast<std::ptrdiff_t>(from + length));
        data.insert(data.begin() + static_cast<std::ptrdiff_t>(at), copy.begin(), copy.end());
        break;
      }
      case 7: {
        const std::size_t length = Below(16) + 1;
        for (std::size_t index = 0; index < length; ++index) data.insert(data.begin() + static_cast<std::ptrdiff_t>(at), static_cast<std::uint8_t>(Below(256)));
        break;
      }
      default: {
        const std::size_t from = protect + Below(data.size() - protect);
        const std::size_t length = std::min<std::size_t>(Below(32) + 1, std::min(data.size() - from, data.size() - at));
        std::memmove(data.data() + at, data.data() + from, length);
        break;
      }
    }
  }
}

// Text mutations for the line formats: lines dropped, doubled or swapped, numbers replaced by edge
// values, tokens made very long, separators broken; then a few byte mutations.
std::string MutateText(std::string text)
{
  std::vector<std::string> lines;
  for (std::size_t start = 0; start <= text.size();)
  {
    const std::size_t end = text.find('\n', start);
    lines.push_back(text.substr(start, end == std::string::npos ? std::string::npos : end - start));
    if (end == std::string::npos) break;
    start = end + 1;
  }
  static const std::array<const char*, 16> kNumbers{"-1", "0", "1", "7", "8", "9", "15", "16", "127", "128", "255", "256",
                                                    "65535", "2147483647", "-2147483648", "99999999999999999999"};
  const int count = 1 + static_cast<int>(Below(6));
  for (int round = 0; round < count && !lines.empty(); ++round)
  {
    const std::size_t at = Below(lines.size());
    std::string& line = lines[at];
    switch (Below(8))
    {
      case 0: lines.erase(lines.begin() + static_cast<std::ptrdiff_t>(at)); break;
      case 1: lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(at), line); break;
      case 2: std::swap(line, lines[Below(lines.size())]); break;
      case 3:
      case 4: {
        // Replace the n-th number on the line.
        std::vector<std::pair<std::size_t, std::size_t>> numbers;
        for (std::size_t index = 0; index < line.size();)
        {
          if (std::isdigit(static_cast<unsigned char>(line[index])) || (line[index] == '-' && index + 1 < line.size() && std::isdigit(static_cast<unsigned char>(line[index + 1]))))
          {
            std::size_t end = index + 1;
            while (end < line.size() && std::isdigit(static_cast<unsigned char>(line[end]))) ++end;
            numbers.emplace_back(index, end - index);
            index = end;
          }
          else ++index;
        }
        if (!numbers.empty())
        {
          const auto [start, length] = numbers[Below(numbers.size())];
          line.replace(start, length, kNumbers[Below(kNumbers.size())]);
        }
        break;
      }
      case 5: line.insert(Below(line.size() + 1), std::string(Below(400) + 1, Chance(50) ? 'X' : ' ')); break;
      case 6: if (!line.empty()) line.resize(Below(line.size())); break;
      default: if (!line.empty()) line[Below(line.size())] = "\t =:,;#\0"[Below(8)]; break;
    }
  }
  std::string out;
  for (std::size_t index = 0; index < lines.size(); ++index) out += lines[index] + (index + 1 < lines.size() ? "\n" : "");
  if (Chance(30))
  {
    Bytes raw(out.begin(), out.end());
    MutateBytes(raw);
    out.assign(raw.begin(), raw.end());
  }
  return out;
}

Bytes ReadFile(const fs::path& path)
{
  std::ifstream file(path, std::ios::binary);
  return Bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
}

void WriteFile(const fs::path& path, const void* data, std::size_t size)
{
  std::ofstream file(path, std::ios::binary | std::ios::trunc);
  file.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
}

// --- SoundFonts -----------------------------------------------------------------------------------

std::vector<std::int16_t> Wave(std::size_t frames, int period)
{
  std::vector<std::int16_t> out(frames);
  for (std::size_t frame = 0; frame < frames; ++frame) out[frame] = static_cast<std::int16_t>(((static_cast<int>(frame) % period) * 2000) - 1000 * period);
  return out;
}

std::vector<::Bytes> FontSeeds(const fs::path& repo)
{
  std::vector<Bytes> seeds;
  using namespace synth::audio::sf2;
  using namespace sf2test;
  {
    FontSpec font;
    font.samples.push_back({"loop", Wave(800, 40), 100, 700});
    font.samples.push_back({"shot", Wave(300, 13), 0, 0, 22050, 64, -20});
    font.instruments.push_back({"keys", {{Range(kKeyRange, 0, 63), G(kSampleModes, 1), G(kSampleId, 0)},
                                         {Range(kKeyRange, 64, 127), G(kCoarseTune, -12), G(kAttackVolEnv, -2000), G(kSampleId, 1)}}});
    font.instruments.push_back({"kit", {{G(kExclusiveClass, 1), G(kOverridingRootKey, 36), G(kSampleId, 1)}, {G(kInitialAttenuation, 200), G(kSampleId, 0)}}});
    font.presets.push_back({"Piano", 0, 0, {{G(kInstrument, 0)}}});
    font.presets.push_back({"Drums", 0, 128, {{Range(kVelRange, 1, 90), G(kInstrument, 1)}, {G(kInstrument, 0)}}});
    seeds.push_back(font.Build());
  }
  {
    FontSpec font;
    font.samples.push_back({"left", Wave(500, 21), 10, 480, 44100, 60, 0, 1, 2});
    font.samples.push_back({"right", Wave(500, 22), 10, 480, 44100, 60, 0, 0, 4});
    font.instruments.push_back({"stereo", {{G(kSampleModes, 3), G(kSampleId, 0)}, {G(kSampleModes, 3), G(kSampleId, 1)}}});
    font.presets.push_back({"Pad", 5, 0, {{G(kInstrument, 0)}}});
    seeds.push_back(font.Build());
  }
  const ::Bytes big = ReadFile(repo / "Library/third_party/amy/sounds/HS-TR-808-Drums.sf2");
  if (!big.empty()) seeds.push_back(big);
  return seeds;
}

void PlayFont(const Bytes& bytes)
{
  sf2::MemorySource source(bytes.data(), bytes.size());
  std::array<std::uint8_t, 2048> window{};
  sf2::Reader reader(source, window.data(), window.size());
  sf2::File file;
  if (file.Open(reader) != sf2::Status::Ok) return;
  const std::size_t presets = std::min<std::size_t>(file.PresetCount(), 6);
  for (std::size_t position = 0; position < presets; ++position)
  {
    char name[21];
    file.PresetName(position, name);
    sf2::Program::Result built = sf2::Program::Build(file, position, 1u << 20);
    if (!built.program) continue;
    sf2::Track track;
    track.SetProgram(built.program.get());
    std::array<std::int32_t, 256> block{};
    for (unsigned key : {0u, 36u, 60u, 61u, 96u, 127u}) track.NoteOn(key, 1 + static_cast<unsigned>(Below(127)));
    for (int blocks = 0; blocks < 6; ++blocks) track.Render(block.data(), block.size());
    track.NoteOff(60);
    track.AllNotesOff();
    for (int blocks = 0; blocks < 3; ++blocks) track.Render(block.data(), block.size());
    track.Silence();
    track.SetProgram(nullptr);
  }
}

void FuzzFonts(const fs::path& repo, int iterations)
{
  const std::vector<Bytes> seeds = FontSeeds(repo);
  for (const Bytes& seed : seeds) PlayFont(seed);
  for (int iteration = 0; iteration < iterations; ++iteration)
  {
    Bytes bytes = seeds[Below(seeds.size())];
    // The big font only through its tables and its first presets: mutate near the front or the end.
    MutateBytes(bytes, Chance(50) ? 0 : 12);
    PlayFont(bytes);
  }
  std::printf("sf2: %d mutated fonts\n", iterations);
}

// --- Voice packs ----------------------------------------------------------------------------------

void StoreU32(Bytes& bytes, std::size_t at, std::uint32_t value)
{
  for (int byte = 0; byte < 4; ++byte) bytes[at + static_cast<std::size_t>(byte)] = static_cast<std::uint8_t>(value >> (8 * byte));
}

void SingPack(const Bytes& bytes)
{
  if (!synth::vocal::Pack::Validate(bytes.data(), bytes.size())) return;
  const auto pack = synth::vocal::Pack::Load(bytes.data(), bytes.size());
  if (!pack) return;
  synth::vocal::Track track;
  track.SetPack(pack);
  std::vector<float> block(256);
  const unsigned words = pack->EntryCount();
  for (int round = 0; round < 6; ++round)
  {
    const unsigned word = words == 0 ? 0 : static_cast<unsigned>(Below(words + 2));
    track.WordKey(synth::vocal::KeyNoteOfWord(static_cast<int>(word)), synth::vocal::KeyVelocityOfWord(static_cast<int>(word)));
    track.NoteOn(static_cast<std::uint8_t>(24 + Below(90)), 0.2f + 0.8f * static_cast<float>(Below(100)) / 100.0f);
    for (int blocks = 0; blocks < 4; ++blocks) track.Render(block.data(), block.size());
    if (Chance(50)) track.NoteOff(static_cast<std::uint8_t>(24 + Below(90)));
  }
  track.SetParameter("voice.mode", static_cast<int>(Below(2)));
  for (int blocks = 0; blocks < 8; ++blocks) track.Render(block.data(), block.size());
}

void FuzzVocal(int iterations)
{
  const Bytes seed(synth::vocal::kBuiltinPack.begin(), synth::vocal::kBuiltinPack.end());
  SingPack(seed);
  int valid = 0;
  for (int iteration = 0; iteration < iterations; ++iteration)
  {
    Bytes bytes = seed;
    MutateBytes(bytes, Chance(70) ? 20 : 0);
    // Most of the time sign it again with the right size and checksum, so the structure checks are what
    // stands between the bytes and the voice.
    if (bytes.size() >= 20 && Chance(85))
    {
      StoreU32(bytes, 12, static_cast<std::uint32_t>(bytes.size()));
      StoreU32(bytes, 16, synth::vocal::Pack::Checksum(bytes.data() + 20, bytes.size() - 20));
    }
    valid += synth::vocal::Pack::Validate(bytes.data(), bytes.size()) ? 1 : 0;
    SingPack(bytes);
  }
  std::printf("vocal: %d mutated packs, %d passed validation and sang\n", iterations, valid);
}

// --- Samples ------------------------------------------------------------------------------------

Bytes WavSeed(std::uint16_t channels, std::uint16_t bits, std::uint32_t rate, std::size_t frames)
{
  Bytes out;
  auto u16 = [&](unsigned value) { out.push_back(static_cast<std::uint8_t>(value)); out.push_back(static_cast<std::uint8_t>(value >> 8)); };
  auto u32 = [&](std::uint32_t value) { for (int byte = 0; byte < 4; ++byte) out.push_back(static_cast<std::uint8_t>(value >> (8 * byte))); };
  const std::uint32_t data = static_cast<std::uint32_t>(frames * channels * (bits / 8));
  out.insert(out.end(), {'R', 'I', 'F', 'F'});
  u32(4 + 24 + 12 + 8 + data);  // the RIFF size: the file less its first 8 bytes
  out.insert(out.end(), {'W', 'A', 'V', 'E', 'f', 'm', 't', ' '});
  u32(16);
  u16(1);
  u16(channels);
  u32(rate);
  u32(rate * channels * (bits / 8));
  u16(channels * (bits / 8));
  u16(bits);
  out.insert(out.end(), {'L', 'I', 'S', 'T'});
  u32(4);
  out.insert(out.end(), {'I', 'N', 'F', 'O'});
  out.insert(out.end(), {'d', 'a', 't', 'a'});
  u32(data);
  for (std::size_t index = 0; index < data; ++index) out.push_back(static_cast<std::uint8_t>(index * 37));
  return out;
}

void FuzzWav(const fs::path& scratch, int iterations)
{
  const std::vector<Bytes> seeds{WavSeed(1, 16, 44100, 300), WavSeed(2, 16, 48000, 200), WavSeed(1, 24, 22050, 100), WavSeed(1, 16, 8000, 3)};
  const fs::path path = scratch / "fuzz.wav";
  int read = 0;
  for (int iteration = 0; iteration < iterations; ++iteration)
  {
    Bytes bytes = seeds[Below(seeds.size())];
    if (iteration > 0) MutateBytes(bytes);
    WriteFile(path, bytes.data(), bytes.size());
    {
      std::ifstream file(path, std::ios::binary);
      synth::sampler::WavInfo info;
      synth::sampler::InspectMono16Wav(file, info);
    }
    synth::audio::SharedSampleBuffer frames;
    std::uint32_t rate = 0;
    read += synth::sampler::ReadMono16Wav(path.string(), frames, rate) ? 1 : 0;
  }
  std::printf("wav: %d mutated files, %d read\n", iterations, read);
}

// --- Projects -------------------------------------------------------------------------------------

struct ProjectSeed {
  std::string project;
  std::string engines;  // the .ccx beside it, or empty
};

std::vector<ProjectSeed> ProjectSeeds(const fs::path& card)
{
  std::vector<ProjectSeed> seeds;
  seeds.push_back({std::string(synth::demo::ProjectText()), {}});
  // Projects the groovebox saved with every engine (written by the app pass below).
  for (const auto& entry : fs::directory_iterator(card / "Apps" / "CardenzaSynth" / "Projects"))
  {
    if (entry.path().extension() != ".ccproj" || entry.path().stem().string().rfind("SEED", 0) != 0) continue;
    const Bytes project = ReadFile(entry.path());
    fs::path engines = entry.path();
    engines.replace_extension(".ccx");
    const Bytes ccx = fs::exists(engines) ? ReadFile(engines) : Bytes{};
    seeds.push_back({std::string(project.begin(), project.end()), std::string(ccx.begin(), ccx.end())});
  }
  return seeds;
}

apps::GrooveApp& Groove()
{
  auto* groove = dynamic_cast<apps::GrooveApp*>(os::system::ActiveApplication());
  if (groove == nullptr)
  {
    std::fprintf(stderr, "the groovebox is not running\n");
    std::abort();
  }
  groove->UseClock(&FakeClock);
  return *groove;
}

void Frames(int count, bool audio = true)
{
  for (int index = 0; index < count; ++index)
  {
    g_now += 16;
    os::system::RunFrame();
    if (audio) CardenzaSim::Input::RenderAudio(706);
  }
}

// Saves projects with every engine on its tracks, as seeds for the mutations.
void SaveEngineSeeds(apps::GrooveApp& groove)
{
  using synth::SynthEngineKind;
  const std::array<std::array<SynthEngineKind, 4>, 3> layouts{{
      {SynthEngineKind::Plaits, SynthEngineKind::Vocal, SynthEngineKind::Wave, SynthEngineKind::Chop},
      {SynthEngineKind::SoundFont, SynthEngineKind::Dx7, SynthEngineKind::Juno, SynthEngineKind::Sampler},
      {SynthEngineKind::Drums, SynthEngineKind::SoundFont, SynthEngineKind::Plaits, SynthEngineKind::Vocal},
  }};
  for (std::size_t layout = 0; layout < layouts.size(); ++layout)
  {
    for (std::size_t track = 0; track < 4; ++track) { std::string error; groove.SwitchEngine(track, layouts[layout][track], error); }
    Frames(20);
    groove::ProjectUiSettings settings;
    std::string message;
    groove.SaveProject("SEED " + std::to_string(layout), true, settings, message);
  }
}

void FuzzProjects(const fs::path& root, int iterations, bool app)
{
  const fs::path card = root / "sdcard";
  const fs::path projects = card / "Apps" / "CardenzaSynth" / "Projects";
  apps::GrooveApp* groove = nullptr;
  if (app)
  {
    os::system::UseClock(&FakeClock);
    if (!os::system::Begin())
    {
      std::fprintf(stderr, "the system did not start\n");
      std::abort();
    }
    groove = &Groove();
    Frames(120);
    SaveEngineSeeds(*groove);
  }
  fs::create_directories(projects);
  const std::vector<ProjectSeed> seeds = ProjectSeeds(card);
  int parsed = 0;
  int loaded = 0;
  for (int iteration = 0; iteration < iterations; ++iteration)
  {
    const ProjectSeed& seed = seeds[Below(seeds.size())];
    std::string project = seed.project;
    std::string engines = seed.engines;
    if (iteration > 0)
    {
      if (engines.empty() || Chance(55)) project = MutateText(project);
      if (!engines.empty() && Chance(55)) engines = MutateText(engines);
      if (!engines.empty() && Chance(5)) engines.clear();
    }
    {
      synth::ProjectData data;
      parsed += synth::LoadProjectText(project, data) == synth::ProjectResult::Ok ? 1 : 0;
    }
    const fs::path path = projects / "FUZZ.ccproj";
    WriteFile(path, project.data(), project.size());
    if (!engines.empty()) WriteFile(fs::path(projects / "FUZZ.ccx"), engines.data(), engines.size());
    else fs::remove(projects / "FUZZ.ccx");
    {
      synth::ProjectData data;
      if (synth::LoadProjectFileAt(path.string(), data) == synth::ProjectResult::Ok)
      {
        synth::ProjectFingerprint(data);
        synth::SaveProjectFileAt((card / "roundtrip.ccproj").string(), data);
      }
    }
    if (groove != nullptr && (iteration % 4 == 0))
    {
      groove::ProjectUiSettings settings;
      std::string message;
      groove::MissingProjectFiles missing;
      if (groove->LoadProject("FUZZ", settings, message, &missing))
      {
        ++loaded;
        // Play it a little: every track's engine gets the project's values.
        CardenzaSim::Input::SetMatrixKey(3, 13, true);
        Frames(2);
        CardenzaSim::Input::SetMatrixKey(3, 13, false);
        Frames(30);
        for (std::size_t column = 1; column <= 8; column += 3)
        {
          CardenzaSim::Input::SetMatrixKey(Below(4), column, true);
          Frames(3);
          CardenzaSim::Input::SetMatrixKey(Below(4), column, false);
        }
        Frames(10);
        CardenzaSim::Input::SetMatrixKey(3, 13, true);
        Frames(2);
        CardenzaSim::Input::SetMatrixKey(3, 13, false);
        Frames(2);
      }
    }
  }
  std::printf("project: %d mutated projects, %d parsed, %d loaded and played in the groovebox\n", iterations, parsed, loaded);
  if (app) os::system::Shutdown();
}

}  // namespace

int main(int argc, char** argv)
{
  int iterations = 0;
  unsigned seed = 20261211u;
  std::string only;
  for (int index = 1; index + 1 < argc; index += 2)
  {
    const std::string option = argv[index];
    if (option == "--iterations") iterations = std::atoi(argv[index + 1]);
    else if (option == "--seed") seed = static_cast<unsigned>(std::strtoul(argv[index + 1], nullptr, 10));
    else if (option == "--only") only = argv[index + 1];
  }
  g_random.seed(seed);
  const fs::path repo = fs::path(CARDENZA_SOURCE_DIR);
  const auto root = fs::temp_directory_path() / ("cardenza-fuzz-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  fs::create_directories(root / "sdcard");
  fs::current_path(root);
  const auto want = [&](const char* part) { return only.empty() || only == part; };
  const int quick = iterations > 0 ? iterations : 300;
  if (want("sf2")) FuzzFonts(repo, quick);
  if (want("vocal")) FuzzVocal(quick * 4);
  if (want("wav")) FuzzWav(root, quick * 2);
  if (want("project") || want("app")) FuzzProjects(root, quick, want("app"));
  fs::current_path(fs::temp_directory_path());
  fs::remove_all(root);
  std::printf("format fuzz: done (seed %u)\n", seed);
  return 0;
}
