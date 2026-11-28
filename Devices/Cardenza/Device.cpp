#include "Devices/Device.h"
#include "Devices/Cardenza/DeviceLog.h"
#include "Devices/KeySettle.h"
#include "Devices/LedFrameBuffer.h"
#include "Devices/LedLight.h"
#include "Library/Memory/Memory.h"

#include <atomic>
#include <new>
#include <cstdlib>
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <string_view>
#include <utility>

#include <esp_attr.h>
#include <esp_heap_caps.h>
#include <esp_timer.h>
#include <esp_vfs_fat.h>
#include <sdkconfig.h>

#include "cardenzaHAL.h"
#include "storage/app_dir.h"
#include "system/settings.h"
#include "usb/usb.h"
#include "Devices/Cardenza/DevicePresence.h"
#include "Devices/Cardenza/DeviceUsbStats.h"

namespace {

// The screen's frame (65 KB) is in PSRAM, among the .bss ESP-IDF puts there
// (CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY): its internal RAM is what Wi-Fi takes while the device is
// online in the community (CardenzaHAL's presence service, Devices/Cardenza/DevicePresence.h), and more
// for AMY's voices while it is not. Only the UI touches it: drawing, the row hashes below, and the HAL's
// copy of what changed into its internal transfer band for the display's DMA; nothing per audio sample,
// no interrupt, no DMA reads it.
#if CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY
EXT_RAM_BSS_ATTR
#endif
alignas(4) std::array<Device::Display::Pixel, Device::Display::kPixelCount> frameBuffer{};
Device::Keyboard::MatrixKeyState keyboardState{};
Device::LED::detail::LedFrameBuffer keyboardLedFrames;

// The HAL mounts the card here. The folders below it belong to the OS storage protocol.
constexpr char kCardRoot[] = "/sdcard";
// A missing card is probed again at most this often (a failed SDMMC mount takes a while).
constexpr std::int64_t kMountRetryUs = 5 * 1000 * 1000;
std::int64_t lastMountAttemptUs = 0;
bool mountAttempted = false;

constexpr bool IsValidMatrixPosition(std::size_t row, std::size_t column) {
  return row < static_cast<std::size_t>(Device::LED::kRows) &&
         column < static_cast<std::size_t>(Device::LED::kColumns);
}

constexpr std::size_t MatrixIndex(std::size_t row, std::size_t column) {
  return row * static_cast<std::size_t>(Device::LED::kColumns) + column;
}

// What the HAL holds now. Key levels are perceived brightness, gamma-mapped to the HAL's linear duty
// (Devices/LedLight.h) and sent as one frame. The master level is not the frame's: it is the board's
// key-light setting (CardenzaHAL's KeyBrightness, Device::LED::SetGlobalBrightness), which the HAL applies.
Device::LED::detail::LedFrame halLeds{};
bool halLedsKnown = false;

void PublishLedFrame(bool changed) {
  if (!changed) return;
  const auto& frame = keyboardLedFrames.Current();
  if (!halLedsKnown || frame.levels != halLeds.levels) {
    CardenzaHAL::Keyboard::LedFrame duties{};
    for (std::size_t index = 0; index < frame.levels.size(); ++index) duties[index] = Device::LED::KeyLevel(frame.levels[index]);
    CardenzaHAL::Keyboard::setLEDFrame(duties);
  }
  if (!halLedsKnown || frame.enabled != halLeds.enabled) (void)CardenzaHAL::Keyboard::enableLED(frame.enabled);
  halLeds = frame;
  halLedsKnown = true;
}

}  // namespace

