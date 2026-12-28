#include "Devices/Device.h"
#include "Devices/LedFrameBuffer.h"
#include "Devices/CardenzaSim/SimulatorInput.h"

#include <mutex>
#include <deque>
#include <string>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>

namespace {

std::array<Device::Display::Pixel, Device::Display::kPixelCount> frameBuffer{};
Device::Keyboard::MatrixKeyState keyboardState{};
bool homeButtonPressed = false;
Device::LED::detail::LedFrameBuffer keyboardLedFrames;
bool audioInputEnabled = false;
// The simulator has no backlight; keep the level so settings round-trip like on hardware.
std::atomic<std::uint8_t> backlightLevel{Device::Display::kDefaultBacklight};

constexpr bool IsValidMatrixPosition(std::size_t row, std::size_t column) {
  return row < static_cast<std::size_t>(Device::LED::kRows) &&
         column < static_cast<std::size_t>(Device::LED::kColumns);
}

constexpr std::size_t MatrixIndex(std::size_t row, std::size_t column) {
  return row * static_cast<std::size_t>(Device::LED::kColumns) + column;
}

}  // namespace

namespace {

// A computer on the USB port (CardenzaSim::Input drives it, Device::USB is what the firmware sees).
std::mutex g_usbMutex;
bool g_usbConnected = false;
std::deque<std::array<std::uint8_t, 4>> g_toDevice, g_fromDevice;
// App messages (the guide): a page in the browser or a test is the computer. They need no cable.
std::deque<std::string> g_appToDevice, g_appFromDevice;
constexpr std::size_t kAppQueue = 64;

}  // namespace

namespace Device::Link {

namespace {

Status g_link;
bool g_linkRadio = true;
bool g_neighbourAgrees[kMaxPeers] = {};

Peer* LinkPeer(std::uint32_t id)
{
  for (std::size_t index = 0; index < g_link.peerCount; ++index)
    if (id != 0 && g_link.peers[index].id == id) return &g_link.peers[index];
  return nullptr;
}
void LinkPeers(Peer& peer)
{
  peer.linked = true;
  g_neighbourAgrees[&peer - g_link.peers] = false;
  g_link.offer = g_link.waiting = 0;
  ++g_link.joins;
}

std::int64_t LinkNow()
{
  const auto now = std::chrono::steady_clock::now().time_since_epoch();
  return std::chrono::duration_cast<std::chrono::microseconds>(now).count();
}

}  // namespace

}  // namespace Device::Link

namespace CardenzaSim::Input {

void SetMatrixKey(std::size_t row, std::size_t column, bool pressed) {
  if (!IsValidMatrixPosition(row, column)) {
    return;
  }

  keyboardState.set(MatrixIndex(row, column), pressed);
}

void SetHomeButton(bool pressed) {
  homeButtonPressed = pressed;
}

void ClearMatrixKeys() {
  keyboardState.reset();
}

void SetComputerConnected(bool connected)
{
  std::lock_guard<std::mutex> lock(g_usbMutex);
  g_usbConnected = connected;
  if (!connected) g_toDevice.clear();
}

void SendComputerMidi(const std::uint8_t packet[4])
{
  std::lock_guard<std::mutex> lock(g_usbMutex);
  if (g_usbConnected) g_toDevice.push_back({packet[0], packet[1], packet[2], packet[3]});
}

void SendComputerApp(const std::string& message)
{
  std::lock_guard<std::mutex> lock(g_usbMutex);
  if (g_appToDevice.size() < kAppQueue) g_appToDevice.push_back(message.substr(0, Device::USB::kAppMessageSize));
}

bool TakeDeviceApp(std::string& message)
{
  std::lock_guard<std::mutex> lock(g_usbMutex);
  if (g_appFromDevice.empty()) return false;
  message = std::move(g_appFromDevice.front());
  g_appFromDevice.pop_front();
  return true;
}

bool TakeDeviceMidi(std::uint8_t packet[4])
{
  std::lock_guard<std::mutex> lock(g_usbMutex);
  if (g_fromDevice.empty()) return false;
  std::copy(g_fromDevice.front().begin(), g_fromDevice.front().end(), packet);
  g_fromDevice.pop_front();
  return true;
}

void SetLinkRadio(bool starts) { Device::Link::g_linkRadio = starts; }

void SetLinkNeighbour(const std::string& name, int rssi, bool linked)
{
  using namespace Device::Link;
  if (name.empty())
  {
    g_link.peerCount = 0;
    g_link.offer = g_link.waiting = 0;
    return;
  }
  std::size_t index = 0;
  while (index < g_link.peerCount && name != g_link.peers[index].name) ++index;
  if (index == kMaxPeers) return;
  g_link.peerCount = std::max(g_link.peerCount, index + 1);
  Peer& peer = g_link.peers[index];
  if (peer.id == 0 || name != peer.name) peer = Peer{};
  peer.id = static_cast<std::uint32_t>(index + 1);
  name.copy(peer.name, sizeof(peer.name) - 1);
  peer.rssi = static_cast<std::int8_t>(rssi);
  const bool near = rssi >= -8;
  if (near && !peer.near && !linked) g_link.offer = peer.id;
  peer.near = near;
  if (linked && !peer.linked) LinkPeers(peer);
  peer.linked = linked;
}

void NeighbourAnswers(const std::string& name, bool yes)
{
  using namespace Device::Link;
  for (std::size_t index = 0; index < g_link.peerCount; ++index)
  {
    Peer& peer = g_link.peers[index];
    if (name != peer.name) continue;
    peer.refused = !yes;
    if (g_link.waiting == peer.id) { yes ? LinkPeers(peer) : void(g_link.waiting = 0); return; }
    g_neighbourAgrees[index] = yes;
    g_link.offer = yes ? peer.id : 0;
  }
}

void NeighbourPlays(bool playing) { playing ? Device::Link::Play() : Device::Link::StopPlaying(); }
void NeighbourTempo(std::uint32_t milliBpm) { Device::Link::SetTempo(milliBpm); }

}  // namespace CardenzaSim::Input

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

