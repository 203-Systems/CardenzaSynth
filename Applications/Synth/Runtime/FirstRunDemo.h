#pragma once

#include <string>
#include <string_view>

#include "Applications/Synth/Runtime/ProjectStorage.h"

// The first-run demo (the user, 2026-11-29): a new device opens LOFI RAIN, a four-track lo-fi project,
// so that PLAY plays music at once, instead of an empty project. Every other start is as before: an
// autosave is restored, and a card that has anything of this app keeps its working state.
//
// The project is read-only data in the image (Applications/Synth/Demo/lofi-rain.ccproj, embedded by
// cmake/EmbeddedFile.cmake; written by tools/demo/lofi_rain.py), never written to internal flash. On the
// first start with a card it is also copied once to Projects/LOFI RAIN.ccproj, so SETUP > FILES lists it.
namespace synth::demo {

inline constexpr std::string_view kProjectName = "LOFI RAIN";

// The project file as it is in the image.
std::string_view ProjectText();

// Whether this start finds nothing of this app to go on with: a run without a card (there is nothing
// to restore), or a card whose app folder (after the move of an older firmware's folder into it) holds
// no file in Session/ (the autosave, a take, a restart count), no app settings (Settings/synth.cfg), no
// file in Projects/ and none below Presets/. A card that was there at the start but does not answer
// now is not a first start: what it holds is not known.
bool IsFirstRun();

// The project as LoadProjectFile reads one.
ProjectResult Load(ProjectData& project);

// Writes the project to Projects/<kProjectName>.ccproj (WriteFileAtomic), unless that file (or a
// backup of it) is there: a file of the user's is never replaced. False when nothing was written.
bool CopyToProjects();

}  // namespace synth::demo