namespace Device {

namespace Display {

FrameBufferView CurrentFrameBuffer() {
  return FrameBufferView{frameBuffer.data(), frameBuffer.size(), kWidth, kHeight};
}

MutableFrameBufferView MutableFrameBuffer() {
  return MutableFrameBufferView{frameBuffer.data(), frameBuffer.size(), kWidth, kHeight};
}

void Clear(Pixel color) {
  frameBuffer.fill(color);
}

void Present() {
  // Only what changed goes to the panel: CardenzaHAL's PresentChanged (display/presenter.h, the path this
  // firmware had, moved into the HAL): every row hashed in segments of 30 pixels against the last frame
  // (the table in PSRAM), the changed regions sent in the panel's scan order, one band of eight rows sent
  // whole every frame (the whole screen every 0.34 s at 50 fps, so nothing a hash missed stays). A whole
  // frame took 17 ms of SPI at 40 MHz, and with the audio busy the UI waited behind the render for every
  // band (25-30 ms, the stress test, 2026-11-04). Its first frame, the one after a failed send and the one
  // after the system menu go whole; it turns the backlight on with the first.
  (void)CardenzaHAL::Display::PresentChanged(frameBuffer.data());
}

void SetBacklight(std::uint8_t level) {
  // Perceived brightness; the HAL applies the gamma and keeps the level until the first frame.
  (void)CardenzaHAL::Display::SetBrightness(level);
}

std::uint8_t Backlight() {
  return CardenzaHAL::Display::GetBrightness();
}

}  // namespace Display

namespace Keyboard {

namespace {
KeySettle<static_cast<std::size_t>(kRows)> leftKeySettle;
std::uint32_t reportedGlitches = 0;
std::uint32_t reportedStuck = 0;
std::int64_t lastKeyReportAt = 0;
}  // namespace

const MatrixKeyState& State() {
  keyboardState.reset();
  CardenzaHAL::Keyboard::updateKeyList();
  for (const auto& key : CardenzaHAL::Keyboard::keyList())
  {
    if (key.y < 0 || key.y >= kRows || key.x < 0 || key.x >= kColumns)
    {
      continue;
    }

    const std::size_t index = static_cast<std::size_t>(key.y) * static_cast<std::size_t>(kColumns) + static_cast<std::size_t>(key.x);
    keyboardState.set(index);
  }
  // ESC, TAB, FN and CTRL decide what every other key means: only settled readings count.
  const std::int64_t now = esp_timer_get_time();
  for (std::size_t row = 0; row < static_cast<std::size_t>(kRows); ++row)
  {
    const std::size_t index = row * static_cast<std::size_t>(kColumns);
    keyboardState.set(index, leftKeySettle.Update(row, keyboardState[index], now));
  }
  // What the filter did, for telling a bad contact or signal from a bug. At most once a second.
  if ((leftKeySettle.Glitches() != reportedGlitches || leftKeySettle.Stuck() != reportedStuck) && now - lastKeyReportAt >= 1000000)
  {
    lastKeyReportAt = now;
    reportedGlitches = leftKeySettle.Glitches();
    reportedStuck = leftKeySettle.Stuck();
    std::printf("keyboard: left column glitches=%u stuck=%u\n", static_cast<unsigned>(reportedGlitches), static_cast<unsigned>(reportedStuck));
  }
  return keyboardState;
}

}  // namespace Keyboard

namespace Buttons {

bool HomePressed() {
  return CardenzaHAL::System::GetFuncButton();
}

}  // namespace Buttons

namespace LED {

void BeginFrame() { keyboardLedFrames.BeginFrame(); }
void Present() { PublishLedFrame(keyboardLedFrames.Present()); }

std::uint8_t Brightness(std::size_t row, std::size_t column) {
  if (!IsValidMatrixPosition(row, column)) {
    return kBrightnessOff;
  }

  return keyboardLedFrames.Current().levels[MatrixIndex(row, column)];
}

void SetKey(std::size_t row, std::size_t column, std::uint8_t brightness) {
  if (!IsValidMatrixPosition(row, column)) {
    return;
  }

  PublishLedFrame(keyboardLedFrames.SetKey(row, column, brightness));
}

void Clear() {
  PublishLedFrame(keyboardLedFrames.Fill(kBrightnessOff));
}

void Fill(std::uint8_t brightness) {
  PublishLedFrame(keyboardLedFrames.Fill(brightness));
}

void SetGlobalBrightness(std::uint8_t brightness) {
  // The board's key-light setting: the HAL applies it and keeps it (the HOME menu shows the same value).
  (void)CardenzaHAL::Settings::Set(CardenzaHAL::Settings::Id::KeyBrightness, (std::min)(brightness, Device::LED::kBrightnessMax));
}

std::uint8_t GlobalBrightness() {
  return static_cast<std::uint8_t>(CardenzaHAL::Settings::Get(CardenzaHAL::Settings::Id::KeyBrightness));
}

void SetEnabled(bool enabled) {
  PublishLedFrame(keyboardLedFrames.SetEnabled(enabled));
}

bool Enabled() {
  return keyboardLedFrames.Current().enabled;
}

}  // namespace LED

namespace USB {

namespace {

std::atomic<std::uint32_t> g_midiIn{0}, g_midiOut{0};

// Incoming MIDI, taken off the HAL's queue every millisecond (an esp_timer, no task of its own) so that
// each message carries when it arrived: a clock (F8) goes straight to the clock handler (the sequencer
// follows it), the rest waits here for ReadMidi, read by the app once a frame. 64 messages, in PSRAM
// (read and written by tasks only).
struct TimedMidi {
  std::uint8_t packet[4];
  std::uint32_t micros;
};
constexpr std::uint32_t kMidiInQueue = 64;
#if CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY
EXT_RAM_BSS_ATTR
#endif
TimedMidi g_midiInQueue[kMidiInQueue];
std::atomic<std::uint32_t> g_midiInHead{0}, g_midiInTail{0};
std::atomic<MidiClockHandler> g_clockHandler{nullptr};
std::atomic<void*> g_clockContext{nullptr};
esp_timer_handle_t g_midiInTimer = nullptr;

void DrainMidiIn(void*)
{
  std::uint8_t packet[4];
  while (CardenzaHAL::USB::MidiRead(packet))
  {
    g_midiIn.fetch_add(1, std::memory_order_relaxed);
    const auto micros = static_cast<std::uint32_t>(esp_timer_get_time());
    if ((packet[0] & 0x0F) == 0x0F && packet[1] == 0xF8)
    {
      const MidiClockHandler handler = g_clockHandler.load(std::memory_order_acquire);
      if (handler != nullptr) handler(g_clockContext.load(std::memory_order_relaxed), micros);
      continue;
    }
    const std::uint32_t tail = g_midiInTail.load(std::memory_order_relaxed);
    if (tail - g_midiInHead.load(std::memory_order_acquire) >= kMidiInQueue) continue;  // full: the newest goes
    TimedMidi& slot = g_midiInQueue[tail % kMidiInQueue];
    std::memcpy(slot.packet, packet, 4);
    slot.micros = micros;
    g_midiInTail.store(tail + 1, std::memory_order_release);
  }
}

void StartMidiIn()
{
  esp_timer_create_args_t args{};
  args.callback = &DrainMidiIn;
  args.name = "midi_in";
  if (esp_timer_create(&args, &g_midiInTimer) != ESP_OK || esp_timer_start_periodic(g_midiInTimer, 1000) != ESP_OK)
    std::printf("Cardenza: MIDI input timer failed: no MIDI from the computer\n");
}

// App messages from the computer, from the USB task (HandleAppReport) to the app (ReadAppMessage).
constexpr std::size_t kAppQueue = 8;
AppMessage g_appMessages[kAppQueue];
std::atomic<std::size_t> g_appHead{0}, g_appTail{0};

// The HAL's app reports (0xFF, or SysEx F0 23 7F): 'S' answers with what has gone through USB so far
// (tools/usb/cardenza_usb.py stats and test read it); everything else is for the app.
void HandleAppReport(const std::uint8_t* report, std::size_t length)
{
  if (length == 0) return;
  if (report[0] != 'S')
  {
    const std::size_t tail = g_appTail.load(std::memory_order_relaxed);
    const std::size_t next = (tail + 1) % kAppQueue;
    if (next == g_appHead.load(std::memory_order_acquire)) return;  // full: the newest goes
    AppMessage& message = g_appMessages[tail];
    // HID reports come padded with zeros: the text ends at the first one.
    message.length = 0;
    while (message.length < length && message.length < kAppMessageSize && report[message.length] != 0)
    {
      message.data[message.length] = static_cast<char>(report[message.length] & 0x7F);
      ++message.length;
    }
    g_appTail.store(next, std::memory_order_release);
    return;
  }
  const Audio::ComputerAudioStats audio = Audio::ComputerStats();
  char text[CardenzaHAL::USB::kReportSize] = {};
  // One report (62 characters at most); the heap and the endpoint counters are in the console.
  const int size = std::snprintf(text, sizeof(text), "S midi_in=%lu midi_out=%lu to_pc=%lu from_pc=%lu peak=%u",
                                 static_cast<unsigned long>(g_midiIn.load()), static_cast<unsigned long>(g_midiOut.load()),
                                 static_cast<unsigned long>(audio.framesToComputer), static_cast<unsigned long>(audio.framesFromComputer),
                                 static_cast<unsigned>(audio.peakFromComputer));
  (void)CardenzaHAL::USB::SendAppReport(reinterpret_cast<const std::uint8_t*>(text), static_cast<std::size_t>(size > 0 ? size : 0));
}

}  // namespace

bool Connected() { return CardenzaHAL::USB::Mounted(); }

bool ReadMidi(std::uint8_t packet[4], std::uint32_t* receivedMicros)
{
  const std::uint32_t head = g_midiInHead.load(std::memory_order_relaxed);
  if (head == g_midiInTail.load(std::memory_order_acquire)) return false;
  const TimedMidi& slot = g_midiInQueue[head % kMidiInQueue];
  std::memcpy(packet, slot.packet, 4);
  if (receivedMicros != nullptr) *receivedMicros = slot.micros;
  g_midiInHead.store(head + 1, std::memory_order_release);
  return true;
}

bool ReadMidi(std::uint8_t packet[4]) { return ReadMidi(packet, nullptr); }

void SetMidiClockHandler(MidiClockHandler handler, void* context)
{
  g_clockContext.store(context, std::memory_order_relaxed);
  g_clockHandler.store(handler, std::memory_order_release);
}

bool WriteMidi(const std::uint8_t packet[4])
{
  if (!CardenzaHAL::USB::MidiWrite(packet)) return false;
  g_midiOut.fetch_add(1, std::memory_order_relaxed);
  return true;
}

bool ReadAppMessage(AppMessage& message)
{
  const std::size_t head = g_appHead.load(std::memory_order_relaxed);
  if (head == g_appTail.load(std::memory_order_acquire)) return false;
  message = g_appMessages[head];
  g_appHead.store((head + 1) % kAppQueue, std::memory_order_release);
  return true;
}

bool WriteAppMessage(const char* data, std::size_t length)
{
  if (!CardenzaHAL::USB::Mounted()) return false;
  return CardenzaHAL::USB::SendAppReport(reinterpret_cast<const std::uint8_t*>(data), std::min(length, kAppMessageSize));
}

void InstallAppChannel()
{
  CardenzaHAL::USB::SetAppReportHandler(&HandleAppReport);
  StartMidiIn();
}

}  // namespace USB

namespace Storage {

std::string RootPath() {
  return kCardRoot;
}

std::string AppPath() {
  // CONFIG_CARDENZA_HAL_APP_NAME (sdkconfig.defaults): CardenzaSynth.
  return CardenzaHAL::Storage::AppDir();
}

bool MoveIntoAppPath(const std::string& oldPath) {
  // The HAL logs a line when it moved or left something (CardenzaStorage).
  using Outcome = CardenzaHAL::Storage::MigrateReport::Outcome;
  const Outcome outcome = CardenzaHAL::Storage::MigrateAppDir(oldPath).outcome;
  return outcome != Outcome::Failed && outcome != Outcome::NoCard;
}

bool Mount() {
  if (CardenzaHAL::Storage::IsMounted()) {
    return true;
  }
  const std::int64_t now = esp_timer_get_time();
  if (mountAttempted && now - lastMountAttemptUs < kMountRetryUs) {
    return false;
  }
  mountAttempted = true;
  lastMountAttemptUs = now;
  return CardenzaHAL::Storage::Init();
}

bool IsMounted() {
  return CardenzaHAL::Storage::IsMounted();
}

void CheckAfterIoError() {
  (void)CardenzaHAL::Storage::CheckAfterIoError();
}

std::uint64_t CapacityBytes() {
  return IsMounted() ? CardenzaHAL::Storage::GetCapacity() : 0;
}

std::uint64_t FreeBytes() {
  std::uint64_t total = 0;
  std::uint64_t free = 0;
  return IsMounted() && esp_vfs_fat_info(kCardRoot, &total, &free) == ESP_OK ? free : 0;
}

}  // namespace Storage

std::string Name() {
  return "Cardenza";
}

std::string BackendName() {
  return "hardware-hal";
}

bool Init() {
  const bool initialized = CardenzaHAL::Init();
  // One composite device: MIDI, audio both ways, HID, WebUSB, and the HAL's system channel on each of them
  // (console, INFO, restart into the Launcher or the ROM download mode). CardenzaHAL::Init started it with the
  // HAL's defaults a moment ago; this Init, within the HAL's second, is what the computer sees.
  CardenzaHAL::USB::Config usb;
  // This firmware's name in IDENTIFY and INFO. The USB names are the board's, the same in every mode ("203
  // Systems" / "Cardenza", the MAC as the serial number); host tools and the guide page find the device by
  // "Cardenza" in its MIDI port's name.
  usb.product = "Cardenza Synth";
  // 0203:2040 (the HAL's default is 0x10C0). Host tools match the VID and the name, not this.
  usb.productId = 0x2040;
  // No HID keyboard: this firmware types nothing, and with one macOS lets host tools open the HID
  // interface only with the Input Monitoring permission.
  usb.keyboard = false;
  // The screen as a lossless stream (the HAL's camera, on the WebUSB interface): with the sound recorded over
  // USB audio, a tutorial or a live stream needs nothing else. It costs nothing until a page opens it. Its IN
  // endpoint is the playback's: the computer plays nothing to this firmware (no line input since 2026-11-06),
  // so USB audio is recording only, which also frees the bus time the playback reserved.
  usb.camera = true;
  usb.audioPlayback = false;
  if (CardenzaHAL::USB::Init(usb)) USB::InstallAppChannel();
  // The USB console reopened stdout and stderr on itself: the log ring goes in front of it again.
  Log::Hook();
  // CardenzaHAL::Init started the community presence service (it looks 10 s later): what the synth keeps.
  device::presence::Begin();
  if (!initialized) {
    return false;
  }

  // CardenzaHAL::Init has just tried to mount the card; Storage::Mount retries later. The SD card is
  // the only storage: internal flash holds the firmware and nothing else of ours.
  mountAttempted = true;
  lastMountAttemptUs = esp_timer_get_time();
  return true;
}

void Start() {}

}  // namespace Device

