#include "Processor.h"
#include "Editor.h"
#include "Params.h"

namespace resynth {

// ---------- background analysis ----------
class Processor::Job : public juce::Thread {
 public:
  Job(Processor& p, std::shared_ptr<const Sample> s) : juce::Thread("RESYNTH analysis"), proc_(p), sample_(std::move(s)) {}
  ~Job() override { stopThread(10000); }

  void run() override {
    try {
      std::vector<double> mono(sample_->mono.begin(), sample_->mono.end());
      result_ = analyze(mono, sample_->rate, [this](double v) {
        proc_.progress_.store(v);
        return !threadShouldExit();
      });
      ok_ = true;
    } catch (const std::exception& e) {
      error_ = e.what();
    }
    done_.store(true);
    if (!threadShouldExit()) proc_.triggerAsyncUpdate();
  }

  bool done() const { return done_.load(); }
  bool ok() const { return ok_; }
  const Analysis& result() const { return result_; }
  const juce::String& error() const { return error_; }
  const std::shared_ptr<const Sample>& sample() const { return sample_; }

 private:
  Processor& proc_;
  std::shared_ptr<const Sample> sample_;
  Analysis result_;
  bool ok_ = false;
  juce::String error_;
  std::atomic<bool> done_{false};
};

// ---------- setup ----------
Processor::Processor()
    : AudioProcessor(BusesProperties().withOutput("Output", juce::AudioChannelSet::stereo(), true)),
      apvts(*this, nullptr, "PARAMS", params::layout()) {
  Patch empty;  // until a sample is loaded: a plain sine with a medium decay, so the plug-in makes a sound
  empty.partials = {{1, 0.5, 2, 1.5}};
  empty.root_note = 60;
  info_.detail = empty;
  detail_ = std::make_shared<const Patch>(empty);
  patch_.partials.reserve(kMaxPartials);
}

Processor::~Processor() {
  job_.reset();  // first: the thread may still post an update while it stops
  cancelPendingUpdate();
}

bool Processor::isBusesLayoutSupported(const BusesLayout& layouts) const {
  const auto out = layouts.getMainOutputChannelSet();
  return out == juce::AudioChannelSet::mono() || out == juce::AudioChannelSet::stereo();
}

void Processor::prepareToPlay(double sampleRate, int samplesPerBlock) {
  rate_ = sampleRate > 0 ? sampleRate : 48000;
  mix_.assign(size_t(std::max(samplesPerBlock, 512)), 0.0f);
  for (auto& v : voices_) v.kill();
  previewPos_ = -1;
}

// ---------- samples and analysis ----------
juce::String Processor::loadSample(const juce::File& file) {
  juce::AudioFormatManager fm;
  fm.registerBasicFormats();
  std::unique_ptr<juce::AudioFormatReader> r(fm.createReaderFor(file));
  if (!r) return "Can't read " + file.getFileName() + " (use WAV, AIFF, FLAC, OGG or MP3)";
  if (r->sampleRate < 8000 || r->sampleRate > 384000) return "Unsupported sample rate";
  if (r->numChannels < 1 || r->numChannels > 8) return "Unsupported channel count";
  if (r->lengthInSamples <= 0) return "The file is empty";
  const auto n = int(std::min<juce::int64>(r->lengthInSamples, juce::int64(kMaxSampleSeconds * r->sampleRate)));
  juce::AudioBuffer<float> buf(int(r->numChannels), n);
  if (!r->read(&buf, 0, n, 0, true, true)) return "Can't read " + file.getFileName();
  auto s = std::make_shared<Sample>();
  s->name = file.getFileNameWithoutExtension();
  s->rate = r->sampleRate;
  s->mono.assign(size_t(n), 0.0f);
  for (int c = 0; c < buf.getNumChannels(); ++c) {
    const float* d = buf.getReadPointer(c);
    for (int i = 0; i < n; ++i) s->mono[size_t(i)] += d[i] / float(buf.getNumChannels());
  }
  loadSample(std::shared_ptr<const Sample>(std::move(s)));
  return {};
}

void Processor::loadSample(std::shared_ptr<const Sample> s) {
  if (!s || s->mono.empty()) return;
  job_.reset();  // cancels a running analysis
  error_.clear();
  sample_ = s;
  std::shared_ptr<const Sample> old;
  {
    const juce::SpinLock::ScopedLockType sl(lock_);
    old = std::move(playSample_);
    playSample_ = s;
  }
  retire(std::move(old));
  progress_.store(0);
  job_ = std::make_unique<Job>(*this, s);
  job_->startThread(juce::Thread::Priority::low);
  changes.sendChangeMessage();
}

std::shared_ptr<const Sample> Processor::sample() const { return sample_; }

void Processor::handleAsyncUpdate() {
  if (!job_ || !job_->done()) return;
  if (job_->ok()) {
    applyAnalysis(job_->result(), job_->sample()->name, job_->sample()->rate);
  } else {
    error_ = job_->error() == "the sample is silent" ? "That sample is silent" : "Couldn't analyse it: " + job_->error();
  }
  job_.reset();
  changes.sendChangeMessage();
}

void Processor::applyAnalysis(const Analysis& a, const juce::String& name, double rate) {
  info_.detail = a.patch;
  info_.trimmed = a.trimmed;
  info_.rate = rate;
  info_.match = a.match;
  info_.kind = a.kind;
  info_.name = name;
  publishDetail(a.patch);
  resetKnobs();
}

void Processor::resetKnobs() {
  const Patch& p = info_.detail;
  auto set = [this](const char* id, double v) {
    if (auto* prm = apvts.getParameter(id)) {
      prm->beginChangeGesture();
      prm->setValueNotifyingHost(prm->convertTo0to1(float(v)));
      prm->endChangeGesture();
    }
  };
  set("tune", 0); set("key_track", 1);
  set("drop", p.pitch_st + p.pitch2_st); set("drop_ms", p.pitch_ms);
  set("tone_db", p.tone_db); set("bright", p.brightness); set("tone_decay", p.tone_decay); set("tone_attack", p.tone_attack);
  set("stretch", p.stretch); set("drive", p.drive);
  set("noise_db", p.noise_db); set("noise_tone", p.noise_tone); set("noise_decay", p.noise_decay);
  set("noise_attack", p.noise_attack); set("bursts", p.bursts); set("burst_ms", p.burst_ms);
  set("cutoff", 20000); set("reso", 0); set("fenv", 0); set("fenv_ms", 150);
  set("attack", p.attack_ms); set("length", p.length_ms); set("release", p.release_ms);
  set("one_shot", 1); set("mono", info_.kind.startsWith("808") ? 1 : 0);
  set("velocity", 0.6); set("volume", 0);
}

void Processor::publishDetail(const Patch& detail) {
  auto d = std::make_shared<const Patch>(detail);
  std::shared_ptr<const Patch> old;
  {
    const juce::SpinLock::ScopedLockType sl(lock_);
    old = std::move(detail_);
    detail_ = std::move(d);
  }
  retire(std::move(old));
}

void Processor::retire(std::shared_ptr<const void> old) {
  // drop what nobody else uses any more (the audio thread holds at most one older sound and sample)
  retired_.erase(std::remove_if(retired_.begin(), retired_.end(), [](const auto& p) { return p.use_count() == 1; }),
                 retired_.end());
  if (old) retired_.push_back(std::move(old));
}

void Processor::buildPatch(Patch& out, const Patch& d) const {
  out = d;  // the partials vector keeps its reserved capacity: no allocation on the audio thread
  out.root_note = d.root_note - param("tune");
  out.key_track = param("key_track");
  const double drop = param("drop"), base = d.pitch_st + d.pitch2_st;
  if (std::abs(base) > 0.01) { out.pitch_st = d.pitch_st * drop / base; out.pitch2_st = d.pitch2_st * drop / base; }
  else { out.pitch_st = drop; out.pitch2_st = 0; }
  const double ms = param("drop_ms");
  out.pitch2_ms = d.pitch2_ms * ms / std::max(0.1, d.pitch_ms);
  out.pitch_ms = ms;
  out.tone_db = param("tone_db"); out.brightness = param("bright"); out.tone_decay = param("tone_decay");
  out.tone_attack = param("tone_attack"); out.stretch = param("stretch"); out.drive = param("drive");
  out.noise_db = param("noise_db"); out.noise_tone = param("noise_tone"); out.noise_decay = param("noise_decay");
  out.noise_attack = param("noise_attack"); out.bursts = int(std::lround(param("bursts"))); out.burst_ms = param("burst_ms");
  out.cutoff_hz = param("cutoff"); out.resonance = param("reso"); out.filter_env_oct = param("fenv"); out.filter_env_ms = param("fenv_ms");
  out.attack_ms = param("attack"); out.length_ms = param("length") < 0.5f ? 0.0 : param("length"); out.release_ms = param("release");
  out.one_shot = param("one_shot") > 0.5f; out.velocity = param("velocity"); out.volume_db = param("volume");
}

Patch Processor::currentPatch() const {
  Patch p;
  buildPatch(p, info_.detail);
  return p;
}

// ---------- audio ----------
void Processor::processBlock(juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midi) {
  juce::ScopedNoDenormals noDenormals;
  buffer.clear();
  {
    const juce::SpinLock::ScopedTryLockType tl(lock_);
    if (tl.isLocked()) { heldDetail_ = detail_; heldSample_ = playSample_; }  // else: keep the last ones
  }
  if (!heldDetail_) return;
  const auto& detail = heldDetail_;
  const auto& smp = heldSample_;
  buildPatch(patch_, *detail);
  const bool mono = param("mono") > 0.5f;

  auto startNote = [&](double note, float velocity) -> Voice& {
    if (mono) for (auto& v : voices_) v.choke();
    int slot = -1;
    for (int i = 0; i < kVoices && slot < 0; ++i) if (!voices_[size_t(i)].active()) slot = i;
    if (slot < 0) {  // steal the oldest
      slot = 0;
      for (int i = 1; i < kVoices; ++i) if (age_[size_t(i)] < age_[size_t(slot)]) slot = i;
    }
    voices_[size_t(slot)].start(patch_, rate_, note, velocity, seed_++);
    age_[size_t(slot)] = ++counter_;
    return voices_[size_t(slot)];
  };
  switch (preview_.exchange(0)) {
    case 1: if (smp) { previewSample_ = smp; previewPos_ = 0; } break;
    case 2:  // no note-off will come for a preview: let it go after the sample's length
      startNote(detail->root_note, 1.0f).release_after(std::max(0.3, detail->sample_seconds));
      break;
    default: break;
  }

  const int n = buffer.getNumSamples();
  auto render = [&](int from, int to) {
    for (int pos = from; pos < to;) {
      const int m = std::min(to - pos, int(mix_.size()));
      std::fill(mix_.begin(), mix_.begin() + m, 0.0f);
      for (auto& v : voices_) if (v.active()) v.render(mix_.data(), m);
      if (previewSample_ && previewPos_ >= 0) {  // the original sample, resampled to the host rate
        const auto& s = previewSample_->mono;
        const double step = previewSample_->rate / rate_;
        for (int i = 0; i < m && previewPos_ >= 0; ++i) {
          const size_t k = size_t(previewPos_);
          if (k + 1 >= s.size()) { previewPos_ = -1; break; }
          const double fr = previewPos_ - double(k);
          mix_[size_t(i)] += float(s[k] * (1 - fr) + s[k + 1] * fr);
          previewPos_ += step;
        }
      }
      for (int c = 0; c < buffer.getNumChannels(); ++c) buffer.addFrom(c, pos, mix_.data(), m);
      pos += m;
    }
  };
  int done = 0;
  for (const auto meta : midi) {
    const int at = juce::jlimit(0, n, meta.samplePosition);
    render(done, at);
    done = at;
    const auto msg = meta.getMessage();
    if (msg.isNoteOn()) {
      startNote(msg.getNoteNumber(), msg.getFloatVelocity());
    } else if (msg.isNoteOff()) {
      for (auto& v : voices_) if (v.active() && std::abs(v.note() - msg.getNoteNumber()) < 1e-6 && !v.released()) v.release();
    } else if (msg.isAllNotesOff()) {
      for (auto& v : voices_) v.release();
    } else if (msg.isAllSoundOff()) {
      for (auto& v : voices_) v.choke();
      previewPos_ = -1;
    }
  }
  render(done, n);
  if (previewPos_ < 0) previewSample_.reset();
}

juce::AudioProcessorEditor* Processor::createEditor() { return new Editor(*this); }

// ---------- state ----------
void Processor::getStateInformation(juce::MemoryBlock& dest) {
  juce::XmlElement root("RESYNTH");
  root.setAttribute("format", 1);
  if (auto params = apvts.copyState().createXml()) root.addChildElement(params.release());
  auto* sound = root.createNewChildElement("SOUND");
  sound->setAttribute("detail", juce::String(to_json(info_.detail)));
  sound->setAttribute("name", info_.name);
  sound->setAttribute("kind", info_.kind);
  sound->setAttribute("match", info_.match);
  if (sample_ && !sample_->mono.empty()) {
    // the sample itself, 16-bit, so the A/B button and the match score still work when the project is reopened
    juce::MemoryBlock pcm(sample_->mono.size() * 2);
    auto* d = static_cast<juce::int16*>(pcm.getData());
    for (size_t i = 0; i < sample_->mono.size(); ++i)
      d[i] = juce::int16(juce::jlimit(-32767, 32767, int(std::lround(sample_->mono[i] * 32767.0f))));
    sound->setAttribute("rate", sample_->rate);
    sound->setAttribute("sample_name", sample_->name);
    sound->setAttribute("audio", pcm.toBase64Encoding());
  }
  copyXmlToBinary(root, dest);
}

void Processor::setStateInformation(const void* data, int size) {
  const auto xml = getXmlFromBinary(data, size);
  if (!xml || !xml->hasTagName("RESYNTH")) return;
  const auto* sound = xml->getChildByName("SOUND");
  if (!sound) return;
  Patch detail;
  try {
    detail = from_json(sound->getStringAttribute("detail").toStdString());
  } catch (const std::exception&) {
    return;  // unreadable: keep the current sound and knobs together
  }
  job_.reset();
  if (auto* params = xml->getChildByName(apvts.state.getType())) apvts.replaceState(juce::ValueTree::fromXml(*params));
  info_.detail = detail;
  info_.name = sound->getStringAttribute("name");
  info_.kind = sound->getStringAttribute("kind");
  info_.match = sound->getDoubleAttribute("match", -1);
  info_.trimmed.clear();
  sample_.reset();
  juce::MemoryBlock pcm;
  const double rate = sound->getDoubleAttribute("rate", 0);
  if (rate >= 8000 && rate <= 384000 && pcm.fromBase64Encoding(sound->getStringAttribute("audio")) && pcm.getSize() >= 2 &&
      pcm.getSize() / 2 <= size_t(kMaxSampleSeconds * rate) + 1) {
    auto s = std::make_shared<Sample>();
    s->name = sound->getStringAttribute("sample_name");
    s->rate = rate;
    const auto* d = static_cast<const juce::int16*>(pcm.getData());
    s->mono.resize(pcm.getSize() / 2);
    for (size_t i = 0; i < s->mono.size(); ++i) s->mono[i] = d[i] / 32767.0f;
    try {
      info_.trimmed = trim_sample(std::vector<double>(s->mono.begin(), s->mono.end()), rate);
      info_.rate = rate;
    } catch (const std::exception&) {}
    sample_ = std::move(s);
  }
  std::shared_ptr<const Sample> old;
  {
    const juce::SpinLock::ScopedLockType sl(lock_);
    old = std::move(playSample_);
    playSample_ = sample_;
  }
  retire(std::move(old));
  publishDetail(info_.detail);
  changes.sendChangeMessage();
}

}  // namespace resynth

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new resynth::Processor(); }
