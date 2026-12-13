// RESYNTH's automatable knobs. Each maps onto a field of resynth::Patch (see Processor::buildPatch).
#pragma once
#include <juce_audio_processors/juce_audio_processors.h>

namespace resynth::params {

struct Knob {
  const char* id;
  const char* name;
  const char* section;
  float lo, hi, def, centre;  // centre: value at the middle of the knob's travel (sets the skew); NaN = linear
  const char* unit;
  int decimals;
};

// order = layout order inside each section
inline const Knob knobs[] = {
    {"tune", "Tune", "PITCH", -24, 24, 0, NAN, "st", 2},
    {"key_track", "Key track", "PITCH", 0, 1, 1, NAN, "", 2},
    {"drop", "Drop", "PITCH", -48, 48, 0, NAN, "st", 1},
    {"drop_ms", "Drop time", "PITCH", 0.5f, 500, 30, 40, "ms", 1},

    {"tone_db", "Level", "TONE", -60, 12, 0, NAN, "dB", 1},
    {"bright", "Bright", "TONE", -12, 12, 0, NAN, "dB/oct", 1},
    {"tone_decay", "Decay", "TONE", 0.05f, 20, 1, 1, "x", 2},
    {"tone_attack", "Attack", "TONE", 0.05f, 20, 1, 1, "x", 2},
    {"stretch", "Stretch", "TONE", -0.1f, 0.1f, 0, NAN, "", 3},
    {"drive", "Drive", "TONE", 0, 1, 0, NAN, "", 2},

    {"noise_db", "Level", "NOISE", -60, 12, 0, NAN, "dB", 1},
    {"noise_tone", "Tone", "NOISE", -12, 12, 0, NAN, "dB/oct", 1},
    {"noise_decay", "Decay", "NOISE", 0.05f, 20, 1, 1, "x", 2},
    {"noise_attack", "Attack", "NOISE", 0.05f, 20, 1, 1, "x", 2},
    {"bursts", "Bursts", "NOISE", 1, 6, 1, NAN, "", 0},
    {"burst_ms", "Spacing", "NOISE", 2, 40, 10, NAN, "ms", 1},

    {"cutoff", "Cutoff", "FILTER", 20, 20000, 20000, 1000, "Hz", 0},
    {"reso", "Reso", "FILTER", 0, 1, 0, NAN, "", 2},
    {"fenv", "Env", "FILTER", -6, 6, 0, NAN, "oct", 1},
    {"fenv_ms", "Env time", "FILTER", 5, 3000, 150, 200, "ms", 0},

    {"attack", "Attack", "AMP", 0, 1000, 0, 20, "ms", 1},
    {"length", "Length", "AMP", 0, 5000, 0, 400, "ms", 0},
    {"release", "Release", "AMP", 5, 5000, 60, 300, "ms", 0},
    {"velocity", "Velocity", "AMP", 0, 1, 0.6f, NAN, "", 2},
    {"volume", "Volume", "AMP", -48, 12, 0, NAN, "dB", 1},
};

inline juce::NormalisableRange<float> range(const Knob& k) {
  juce::NormalisableRange<float> r(k.lo, k.hi, k.decimals == 0 ? 1.0f : 0.0f);
  if (!std::isnan(k.centre)) r.setSkewForCentre(k.centre);
  return r;
}

inline juce::AudioProcessorValueTreeState::ParameterLayout layout() {
  juce::AudioProcessorValueTreeState::ParameterLayout l;
  for (const auto& k : knobs) {
    const juce::String unit = k.unit;
    const int dec = k.decimals;
    const bool length = juce::String(k.id) == "length";
    auto attrs = juce::AudioParameterFloatAttributes().withLabel(unit).withStringFromValueFunction(
        [unit, dec, length](float v, int) {
          if (length && v < 0.5f) return juce::String("off");
          return juce::String(v, dec) + (unit.isEmpty() ? "" : " " + unit);
        });
    l.add(std::make_unique<juce::AudioParameterFloat>(juce::ParameterID{k.id, 1}, juce::String(k.section).toLowerCase() + " " + k.name,
                                                      range(k), k.def, attrs));
  }
  l.add(std::make_unique<juce::AudioParameterBool>(juce::ParameterID{"one_shot", 1}, "One-shot", true));
  l.add(std::make_unique<juce::AudioParameterBool>(juce::ParameterID{"mono", 1}, "Mono", false));
  return l;
}

}  // namespace resynth::params
