#include "Applications/Synth/Runtime/FirstRunDemo.h"

#include "Applications/Synth/Runtime/SynthStorage.h"
#include "OS/Storage/Storage.h"

// kFirstRunDemoProject[], kFirstRunDemoProjectSize: lofi-rain.ccproj (cmake/EmbeddedFile.cmake).
#include "CardenzaFirstRunDemo.inc"

namespace synth::demo {

std::string_view ProjectText()
{
  return {reinterpret_cast<const char*>(kFirstRunDemoProject), kFirstRunDemoProjectSize};
}

bool IsFirstRun()
{
  if (os::storage::CardMissingThisRun()) return true;
  if (!os::storage::CardMounted()) return false;
  const auto& app = storage::AppFolder();
  const std::string settings = app.SettingsPath();
  return !os::storage::Exists(settings) && !os::storage::Exists(settings + ".bak") && !os::storage::HoldsFile(app.Session()) &&
         !os::storage::HoldsFile(app.Projects()) && !os::storage::HoldsFile(app.Presets(), 1);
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
