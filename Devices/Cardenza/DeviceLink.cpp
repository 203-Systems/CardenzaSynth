// Device::Link on the board: CardenzaHAL's 203 Link (net/link.h) under this device's name.
#include "Devices/Device.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "net/link.h"
#include "net/now.h"

namespace Device::Link {

namespace Hal = CardenzaHAL::Link;

static_assert(kMaxPeers == Hal::kMaxPeers && sizeof(Peer::name) == Hal::kNameBytes + 1);

bool Start()
{
  // The firmware, and the end of the board's address to tell two of them apart.
  const auto self = CardenzaHAL::Now::Self();
  char name[Hal::kNameBytes + 1];
  std::snprintf(name, sizeof(name), "SYNTH %02X%02X", self.bytes[4], self.bytes[5]);
  return Hal::Start(name);
}

void Stop() { Hal::Stop(); }
void Tick() { Hal::Tick(); }
void SetTempo(std::uint32_t milliBpm) { Hal::SetTempo(milliBpm); }
void Play() { Hal::Play(); }
void StopPlaying() { Hal::StopPlaying(); }
void Leave() { Hal::Leave(); }

Status GetStatus()
{
  const Hal::Status hal = Hal::GetStatus();
  Status status;
  status.running = hal.running;
  status.members = hal.members;
  status.inStep = hal.inStep;
  status.joins = hal.joins;
  status.milliBpm = hal.timeline.milliBpm;
  status.playing = hal.timeline.playing;
  status.beatZeroMicros = hal.timeline.beatZeroUs - hal.offsetUs;
  status.peerCount = std::min(hal.peerCount, kMaxPeers);
  for (std::size_t index = 0; index < status.peerCount; ++index)
  {
    const Hal::Peer& peer = hal.peers[index];
    std::memcpy(status.peers[index].name, peer.name, sizeof(status.peers[index].name));
    status.peers[index].rssi = peer.rssi;
    status.peers[index].linked = hal.group != 0 && peer.group == hal.group;
    status.peers[index].near = peer.near;
  }
  return status;
}

}  // namespace Device::Link
