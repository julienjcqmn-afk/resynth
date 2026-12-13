// RESYNTH plug-in: holds the measured patch, the knobs, the dropped sample (for A/B), and plays MIDI notes.
#pragma once
#include <juce_audio_formats/juce_audio_formats.h>
#include <juce_audio_processors/juce_audio_processors.h>
#include <array>
#include <atomic>
#include <memory>
#include "../engine/resynth.h"

namespace resynth {

struct Sample {
  juce::String name;
  double rate = 44100;
  std::vector<float> mono;  // the file as loaded (up to kMaxSampleSeconds), for the A/B preview
};

// What the editor shows about the current sound; replaced as a whole (message thread only).
struct SoundInfo {
  Patch detail;                 // partials, bands, root, pitch drop shape from the analysis
  std::vector<double> trimmed;  // the analysed part of the sample (for the match score), at the sample rate
  double rate = 44100;
  double match = -1;            // -1: nothing analysed yet
  juce::String kind, name;
};

class Processor : public juce::AudioProcessor, private juce::AsyncUpdater {
 public:
  static constexpr double kMaxSampleSeconds = 20;
  static constexpr int kVoices = 16;

  Processor();
  ~Processor() override;

  // ---- analysis (message thread) ----
  // Loads an audio file and starts analysing it in the background. Returns an error text, or empty on success.
  juce::String loadSample(const juce::File& file);
  void loadSample(std::shared_ptr<const Sample> s);
  bool analysing() const { return job_ != nullptr; }
  double progress() const { return progress_.load(); }
  juce::String lastError() const { return error_; }
  const SoundInfo& info() const { return info_; }
  std::shared_ptr<const Sample> sample() const;
  Patch currentPatch() const;   // detail + knobs, as the next note will play it
  void resetKnobs();            // every knob back to what the analysis measured
  juce::ChangeBroadcaster changes;  // analysis finished, sample changed, state loaded

  // ---- A/B preview (any thread) ----
  void previewOriginal() { preview_.store(1); }
  void previewSynth() { preview_.store(2); }

  juce::AudioProcessorValueTreeState apvts;

  // ---- juce::AudioProcessor ----
  void prepareToPlay(double sampleRate, int samplesPerBlock) override;
  void releaseResources() override {}
  bool isBusesLayoutSupported(const BusesLayout& layouts) const override;
  void processBlock(juce::AudioBuffer<float>&, juce::MidiBuffer&) override;
  using AudioProcessor::processBlock;
  juce::AudioProcessorEditor* createEditor() override;
  bool hasEditor() const override { return true; }
  const juce::String getName() const override { return "RESYNTH"; }
  bool acceptsMidi() const override { return true; }
  bool producesMidi() const override { return false; }
  double getTailLengthSeconds() const override { return 0; }
  int getNumPrograms() override { return 1; }
  int getCurrentProgram() override { return 0; }
  void setCurrentProgram(int) override {}
  const juce::String getProgramName(int) override { return {}; }
  void changeProgramName(int, const juce::String&) override {}
  void getStateInformation(juce::MemoryBlock& dest) override;
  void setStateInformation(const void* data, int size) override;

 private:
  class Job;
  void handleAsyncUpdate() override;
  void applyAnalysis(const Analysis& a, const juce::String& name, double rate);
  void publishDetail(const Patch& detail);
  void buildPatch(Patch& out, const Patch& detail) const;
  float param(const char* id) const { return apvts.getRawParameterValue(id)->load(); }

  SoundInfo info_;
  std::shared_ptr<const Sample> sample_;
  std::unique_ptr<Job> job_;
  std::atomic<double> progress_{0};
  juce::String error_;

  // shared with the audio thread, swapped under the lock (the audio thread only try-locks)
  juce::SpinLock lock_;
  std::shared_ptr<const Patch> detail_;
  std::shared_ptr<const Sample> playSample_;
  // replaced sounds and samples stay here until the audio thread has let go of them, so the audio thread
  // never frees memory (message thread only)
  std::vector<std::shared_ptr<const void>> retired_;
  void retire(std::shared_ptr<const void> old);

  // audio thread only
  std::shared_ptr<const Patch> heldDetail_;  // last sound it got: used when the try-lock fails
  std::shared_ptr<const Sample> heldSample_;
  Patch patch_;
  std::array<Voice, kVoices> voices_;
  std::array<uint64_t, kVoices> age_{};
  uint64_t counter_ = 0;
  uint32_t seed_ = 1;
  std::vector<float> mix_;
  double rate_ = 48000;
  std::atomic<int> preview_{0};
  std::shared_ptr<const Sample> previewSample_;
  double previewPos_ = -1;

  JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(Processor)
};

}  // namespace resynth
