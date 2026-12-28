#pragma once

#include <bitset>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace Device {

namespace Display {

inline constexpr int kWidth = 240;
inline constexpr int kHeight = 135;
inline constexpr std::size_t kPixelCount = static_cast<std::size_t>(kWidth) * static_cast<std::size_t>(kHeight);

using Pixel = std::uint16_t;

struct FrameBufferView {
  const Pixel* pixels = nullptr;
  std::size_t pixelCount = kPixelCount;
  int width = kWidth;
  int height = kHeight;
};

struct MutableFrameBufferView {
  Pixel* pixels = nullptr;
  std::size_t pixelCount = kPixelCount;
  int width = kWidth;
  int height = kHeight;

  operator FrameBufferView() const {
    return FrameBufferView{pixels, pixelCount, width, height};
  }
};

FrameBufferView CurrentFrameBuffer();
MutableFrameBufferView MutableFrameBuffer();
void Clear(Pixel color = 0);
void Present();

// Power-on level of the firmware HAL's backlight PWM (the light UI needs less than full).
inline constexpr std::uint8_t kDefaultBacklight = 180;

// Backlight PWM level, 0 (off) .. 255 (full). Takes effect immediately, or when the display
// starts if it has not been initialized yet. On a Cardenza the backlight is the board's setting
// (CardenzaHAL's ScreenBrightness, the 203 Launcher's own): this takes it over until that setting
// changes again, and the groovebox does not call it.
void SetBacklight(std::uint8_t level);
std::uint8_t Backlight();

}  // namespace Display

namespace Keyboard {

inline constexpr int kRows = 4;
inline constexpr int kColumns = 14;
inline constexpr int kKeyCount = kRows * kColumns;

using MatrixKeyState = std::bitset<kKeyCount>;

const MatrixKeyState& State();

}  // namespace Keyboard

namespace Buttons {

bool HomePressed();

}  // namespace Buttons

namespace LED {

inline constexpr int kRows = Keyboard::kRows;
inline constexpr int kColumns = Keyboard::kColumns;
inline constexpr int kLedCount = kRows * kColumns;
inline constexpr std::uint8_t kBrightnessOff = 0;
inline constexpr std::uint8_t kBrightnessMax = 15;
// Key levels are perceived brightness (0 off, 15 full); the device gamma-corrects them
// (Devices/LedLight.h). The global level is the board's key-light setting: on a Cardenza
// CardenzaHAL's KeyBrightness (the HOME menu's, the same in every firmware, kept by the HAL);
// simulators keep it for the run.

// Stage a complete update without blanking the currently displayed LED frame.
void BeginFrame();
void Present();
std::uint8_t Brightness(std::size_t row, std::size_t column);
void SetKey(std::size_t row, std::size_t column, std::uint8_t brightness);
void Clear();
void Fill(std::uint8_t brightness);
// Master intensity scales each key's level; it does not clip bright states together.
void SetGlobalBrightness(std::uint8_t brightness);
std::uint8_t GlobalBrightness();
void SetEnabled(bool enabled);
bool Enabled();

}  // namespace LED

