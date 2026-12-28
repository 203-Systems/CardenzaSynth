// Playing in step with devices nearby (Device::Link, SETUP > LINK): who starts and stops, whose tempo it is, and when
// the radio may start. While the link runs the sequencer's transport is on its clock, alone too, so a device laid on
// this one while it plays joins it in the middle of the song.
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
    info.waiting = guide_ ? groove::LinkWait::Guide : linkFailed_ ? groove::LinkWait::NoRadio : linkNoRoom_ ? groove::LinkWait::Memory : groove::LinkWait::Playing;
  return info;
}

void GrooveApp::SetPlaying(bool playing)
{
  // PLAY and STOP are everyone's, unless this device keeps its own in a group (LINK > PLAY); its start is on the
  // shared bar line either way.
  const bool own = link_.members > 1 && LinkPlayMode() == os::storage::LinkPlay::Own;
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
}

void GrooveApp::ServiceLink(std::uint32_t now)
{
  const bool wanted = LinkOn() && !guide_;
  if (!link_.running)
  {
    if (!wanted || now - linkTriedAt_ < kLinkRetryMs) return;
    // Starting the radio holds up the clock for some 30 ms: heard while something plays, so not then.
    if (sequencer_.ClockRunning()) return;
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
    std::printf("Groove: link on, internal RAM %u free\n", static_cast<unsigned>(memory::FastFree()));
    sequencer_.FollowLink(link_.beatZeroMicros, link_.milliBpm);
    return;
  }
  if (!wanted)
  {
    StopLink();
    std::printf("Groove: link off\n");
    return;
  }
  Device::Link::Tick();
  FollowLink();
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
