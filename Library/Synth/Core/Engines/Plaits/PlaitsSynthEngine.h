#pragma once

#include <array>
#include <cstddef>

#include "Library/Synth/Core/PagedSynthEngine.h"

namespace synth {

// The Plaits macro oscillator (Emilie Gillet's, Library/third_party/eurorack), MACRO on screen: one
// oscillator model per track, shaped by HARMONICS, TIMBRE and MORPH, through its low-pass gate. The
// audio side is Library/Synth/Audio/Plaits/PlaitsTrack: it keeps no presets, every value is sent.
//
// The models in the order plaits::Voice registers them, which is what "osc.model" counts in: the eight
// of firmware 1.2 first, then the sixteen original ones. The names are the screen's (a cell's width).
inline constexpr std::size_t kPlaitsModelCount = 24;
inline constexpr std::array<const char*, kPlaitsModelCount> kPlaitsModelNames{{
    "VA VCF", "PHASE", "6OP A", "6OP B", "6OP C", "TERRAIN", "ENSEMBLE", "CHIP",
    "ANALOG", "SHAPER", "FM", "GRAIN", "ADDITIVE", "WTABLE", "CHORD", "SPEECH",
    "SWARM", "NOISE", "PARTICLE", "STRING", "MODAL", "KICK", "SNARE", "HIHAT"}};

// Models that carry an envelope of their own, which Plaits' low-pass gate leaves alone: the 6-operator
// banks (their patch's envelopes follow the key), the chiptune voices (TIMBRE ENV), the string, the
// modal resonator and the three drums.
constexpr bool PlaitsModelHasOwnEnvelope(int model)
{
  return (model >= 2 && model <= 4) || model == 7 || model >= 19;
}

// "lpg.mode": what opens the low-pass gate.
inline constexpr int kPlaitsEnvelopeGate = 0;  // open while the key is down, DECAY is the release
inline constexpr int kPlaitsEnvelopePing = 1;  // struck at the note's start, DECAY is its length

class PlaitsSynthEngine final : public PagedSynthEngine {
public:
  PlaitsSynthEngine();

protected:
  std::string FormatParameterValue(const SynthParameterInfo& parameter) const override;
  // The audio runtime does not know the presets: every value is sent with one.
  bool ShouldSyncParameterOnPresetLoad(const SynthParameterInfo&) const override { return true; }
};

}  // namespace synth