namespace Audio {

inline constexpr int kOutputChannels = 2;
inline constexpr bool kHasInput = true;
inline constexpr std::uint32_t kDefaultInputSampleRate = 44100;
inline constexpr std::uint8_t kInputChannels = 1;
inline constexpr std::uint8_t kInputBitsPerSample = 16;

struct SampleBufferView {
  const std::int16_t* samples = nullptr;
  std::size_t frameCount = 0;
};

struct InputStreamInfo {
  std::uint32_t sampleRate = kDefaultInputSampleRate;
  std::uint8_t channelCount = kInputChannels;
  std::uint8_t bitsPerSample = kInputBitsPerSample;
};

enum class InputStatus {
  Ready,
  NotReady,
  InvalidArgument,
  Overflow,
};

// The output volume: a level, 0 (silent) to 127, each one step of the codec's volume from CardenzaHAL's table
// (system/settings_logic.h kVolumeRegisters, measured by ear on 2026-12-01): 1 the quietest heard (-78 dB), 1 dB a
// level to 31 (-48 dB), then 0.5 dB a level to 127 (0 dB, the DAC's full scale). The default, 43 (-42 dB), is the
// comfortable level on headphones with this firmware's output (music at about -10 dBFS RMS). On a Cardenza it is
// the board's setting (CardenzaHAL's Volume: the HOME menu's, the same in every firmware, kept in the board's flash
// by the HAL a second after the last change, held under the board's volume limit); simulators keep it for the run.
// The device output stage applies it after the synth mix, so it never changes what the synth renders.
inline constexpr std::uint8_t kMaxOutputVolume = 127;
inline constexpr std::uint8_t kDefaultOutputVolume = 43;
void SetOutputVolume(std::uint8_t level);
std::uint8_t OutputVolume();
// A level in dB at the codec: -78 at 1, -42 at 43, 0 at 127 (0 is silent: -95.5, the codec's lowest).
float OutputVolumeDb(std::uint8_t level);
// The value nearest a level on the 0-100 curve the volume had until 2026-12-01 (-60 (1 - v/100)^1.5 dB): project
// files still carry it (MASTER) so that older firmware reads a value in its range.
std::uint8_t LegacyOutputVolume(std::uint8_t level);

InputStreamInfo InputInfo();
InputStatus StartInput();
void StopInput();
// The microphone's gain in dB, held at -12..+36 (CardenzaHAL's mic/gain.h): ReadInputFrames returns the
// samples times it, held at the int16 range (saturating, never wrapping). The firmware keeps it with its
// own settings (the board does not); 0 dB until set.
void SetInputGain(int gainDb);
int InputGain();
InputStatus ReadInputFrames(std::int16_t* destination,
                            std::size_t frameCount,
                            std::size_t& framesRead,
                            std::uint32_t timeoutMs = 0);

// What a computer plays to the device over USB: interleaved stereo int16 frames at 44.1 kHz, its own
// mute and volume already applied. Returns the frames given; 0 when nothing plays. In a block where
// nothing reads it, the device takes it from USB and drops it, so the computer's stream keeps running
// for an app that does not use it.
std::size_t ReadComputerAudio(std::int16_t* stereoFrames, std::size_t frameCount);

// The output task's timing since it started (zeros on hosts, which have no real-time output): blocks
// rendered and the time they took, renders longer than a block (overruns, which the DMA queue covers),
// the times the queue ran dry (underruns: a click), and the longest render since the last call.
struct RenderTiming {
  std::uint32_t blocks = 0;
  std::uint32_t renderMicros = 0;  // wraps (about 71 minutes of rendering): take differences
  std::uint32_t overruns = 0;
  std::uint32_t underruns = 0;
  std::uint32_t longestRenderMicros = 0;
};
RenderTiming Timing();

}  // namespace Audio

// The USB port as a MIDI interface to a computer (USB-MIDI 1.0 event packets on cable 0: the code
// index number, then three MIDI bytes). The device also appears as an audio interface (Audio above,
// and the rendered sound goes to the computer) and a HID device; that is the device layer's business.
namespace USB {
bool Connected();
bool ReadMidi(std::uint8_t packet[4]);
bool WriteMidi(const std::uint8_t packet[4]);
// Messages between the firmware and a page or tool on the computer (the guide link in Applications/Synth/GrooveAppGuide.cpp):
// short 7-bit ASCII, over HID or as SysEx F0 23 7F <bytes> F7 (CardenzaHAL's app channel). Read takes
// the oldest waiting message (false when none); Write is false when it could not be queued.
inline constexpr std::size_t kAppMessageSize = 60;
struct AppMessage {
  std::size_t length = 0;
  char data[kAppMessageSize] = {};
};
bool ReadAppMessage(AppMessage& message);
bool WriteAppMessage(const char* data, std::size_t length);
}  // namespace USB

namespace Storage {

struct FileHandleView {
  const char* path = nullptr;
  bool writable = false;
};

// Low-level storage only: the SD card is the only place anything is kept (nothing in internal flash).
// Folders and files on the card belong to the OS storage protocol (OS/Storage,
// docs/app-storage-protocol.md); apps never call these functions directly.

// Root of the removable card: "/sdcard" on the device, "<working directory>/sdcard" in the
// simulator (beside the executable on Windows).
std::string RootPath();
// This firmware's folder on the card in CardenzaHAL's layout for every firmware (its docs/SD-CARD.md):
// "<RootPath()>/Apps/CardenzaSynth". The OS keeps its storage protocol below it.
std::string AppPath();
// Moves `oldPath`, a folder on the card this firmware kept its files in before, to AppPath(): one rename
// when only the old folder is there; when both are, what AppPath() lacks moves in and nothing there is
// overwritten (CardenzaHAL's MigrateAppDir). Each step is one rename, so a power cut loses nothing and the
// next call finishes; with nothing to move it costs a stat. False when a step failed or there is no card.
bool MoveIntoAppPath(const std::string& oldPath);
// Mounts the card when it is not mounted. False when it is missing or cannot be mounted; the device
// may limit how often a missing card is probed.
bool Mount();
bool IsMounted();
// Call after a file operation failed, with the file closed: a card that stopped responding counts
// as missing from now on (Mount() then retries it); a healthy one (a full disk) stays mounted.
void CheckAfterIoError();
// Size and free space of the mounted card in bytes (0 when unknown).
std::uint64_t CapacityBytes();
std::uint64_t FreeBytes();

}  // namespace Storage

