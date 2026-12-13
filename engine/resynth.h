// RESYNTH engine: a small synth whose every setting can be measured from a sample.
//
//   tone  = up to 32 sine partials (ratio to the root pitch, level, attack, decay) sharing a pitch drop
//   noise = white noise through 16 band-pass filters (level, attack, decay per band), optional clap bursts
//   then drive (tone only), a low-pass filter with its own envelope, and the amp envelope.
//
// analyze() measures a patch from a one-shot sample and fine-tunes it by comparing renders with the original.
#pragma once
#include <array>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace resynth {

// ---------- audio ----------
struct Audio {
  int sample_rate = 44100;
  std::vector<double> samples;                // mono mix, -1..1 (analysis uses this)
  std::vector<std::vector<double>> channels;  // the channels themselves when there are 2+ (empty = mono)
  double seconds() const { return sample_rate ? double(samples.size()) / sample_rate : 0.0; }
  int channel_count() const { return channels.empty() ? 1 : int(channels.size()); }
  const std::vector<double>& channel(int c) const { return channels.empty() ? samples : channels[size_t(c)]; }
  void set_channels(std::vector<std::vector<double>> chans);  // fills channels (if 2+) and the mono mix
};
Audio read_wav(const std::string& path);                  // PCM 16/24/32 or float32/64, any channel count
void write_wav(const std::string& path, const Audio& a);  // 24-bit PCM, all channels

// ---------- patch ----------
constexpr int kMaxPartials = 32;
constexpr int kBands = 16;
double band_center_hz(int k);  // 40 Hz .. 16 kHz, evenly spaced in octaves
constexpr double kBandQ = 1.6; // per stage; two stages per band: about 0.6 octave wide, 12 dB/octave skirts

struct Partial {
  double ratio = 1;      // frequency relative to the root pitch
  double level = 0;      // peak amplitude (1 = full-scale sine)
  double attack_ms = 0;  // fade-in time
  double decay_s = 1;    // time to fall 60 dB after the attack
};

struct Band {
  double level = 0;      // gain on unit-variance white noise filtered by this band
  double attack_ms = 0;
  double decay_s = 0.2;
};

struct Patch {
  // pitch
  double root_note = 60;                  // MIDI note that plays the sound at its original pitch (60.25 = C4 +25 cents)
  double key_track = 1;                   // 1 = follows the keyboard, 0 = same pitch on every key
  double pitch_st = 0, pitch_ms = 30;     // pitch drop: semitones above the end pitch at the start, time constant
  double pitch2_st = 0, pitch2_ms = 4;    // second, faster part of the drop
  // tone
  std::vector<Partial> partials;
  double tone_db = 0;       // level of the whole tone
  double brightness = 0;    // dB per octave above the root (tilts the partial levels)
  double tone_decay = 1;    // multiplies every partial's decay
  double tone_attack = 1;   // multiplies every partial's attack
  double stretch = 0;       // inharmonicity: ratio -> ratio^(1+stretch)
  double drive = 0;         // 0..1 soft saturation of the tone
  // noise
  std::array<Band, kBands> bands{};
  double noise_db = 0;      // level of the whole noise
  double noise_tone = 0;    // dB per octave tilt around 1 kHz
  double noise_decay = 1;   // multiplies every band's decay
  double noise_attack = 1;  // multiplies every band's attack
  int bursts = 1;           // clap: number of noise hits
  double burst_ms = 10;     // time between the hits
  // filter (low-pass on everything; 20 kHz and no envelope = off)
  double cutoff_hz = 20000, resonance = 0, filter_env_oct = 0, filter_env_ms = 150;
  // amp
  double attack_ms = 0, release_ms = 60;  // release: time to fade 60 dB
  double length_ms = 0;     // 0 = unlimited; else the sound fades out (release) after this time, one-shot or not
  bool one_shot = true;     // ignore note-off: the sound always plays out
  double velocity = 0.6;    // velocity sensitivity 0..1
  double volume_db = 0;
  // info
  double sample_seconds = 0;  // length of the analysed sample

