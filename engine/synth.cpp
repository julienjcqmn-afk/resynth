// The RESYNTH voice: sine partials with a shared pitch drop, band-filtered noise, drive, low-pass, amp envelope.
#include <algorithm>
#include <cmath>
#include "resynth.h"

namespace resynth {

static constexpr double kTwoPi = 6.283185307179586;
static constexpr double kLn1000 = 6.907755278982137;  // 60 dB in nepers

double band_center_hz(int k) { return 40.0 * std::pow(400.0, k / double(kBands - 1)); }

bool Patch::has_tone() const {
  for (const auto& p : partials) if (p.level > 0) return true;
  return false;
}
bool Patch::has_noise() const {
  for (const auto& b : bands) if (b.level > 0) return true;
  return false;
}

static double db(double v) { return std::pow(10.0, v / 20.0); }

// sin(ph) for ph in [0, 2pi): folded to [-pi/2, pi/2], odd Taylor series to x^11 (error < 6e-8, -145 dB);
// several times faster than std::sin, which matters with 32 partials x 16 voices
static inline double fast_sin(double ph) {
  constexpr double pi = 3.141592653589793, half = 1.5707963267948966;
  double x = ph > pi ? ph - 2 * pi : ph;
  if (x > half) x = pi - x;
  else if (x < -half) x = -pi - x;
  const double x2 = x * x;
  return x * (1 + x2 * (-1.0 / 6 + x2 * (1.0 / 120 + x2 * (-1.0 / 5040 + x2 * (1.0 / 362880 + x2 * (-1.0 / 39916800))))));
}
static double per_sample_decay(double seconds_to_60db, double sr) {
  return std::exp(-kLn1000 / std::max(1e-4, seconds_to_60db * sr));
}

void Voice::start(const Patch& p, double sr, double note, double velocity, uint32_t seed) {
  sr_ = sr; note_ = note; t_ = 0; active_ = true; released_ = false; one_shot_ = p.one_shot;
  const double root_hz = 440.0 * std::pow(2.0, (p.root_note - 69.0) / 12.0);
  const double base_hz = root_hz * std::pow(2.0, p.key_track * (note - p.root_note) / 12.0);

  p1_ = p.pitch_st; p1d_ = std::exp(-1.0 / std::max(1.0, p.pitch_ms * 1e-3 * sr));
  p2_ = p.pitch2_st; p2d_ = std::exp(-1.0 / std::max(1.0, p.pitch2_ms * 1e-3 * sr));

  parts_.clear();
  const double tone_gain = db(p.tone_db);
  for (const auto& q : p.partials) {
    if (q.level <= 0 || q.ratio <= 0) continue;
    const double ratio = std::pow(q.ratio, 1.0 + p.stretch);
    const double f = base_hz * ratio;
    if (f < 5 || f > 0.49 * sr) continue;
    P s{};
    s.inc = kTwoPi * f / sr; s.phase = 0; s.amp = 1;
    s.dec = per_sample_decay(q.decay_s * p.tone_decay, sr);
    s.att_len = int(q.attack_ms * p.tone_attack * 1e-3 * sr); s.att_pos = 0;
    s.gain = tone_gain * q.level * db(p.brightness * std::log2(ratio));
    parts_.push_back(s);
  }
  tone_alive_ = !parts_.empty();

  bands_.clear();
  const double noise_gain = db(p.noise_db);
  for (int k = 0; k < kBands; ++k) {
    const Band& b = p.bands[size_t(k)];
    const double fc = band_center_hz(k);
    if (b.level <= 0 || fc > 0.45 * sr) continue;
    const double w0 = kTwoPi * fc / sr, alpha = std::sin(w0) / (2 * kBandQ), a0 = 1 + alpha;
    B s{};
    s.b0 = alpha / a0; s.a1 = -2 * std::cos(w0) / a0; s.a2 = (1 - alpha) / a0;
    s.peak = noise_gain * b.level * db(p.noise_tone * std::log2(fc / 1000.0));
    s.amp = 1; s.dec = per_sample_decay(b.decay_s * p.noise_decay, sr);
    s.att_len = int(b.attack_ms * p.noise_attack * 1e-3 * sr); s.att_pos = 0;
    // every band gets its own noise: then their powers add up (one shared source makes neighbouring bands cancel)
    s.rng = (seed ? seed : 1u) * 2654435761u + uint32_t(k + 1) * 40503u;
    if (!s.rng) s.rng = 1;
    bands_.push_back(s);
  }
  noise_alive_ = !bands_.empty();
  bursts_ = std::clamp(p.bursts, 1, 8);
  burst_len_ = std::max<long long>(1, (long long)(p.burst_ms * 1e-3 * sr));
  burst_dec_ = std::exp(-1.0 / std::max(1.0, 0.3 * double(burst_len_)));
  burst_env_ = 1;

  drive_ = 1 + 24 * p.drive * p.drive;
  drive_norm_ = 1 / std::tanh(drive_);

  filter_on_ = p.cutoff_hz < 19999 || std::abs(p.filter_env_oct) > 1e-3;
  cutoff_ = p.cutoff_hz; k_ = 2 - 1.96 * std::clamp(p.resonance, 0.0, 1.0);
  fenv_ = 1; fenv_oct_ = p.filter_env_oct; fenv_dec_ = std::exp(-1.0 / std::max(1.0, p.filter_env_ms * 1e-3 * sr));
  ic1_ = ic2_ = 0; g_ = 0;

  gain_ = (1 - std::clamp(p.velocity, 0.0, 1.0) * (1 - std::clamp(velocity, 0.0, 1.0))) * db(p.volume_db);
  amp_att_len_ = p.attack_ms * 1e-3 * sr;
  rel_ = 1; rel_dec_ = std::exp(-kLn1000 / std::max(1.0, p.release_ms * 1e-3 * sr));
  length_ = p.length_ms > 0 ? std::max<long long>(1, (long long)(p.length_ms * 1e-3 * sr)) : 0;
}

void Voice::release() {
  if (!one_shot_) released_ = true;
}

void Voice::release_after(double seconds) {
  const long long n = std::max<long long>(1, (long long)(seconds * sr_));
  if (!length_ || n < length_) length_ = n;
}

void Voice::choke() {
  if (!active_) return;
  released_ = true;
  rel_dec_ = std::min(rel_dec_, std::exp(-kLn1000 / std::max(1.0, 0.005 * sr_)));
}

void Voice::render(float* out, int n) {
  if (!active_) return;
  constexpr int kBlock = 128;
  double fm[kBlock], tone[kBlock], noise[kBlock];
  for (int done = 0; done < n && active_;) {
    const int m = std::min(kBlock, n - done);
    for (int i = 0; i < m; ++i) {
      fm[i] = std::exp2((p1_ + p2_) / 12.0);
      p1_ *= p1d_; p2_ *= p2d_;
      tone[i] = 0; noise[i] = 0;
    }
    // tone
    bool any_tone = false;
    for (auto& s : parts_) {
      if (s.gain == 0) continue;
      any_tone = true;
      for (int i = 0; i < m; ++i) {
        double env = s.amp;
        if (s.att_pos < s.att_len) env *= double(s.att_pos++) / s.att_len;
        else s.amp *= s.dec;
        const double inc = s.inc * fm[i];
        if (inc < 3.08) tone[i] += s.gain * env * fast_sin(s.phase);  // above Nyquist: silent
        s.phase += inc;
        if (s.phase > kTwoPi) s.phase -= kTwoPi;
      }
      if (s.att_pos >= s.att_len && s.amp < 1e-6) s.gain = 0;
    }
    tone_alive_ = any_tone;
    // noise
    bool any_noise = false;
    if (noise_alive_) {
      const long long t0 = (bursts_ - 1) * burst_len_;
      double burst[kBlock];
      for (int i = 0; i < m; ++i) {
        const long long t = t_ + i;
        if (t < t0) {
          if (t % burst_len_ == 0) burst_env_ = 1;
          burst[i] = burst_env_; burst_env_ *= burst_dec_;
        } else {
          burst[i] = -1;  // the bands' own envelopes run
        }
      }
      for (auto& s : bands_) {
        if (s.peak == 0) continue;
        any_noise = true;
        for (int i = 0; i < m; ++i) {
          s.rng ^= s.rng << 13; s.rng ^= s.rng >> 17; s.rng ^= s.rng << 5;
          const double x = (double(s.rng) / 2147483648.0 - 1.0) * 1.7320508075688772;  // unit variance
          const double u = s.b0 * (x - s.x2) - s.a1 * s.y1 - s.a2 * s.y2;  // two band-pass stages
          s.x2 = s.x1; s.x1 = x; s.y2 = s.y1; s.y1 = u;
          const double y = s.b0 * (u - s.u2) - s.a1 * s.v1 - s.a2 * s.v2;
          s.u2 = s.u1; s.u1 = u; s.v2 = s.v1; s.v1 = y;
          double env;
          if (burst[i] >= 0) {
            env = burst[i];
          } else {
            env = s.amp;
            if (s.att_pos < s.att_len) env *= double(s.att_pos++) / s.att_len;
            else s.amp *= s.dec;
          }
          noise[i] += s.peak * env * y;
        }
        if (s.att_pos >= s.att_len && s.amp < 1e-6) s.peak = 0;
      }
    }
    noise_alive_ = any_noise;
    // mix, drive, filter, amp
    for (int i = 0; i < m; ++i) {
      double tn = tone[i];
      if (drive_ > 1.0001) tn = std::tanh(drive_ * tn) * drive_norm_;
      double v = tn + noise[i];
      if (filter_on_) {
        if ((i & 7) == 0) {
          const double fc = std::clamp(cutoff_ * std::exp2(fenv_oct_ * fenv_), 20.0, 0.45 * sr_);
          g_ = std::tan(3.141592653589793 * fc / sr_);
        }
        fenv_ *= fenv_dec_;
        const double a1 = 1 / (1 + g_ * (g_ + k_)), a2 = g_ * a1, a3 = g_ * a2;
        const double v3 = v - ic2_, v1 = a1 * ic1_ + a2 * v3, v2 = ic2_ + a2 * ic1_ + a3 * v3;
        ic1_ = 2 * v1 - ic1_; ic2_ = 2 * v2 - ic2_;
        v = v2;
      }
      double amp = gain_;
      const double t = double(t_ + i);
      if (t < amp_att_len_) amp *= t / amp_att_len_;
      if (length_ && t_ + i >= length_) released_ = true;
      if (released_) { amp *= rel_; rel_ *= rel_dec_; }
      out[done + i] += float(v * amp);
    }
    t_ += m; done += m;
    const bool silent = !tone_alive_ && !noise_alive_ && std::abs(ic1_) + std::abs(ic2_) < 1e-7;
    if (silent || (released_ && rel_ < 1e-4) || t_ > (long long)(60 * sr_)) active_ = false;
  }
}

std::vector<double> render_note(const Patch& p, double sr, double seconds, double note, uint32_t seed) {
  const size_t n = size_t(std::max(0.0, seconds) * sr);
  std::vector<float> buf(n, 0.0f);
  Voice v;
  v.start(p, sr, note, 1.0, seed);
  for (size_t pos = 0; pos < n && v.active();) {
    const int m = int(std::min<size_t>(4096, n - pos));
    v.render(buf.data() + pos, m);
    pos += size_t(m);
  }
  return std::vector<double>(buf.begin(), buf.end());
}

}  // namespace resynth
