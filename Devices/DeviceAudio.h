#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>

namespace device {

inline constexpr std::uint32_t kDefaultSynthAudioSampleRate = 44100;

// Each callback returns the number of complete frames written.
using SynthAudioRenderCallback = std::size_t (*)(std::int16_t* destination, std::size_t frameCount);

struct SynthAudioRenderProvider {
  std::uint32_t sampleRate = kDefaultSynthAudioSampleRate;
  SynthAudioRenderCallback renderFrames = nullptr;       // One sample per frame.
  SynthAudioRenderCallback renderStereoFrames = nullptr; // Interleaved L/R.

  void RenderStereo(std::int16_t* out, std::size_t frames) const
  {
    std::size_t count = 0;
    if (renderStereoFrames)
      count = renderStereoFrames(out, frames);
    else if (renderFrames)
    {
      count = (std::min)(renderFrames(out, frames), frames);
      // Expand backwards so each input sample survives until both channels have read it.
      for (std::size_t i = count; i > 0; --i)
        out[2 * i - 2] = out[2 * i - 1] = out[i - 1];
    }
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