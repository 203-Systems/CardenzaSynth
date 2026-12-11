#include "Applications/Synth/Runtime/SessionStore.h"

#include <cstdio>
#include <cstdlib>
#include <string>

#include "Applications/Synth/Runtime/SynthStorage.h"
#include "OS/Storage/Storage.h"

namespace synth {

namespace {

// At this many starts begun with the autosave and not finished, the next start skips it once.
constexpr int kMaxRestoreTries = 3;
constexpr std::size_t kMaxInfoBytes = 512;

std::string ProjectPath() { return os::storage::JoinPath(storage::SessionDirectory(), "autosave.ccproj"); }
std::string InfoPath() { return os::storage::JoinPath(storage::SessionDirectory(), "autosave.txt"); }
std::string TriesPath() { return os::storage::JoinPath(storage::SessionDirectory(), "restoring.txt"); }

// `key=value` lines; what does not look like one is skipped.
template <typename Visit>
void ForEachLine(const std::string& text, Visit visit)
{
  std::size_t start = 0;
  while (start < text.size())
  {
    std::size_t end = text.find('\n', start);
    if (end == std::string::npos) end = text.size();
    std::string line = text.substr(start, end - start);
    start = end + 1;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    const std::size_t equals = line.find('=');
    if (equals != std::string::npos) visit(line.substr(0, equals), line.substr(equals + 1));
  }
}

}  // namespace

std::uint32_t MissingFilesKey(const std::array<std::string, kSynthTrackCount>& missing)
{
  std::uint32_t hash = 2166136261u;
  bool any = false;
  for (std::size_t track = 0; track < missing.size(); ++track)
  {
    if (missing[track].empty()) continue;
    any = true;
    for (const char c : std::to_string(track) + ' ' + missing[track] + '\n') hash = (hash ^ static_cast<unsigned char>(c)) * 16777619u;
  }
  return any ? (hash | 1u) : 0u;
}

bool SessionStore::Save(const SessionInfo& info, const ProjectData& project)
{
  // The project first, then the text that names it.
  if (SaveProjectFileAt(ProjectPath(), project) != ProjectResult::Ok) return false;
  std::string text = "generation=" + std::to_string(info.generation) + "\nname=" + info.name + "\ndirty=" + (info.dirty ? "1" : "0") + "\n";
  if (info.missingSeen != 0) text += "missing.seen=" + std::to_string(info.missingSeen) + "\n";
  // The caller reports a failure from the system loop (this runs on the background task too).
  return os::storage::WriteFileAtomic(InfoPath(), text, false);
}

bool SessionStore::ReadInfo(SessionInfo& info)
{
  std::string text;
  if (!os::storage::ReadFileWithBackup(InfoPath(), text, kMaxInfoBytes)) return false;
  SessionInfo read;
  ForEachLine(text, [&](const std::string& key, const std::string& value) {
    if (key == "generation") read.generation = static_cast<std::uint32_t>(std::strtoul(value.c_str(), nullptr, 10));
    else if (key == "name") read.name = value;
    else if (key == "dirty") read.dirty = value == "1";
    else if (key == "missing.seen") read.missingSeen = static_cast<std::uint32_t>(std::strtoul(value.c_str(), nullptr, 10));
  });
  if (read.generation == 0) return false;
  info = read;
  return true;
}

bool SessionStore::Load(SessionInfo& info, ProjectData& project)
{
  return ReadInfo(info) && LoadProjectFileAt(ProjectPath(), project) == ProjectResult::Ok;
}

bool SessionStore::BeginRestore()
{
  std::string text;
  int tries = 0;
  if (os::storage::ReadFileWithBackup(TriesPath(), text, kMaxInfoBytes))
    ForEachLine(text, [&](const std::string& key, const std::string& value) {
      if (key == "starts") tries = std::atoi(value.c_str());
    });
  if (tries >= kMaxRestoreTries)
  {
    FinishRestore();
    return false;
  }
  // Not written, it cannot count: the start goes on as if it could.
  (void)os::storage::WriteFileAtomic(TriesPath(), "starts=" + std::to_string(tries + 1) + "\n");
  return true;
}

bool SessionStore::SetAside(std::string& name)
{
  const std::string project = ProjectPath();
  const bool file = os::storage::Exists(project);
  const bool backup = os::storage::Exists(project + ".bak");
  if (!file && !backup) return false;
  const std::string directory = storage::ProjectDirectory();
  const std::string session = storage::SessionDirectory();
  for (int number = 1; number < 1000; ++number)
  {
    const std::string candidate = "RECOVERED " + std::to_string(number);
    const std::string target = os::storage::JoinPath(directory, candidate + ".ccproj");
    const std::string engines = os::storage::JoinPath(directory, candidate + ".ccx");
    if (os::storage::Exists(target) || os::storage::Exists(target + ".bak") || os::storage::Exists(engines)) continue;
    // The file and its backup both (a project reads its backup when the file does not), then the engine
    // file and what a cut while it was replaced left of it.
    const auto move = [](const std::string& from, const std::string& to) {
      return !os::storage::Exists(from) || std::rename(from.c_str(), to.c_str()) == 0;
    };
    if (!move(file ? project : project + ".bak", file ? target : target + ".bak")) return false;
    if (file) (void)move(project + ".bak", target + ".bak");  // the file itself is kept already
    const std::string sessionEngines = os::storage::JoinPath(session, "autosave.ccx");
    for (const char* suffix : {"", ".tmp", ".bak"}) (void)move(sessionEngines + suffix, engines + suffix);
    name = candidate;
    return true;
  }
  return false;
}

void SessionStore::FinishRestore()
{
  (void)os::storage::RemoveFile(TriesPath());
  (void)os::storage::RemoveFile(TriesPath() + ".bak");
}

}  // namespace synth