void Present() {}

void SetBacklight(std::uint8_t level) {
  backlightLevel.store(level, std::memory_order_relaxed);
}

std::uint8_t Backlight() {
  return backlightLevel.load(std::memory_order_relaxed);
}

}  // namespace Display

namespace Keyboard {

const MatrixKeyState& State() {
  return keyboardState;
}

}  // namespace Keyboard

namespace USB {

bool Connected()
{
  std::lock_guard<std::mutex> lock(g_usbMutex);
  return g_usbConnected;
}

bool ReadMidi(std::uint8_t packet[4])
{
  std::lock_guard<std::mutex> lock(g_usbMutex);
  if (g_toDevice.empty()) return false;
  std::copy(g_toDevice.front().begin(), g_toDevice.front().end(), packet);
  g_toDevice.pop_front();
  return true;
}

bool WriteMidi(const std::uint8_t packet[4])
{
  std::lock_guard<std::mutex> lock(g_usbMutex);
  if (!g_usbConnected) return false;
  g_fromDevice.push_back({packet[0], packet[1], packet[2], packet[3]});
  return true;
}

bool ReadAppMessage(AppMessage& message)
{
  std::lock_guard<std::mutex> lock(g_usbMutex);
  if (g_appToDevice.empty()) return false;
  const std::string& text = g_appToDevice.front();
  message.length = std::min(text.size(), kAppMessageSize);
  std::copy_n(text.data(), message.length, message.data);
  g_appToDevice.pop_front();
  return true;
}

bool WriteAppMessage(const char* data, std::size_t length)
{
  std::lock_guard<std::mutex> lock(g_usbMutex);
  // Nobody reads: the oldest goes.
  if (g_appFromDevice.size() >= kAppQueue) g_appFromDevice.pop_front();
  g_appFromDevice.emplace_back(data, std::min(length, kAppMessageSize));
  return true;
}

}  // namespace USB

