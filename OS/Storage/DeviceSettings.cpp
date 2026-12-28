#include "OS/Storage/DeviceSettings.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <string>
#include <string_view>

#include "Devices/Device.h"
#include "OS/Storage/Settings.h"

namespace os::storage {

namespace {

constexpr const char* kLogKey = "sys.log";
constexpr const char* kThemeKey = "sys.theme";
constexpr std::array<const char*, kThemeCount> kThemeNames{{"dark", "light", "retro"}};
constexpr const char* kOutputKey = "sys.output";
constexpr std::array<const char*, kAudioOutputCount> kOutputNames{{"stereo", "mono"}};
constexpr const char* kLinkKey = "sys.link";
constexpr const char* kLinkPlayKey = "sys.link.play";
constexpr std::array<const char*, kLinkPlayCount> kLinkPlayNames{{"shared", "own"}};

struct Cache {
  bool loaded = false;
  bool log = kDefaultLogEnabled;
  Theme theme = kDefaultTheme;
  AudioOutput output = kDefaultAudioOutput;
  bool link = kDefaultLinkEnabled;
  LinkPlay linkPlay = kDefaultLinkPlay;
};

// Tolerant like every setting: the name in any case, anything unknown is the default.
template <typename Value, std::size_t kCount>
Value ReadNamed(const Settings& system, const char* key, const std::array<const char*, kCount>& names, Value fallback)
{
  const std::string text = system.GetString(key);
  for (std::size_t index = 0; index < names.size(); ++index)
  {
    const std::string_view name = names[index];
    if (text.size() == name.size() &&
        std::equal(text.begin(), text.end(), name.begin(), [](char a, char b) { return std::tolower(static_cast<unsigned char>(a)) == b; }))
      return static_cast<Value>(index);
  }
  return fallback;
}

Theme ReadTheme(const Settings& system)
{
  return ReadNamed(system, kThemeKey, kThemeNames, kDefaultTheme);
}

Cache& Values()
{
  static Cache cache;
  if (!cache.loaded)
  {
    Settings& system = SystemSettings();
    cache.log = system.GetBool(kLogKey, kDefaultLogEnabled);
    cache.theme = ReadTheme(system);
    cache.output = ReadNamed(system, kOutputKey, kOutputNames, kDefaultAudioOutput);
    cache.link = system.GetBool(kLinkKey, kDefaultLinkEnabled);
    cache.linkPlay = ReadNamed(system, kLinkPlayKey, kLinkPlayNames, kDefaultLinkPlay);
    cache.loaded = true;
  }
  return cache;
}

}  // namespace

void ApplyDeviceSettings()
{
  Values().loaded = false;
  (void)Values();
}

void SetOutputVolume(std::uint8_t level)
{
  Device::Audio::SetOutputVolume(std::min(level, kMaxOutputVolume));
}

std::uint8_t OutputVolume()
{
  return Device::Audio::OutputVolume();
}

void SetLogEnabled(bool enabled)
{
  Values().log = enabled;
  SystemSettings().SetBool(kLogKey, enabled);
}

bool LogEnabled()
{
  return Values().log;
}

void SetScreenTheme(Theme theme)
{
  if (static_cast<std::size_t>(theme) >= kThemeCount) theme = kDefaultTheme;
  Values().theme = theme;
  SystemSettings().SetString(kThemeKey, kThemeNames[static_cast<std::size_t>(theme)]);
}

Theme ScreenTheme()
{
  return Values().theme;
}

void SetAudioOutput(AudioOutput output)
{
  if (static_cast<std::size_t>(output) >= kAudioOutputCount) output = kDefaultAudioOutput;
  Values().output = output;
  SystemSettings().SetString(kOutputKey, kOutputNames[static_cast<std::size_t>(output)]);
}

AudioOutput AudioOutputMode()
{
  return Values().output;
}

void SetLinkEnabled(bool enabled)
{
  Values().link = enabled;
  SystemSettings().SetBool(kLinkKey, enabled);
}

bool LinkEnabled()
{
  return Values().link;
}

void SetLinkPlay(LinkPlay play)
{
  if (static_cast<std::size_t>(play) >= kLinkPlayCount) play = kDefaultLinkPlay;
  Values().linkPlay = play;
  SystemSettings().SetString(kLinkPlayKey, kLinkPlayNames[static_cast<std::size_t>(play)]);
}

LinkPlay LinkPlayMode()
{
  return Values().linkPlay;
}

}  // namespace os::storage
