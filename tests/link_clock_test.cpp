// The sequencer on a clock shared with other devices (SynthSequencer::FollowLink, PlayOnLink): two sequencers, as two
// devices, are in step whenever the second one comes in, follow a tempo change, stop and start on their own, and go
// on by themselves when the link ends. On the real clock: some seconds.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "Applications/Synth/Runtime/Sequencer/SynthSequencer.h"

namespace {

using synth::SynthSequencer;

#define CHECK(condition)                                                                  \
  do                                                                                      \
  {                                                                                       \
    if (!(condition))                                                                     \
    {                                                                                     \
      std::fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #condition); \
      std::abort();                                                                       \
    }                                                                                     \
  } while (0)

// A busy computer wakes a thread late now and then; a device's clock task does not.
constexpr std::int64_t kSlackMicros = 25000;

struct Player {
  std::mutex mutex;
  std::vector<std::int64_t> hits;  // when a note came, on ClockMicros
  std::unique_ptr<SynthSequencer> sequencer = std::make_unique<SynthSequencer>();

  Player()
  {
    sequencer->SetMidiSink(&Player::Sink, this);
    const std::uint8_t note = 60;
    CHECK(sequencer->SetStepNotes(0, 0, &note, 1, 100));  // one note a bar, on its first step
  }
  static void Sink(void* context, std::size_t, const midi::MidiPacket& packet)
  {
    auto& self = *static_cast<Player*>(context);
    if (packet.status != midi::MidiStatus::NoteOn || packet.data[2] == 0) return;
    std::lock_guard<std::mutex> lock(self.mutex);
    self.hits.push_back(static_cast<std::int64_t>(SynthSequencer::ClockMicros()));
  }
  std::vector<std::int64_t> Take()
  {
    std::lock_guard<std::mutex> lock(mutex);
    return std::exchange(hits, {});
  }
};

void Sleep(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

// Every note is on a bar line of the shared clock.
void CheckOnBars(const std::vector<std::int64_t>& hits, std::int64_t beatZero, std::uint32_t milliBpm, std::size_t atLeast)
{
  const std::int64_t bar = 4 * static_cast<std::int64_t>(60000000000ULL / milliBpm);
  CHECK(hits.size() >= atLeast);
  for (const std::int64_t hit : hits)
  {
    const std::int64_t off = (hit - beatZero) % bar;
    if (off > kSlackMicros) std::fprintf(stderr, "a note %lld us after its bar line\n", static_cast<long long>(off));
    CHECK(hit >= beatZero && off <= kSlackMicros);
  }
}

void TestInStep()
{
  Player one, two;
  constexpr std::uint32_t kFast = 300000;  // a bar is 0.8 s
  std::int64_t beatZero = static_cast<std::int64_t>(SynthSequencer::ClockMicros()) + 80000;
  one.sequencer->FollowLink(beatZero, kFast);
  two.sequencer->FollowLink(beatZero, kFast);
  one.sequencer->PlayOnLink();
  CHECK(one.sequencer->Playing());
  CHECK(one.Take().empty());  // beat 0 is still to come
  Sleep(1100);
  two.sequencer->PlayOnLink();  // in the middle of a bar: comes in on the next one, with its first step
  CHECK(two.sequencer->Playing());
  Sleep(1500);
  CheckOnBars(one.Take(), beatZero, kFast, 3);
  CheckOnBars(two.Take(), beatZero, kFast, 1);

  // The measured clock moves a little under them, then the tempo changes and the beat goes on.
  beatZero += 400;
  const std::uint32_t slower = 240000;  // a bar is 1 s
  const auto now = static_cast<std::int64_t>(SynthSequencer::ClockMicros());
  const std::int64_t beatsTimes = (now - beatZero) * (kFast / 1000);
  beatZero = now - beatsTimes / (slower / 1000);
  one.sequencer->FollowLink(beatZero, slower);
  two.sequencer->FollowLink(beatZero, slower);
  Sleep(2200);
  CheckOnBars(one.Take(), beatZero, slower, 2);
  CheckOnBars(two.Take(), beatZero, slower, 2);

  // One stops and comes back by itself.
  two.sequencer->Stop();
  CHECK(!two.sequencer->Playing());
  Sleep(50);
  (void)two.Take();
  Sleep(1100);
  CHECK(two.Take().empty());
  two.sequencer->PlayOnLink();
  Sleep(1300);
  CheckOnBars(two.Take(), beatZero, slower, 1);
  CheckOnBars(one.Take(), beatZero, slower, 2);
  // Stopped while it waited for its bar line: it never starts.
  two.sequencer->Stop();
  (void)two.Take();
  two.sequencer->FollowLink(static_cast<std::int64_t>(SynthSequencer::ClockMicros()) + 300000, slower);
  two.sequencer->PlayOnLink();
  two.sequencer->Stop();
  Sleep(500);
  CHECK(two.Take().empty() && !two.sequencer->Playing());

  // The link ends: what plays plays on, at the project's tempo.
  one.sequencer->SetTempo(240);
  one.sequencer->UnfollowLink();
  (void)one.Take();
  Sleep(1300);
  CHECK(one.sequencer->Playing() && !one.Take().empty());
}

}  // namespace

int main()
{
  TestInStep();
  std::puts("link clock: ok");
}
