#include "Editor.h"
#include "Params.h"

namespace resynth {

namespace colours {
const juce::Colour bg{0xff0f1115}, panel{0xff171a20}, edge{0xff262a33}, text{0xffe8eaed}, dim{0xff8a909c},
    accent{0xffff5a36}, cyan{0xff3fd0e0}, track{0xff2a2f39}, good{0xff4cd27a}, ok{0xffffc542};
}

// ---------- look ----------
Look::Look() {
  using namespace colours;
  setColour(juce::ResizableWindow::backgroundColourId, bg);
  setColour(juce::Slider::textBoxTextColourId, text);
  setColour(juce::Slider::textBoxOutlineColourId, juce::Colours::transparentBlack);
  setColour(juce::Slider::textBoxBackgroundColourId, juce::Colours::transparentBlack);
  setColour(juce::TextButton::buttonColourId, track);
  setColour(juce::TextButton::textColourOffId, text);
  setColour(juce::Label::textColourId, text);
  setColour(juce::ToggleButton::textColourId, text);
  setColour(juce::ToggleButton::tickColourId, accent);
}

void Look::drawRotarySlider(juce::Graphics& g, int x, int y, int w, int h, float pos, float start, float end, juce::Slider& s) {
  using namespace colours;
  const auto r = juce::Rectangle<float>(float(x), float(y), float(w), float(h)).reduced(4);
  const float radius = std::min(r.getWidth(), r.getHeight()) / 2, cx = r.getCentreX(), cy = r.getCentreY();
  const float angle = start + pos * (end - start);
  juce::Path bgArc, valArc;
  bgArc.addCentredArc(cx, cy, radius - 3, radius - 3, 0, start, end, true);
  g.setColour(track);
  g.strokePath(bgArc, juce::PathStrokeType(4, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
  // bipolar knobs (range around 0) fill from the middle
  const double lo = s.getMinimum(), hi = s.getMaximum();
  const float from = (lo < 0 && hi > 0) ? start + float(s.valueToProportionOfLength(0)) * (end - start) : start;
  valArc.addCentredArc(cx, cy, radius - 3, radius - 3, 0, std::min(from, angle), std::max(from, angle), true);
  g.setColour(s.isEnabled() ? accent : dim);
  g.strokePath(valArc, juce::PathStrokeType(4, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
  g.setColour(panel.brighter(0.15f));
  g.fillEllipse(cx - radius + 9, cy - radius + 9, (radius - 9) * 2, (radius - 9) * 2);
  juce::Path needle;
  needle.addRoundedRectangle(-1.5f, -(radius - 10), 3.0f, radius * 0.45f, 1.5f);
  g.setColour(text);
  g.fillPath(needle, juce::AffineTransform::rotation(angle).translated(cx, cy));
}

void Look::drawButtonBackground(juce::Graphics& g, juce::Button& b, const juce::Colour& c, bool over, bool down) {
  auto r = b.getLocalBounds().toFloat().reduced(0.5f);
  auto col = c;
  if (down) col = col.brighter(0.2f);
  else if (over) col = col.brighter(0.08f);
  g.setColour(col);
  g.fillRoundedRectangle(r, 6);
}

void Look::drawToggleButton(juce::Graphics& g, juce::ToggleButton& b, bool over, bool) {
  using namespace colours;
  const auto r = b.getLocalBounds().toFloat();
  const auto box = juce::Rectangle<float>(r.getX() + 2, r.getCentreY() - 9, 34, 18);
  g.setColour(b.getToggleState() ? accent : track.brighter(over ? 0.1f : 0.0f));
  g.fillRoundedRectangle(box, 9);
  g.setColour(text);
  const float kx = b.getToggleState() ? box.getRight() - 16 : box.getX() + 2;
  g.fillEllipse(kx, box.getY() + 2, 14, 14);
  g.setFont(juce::FontOptions(13.0f));
  g.drawText(b.getButtonText(), r.withTrimmedLeft(44), juce::Justification::centredLeft);
}

juce::Label* Look::createSliderTextBox(juce::Slider& s) {
  auto* l = LookAndFeel_V4::createSliderTextBox(s);
  l->setFont(juce::FontOptions(12.0f));
  l->setJustificationType(juce::Justification::centred);
  return l;
}

// ---------- live score: renders the synth and scores it against the sample, off the message thread ----------
class LiveScore : public juce::Thread {
 public:
  explicit LiveScore(Editor& e) : juce::Thread("RESYNTH score"), editor_(&e) { startThread(juce::Thread::Priority::low); }
  ~LiveScore() override { stopThread(5000); }
  void request(const Patch& p, std::shared_ptr<const std::vector<double>> ref, double rate) {
    {
      const juce::ScopedLock sl(cs_);
      patch_ = p; ref_ = std::move(ref); rate_ = rate; pending_ = true;
    }
    notify();
  }
  void run() override {
    while (!threadShouldExit()) {
      Patch p; std::shared_ptr<const std::vector<double>> ref; double rate = 48000;
      bool have = false;
      {
        const juce::ScopedLock sl(cs_);
        if (pending_) { p = patch_; ref = ref_; rate = rate_; pending_ = false; have = true; }
      }
      if (!have) { wait(-1); continue; }  // request() notifies; a notify that came early leaves the event set
      const double secs = ref ? std::max(0.05, double(ref->size()) / rate) : 1.0;
      const auto synth = render_note(p, rate, std::min(secs, 6.0), p.root_note);
      double match = -1;
      if (ref && !ref->empty()) match = match_score(*ref, p, rate);
      std::vector<float> s(synth.begin(), synth.end());
      auto target = editor_;
      juce::MessageManager::callAsync([target, s = std::move(s), match]() mutable {
        if (target) target->setLive(std::move(s), match);
      });
    }
  }

 private:
  juce::Component::SafePointer<Editor> editor_;
  juce::CriticalSection cs_;
  Patch patch_;
  std::shared_ptr<const std::vector<double>> ref_;
  double rate_ = 0;
  bool pending_ = false;
};

// ---------- editor ----------

Editor::Editor(Processor& p) : AudioProcessorEditor(p), proc_(p) {
  setLookAndFeel(&look_);
  for (const auto& k : params::knobs) {
    Knob kn;
    kn.section = k.section;
    kn.slider = std::make_unique<juce::Slider>(juce::Slider::RotaryHorizontalVerticalDrag, juce::Slider::TextBoxBelow);
    kn.slider->setTextBoxStyle(juce::Slider::TextBoxBelow, false, 84, 18);
    kn.slider->setPopupDisplayEnabled(false, false, nullptr);
    kn.label = std::make_unique<juce::Label>(juce::String(), k.name);
    kn.label->setJustificationType(juce::Justification::centred);
    kn.label->setFont(juce::FontOptions(12.5f));
    kn.label->setColour(juce::Label::textColourId, colours::dim);
    addAndMakeVisible(*kn.slider);
    addAndMakeVisible(*kn.label);
    kn.attach = std::make_unique<juce::AudioProcessorValueTreeState::SliderAttachment>(proc_.apvts, k.id, *kn.slider);
    proc_.apvts.addParameterListener(k.id, this);
    knobs_.push_back(std::move(kn));
  }
  for (auto* b : {&oneShot_, &mono_}) addAndMakeVisible(*b);
  oneShotAttach_ = std::make_unique<juce::AudioProcessorValueTreeState::ButtonAttachment>(proc_.apvts, "one_shot", oneShot_);
  monoAttach_ = std::make_unique<juce::AudioProcessorValueTreeState::ButtonAttachment>(proc_.apvts, "mono", mono_);
  oneShot_.setTooltip("On: every note plays out fully. Off: releasing the key fades the sound (Release).");
  mono_.setTooltip("On: a new note cuts the previous one (typical for 808s).");
  for (auto* b : {&load_, &playA_, &playB_, &reset_}) addAndMakeVisible(*b);
  playA_.setColour(juce::TextButton::buttonColourId, colours::track.brighter(0.05f));
  playB_.setColour(juce::TextButton::buttonColourId, colours::accent);
  load_.onClick = [this] { chooseFile(); };
  playA_.onClick = [this] { proc_.previewOriginal(); };
  playB_.onClick = [this] { proc_.previewSynth(); };
  reset_.onClick = [this] { proc_.resetKnobs(); };
  reset_.setTooltip("Put every knob back where the analysis set it");
  proc_.changes.addChangeListener(this);
  scorer_ = std::make_unique<LiveScore>(*this);
  setSize(1000, 676);
  refreshFromProcessor();
  startTimerHz(15);
}

Editor::~Editor() {
  for (const auto& k : params::knobs) proc_.apvts.removeParameterListener(k.id, this);
  proc_.changes.removeChangeListener(this);
  scorer_.reset();
  setLookAndFeel(nullptr);
}

void Editor::chooseFile() {
  chooser_ = std::make_unique<juce::FileChooser>("Choose a sample", juce::File(), "*.wav;*.aif;*.aiff;*.flac;*.ogg;*.mp3");
  chooser_->launchAsync(juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles, [this](const juce::FileChooser& fc) {
    const auto f = fc.getResult();
    if (f.existsAsFile()) { message_ = proc_.loadSample(f); repaint(); }
  });
}

bool Editor::isInterestedInFileDrag(const juce::StringArray& files) {
  for (const auto& f : files)
    if (juce::File(f).hasFileExtension("wav;aif;aiff;flac;ogg;mp3")) return true;
  return false;
}

void Editor::filesDropped(const juce::StringArray& files, int, int) {
  dragOver_ = false;
  for (const auto& f : files) {
    const juce::File file(f);
    if (file.hasFileExtension("wav;aif;aiff;flac;ogg;mp3")) { message_ = proc_.loadSample(file); break; }
  }
  repaint();
}

void Editor::changeListenerCallback(juce::ChangeBroadcaster*) { refreshFromProcessor(); }

void Editor::refreshFromProcessor() {
  const auto& info = proc_.info();
  original_.assign(info.trimmed.begin(), info.trimmed.end());
  if (original_.size() > size_t(6 * info.rate)) original_.resize(size_t(6 * info.rate));
  liveMatch_ = info.match;
  if (!proc_.lastError().isEmpty()) message_ = proc_.lastError();
  else if (!proc_.analysing()) message_.clear();
  requestScore();
  repaint();
}

void Editor::requestScore() {
  const auto& info = proc_.info();
  std::shared_ptr<const std::vector<double>> ref;
  if (!info.trimmed.empty()) ref = std::make_shared<const std::vector<double>>(info.trimmed);
  scorer_->request(proc_.currentPatch(), ref, info.trimmed.empty() ? 48000.0 : info.rate);
}

void Editor::setLive(std::vector<float> synth, double match) {
  synth_ = std::move(synth);
  if (match >= 0) liveMatch_ = match;
  repaint(waveArea_.getUnion(headerArea_).getUnion(mapArea_));
}

void Editor::timerCallback() {
  const bool busy = proc_.analysing();
  if (busy || busy != wasAnalysing_) repaint(headerArea_.getUnion(waveArea_));
  wasAnalysing_ = busy;
  if (dirty_.exchange(false)) {
    lastChange_ = juce::Time::getMillisecondCounter();
    repaint(mapArea_);
  }
  if (lastChange_ && juce::Time::getMillisecondCounter() - lastChange_ > 250) {
    lastChange_ = 0;
    requestScore();
  }
}

// ---------- painting ----------
void Editor::paint(juce::Graphics& g) {
  using namespace colours;
  g.fillAll(bg);
  const auto& info = proc_.info();
  // header
  g.setColour(text);
  g.setFont(juce::FontOptions(28.0f, juce::Font::bold));
  g.drawText("RESYNTH", headerArea_.getX(), headerArea_.getY() + 6, 200, 32, juce::Justification::left);
  g.setFont(juce::FontOptions(13.0f));
  juce::String sub;
  if (proc_.analysing()) sub = "Listening to " + (proc_.sample() ? proc_.sample()->name : juce::String()) + " ...";
  else if (info.match >= 0) sub = info.name + "  -  " + info.kind;
  else sub = "Drop a sample (808, kick, snare, hat, clap, pluck, bell, bass ...)";
  g.setColour(message_.isNotEmpty() ? accent : dim);
  g.drawText(message_.isNotEmpty() ? message_ : sub, headerArea_.getX(), headerArea_.getY() + 38, 372, 18, juce::Justification::left, true);
  // match badge
  const auto badge = juce::Rectangle<int>(headerArea_.getRight() - 132, headerArea_.getY() + 6, 132, 50);
  g.setColour(panel);
  g.fillRoundedRectangle(badge.toFloat(), 8);
  g.setFont(juce::FontOptions(11.0f, juce::Font::bold));
  g.setColour(dim);
  g.drawText("MATCH", badge.withTrimmedTop(5).withHeight(14), juce::Justification::centred);
  juce::String val = "--";
  juce::Colour vc = dim;
  if (proc_.analysing()) { val = juce::String(int(proc_.progress() * 100)) + "%"; vc = cyan; }
  else if (liveMatch_ >= 0) { val = juce::String(liveMatch_, 1) + "%"; vc = liveMatch_ >= 90 ? good : liveMatch_ >= 75 ? ok : accent; }
  g.setColour(vc);
  g.setFont(juce::FontOptions(24.0f, juce::Font::bold));
  g.drawText(val, badge.withTrimmedTop(18), juce::Justification::centred);
  if (proc_.analysing()) {
    g.setColour(cyan);
    g.fillRect(badge.getX() + 10, badge.getBottom() - 5, int((badge.getWidth() - 20) * proc_.progress()), 2);
  }

  paintWave(g, waveArea_);
  paintMap(g, mapArea_);

  // knob panels
  for (const auto& [name, r] : sections_) {
    g.setColour(panel);
    g.fillRoundedRectangle(r.toFloat(), 8);
    g.setColour(dim);
    g.setFont(juce::FontOptions(11.0f, juce::Font::bold));
    g.drawText(name, r.getX() + 12, r.getY() + 6, 200, 14, juce::Justification::left);
  }
  // sound info, next to the AMP section
  if (!sections_.empty()) {
    const auto r = sections_.back().second;
    const auto box = juce::Rectangle<int>(r.getRight() + 12, r.getY(), getWidth() - 14 - (r.getRight() + 12), r.getHeight());
    g.setColour(panel);
    g.fillRoundedRectangle(box.toFloat(), 8);
    g.setColour(dim);
    g.setFont(juce::FontOptions(11.0f, juce::Font::bold));
    g.drawText("SOUND", box.getX() + 12, box.getY() + 6, 200, 14, juce::Justification::left);
    const Patch& d = info.detail;
    static const char* names[] = {"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};
    const int nn = int(std::lround(d.root_note));
    const int cents = int(std::lround((d.root_note - nn) * 100));
    int parts = 0, bands = 0;
    for (const auto& q : d.partials) parts += q.level > 0;
    for (const auto& b : d.bands) bands += b.level > 0;
    juce::String t;
    t << "Root key  " << names[((nn % 12) + 12) % 12] << (nn / 12 - 1) << (cents ? (cents > 0 ? " +" : " ") + juce::String(cents) + " ct" : juce::String())
      << "\nPartials  " << parts << "    Noise bands  " << bands
      << "\n\nPlay the root key to hear the original pitch. Turn any knob: the match updates as you go.";
    g.setColour(text);
    g.setFont(juce::FontOptions(13.0f));
    g.drawFittedText(t, box.reduced(12).withTrimmedTop(18), juce::Justification::topLeft, 6);
  }
}

void Editor::paintWave(juce::Graphics& g, juce::Rectangle<int> area) {
  using namespace colours;
  g.setColour(panel);
  g.fillRoundedRectangle(area.toFloat(), 8);
  if (dragOver_) { g.setColour(accent); g.drawRoundedRectangle(area.toFloat().reduced(1), 8, 2); }
  auto r = area.reduced(12).withTrimmedTop(16);
  g.setColour(dim);
  g.setFont(juce::FontOptions(11.0f, juce::Font::bold));
  g.drawText("WAVEFORM", area.getX() + 12, area.getY() + 6, 100, 14, juce::Justification::left);
  g.setColour(juce::Colour(0xffb9bec8));
  g.drawText("original", area.getRight() - 160, area.getY() + 6, 70, 14, juce::Justification::right);
  g.setColour(cyan);
  g.drawText("synth", area.getRight() - 80, area.getY() + 6, 68, 14, juce::Justification::right);
  if (original_.empty() && synth_.empty()) {
    g.setColour(dim);
    g.setFont(juce::FontOptions(15.0f));
    g.drawText(proc_.analysing() ? "Listening ..." : "Drop a sample here, or click Load sample", r, juce::Justification::centred);
    return;
  }
  const size_t len = std::max(original_.size(), synth_.size());
  float peak = 1e-6f;
  for (float v : original_) peak = std::max(peak, std::abs(v));
  for (float v : synth_) peak = std::max(peak, std::abs(v));
  const float mid = float(r.getCentreY()), half = r.getHeight() / 2.0f - 2;
  auto draw = [&](const std::vector<float>& w, juce::Colour c, bool fill) {
    if (w.empty()) return;
    juce::Path top, path;
    const int W = r.getWidth();
    std::vector<float> hi(size_t(W), 0), lo(size_t(W), 0);
    for (int x = 0; x < W; ++x) {
      const size_t a = size_t(double(x) / W * len), b = std::max(a + 1, size_t(double(x + 1) / W * len));
      float mx = 0, mn = 0;
      for (size_t i = a; i < b && i < w.size(); ++i) { mx = std::max(mx, w[i]); mn = std::min(mn, w[i]); }
      hi[size_t(x)] = mx; lo[size_t(x)] = mn;
    }
    path.startNewSubPath(float(r.getX()), mid);
    for (int x = 0; x < W; ++x) path.lineTo(float(r.getX() + x), mid - hi[size_t(x)] / peak * half);
    for (int x = W - 1; x >= 0; --x) path.lineTo(float(r.getX() + x), mid - lo[size_t(x)] / peak * half);
    path.closeSubPath();
    if (fill) { g.setColour(c); g.fillPath(path); }
    else { g.setColour(c); g.strokePath(path, juce::PathStrokeType(1.0f)); }
  };
  draw(original_, juce::Colour(0xffb9bec8).withAlpha(0.35f), true);
  draw(synth_, cyan.withAlpha(0.9f), false);
}

void Editor::paintMap(juce::Graphics& g, juce::Rectangle<int> area) {
  using namespace colours;
  g.setColour(panel);
  g.fillRoundedRectangle(area.toFloat(), 8);
  g.setColour(dim);
  g.setFont(juce::FontOptions(11.0f, juce::Font::bold));
  g.drawText("SOUND MAP", area.getX() + 12, area.getY() + 6, 100, 14, juce::Justification::left);
  g.setColour(cyan);
  g.drawText("partials", area.getRight() - 150, area.getY() + 6, 70, 14, juce::Justification::right);
  g.setColour(accent);
  g.drawText("noise", area.getRight() - 72, area.getY() + 6, 60, 14, juce::Justification::right);
  const auto r = area.reduced(12).withTrimmedTop(18).withTrimmedBottom(12);
  const Patch p = proc_.currentPatch();
  auto xOf = [&](double hz) { return float(r.getX() + r.getWidth() * std::log(std::clamp(hz, 20.0, 20000.0) / 20.0) / std::log(1000.0)); };
  const float floorDb = -60;
  auto yOf = [&](double db) { return float(r.getBottom() - r.getHeight() * std::clamp((db - floorDb) / -floorDb, 0.0, 1.0)); };
  g.setColour(edge);
  for (double f : {100.0, 1000.0, 10000.0}) g.drawVerticalLine(int(xOf(f)), float(r.getY()), float(r.getBottom()));
  g.setColour(dim);
  g.setFont(juce::FontOptions(10.0f));
  g.drawText("100", int(xOf(100)) + 2, r.getBottom(), 40, 12, juce::Justification::left);
  g.drawText("1k", int(xOf(1000)) + 2, r.getBottom(), 40, 12, juce::Justification::left);
  g.drawText("10k", int(xOf(10000)) + 2, r.getBottom(), 40, 12, juce::Justification::left);
  // loudness (RMS) relative to the loudest element: a partial's RMS is level/sqrt2; a noise band's is its level
  // times the share of the spectrum it lets through (two band-pass stages: ~0.45 x centre frequency wide)
  double top = 1e-9;
  std::vector<std::pair<double, double>> parts, bands;  // (hz, amplitude)
  // where the partials sound when the root key is played (Tune shifts them)
  const double tune = proc_.info().detail.root_note - p.root_note;
  const double root_hz = 440.0 * std::pow(2.0, (proc_.info().detail.root_note - 69.0 + tune) / 12.0);
  for (const auto& q : p.partials) {
    if (q.level <= 0) continue;
    const double ratio = std::pow(q.ratio, 1 + p.stretch);
    const double a = q.level * std::pow(10.0, (p.tone_db + p.brightness * std::log2(ratio)) / 20) * 0.7071;
    parts.push_back({root_hz * ratio, a});
    top = std::max(top, a);
  }
  for (int k = 0; k < kBands; ++k) {
    const auto& b = p.bands[size_t(k)];
    if (b.level <= 0) continue;
    const double fc = band_center_hz(k);
    const double a = b.level * std::pow(10.0, (p.noise_db + p.noise_tone * std::log2(fc / 1000)) / 20) * std::sqrt(0.45 * fc / 24000.0);
    bands.push_back({fc, a});
    top = std::max(top, a);
  }
  for (const auto& [hz, a] : bands) {
    const float x0 = xOf(hz / std::pow(2.0, 0.29)), x1 = xOf(hz * std::pow(2.0, 0.29));
    const float y = yOf(20 * std::log10(a / top));
    g.setColour(accent.withAlpha(0.35f));
    g.fillRect(juce::Rectangle<float>(x0 + 1, y, x1 - x0 - 2, float(r.getBottom()) - y));
  }
  for (const auto& [hz, a] : parts) {
    const float x = xOf(hz), y = yOf(20 * std::log10(a / top));
    g.setColour(cyan);
    g.fillRect(juce::Rectangle<float>(x - 1, y, 2.5f, float(r.getBottom()) - y));
    g.fillEllipse(x - 3, y - 3, 6, 6);
  }
  if (parts.empty() && bands.empty()) {
    g.setColour(dim);
    g.setFont(juce::FontOptions(13.0f));
    g.drawText("The partials and noise bands of the sound show up here", r, juce::Justification::centred);
  }
}

// ---------- layout ----------
void Editor::resized() {
  const int margin = 14, cellW = 92, cellH = 104, pad = 10, titleH = 20;
  headerArea_ = juce::Rectangle<int>(margin + 6, 4, getWidth() - 2 * margin - 6, 60);
  {
    int x = 404;
    for (auto* b : {&load_, &playA_, &playB_, &reset_}) {
      const int w = b == &reset_ ? 104 : b == &load_ ? 110 : 96;
      b->setBounds(x, 18, w, 32);
      x += w + 8;
    }
  }
  const int dispY = 72, dispH = 186;
  waveArea_ = juce::Rectangle<int>(margin, dispY, 590, dispH);
  mapArea_ = juce::Rectangle<int>(waveArea_.getRight() + 12, dispY, getWidth() - margin - waveArea_.getRight() - 12, dispH);

  sections_.clear();
  const std::vector<std::vector<const char*>> rows = {{"PITCH", "TONE"}, {"NOISE", "FILTER"}, {"AMP"}};
  int y = dispY + dispH + 12;
  for (const auto& row : rows) {
    int x = margin;
    for (const char* sec : row) {
      std::vector<Knob*> ks;
      for (auto& k : knobs_) if (k.section == sec) ks.push_back(&k);
      const int extra = juce::String(sec) == "AMP" ? 110 : 0;  // the two switches
      const int w = int(ks.size()) * cellW + 2 * pad + extra;
      sections_.push_back({sec, {x, y, w, cellH + titleH + 4}});
      int cx = x + pad;
      for (auto* k : ks) {
        k->label->setBounds(cx, y + titleH, cellW, 16);
        k->slider->setBounds(cx + 4, y + titleH + 16, cellW - 8, cellH - 18);
        cx += cellW;
      }
      if (extra) {
        oneShot_.setBounds(cx + 6, y + titleH + 22, extra - 8, 26);
        mono_.setBounds(cx + 6, y + titleH + 58, extra - 8, 26);
      }
      x += w + 12;
    }
    y += cellH + titleH + 4 + 10;
  }
}

}  // namespace resynth
