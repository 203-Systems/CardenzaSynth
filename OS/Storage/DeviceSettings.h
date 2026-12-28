#pragma once

#include <cstddef>
#include <cstdint>

#include "Devices/Device.h"

// Device-wide settings of this firmware: kept in Settings/system.cfg (sys.log, sys.theme, sys.output, sys.link,
// sys.link.play), applied at boot and shared by every app. Apps change them only through these functions; projects never carry
// them.
//
// The output volume, the key lights' master level and the screen's backlight are the board's, not ours
// (since 2026-11-23, the user: "从 SETUP 里去掉"): CardenzaHAL's settings, one value in every firmware,
// changed in the HOME menu and over USB and kept by the HAL; the device facade reads and sets them
// (Device::Audio::SetOutputVolume, Device::LED::SetGlobalBrightness). The sys.volume, sys.led and
// sys.screen an older firmware wrote in system.cfg are left there unread.
namespace os::storage {

// The board's volume is a level, 0 to 127, of CardenzaHAL's table (Device::Audio::SetOutputVolume): 1 is -78 dB,
// the default 43 is -42 dB (comfortable on headphones with this firmware's output), 127 is 0 dB.
inline constexpr std::uint8_t kMaxOutputVolume = Device::Audio::kMaxOutputVolume;
inline constexpr std::uint8_t kDefaultOutputVolume = Device::Audio::kDefaultOutputVolume;
// The log on the card (OS/System/Log.h) is on unless someone turns it off.
inline constexpr bool kDefaultLogEnabled = true;

// The screen's colors. DARK is light on black (the shipped screen), LIGHT the same colors as ink on
// white paper, RETRO a backlit green LCD. Stored by name (`dark`, `light`, `retro`); anything else
// reads as the default.
enum class Theme : std::uint8_t {
  Dark,
  Light,
  Retro,
};
inline constexpr std::size_t kThemeCount = 3;
inline constexpr Theme kDefaultTheme = Theme::Dark;

// What the output carries (the 3.5 mm jack and USB recording alike): both sides as the mix has them, or
// their mean on both (for a mono cable or a single earbud, which would hear the left side only). Stored
// by name (`stereo`, `mono`); anything else reads as STEREO.
enum class AudioOutput : std::uint8_t {
  Stereo,
  Mono,
};
inline constexpr std::size_t kAudioOutputCount = 2;
inline constexpr AudioOutput kDefaultAudioOutput = AudioOutput::Stereo;

// Playing in step with devices nearby (Device::Link): off unless someone turns it on, for the radio takes 22 KB of
// internal RAM. PLAY and STOP are everyone's (`shared`) or this device's alone, on the shared beat (`own`).
inline constexpr bool kDefaultLinkEnabled = false;
enum class LinkPlay : std::uint8_t {
  Shared,
  Own,
};
inline constexpr std::size_t kLinkPlayCount = 2;
inline constexpr LinkPlay kDefaultLinkPlay = LinkPlay::Shared;

// Reads the system settings again (boot, a card that came back).
void ApplyDeviceSettings();

// The board's output volume, a level 0..127 (Device::Audio::SetOutputVolume): the groovebox's volume keys
// and its MIX master change the same value as the HOME menu.
void SetOutputVolume(std::uint8_t level);
std::uint8_t OutputVolume();
// The console log written to the card (Apps/CardenzaSynth/Logs).
void SetLogEnabled(bool enabled);
bool LogEnabled();
// The screen theme. The app that draws applies it (only it knows its colors).
void SetScreenTheme(Theme theme);
Theme ScreenTheme();
// The output's channels. The app that renders applies it.
void SetAudioOutput(AudioOutput output);
AudioOutput AudioOutputMode();
// The link with devices nearby. The app runs it.
void SetLinkEnabled(bool enabled);
bool LinkEnabled();
void SetLinkPlay(LinkPlay play);
LinkPlay LinkPlayMode();

}  // namespace os::storage