// libstdc++'s nothrow new calls plain new and catches what it throws, but this firmware is built
// without exceptions: the throw itself aborts, so every `new (std::nothrow)` that ran out of memory
// rebooted the device. These replace them for the whole program: out of memory is a null pointer.
// A large block must not take the internal RAM the small plain allocations need: below the floor it
// goes to PSRAM (slower, but there). Any block goes to PSRAM when internal RAM has none, and is null
// only when PSRAM is full too. Small nothrow blocks get no floor: libraries use them for what they
// need (a flash library refused to write when they had one, 2026-11-03); our own optional small
// pieces check for themselves (the effects' choruses and buses). Data that belongs in PSRAM asks for
// it (Library/Memory/Memory.h); malloc itself never goes there, so C code and the drivers stay in
// internal RAM.
namespace {

constexpr std::size_t kLargeAllocationBytes = 4 * 1024;
constexpr std::size_t kHeapFloorBytes = 20 * 1024;

// Internal RAM, else PSRAM; a failure is logged (Log::NoteFailedAllocation) only when both are full.
void* AllocateInternalOrSlow(std::size_t size)
{
  return heap_caps_malloc_prefer(size, 2, MALLOC_CAP_DEFAULT | MALLOC_CAP_INTERNAL, memory::kSlowCaps);
}

void* AllocateOrNull(std::size_t size)
{
  if (size == 0) size = 1;
  if (size >= kLargeAllocationBytes && memory::FastFree() < size + kHeapFloorBytes)
    return heap_caps_malloc(size, memory::kSlowCaps);
  return AllocateInternalOrSlow(size);
}

}  // namespace

// Plain new as well: internal RAM, PSRAM when that is full, and the end of the program (as before:
// the firmware has no exceptions) only when both are.
void* operator new(std::size_t size)
{
  if (void* block = AllocateInternalOrSlow(size != 0 ? size : 1)) return block;
  std::abort();
}

void* operator new[](std::size_t size)
{
  return operator new(size);
}

void* operator new(std::size_t size, const std::nothrow_t&) noexcept
{
  return AllocateOrNull(size);
}

void* operator new[](std::size_t size, const std::nothrow_t&) noexcept
{
  return AllocateOrNull(size);
}