// The console log: what the firmware prints (printf, ESP-IDF log lines, the @K key trace). The device
// keeps the newest of it in a small ring that outlives a crash reset, and adds the crash itself (the
// reason, the task and a backtrace) there; OS/System/Log.h takes it out and writes it to the card
// while the LOG setting is on (docs/app-storage-protocol.md). Nothing here allocates.
namespace Log {
// Copies text nobody has taken yet, oldest first, at most `capacity` bytes, and returns how many (0:
// nothing new). `lost` gets the bytes overwritten before anyone took them.
std::size_t Take(char* destination, std::size_t capacity, std::size_t& lost);
// Bytes waiting to be taken (at most the ring's size).
std::size_t Pending();
// A line for the log and the console. The simulator's log holds only what comes through here.
void Write(std::string_view line);
}  // namespace Log

// The 203 community. On the device, CardenzaHAL's presence service keeps a board the 203 Launcher bound to
// the community and connected to Wi-Fi online there while this firmware runs, and hands firmware sent
// from the website to the Launcher; the device layer runs it and tells it what the synth is doing
// (Devices/Cardenza/DevicePresence.h). This is its status, for diagnostics (the stress test). The
// simulator has none: not planned, "off".
namespace Community {
struct Status {
  bool planned = false;          // the Launcher's settings say it goes online in this run
  const char* state = "off";     // off, idle, connecting, online, waiting, signed out, handing over
  const char* waiting = "";      // while waiting: activity, audio, ram, request, failure
  std::uint32_t asked = 0;       // inbox requests the community answered
  std::uint32_t failed = 0;      // connections and requests that failed
  std::uint32_t joins = 0;       // times Wi-Fi came up
  std::uint32_t letGo = 0;       // times Wi-Fi was let go for the synth (a recording, its RAM floor)
  std::uint32_t wifiBytes = 0;   // internal RAM Wi-Fi took when it last came up
  std::uint32_t lastAskMs = 0;   // the last request's time
};
Status GetStatus();
}  // namespace Community

// Cardenzas (and other devices of 203 Systems) near each other playing in step: one tempo, one beat, PLAY and STOP for
// all, over the radio, with no router and no leader. Linked once the users of both say yes: both are asked when one is
// laid on the other, and either may ask a device in range. CardenzaHAL's net/link.h. The
// simulator has no radio: Start answers false there, except with its pretend neighbours (CardenzaSim::Link).
// System loop only, but GetStatus (any task).
namespace Link {
inline constexpr std::size_t kMaxPeers = 7;
inline constexpr std::uint32_t kAskMs = 15000;
struct Peer {
  std::uint32_t id = 0;
  char name[13] = {};
  std::int8_t rssi = -127;  // dBm
  bool linked = false;      // in step with this device
  bool near = false;        // laid on it
  bool refused = false;     // its user just said no
  std::uint32_t silentMs = 0;  // since it was last heard; gone after 3000
};
struct Status {
  bool running = false;
  char name[13] = {};          // this device's, as the others see it
  std::size_t members = 0;     // linked devices, this one among them; 0: none
  bool inStep = false;         // linked, and on the others' time
  std::uint32_t joins = 0;     // goes up when this device is linked with others
  std::uint32_t milliBpm = 0;
  bool playing = false;
  std::int64_t beatZeroMicros = 0;  // when beat 0 was (or will be), on this device's clock
  std::uint32_t offer = 0;     // the peer to ask this device's user about; 0: none
  std::uint32_t waiting = 0;   // the peer this device said yes to, whose user has not answered; 0: none
  std::uint32_t offerLeftMs = 0;    // until the question goes away by itself, kAskMs at first
  std::uint32_t waitingLeftMs = 0;  // and until this device's yes does
  std::size_t peerCount = 0;
  Peer peers[kMaxPeers];       // every device in range
};
// Starts the radio: some 50 ms, during which a playing sequencer would stumble, and 22 KB of internal RAM.
bool Start();
void Stop();
void Tick();  // may stand still for a while: the link's own task goes on
Status GetStatus();
void SetTempo(std::uint32_t milliBpm);
void Play();         // beat 0 is a moment from now, for everyone (alone: now)
void StopPlaying();
void Agree(std::uint32_t peer);   // to the offer, or to ask a peer's user; linked once both agree
void Refuse(std::uint32_t peer);  // the offer, or takes a yes back
void Leave();
}  // namespace Link

// One task below the UI for slow work nobody may wait for: what goes to the card while the device plays
// (the log, the autosave), a card taking seconds to accept a write then holds up nobody. Run registers
// `job` (once; a few at most) and wakes the task, which calls every registered job in turn, again if
// woken while busy; a job returns at once when it has nothing to do. Call it from the system loop.
// False where there is no such task (the simulator): the caller does the work itself.
namespace Background {
bool Run(void (*job)());
}  // namespace Background

std::string Name();
std::string BackendName();
bool Init();
void Start();

}  // namespace Device
