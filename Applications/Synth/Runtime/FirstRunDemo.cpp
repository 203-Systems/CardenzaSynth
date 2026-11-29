#include "Applications/Synth/Runtime/FirstRunDemo.h"

#include "Applications/Synth/Runtime/SynthStorage.h"
#include "OS/Storage/Storage.h"

// kFirstRunDemoProject[], kFirstRunDemoProjectSize: lofi-rain.ccproj (cmake/EmbeddedFile.cmake).
#include "CardenzaFirstRunDemo.inc"

namespace synth::demo {

namespace {

bool HasFile(const std::string& folder)
{
  for (const auto& entry : os::storage::ListDirectory(folder))
    if (!entry.directory) return true;
  return false;
}

}  // namespace

std::string_view ProjectText()
{
  return {reinterpret_cast<const char*>(kFirstRunDemoProject), kFirstRunDemoProjectSize};
}

bool IsFirstRun()
{
  if (os::storage::CardMissingThisRun()) return true;
  if (!os::storage::CardMounted()) return false;
  const auto& app = storage::AppFolder();
  if (HasFile(app.Session()) || HasFile(app.Projects())) return false;
  const std::string settings = app.SettingsPath();
  if (os::storage::Exists(settings) || os::storage::Exists(settings + ".bak")) return false;
  for (const auto& group : os::storage::ListDirectory(app.Presets()))
    if (!group.directory || HasFile(os::storage::JoinPath(app.Presets(), group.name))) return false;
  return true;
}

ProjectResult Load(ProjectData& project)
{
  return LoadProjectText(ProjectText(), project);
}

bool CopyToProjects()
{
  if (os::storage::CardMissingThisRun() || !os::storage::CardMounted()) return false;
  const std::string path = os::storage::JoinPath(storage::ProjectDirectory(), std::string(kProjectName) + ".ccproj");
  if (os::storage::Exists(path) || os::storage::Exists(path + ".bak")) return false;
  return os::storage::WriteFileAtomic(path, ProjectText());
}

}  // namespace synth::demo