  bool has_tone() const;
  bool has_noise() const;
};

std::string to_json(const Patch& p);
Patch from_json(const std::string& json);  // throws std::runtime_error on malformed input; missing keys keep defaults

// ---------- synth ----------
class Voice {
 public:
  Voice() { parts_.reserve(kMaxPartials); bands_.reserve(kBands); }  // start() then never allocates
  // note: MIDI note (fractional allowed); velocity 0..1; seed varies the noise
  void start(const Patch& p, double sample_rate, double note, double velocity, uint32_t seed = 1);
  void release();                 // note-off (ignored for one-shot patches)
  void choke();                   // fade out in 5 ms, one-shot or not (a new note in mono mode)
  void release_after(double seconds);  // start the release after this long at the latest (preview notes)
  void kill() { active_ = false; }
  bool active() const { return active_; }
  double note() const { return note_; }
  bool released() const { return released_; }
  void render(float* out, int n);  // adds n mono samples to out

 private:
  struct P { double inc, phase, amp, dec; int att_len, att_pos; double gain; };
  struct B { double b0, a1, a2, x1, x2, y1, y2, u1, u2, v1, v2, amp, dec, peak; int att_len, att_pos; uint32_t rng; };
  bool active_ = false, released_ = false, one_shot_ = true;
  double sr_ = 48000, note_ = 60;
  long long t_ = 0;
  double p1_ = 0, p1d_ = 1, p2_ = 0, p2d_ = 1, fm_ = 1;
  std::vector<P> parts_;
  std::vector<B> bands_;
  double drive_ = 0, drive_norm_ = 1;
  int bursts_ = 1; long long burst_len_ = 0; double burst_dec_ = 1, burst_env_ = 0;
  bool filter_on_ = false; double cutoff_ = 20000, k_ = 2, fenv_ = 0, fenv_oct_ = 0, fenv_dec_ = 1, ic1_ = 0, ic2_ = 0, g_ = 0;
  double gain_ = 1, amp_att_len_ = 0, rel_ = 1, rel_dec_ = 1;
  long long length_ = 0;
  bool tone_alive_ = false, noise_alive_ = false;
};

// Renders one note of the patch (velocity 1) for the given time; used by the analysis and the tests.
std::vector<double> render_note(const Patch& p, double sample_rate, double seconds, double note, uint32_t seed = 1);
inline std::vector<double> render_note(const Patch& p, double sample_rate, double seconds) {
  return render_note(p, sample_rate, seconds, p.root_note);
}

// ---------- analysis ----------
struct Analysis {
  Patch patch;
  double match = 0;          // 0..100: how close the synth sounds to the sample
  std::string kind;          // short description, e.g. "808 / kick (pitch drop)", "noise (hat, cymbal)"
  std::vector<double> trimmed;  // the sample as analysed (silence before the hit removed), at the sample's rate
};

// Progress callback gets 0..1 and returns false to cancel (analyze() then throws std::runtime_error("cancelled")).
using Progress = std::function<bool(double)>;
Analysis analyze(const std::vector<double>& mono, double sample_rate, const Progress& progress = {});
// The part of a sample analyze() works on: from 1 ms before the hit to where it has died away (max 6 s),
// DC and rumble below 12 Hz removed. Throws std::runtime_error for silence or an unusable sample rate.
std::vector<double> trim_sample(const std::vector<double>& mono, double sample_rate);

// Spectral distance between two sounds (mean dB difference on a log-frequency spectrogram, two time
// resolutions) and the 0..100 score made from it.
double spectral_distance(const std::vector<double>& a, const std::vector<double>& b, double sample_rate);
double match_from_distance(double d);
// Match (0..100) of a patch played at its root note against a sound trimmed like Analysis::trimmed.
double match_score(const std::vector<double>& trimmed, const Patch& p, double sample_rate);
// Diagnostics: where the synth differs from the sample (by time and frequency region), as text.
std::string distance_report(const std::vector<double>& ref, const std::vector<double>& x, double sample_rate);

}  // namespace resynth
