#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>

namespace device {

inline constexpr std::uint32_t kDefaultSynthAudioSampleRate = 44100;

// Renders `frameCount` frames of the synth's output, interleaved stereo (left, right: two int16 a
// frame), and returns the number of complete frames written.
using SynthAudioRenderCallback = std::size_t (*)(std::int16_t* destination, std::size_t frameCount);

struct SynthAudioRenderProvider {
  std::uint32_t sampleRate = kDefaultSynthAudioSampleRate;
  SynthAudioRenderCallback renderStereoFrames = nullptr;

  // Fills `frames` stereo frames: silence where nothing renders.
  void RenderStereo(std::int16_t* out, std::size_t frames) const
  {
    const std::size_t count = renderStereoFrames != nullptr ? (std::min)(renderStereoFrames(out, frames), frames) : 0;
    if (count < frames) std::fill(out + 2 * count, out + 2 * frames, std::int16_t{0});
  }
};

struct SynthAudioPipelineBinding {
  std::size_t engineIndex = 0;
  bool connected = false;
  bool hasNativeOutput = false;
  std::string backendName = "none";
};

void SetSynthAudioRenderProvider(SynthAudioRenderProvider provider);
SynthAudioPipelineBinding ConnectSynthAudioPipeline(std::size_t engineIndex);

}  // namespace device