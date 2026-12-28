// Device::Link on the board: CardenzaHAL's 203 Link (net/link.h) under this device's name.
#include "Devices/Device.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "esp_timer.h"
#include "net/link.h"
#include "net/now.h"

// Library/Synth/Audio/Amy/AmyEmbeddedStubs.c
extern "C" void cardenza_amy_set_fast_floor_extra(std::uint32_t bytes);

namespace Device::Link {

namespace Hal = CardenzaHAL::Link;

static_assert(kMaxPeers == Hal::kMaxPeers && kAskMs == Hal::kAskMs && sizeof(Peer::name) == Hal::kNameBytes + 1);

namespace {

// The radio's 22 KB come out of what AMY leaves free (64 KB), or the voices set up after it go to PSRAM and render a
// sixth slower. What they get back here is missing where engines are switched while everything plays: with 16 KB the
// heaviest project ran dry half as often, but the live operations left 9 KB free instead of 25 (stress test, 2026-12-28).
constexpr std::uint32_t kVoiceRoomBytes = 8 * 1024;

char g_name[Hal::kNameBytes + 1] = {};

}  // namespace

bool Start()
{
  // The firmware, and the end of the board's address to tell two of them apart.
  const auto self = CardenzaHAL::Now::Self();
  std::snprintf(g_name, sizeof(g_name), "SYNTH %02X%02X", self.bytes[4], self.bytes[5]);
  if (!Hal::Start(g_name)) return false;
  cardenza_amy_set_fast_floor_extra(0u - kVoiceRoomBytes);
  return true;
}

void Stop()
{
  if (!Hal::Running()) return;
  Hal::Stop();
  cardenza_amy_set_fast_floor_extra(0);
}

void Tick() { Hal::Tick(); }
void SetTempo(std::uint32_t milliBpm) { Hal::SetTempo(milliBpm); }
void Play() { Hal::Play(); }
void StopPlaying() { Hal::StopPlaying(); }
void Agree(std::uint32_t peer) { Hal::Agree(peer); }
void Refuse(std::uint32_t peer) { Hal::Refuse(peer); }
void Leave() { Hal::Leave(); }

Status GetStatus()
{
  const Hal::Status hal = Hal::GetStatus();
  Status status;
  status.running = hal.running;
  std::memcpy(status.name, g_name, sizeof(status.name));
  status.members = hal.members;
  status.inStep = hal.inStep;
  status.joins = hal.joins;
  status.milliBpm = hal.timeline.milliBpm;
  status.playing = hal.timeline.playing;
  status.beatZeroMicros = hal.timeline.beatZeroUs - hal.offsetUs;
  status.offer = hal.offer;
  status.waiting = hal.waiting;
  status.offerLeftMs = hal.offerLeftMs;
  status.waitingLeftMs = hal.waitingLeftMs;
  status.peerCount = std::min(hal.peerCount, kMaxPeers);
  const std::int64_t now = esp_timer_get_time();
  for (std::size_t index = 0; index < status.peerCount; ++index)
  {
    const Hal::Peer& peer = hal.peers[index];
    status.peers[index].id = peer.id;
    status.peers[index].refused = peer.refused;
    std::memcpy(status.peers[index].name, peer.name, sizeof(status.peers[index].name));
    status.peers[index].rssi = peer.rssi;
    status.peers[index].linked = hal.group != 0 && peer.group == hal.group;
    status.peers[index].near = peer.near;
    status.peers[index].silentMs = static_cast<std::uint32_t>(std::max<std::int64_t>(0, now - peer.heardUs) / 1000);
  }
  return status;
}

}  // namespace Device::Link