// The simulator's radio starts and hears nobody: the neighbours are pretended (CardenzaSim::Input::SetLinkNeighbour).
namespace Link {

bool Start()
{
  if (!g_linkRadio) return false;
  g_link.running = true;
  g_link.milliBpm = 120000;
  g_link.beatZeroMicros = LinkNow();
  return true;
}

void Stop() { g_link.running = false; g_link.playing = false; }
void Tick() {}

Status GetStatus()
{
  Status status = g_link;
  if (!status.running) return Status{};
  std::size_t linked = 0;
  for (std::size_t index = 0; index < status.peerCount; ++index) linked += status.peers[index].linked ? 1 : 0;
  status.members = linked != 0 ? linked + 1 : 0;
  status.inStep = linked != 0;
  std::string("SYNTH E3FC").copy(status.name, sizeof(status.name) - 1);
  // A question and a yes without an answer end by themselves, as on the board.
  static std::uint32_t offer = 0, waiting = 0;
  static std::int64_t offerAt = 0, waitingAt = 0;
  const std::int64_t now = LinkNow();
  const auto left = [&](std::uint32_t id, std::uint32_t& last, std::int64_t& at) {
    if (id != last) { last = id; at = now; }
    return id == 0 ? 0u : static_cast<std::uint32_t>(std::max<std::int64_t>(0, kAskMs - (now - at) / 1000));
  };
  status.offerLeftMs = left(status.offer, offer, offerAt);
  status.waitingLeftMs = left(status.waiting, waiting, waitingAt);
  if (status.offer != 0 && status.offerLeftMs == 0) status.offer = g_link.offer = 0;
  if (status.waiting != 0 && status.waitingLeftMs == 0) status.waiting = g_link.waiting = 0;
  return status;
}

void SetTempo(std::uint32_t milliBpm)
{
  if (milliBpm == 0 || milliBpm == g_link.milliBpm) return;
  const std::int64_t now = LinkNow();
  const double beat = static_cast<double>(now - g_link.beatZeroMicros) * g_link.milliBpm / 60e9;
  g_link.milliBpm = milliBpm;
  g_link.beatZeroMicros = now - static_cast<std::int64_t>(beat * 60e9 / milliBpm);
}

void Play()
{
  if (g_link.playing) return;
  g_link.playing = true;
  g_link.beatZeroMicros = LinkNow();
}

void StopPlaying() { g_link.playing = false; }

void Agree(std::uint32_t id)
{
  Peer* const peer = LinkPeer(id);
  if (peer == nullptr || peer->linked) return;
  peer->refused = false;
  if (g_link.offer == id) g_link.offer = 0;
  if (g_neighbourAgrees[peer - g_link.peers]) LinkPeers(*peer);
  else g_link.waiting = id;
}

void Refuse(std::uint32_t id)
{
  if (Peer* const peer = LinkPeer(id); peer != nullptr) g_neighbourAgrees[peer - g_link.peers] = false;
  if (g_link.offer == id) g_link.offer = 0;
  if (g_link.waiting == id) g_link.waiting = 0;
}

void Leave()
{
  for (Peer& peer : g_link.peers) peer.linked = false;
}

}  // namespace Link

// No community in the simulator.
namespace Community {

Status GetStatus()
{
  return Status{};
}

}  // namespace Community

// The simulator's console is the terminal: its log holds what comes through Write (the system's own
// lines, tests), in a ring like the device's.
namespace Log {

namespace {

constexpr std::size_t kRingBytes = 64 * 1024;
std::mutex g_logMutex;
std::string g_log;          // not taken yet, oldest first
std::size_t g_logLost = 0;  // dropped before anyone took it

}  // namespace

std::size_t Take(char* destination, std::size_t capacity, std::size_t& lost)
{
  std::lock_guard<std::mutex> lock(g_logMutex);
  lost = g_logLost;
  g_logLost = 0;
  const std::size_t count = std::min(capacity, g_log.size());
  std::copy_n(g_log.data(), count, destination);
  g_log.erase(0, count);
  return count;
}

std::size_t Pending()
{
  std::lock_guard<std::mutex> lock(g_logMutex);
  return g_log.size();
}

}  // namespace Log

namespace Background {
bool Run(void (*)()) { return false; }
}  // namespace Background

namespace Log {

void Write(std::string_view line)
{
  std::lock_guard<std::mutex> lock(g_logMutex);
  g_log.append(line.data(), line.size());
  if (line.empty() || line.back() != '\n') g_log.push_back('\n');
  if (g_log.size() > kRingBytes)
  {
    g_logLost += g_log.size() - kRingBytes;
    g_log.erase(0, g_log.size() - kRingBytes);
  }
}

}  // namespace Log

namespace Buttons {

bool HomePressed() {
  return homeButtonPressed;
}

}  // namespace Buttons

namespace LED {

void BeginFrame() { keyboardLedFrames.BeginFrame(); }
void Present() { (void)keyboardLedFrames.Present(); }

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

  (void)keyboardLedFrames.SetKey(row, column, brightness);
}

void Clear() {
  (void)keyboardLedFrames.Fill(kBrightnessOff);
}

void Fill(std::uint8_t brightness) {
  (void)keyboardLedFrames.Fill(brightness);
}

void SetGlobalBrightness(std::uint8_t brightness) {
  (void)keyboardLedFrames.SetMaster(brightness);
}

std::uint8_t GlobalBrightness() {
  return keyboardLedFrames.Current().master;
}

void SetEnabled(bool enabled) {
  (void)keyboardLedFrames.SetEnabled(enabled);
}

bool Enabled() {
  return keyboardLedFrames.Current().enabled;
}

}  // namespace LED

std::string Name() {
#if defined(__EMSCRIPTEN__)
  return "CardenzaWeb";  // Devices/CardenzaWeb reuses this facade in the browser.
#else
  return "CardenzaSim";
#endif
}

std::string BackendName() {
#if defined(__EMSCRIPTEN__)
  return "sim-web";
#else
  return "sim-host";
#endif
}

bool Init() {
  // The card folders themselves belong to the OS storage protocol (os::storage).
  (void)Storage::Mount();
  return true;
}

void Start() {}

}  // namespace Device
