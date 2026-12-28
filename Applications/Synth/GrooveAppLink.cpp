// Playing in step with devices nearby (Device::Link, SETUP > LINK): who starts and stops, whose tempo it is, and when
// the radio may run. It is on by default, on every screen, and by itself it only listens for company: it goes for as long
// as this device plays (22 KB of internal RAM, and at full load more than half of the render's dropouts) and comes back
// once it rests. In a group it stays, and the sequencer's transport is on the link's clock.
#include "Applications/Synth/GrooveApp.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>

#include "Devices/Device.h"
#include "Library/Memory/Memory.h"
#include "OS/Storage/DeviceSettings.h"

namespace apps {

namespace {

// The radio takes 22 KB of internal RAM; the voices, the effects and the card need the rest.
constexpr std::size_t kLinkHeapBytes = 22 * 1024 + 24 * 1024;
constexpr std::uint32_t kLinkRetryMs = 2000;
constexpr std::uint32_t kLinkFailedRetryMs = 30000;  // a radio that does not start holds the screen up at every try
// No key for this long, and nothing plays: the radio's start (some 30 ms in which the clock is late) meets no note.
constexpr std::uint32_t kLinkRestMs = 1500;
// Worth a line in the log: closer than side by side (-15 to -17 dBm), whether it then asks (-8) or not.
constexpr int kLinkCloseDbm = -14;
constexpr int kLinkApartDbm = -22;
// The shared beat moved further than any measuring does: someone started again, or this device came to another group.
constexpr std::int64_t kLinkJumpMicros = 30000;

std::uint16_t WholeBpm(std::uint32_t milliBpm) { return static_cast<std::uint16_t>((milliBpm + 500) / 1000); }

}  // namespace

void GrooveApp::SetLink(bool on)
{
  os::storage::SetLinkEnabled(on);
  linkFailed_ = false;
  linkTriedAt_ = NowMs() - kLinkRetryMs;
}

bool GrooveApp::LinkOn() const { return os::storage::LinkEnabled(); }

void GrooveApp::SetLinkPlay(os::storage::LinkPlay play) { os::storage::SetLinkPlay(play); }

os::storage::LinkPlay GrooveApp::LinkPlayMode() const { return os::storage::LinkPlayMode(); }

void GrooveApp::AnswerLink(std::uint32_t peer, bool yes)
{
  yes ? Device::Link::Agree(peer) : Device::Link::Refuse(peer);
  link_ = Device::Link::GetStatus();
}

void GrooveApp::LeaveLink() { Device::Link::Leave(); }

groove::LinkInfo GrooveApp::QueryLink() const
{
  groove::LinkInfo info;
  info.status = link_;
  if (LinkOn() && !link_.running)
    info.waiting = guide_ ? groove::LinkWait::Guide
                   : linkFailed_ ? groove::LinkWait::NoRadio
                   : linkNoRoom_ || EffectsShortOfRoom() ? groove::LinkWait::Memory
                   : LinkMakesWay() || sequencer_.ClockRunning() ? groove::LinkWait::Playing
                                 : groove::LinkWait::Starting;
  return info;
}

void GrooveApp::SetPlaying(bool playing)
{
  // PLAY and STOP are everyone's, unless this device keeps its own in a group (LINK > PLAY); its start is on the
  // shared bar line either way.
  const bool own = link_.members > 1 && LinkPlayMode() == os::storage::LinkPlay::Own;
  if (playing && link_.running && LinkAlone())
  {
    // On its own clock and at once; the next frame lets the radio go.
    sequencer_.UnfollowLink();
    sequencer_.Play();
    return;
  }
  if (!link_.running || own)
  {
    if (!playing) sequencer_.Stop();
    else if (link_.running) sequencer_.PlayOnLink();
    else sequencer_.Play();
    return;
  }
  if (playing) Device::Link::Play();
  else Device::Link::StopPlaying();
  FollowLink();
}

void GrooveApp::StopLink()
{
  if (!link_.running) return;
  sequencer_.UnfollowLink();
  Device::Link::Stop();
  link_ = {};
  controller_.ServiceLinkQuestion(link_);
  linkPlayed_ = false;
  linkTriedAt_ = NowMs();
  synth::audio::RetryEffects();
}

bool GrooveApp::LinkMakesWay() const
{
  return sequencer_.Playing() || synth::audio::SampleStreamsReading() || sampler_.RecordingTrack() >= 0 || EffectsShortOfRoom();
}

bool GrooveApp::EffectsShortOfRoom() const
{
  return !synth::audio::FxBusAvailable(synth::fx::kBusDelay) || !synth::audio::FxBusAvailable(synth::fx::kBusReverb);
}

bool GrooveApp::GiveLinkRoom()
{
  if (!link_.running || !LinkAlone()) return false;
  StopLink();
  std::printf("Groove: link: the radio's memory goes to something else, %u free\n", static_cast<unsigned>(memory::FastFree()));
  return true;
}

void GrooveApp::ServiceLink(std::uint32_t now)
{
  const bool wanted = LinkOn() && !guide_;
  if (!link_.running)
  {
    if (!wanted || now - linkTriedAt_ < (linkFailed_ ? kLinkFailedRetryMs : kLinkRetryMs)) return;
    if (sequencer_.ClockRunning() || keysHeld_ > 0 || now - lastKeyAt_ < kLinkRestMs || LinkMakesWay()) return;
    linkTriedAt_ = now;
#if defined(ESP_PLATFORM)
    linkNoRoom_ = memory::FastFree() < kLinkHeapBytes;
    if (linkNoRoom_) return;
#endif
    if (!Device::Link::Start())
    {
      if (!linkFailed_) std::printf("Groove: link: the radio does not start\n");
      linkFailed_ = true;
      return;
    }
    linkFailed_ = false;
    linkBpm_ = sequencer_.Tempo();
    Device::Link::SetTempo(linkBpm_ * 1000u);
    link_ = Device::Link::GetStatus();
    linkJoins_ = link_.joins;
    if (!linkAnnounced_) std::printf("Groove: link on, internal RAM %u free\n", static_cast<unsigned>(memory::FastFree()));
    linkAnnounced_ = true;
    sequencer_.FollowLink(link_.beatZeroMicros, link_.milliBpm);
    return;
  }
  if (!wanted)
  {
    StopLink();
    std::printf("Groove: link off\n");
    linkAnnounced_ = false;
    return;
  }
  if (LinkAlone() && LinkMakesWay())
  {
    StopLink();
    return;
  }
  Device::Link::Tick();
  FollowLink();
}

// What a touch that asked nothing looked like, and one that did.
void GrooveApp::LogLinkNeighbours()
{
  for (std::size_t index = 0; index < link_.peerCount; ++index)
  {
    const Device::Link::Peer& peer = link_.peers[index];
    if (peer.id == linkClose_ && peer.rssi < kLinkApartDbm) linkClose_ = 0;
    if (peer.id != linkClose_ && !peer.linked && peer.rssi >= kLinkCloseDbm)
    {
      linkClose_ = peer.id;
      std::printf("Groove: link: %s close, %d dBm\n", peer.name, static_cast<int>(peer.rssi));
    }
    if (peer.id == link_.offer && link_.offer != linkOffer_) std::printf("Groove: link: %s asks, %d dBm\n", peer.name, static_cast<int>(peer.rssi));
  }
  linkOffer_ = link_.offer;
  // Out of reach and back: what to look for when two fell out of step.
  if (link_.members < linkMembers_ && link_.members != 0) std::printf("Groove: link: a device went silent, %u left\n", static_cast<unsigned>(link_.members));
  if (link_.members > linkMembers_ && linkMembers_ != 0) std::printf("Groove: link: %u devices\n", static_cast<unsigned>(link_.members));
  linkMembers_ = link_.members;
}

void GrooveApp::FollowLink()
{
  const Device::Link::Status before = link_;
  // A tempo changed here (BPM, TAP, a project loaded) is everyone's.
  if (const std::uint16_t bpm = sequencer_.Tempo(); bpm != linkBpm_)
  {
    linkBpm_ = bpm;
    Device::Link::SetTempo(bpm * 1000u);
  }
  link_ = Device::Link::GetStatus();
  if (const std::uint16_t bpm = WholeBpm(link_.milliBpm); bpm != linkBpm_)
  {
    sequencer_.SetTempo(bpm);
    // As the sequencer keeps it: one outside its range is not sent back as a change of ours.
    linkBpm_ = sequencer_.Tempo();
    controller_.ProjectChangedByLink();
    MarkSessionChanged(NowMs());
  }
  sequencer_.FollowLink(link_.beatZeroMicros, link_.milliBpm);
  if (link_.joins != linkJoins_)
  {
    linkJoins_ = link_.joins;
    const Device::Link::Peer* const begin = link_.peers;
    const Device::Link::Peer* const end = begin + link_.peerCount;
    // The one it was about (its frame may still say it is in no group), else any of the group.
    const Device::Link::Peer* other = std::find_if(begin, end, [&](const Device::Link::Peer& peer) { return peer.id == before.waiting; });
    if (other == end) other = std::find_if(begin, end, [](const Device::Link::Peer& peer) { return peer.linked; });
    std::printf("Groove: linked with %s, %u devices, %u BPM\n", other != end ? other->name : "?", static_cast<unsigned>(link_.members),
                static_cast<unsigned>(WholeBpm(link_.milliBpm)));
    controller_.ShowLinked(other != end ? other->name : "");
  }
  LogLinkNeighbours();
  controller_.ServiceLinkQuestion(link_);
  const bool own = link_.members > 1 && LinkPlayMode() == os::storage::LinkPlay::Own;
  const bool plays = sequencer_.Playing();
  if (own)
  {
    linkPlayed_ = plays;
    return;
  }
  // Alone, a stop of the app's own (a project loaded, everything silenced) is the timeline's too; in a group this
  // device comes back in on the next bar line.
  if (linkPlayed_ && !plays && link_.playing && link_.members <= 1)
  {
    Device::Link::StopPlaying();
    link_ = Device::Link::GetStatus();
  }
  // Moved under the transport by more than measuring does: from the next bar line again.
  const bool moved = before.running && before.milliBpm == link_.milliBpm && std::llabs(link_.beatZeroMicros - before.beatZeroMicros) > kLinkJumpMicros;
  if (plays && (!link_.playing || moved)) sequencer_.Stop();
  if (link_.playing) sequencer_.PlayOnLink();
  linkPlayed_ = link_.playing;
}

}  // namespace apps
