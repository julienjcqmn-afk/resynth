// Smoke test of the whole plug-in without a host:
//   resynth_plugin_test sample.wav [window.png]
// loads the sample, waits for the analysis, plays a note and the A/B preview, checks the audio, saves and restores
// the state into a second instance, times 16 voices, and (optionally) saves a screenshot of the window.
#include <chrono>
#include <cstdio>
#include "../plugin/Processor.h"

using namespace resynth;

static int failures = 0;
static void check(bool ok, const char* what) {
  std::printf("  %s %s\n", ok ? "PASS" : "FAIL", what);
  if (!ok) ++failures;
}

struct Stats { float peak = 0; bool finite = true; };
static Stats run(Processor& p, int blocks, juce::MidiBuffer first = {}) {
  Stats s;
  juce::AudioBuffer<float> buf(2, 512);
  for (int b = 0; b < blocks; ++b) {
    juce::MidiBuffer midi;
    if (b == 0) midi = first;
    p.processBlock(buf, midi);
    for (int c = 0; c < 2; ++c)
      for (int i = 0; i < 512; ++i) {
        const float v = buf.getSample(c, i);
        if (!std::isfinite(v)) s.finite = false;
        s.peak = std::max(s.peak, std::abs(v));
      }
  }
  return s;
}

int main(int argc, char** argv) {
  if (argc < 2) { std::fprintf(stderr, "usage: resynth_plugin_test sample.wav [window.png]\n"); return 2; }
  juce::ScopedJuceInitialiser_GUI gui;
  Processor proc;
  proc.setRateAndBufferSizeDetails(48000, 512);
  proc.prepareToPlay(48000, 512);

  std::printf("load + analyse\n");
  check(proc.loadSample(juce::File("/nonexistent.wav")).isNotEmpty(), "a missing file gives an error");
  const auto err = proc.loadSample(juce::File(juce::String(argv[1])));
  check(err.isEmpty(), "sample loads");
  const auto t0 = std::chrono::steady_clock::now();
  for (int i = 0; i < 1200 && (proc.analysing()); ++i) juce::MessageManager::getInstance()->runDispatchLoopUntil(50);
  const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  check(!proc.analysing() && proc.info().match >= 0, "analysis finishes");
  std::printf("    match %.1f%%  kind '%s'  root %.2f  (%.1f s)\n", proc.info().match, proc.info().kind.toRawUTF8(),
              proc.info().detail.root_note, secs);
  check(std::abs(proc.apvts.getRawParameterValue("tone_db")->load() - float(proc.info().detail.tone_db)) < 0.01f ||
            !proc.info().detail.has_tone(), "knobs set to the measured values");

  std::printf("audio\n");
  const int root = int(std::lround(proc.info().detail.root_note));
  juce::MidiBuffer on;
  on.addEvent(juce::MidiMessage::noteOn(1, juce::jlimit(0, 127, root), 1.0f), 10);
  const auto note = run(proc, 100, on);
  check(note.finite && note.peak > 0.01f, "a note plays (finite, audible)");
  check(note.peak < 8.0f, "no runaway level");
  juce::MidiBuffer off; off.addEvent(juce::MidiMessage::allSoundOff(1), 0);
  run(proc, 4, off);
  proc.previewOriginal();
  const auto a = run(proc, 60);
  check(a.finite && a.peak > 0.01f, "A/B: the original plays");
  proc.previewSynth();
  const auto b = run(proc, 60);
  check(b.finite && b.peak > 0.01f, "A/B: the synth plays");

  std::printf("state\n");
  juce::MemoryBlock state;
  proc.getStateInformation(state);
  proc.apvts.getParameter("drive")->setValueNotifyingHost(0.7f);
  proc.getStateInformation(state);
  Processor copy;
  copy.setRateAndBufferSizeDetails(48000, 512);
  copy.prepareToPlay(48000, 512);
  copy.setStateInformation(state.getData(), int(state.getSize()));
  check(copy.info().detail.partials.size() == proc.info().detail.partials.size(), "restored: partials");
  check(std::abs(copy.apvts.getRawParameterValue("drive")->load() - proc.apvts.getRawParameterValue("drive")->load()) < 1e-4f, "restored: knob");
  check(copy.sample() && copy.sample()->mono.size() == proc.sample()->mono.size(), "restored: sample for A/B");
  check(!copy.info().trimmed.empty(), "restored: match reference");
  copy.setStateInformation("garbage", 7);  // must be ignored
  check(copy.info().detail.partials.size() == proc.info().detail.partials.size(), "garbage state is ignored");

  std::printf("cpu\n");
  {
    juce::MidiBuffer many;
    for (int n = 0; n < 16; ++n) many.addEvent(juce::MidiMessage::noteOn(1, 36 + n * 2, 1.0f), n);
    proc.apvts.getParameter("mono")->setValueNotifyingHost(0.0f);
    const auto c0 = std::chrono::steady_clock::now();
    const auto st = run(proc, 94, many);  // ~1 s of audio
    const double cpu = std::chrono::duration<double>(std::chrono::steady_clock::now() - c0).count();
    std::printf("    16 voices: %.0f ms for 1 s of audio\n", cpu * 1000);
    check(st.finite, "16 voices stay finite");
    check(cpu < 0.5, "16 voices take under half the real time");
  }

  if (argc >= 3) {
    std::unique_ptr<juce::AudioProcessorEditor> ed(proc.createEditor());
    ed->setVisible(true);
    juce::MessageManager::getInstance()->runDispatchLoopUntil(1500);  // let the live scorer render the synth waveform
    auto img = ed->createComponentSnapshot(ed->getLocalBounds(), true, 1.0f);
    juce::File out = juce::File::getCurrentWorkingDirectory().getChildFile(argv[2]);
    out.deleteFile();
    juce::FileOutputStream os(out);
    juce::PNGImageFormat().writeImageToStream(img, os);
    std::printf("saved %s (%dx%d)\n", argv[2], img.getWidth(), img.getHeight());
  }
  std::printf(failures ? "%d FAILED\n" : "all passed\n", failures);
  return failures ? 1 : 0;
}
