// RESYNTH's window: drop zone + waveform (original vs synth), sound map (partials and noise bands), knobs.
#pragma once
#include <juce_gui_basics/juce_gui_basics.h>
#include <juce_audio_processors/juce_audio_processors.h>
#include "Processor.h"

namespace resynth {

class LiveScore;

class Look : public juce::LookAndFeel_V4 {
 public:
  Look();
  void drawRotarySlider(juce::Graphics&, int x, int y, int w, int h, float pos, float start, float end, juce::Slider&) override;
  void drawButtonBackground(juce::Graphics&, juce::Button&, const juce::Colour&, bool over, bool down) override;
  void drawToggleButton(juce::Graphics&, juce::ToggleButton&, bool over, bool down) override;
  juce::Label* createSliderTextBox(juce::Slider&) override;
};

class Editor : public juce::AudioProcessorEditor,
               public juce::FileDragAndDropTarget,
               private juce::ChangeListener,
               private juce::AudioProcessorValueTreeState::Listener,
               private juce::Timer {
 public:
  explicit Editor(Processor&);
  ~Editor() override;
  void paint(juce::Graphics&) override;
  void resized() override;
  bool isInterestedInFileDrag(const juce::StringArray& files) override;
  void filesDropped(const juce::StringArray& files, int, int) override;
  void fileDragEnter(const juce::StringArray&, int, int) override { dragOver_ = true; repaint(); }
  void fileDragExit(const juce::StringArray&) override { dragOver_ = false; repaint(); }

  // results of the background scorer
  void setLive(std::vector<float> synth, double match);

 private:
  struct Knob {
    std::unique_ptr<juce::Slider> slider;
    std::unique_ptr<juce::Label> label;
    std::unique_ptr<juce::AudioProcessorValueTreeState::SliderAttachment> attach;
    juce::String section;
  };
  void changeListenerCallback(juce::ChangeBroadcaster*) override;
  void parameterChanged(const juce::String&, float) override { dirty_ = true; }
  void timerCallback() override;
  void chooseFile();
  void refreshFromProcessor();
  void requestScore();
  void paintWave(juce::Graphics&, juce::Rectangle<int>);
  void paintMap(juce::Graphics&, juce::Rectangle<int>);

  Processor& proc_;
  Look look_;
  juce::TextButton load_{"Load sample"}, playA_{"Original"}, playB_{"Synth"}, reset_{"Reset knobs"};
  juce::ToggleButton oneShot_{"One-shot"}, mono_{"Mono"};
  std::unique_ptr<juce::AudioProcessorValueTreeState::ButtonAttachment> oneShotAttach_, monoAttach_;
  std::vector<Knob> knobs_;
  std::vector<std::pair<juce::String, juce::Rectangle<int>>> sections_;
  juce::Rectangle<int> waveArea_, mapArea_, headerArea_;
  std::unique_ptr<juce::FileChooser> chooser_;
  std::unique_ptr<LiveScore> scorer_;

  std::vector<float> original_, synth_;  // the analysed sample and the synth's version, at the sample rate
  double liveMatch_ = -1;
  std::atomic<bool> dirty_{false};  // set by parameterChanged, which hosts may call from any thread
  bool dragOver_ = false, wasAnalysing_ = false;
  juce::uint32 lastChange_ = 0;
  juce::String message_;

  JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(Editor)
};

}  // namespace resynth
