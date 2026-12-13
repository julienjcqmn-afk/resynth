// Measures a RESYNTH patch from a one-shot sample.
//
//  1. trim the silence before the hit
//  2. sinusoidal tracking (STFT peaks linked frame to frame, from the end of the sound backwards so the pitch
//     drop at the start is followed from the settled pitch) -> root pitch, pitch drop, partial ratios/envelopes
//  3. the rest of the spectrum (partials masked out) is fitted per frame with the 16 noise bands (KL-NMF)
//     -> band levels/envelopes; clap bursts from the high-passed envelope
//  4. Nelder-Mead on the global knobs, minimising the spectral distance between render and sample
#include <algorithm>
#include <cmath>
#include <complex>
#include <cstdio>
#include <cstdlib>
#include <numeric>
#include <stdexcept>
#include "fft.h"
#include "resynth.h"

namespace resynth {

namespace {

using cd = std::complex<double>;
constexpr double kPi = 3.141592653589793;

int next_pow2(double v) { int n = 1; while (n < v && n < (1 << 20)) n <<= 1; return n; }
double to_db(double a) { return 20 * std::log10(std::max(a, 1e-12)); }
double median(std::vector<double> v) {
  if (v.empty()) return 0;
  std::nth_element(v.begin(), v.begin() + long(v.size() / 2), v.end());
  return v[v.size() / 2];
}

// ---------- STFT ----------
struct Spec {
  int N = 0, nfft = 0, hop = 0, frames = 0, bins = 0;
  double sr = 0, wsum = 0, w2sum = 0;
  std::vector<float> mag;  // frames x bins
  float at(int f, int b) const { return mag[size_t(f) * size_t(bins) + size_t(b)]; }
  double time(int f) const { return double(f) * hop / sr; }  // frame centre, from the start of the sound
  double df() const { return sr / nfft; }
};

Spec stft(const std::vector<double>& y, double sr, int N, int hop, int zp) {
  Spec s;
  s.N = N; s.nfft = N * zp; s.hop = hop; s.sr = sr; s.bins = s.nfft / 2 + 1;
  s.frames = int(y.size() / size_t(hop)) + 1;
  std::vector<double> w(static_cast<size_t>(N));
  for (int i = 0; i < N; ++i) {
    w[size_t(i)] = 0.5 - 0.5 * std::cos(2 * kPi * (i + 0.5) / N);
    s.wsum += w[size_t(i)]; s.w2sum += w[size_t(i)] * w[size_t(i)];
  }
  detail::FFT fft(s.nfft);
  std::vector<cd> buf(size_t(s.nfft));
  s.mag.assign(size_t(s.frames) * size_t(s.bins), 0.0f);
  for (int f = 0; f < s.frames; ++f) {
    const long start = long(f) * hop - N / 2;
    std::fill(buf.begin(), buf.end(), cd(0, 0));
    for (int i = 0; i < N; ++i) {
      const long idx = start + i;
      if (idx >= 0 && idx < long(y.size())) buf[size_t(i)] = y[size_t(idx)] * w[size_t(i)];
    }
    fft.run(buf, false);
    float* row = &s.mag[size_t(f) * size_t(s.bins)];
    for (int b = 0; b < s.bins; ++b) row[b] = float(std::abs(buf[size_t(b)]));
  }
  return s;
}

// ---------- peaks ----------
struct Peak { double hz, amp, db, prom; };  // prom: dB above the local median floor

std::vector<Peak> find_peaks(const Spec& s, int f, double global_db, int zp) {
  const int B = s.bins;
  std::vector<double> d(static_cast<size_t>(B));
  double fmax = -300;
  for (int b = 0; b < B; ++b) { d[size_t(b)] = to_db(s.at(f, b)); fmax = std::max(fmax, d[size_t(b)]); }
  std::vector<Peak> out;
  if (fmax < global_db - 80) return out;
  // local floor: 20th percentile over +-12 natural bins (partials stick far out of it, noise peaks only
  // ~11 dB), computed on a coarse grid and interpolated
  const int W = 12 * zp, G = 2 * zp;
  std::vector<double> grid;
  std::vector<double> win;
  for (int g = 0; g < B + G; g += G) {
    win.assign(d.begin() + std::max(0, g - W), d.begin() + std::min(B, g + W + 1));
    if (win.empty()) { grid.push_back(-300); continue; }
    std::nth_element(win.begin(), win.begin() + long(win.size() / 5), win.end());
    grid.push_back(win[win.size() / 5]);
  }
  auto floor_at = [&](int b) {
    const size_t i = size_t(b / G); const double fr = double(b % G) / G;
    return i + 1 < grid.size() ? grid[i] * (1 - fr) + grid[i + 1] * fr : grid.back();
  };
  for (int b = 2; b < B - 2; ++b) {
    const double v = d[size_t(b)];
    if (!(v > d[size_t(b) - 1] && v >= d[size_t(b) + 1] && v >= d[size_t(b) - 2] && v >= d[size_t(b) + 2])) continue;
    if (v < fmax - 60 || v < global_db - 80) continue;
    const double prom = v - floor_at(b);
    if (prom < 10) continue;
    const double a = d[size_t(b) - 1], c = d[size_t(b) + 1];
    const double den = a - 2 * v + c;
    const double p = std::abs(den) > 1e-12 ? std::clamp(0.5 * (a - c) / den, -0.5, 0.5) : 0.0;
    const double hz = (b + p) * s.df();
    const double pdb = v - 0.25 * (a - c) * p;
    if (hz < 20 || hz > 0.48 * s.sr) continue;
    out.push_back({hz, std::pow(10.0, pdb / 20) * 2 / s.wsum, pdb, prom});
  }
  std::sort(out.begin(), out.end(), [](const Peak& x, const Peak& y) { return x.db > y.db; });
  if (out.size() > 48) out.resize(48);
  return out;
}

// ---------- tracks ----------
struct Track {
  std::vector<int> fr;
  std::vector<double> hz, amp, prom;
  int gap = 0;
  double energy = 0;
  double stable_hz() const {  // median frequency over the later half of the track
    std::vector<double> late;
    const size_t n = fr.size();
    for (size_t i = 0; i < n; ++i) if (fr[i] >= fr[n / 2]) late.push_back(hz[i]);
    return median(late);
  }
};

std::vector<Track> track_partials(const Spec& s, double spacing_hz, int zp) {
  double global_db = -300;
  for (float m : s.mag) global_db = std::max(global_db, to_db(m));
  std::vector<Track> done, alive;
  for (int f = s.frames - 1; f >= 0; --f) {
    auto pk = find_peaks(s, f, global_db, zp);
    std::vector<char> used(pk.size(), 0);
    std::sort(alive.begin(), alive.end(), [](const Track& a, const Track& b) { return a.amp.back() > b.amp.back(); });
    std::vector<Track> next;
    for (auto& t : alive) {
      const double fl = t.hz.back();
      const double sp = spacing_hz > 0 ? spacing_hz : fl;
      const double tol = std::max(0.06 * fl, std::min(0.35 * sp, 0.15 * fl));
      int best = -1; double bd = tol;
      for (size_t j = 0; j < pk.size(); ++j)
        if (!used[j] && std::abs(pk[j].hz - fl) < bd) { bd = std::abs(pk[j].hz - fl); best = int(j); }
      if (best >= 0) {
        used[size_t(best)] = 1;
        t.fr.push_back(f); t.hz.push_back(pk[size_t(best)].hz); t.amp.push_back(pk[size_t(best)].amp);
        t.prom.push_back(pk[size_t(best)].prom); t.gap = 0;
      } else if (++t.gap > 3) {
        done.push_back(std::move(t));
        continue;
      }
      next.push_back(std::move(t));
    }
    for (size_t j = 0; j < pk.size(); ++j) {
      if (used[j]) continue;
      Track t; t.fr = {f}; t.hz = {pk[j].hz}; t.amp = {pk[j].amp}; t.prom = {pk[j].prom};
      next.push_back(std::move(t));
    }
    alive = std::move(next);
  }
  for (auto& t : alive) done.push_back(std::move(t));
  // keep tracks that last longer than the analysis window (overlapping frames make a noise peak persist for
  // about one window), stand well out of the noise floor and move smoothly
  const int min_len = std::max(4, int(std::ceil(1.2 * s.N / s.hop)));
  std::vector<Track> out;
  for (auto& t : done) {
    if (int(t.fr.size()) < min_len) continue;
    std::reverse(t.fr.begin(), t.fr.end()); std::reverse(t.hz.begin(), t.hz.end()); std::reverse(t.amp.begin(), t.amp.end());
    std::vector<double> d2;
    for (size_t i = 2; i < t.hz.size(); ++i)
      d2.push_back(std::abs(std::log(t.hz[i] / t.hz[i - 1]) - std::log(t.hz[i - 1] / t.hz[i - 2])));
    const bool keep = median(d2) <= 0.005 && median(t.prom) >= 19;
    if (std::getenv("RESYNTH_DEBUG") && t.fr.size() >= 4)
      std::fprintf(stderr, "track %7.1f Hz  from %5.3f s  %3zu frames  prom %4.1f  d2 %.4f %s\n", t.hz.back(),
                   s.time(t.fr.front()), t.fr.size(), median(t.prom), median(d2), keep ? "KEEP" : "");
    if (!keep) continue;
    for (double a : t.amp) t.energy += a * a;
    out.push_back(std::move(t));
  }
  std::sort(out.begin(), out.end(), [](const Track& a, const Track& b) { return a.energy > b.energy; });
  return out;
}

// ---------- envelopes ----------
struct Env { double level = 0, attack_ms = 0, decay_s = 1; };

// Fits attack (linear ramp), decay (to -60 dB) and level to an envelope measured with a Hann window of win
// seconds: the model is the true envelope smeared by that window, so fast attacks and decays come out right even
// with the long windows low sounds need. Frames before t_min are ignored (and the attack is then taken as 0).
Env fit_env(const std::vector<double>& ts, const std::vector<double>& amps, double win, double t_min = 0) {
  Env e;
  if (ts.empty()) return e;
  size_t p = 0;
  for (size_t i = 1; i < amps.size(); ++i) if (amps[i] > amps[p]) p = i;
  const double peak_db = to_db(amps[p]);
  std::vector<double> T, D;
  for (size_t i = 0; i < amps.size(); ++i) {
    const double v = to_db(amps[i]);
    if (i > p && v < peak_db - 50) break;
    if (v < peak_db - 50 || ts[i] < t_min) continue;
    T.push_back(ts[i]); D.push_back(v);
  }
  if (T.size() < 2) {  // a single frame: a short blip
    e.level = amps[p]; e.attack_ms = 0; e.decay_s = std::max(0.01, win);
    return e;
  }
  if (T.size() > 120) {  // thin out long envelopes
    std::vector<double> t2, d2;
    const double stride = double(T.size()) / 120;
    for (double k = 0; size_t(k) < T.size(); k += stride) { t2.push_back(T[size_t(k)]); d2.push_back(D[size_t(k)]); }
    T = t2; D = d2;
  }
  constexpr int J = 17;
  double off[J], wt[J], wsum = 0;
  for (int j = 0; j < J; ++j) {
    off[j] = (j / double(J - 1) - 0.5) * win;
    wt[j] = 0.5 - 0.5 * std::cos(2 * kPi * (j + 0.5) / J); wsum += wt[j];
  }
  for (double& w : wt) w /= wsum;
  auto score = [&](double a, double d, double& level_db) {
    std::vector<double> md(T.size());
    double mean = 0;
    for (size_t i = 0; i < T.size(); ++i) {
      double m = 0;
      for (int j = 0; j < J; ++j) {
        const double t = T[i] + off[j];
        if (t <= 0) continue;
        m += wt[j] * (t < a ? t / a : std::pow(10.0, -3 * (t - a) / d));
      }
      md[i] = to_db(m);
      mean += (D[i] - md[i]) / double(T.size());
    }
    double sse = 0;
    for (size_t i = 0; i < T.size(); ++i) { const double r = D[i] - md[i] - mean; sse += r * r; }
    level_db = mean;
    return sse;
  };
  const bool fit_attack = t_min <= 0;
  const double attacks[] = {0, 0.001, 0.002, 0.004, 0.007, 0.012, 0.02, 0.035, 0.06, 0.1, 0.17, 0.3};
  double best = 1e300, ba = 0, bd = 1, bl = peak_db;
  for (double a : attacks) {
    if (!fit_attack && a > 0) break;
    for (int k = 0; k < 28; ++k) {
      const double d = 0.01 * std::pow(3000.0, k / 27.0);
      double l; const double s = score(a, d, l);
      if (s < best) { best = s; ba = a; bd = d; bl = l; }
    }
  }
  for (int k = -4; k <= 4; ++k) {  // finer decay around the best
    const double d = bd * std::pow(2.0, k / 12.0);
    double l; const double s = score(ba, d, l);
    if (s < best) { best = s; bd = d; bl = l; }
  }
  e.attack_ms = ba * 1000;
  e.decay_s = std::min(bd, 30.0);
  e.level = std::pow(10.0, std::min(bl, peak_db + 12) / 20);
  return e;
}

double env_at(const Env& e, double t) {
  if (t < 0) return 0;
  const double att = e.attack_ms * 1e-3;
  if (t < att) return e.level * t / att;
  return e.level * std::pow(10.0, -3 * (t - att) / e.decay_s);
}

// ---------- simple filters ----------
struct Biquad {
  double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0, x1 = 0, x2 = 0, y1 = 0, y2 = 0;
  static Biquad lowpass(double fc, double sr) { return make(fc, sr, true); }
  static Biquad highpass(double fc, double sr) { return make(fc, sr, false); }
  static Biquad make(double fc, double sr, bool lp) {
    const double w0 = 2 * kPi * std::min(fc, 0.45 * sr) / sr, alpha = std::sin(w0) / (2 * 0.7071), c = std::cos(w0), a0 = 1 + alpha;
    Biquad q;
    if (lp) { q.b0 = (1 - c) / 2 / a0; q.b1 = (1 - c) / a0; q.b2 = q.b0; }
    else { q.b0 = (1 + c) / 2 / a0; q.b1 = -(1 + c) / a0; q.b2 = q.b0; }
    q.a1 = -2 * c / a0; q.a2 = (1 - alpha) / a0;
    return q;
  }
  double operator()(double x) {
    const double y = b0 * x + b1 * x1 + b2 * x2 - a1 * y1 - a2 * y2;
    x2 = x1; x1 = x; y2 = y1; y1 = y;
    return y;
  }
};

// |H|^2 of the synth's noise band k at frequency hz
double band_power(int k, double hz, double sr) {
  const double fc = band_center_hz(k);
  if (fc > 0.45 * sr) return 0;
  const double w0 = 2 * kPi * fc / sr, alpha = std::sin(w0) / (2 * kBandQ), a0 = 1 + alpha;
  const double b0 = alpha / a0, a1 = -2 * std::cos(w0) / a0, a2 = (1 - alpha) / a0;
  const double w = 2 * kPi * hz / sr;
  const cd z1 = std::polar(1.0, -w), z2 = std::polar(1.0, -2 * w);
  const cd h = b0 * (1.0 - z2) / (1.0 + a1 * z1 + a2 * z2);
  return std::norm(h) * std::norm(h);  // two stages
}

// ---------- pitch drop ----------
struct PitchFit { double a1 = 0, t1 = 0.03, a2 = 0, t2 = 0.004; };
double pitch_at(const PitchFit& p, double t) { return p.a1 * std::exp(-t / p.t1) + p.a2 * std::exp(-t / p.t2); }

PitchFit fit_pitch(const std::vector<double>& ts, const std::vector<double>& st) {
  PitchFit best;
  if (ts.size() < 3) return best;
  double maxdev = 0;
  for (double v : st) maxdev = std::max(maxdev, std::abs(v));
  if (maxdev < 0.4) return best;
  std::vector<double> grid;
  for (int i = 0; i < 40; ++i) grid.push_back(0.0015 * std::pow(400.0, i / 39.0));  // 1.5 ms .. 600 ms
  double sse1 = 1e300;
  for (double t1 : grid) {
    double se = 0, ee = 0;
    for (size_t i = 0; i < ts.size(); ++i) { const double e = std::exp(-ts[i] / t1); se += st[i] * e; ee += e * e; }
    if (ee < 1e-12) continue;
    const double a = std::clamp(se / ee, -48.0, 48.0);
    double sse = 0;
    for (size_t i = 0; i < ts.size(); ++i) { const double r = st[i] - a * std::exp(-ts[i] / t1); sse += r * r; }
    if (sse < sse1) { sse1 = sse; best = {a, t1, 0, 0.004}; }
  }
  double sse2 = 1e300; PitchFit two = best;
  for (double t1 : grid) for (double t2 : grid) {
    if (t2 > t1 / 2.5) continue;
    double s11 = 0, s12 = 0, s22 = 0, r1 = 0, r2 = 0;
    for (size_t i = 0; i < ts.size(); ++i) {
      const double e1 = std::exp(-ts[i] / t1), e2 = std::exp(-ts[i] / t2);
      s11 += e1 * e1; s12 += e1 * e2; s22 += e2 * e2; r1 += st[i] * e1; r2 += st[i] * e2;
    }
    const double det = s11 * s22 - s12 * s12;
    if (std::abs(det) < 1e-12) continue;
    const double a1 = std::clamp((r1 * s22 - r2 * s12) / det, -48.0, 48.0), a2 = std::clamp((r2 * s11 - r1 * s12) / det, -48.0, 48.0);
    double sse = 0;
    for (size_t i = 0; i < ts.size(); ++i) {
      const double r = st[i] - a1 * std::exp(-ts[i] / t1) - a2 * std::exp(-ts[i] / t2); sse += r * r;
    }
    if (sse < sse2) { sse2 = sse; two = {a1, t1, a2, t2}; }
  }
  PitchFit r = sse2 < 0.6 * sse1 ? two : best;
  // only keep a drop that explains most of the pitch movement and settles within 400 ms
  double mean = 0, var = 0;
  for (double v : st) mean += v / double(st.size());
  for (double v : st) var += (v - mean) * (v - mean);
  const double sse = std::min(sse1, sse2);
  if (var <= 0 || sse > 0.4 * var || r.t1 > 0.4) return PitchFit{};
  return r;
}

// zero-crossing frequency of the low-passed sound (follows a kick's fast pitch drop much better than an STFT)
void zero_cross_pitch(const std::vector<double>& y, double sr, double F, std::vector<double>& ts, std::vector<double>& hz) {
  const double fc = std::min(3 * F, 0.4 * sr);
  Biquad l1 = Biquad::lowpass(fc, sr), l2 = Biquad::lowpass(fc, sr);
  const size_t n = std::min(y.size(), size_t(0.5 * sr));
  std::vector<double> z(n);
  double peak = 0;
  for (size_t i = 0; i < n; ++i) { z[i] = l2(l1(y[i])); peak = std::max(peak, std::abs(z[i])); }
  const double delay = 0.45 / fc;  // group delay of the two low-passes, roughly
  double last = -1; double local = 0;
  for (size_t i = 1; i < n; ++i) {
    local = std::max(local * 0.999, std::abs(z[i]));
    if (z[i - 1] < 0 && z[i] >= 0) {
      const double t = (double(i) - 1 + z[i - 1] / (z[i - 1] - z[i])) / sr;
      if (last >= 0 && local > peak * 0.003) {
        const double f = 1 / (t - last);
        if (f > 0.7 * F && f < 16 * F) { ts.push_back(std::max(0.0, 0.5 * (t + last) - delay)); hz.push_back(f); }
      }
      last = t;
    }
  }
}

// ---------- spectral distance ----------
struct Res {
  int N, hop;
  std::vector<std::vector<std::pair<int, float>>> filt;  // log-frequency band -> (bin, weight)
};

Res make_res(int N, int hop, double sr, int bands = 48) {
  Res r{N, hop, {}};
  const double lo = 30, hi = std::min(16000.0, 0.47 * sr);
  const int B = N / 2 + 1;
  std::vector<double> edges;
  for (int i = 0; i < bands + 2; ++i) edges.push_back(lo * std::pow(hi / lo, i / double(bands + 1)));
  r.filt.resize(size_t(bands));
  for (int m = 0; m < bands; ++m) {
    const double a = edges[size_t(m)], c = edges[size_t(m) + 1], e = edges[size_t(m) + 2];
    for (int b = 0; b < B; ++b) {
      const double f = b * sr / N;
      double w = 0;
      if (f > a && f <= c) w = (f - a) / (c - a);
      else if (f > c && f < e) w = (e - f) / (e - c);
      if (w > 0) r.filt[size_t(m)].push_back({b, float(w)});
    }
    if (r.filt[size_t(m)].empty()) {  // band narrower than a bin: take the nearest bin
      r.filt[size_t(m)].push_back({std::min(B - 1, int(std::lround(c * N / sr))), 1.0f});
    }
  }
  return r;
}

std::vector<float> log_spec(const Res& r, const std::vector<double>& y, double sr, int frames) {
  const Spec s = stft(y, sr, r.N, r.hop, 1);
  const int M = int(r.filt.size());
  std::vector<float> out(size_t(frames) * size_t(M), -240.0f);
  for (int f = 0; f < std::min(frames, s.frames); ++f)
    for (int m = 0; m < M; ++m) {
      double p = 0;
      for (auto [b, w] : r.filt[size_t(m)]) { const double v = s.at(f, b); p += w * v * v; }
      out[size_t(f) * size_t(M) + size_t(m)] = float(10 * std::log10(p + 1e-24));
    }
  // light smoothing over time (noise frames vary from frame to frame)
  std::vector<float> sm(out);
  for (int f = 1; f + 1 < frames; ++f)
    for (int m = 0; m < M; ++m) {
      const size_t i = size_t(f) * size_t(M) + size_t(m);
      const float a = out[i - size_t(M)], b = out[i], c = out[i + size_t(M)];
      sm[i] = float(10 * std::log10((std::pow(10.0, a / 10) + 2 * std::pow(10.0, b / 10) + std::pow(10.0, c / 10)) / 4 + 1e-24));
    }
  return sm;
}

class Distance {
 public:
  Distance(const std::vector<double>& ref, double sr) : sr_(sr), len_(ref.size()) {
    res_.push_back(make_res(next_pow2(sr * 0.043), next_pow2(sr * 0.043) / 4, sr));   // ~2048 @ 48k: pitch detail
    res_.push_back(make_res(next_pow2(sr * 0.0053), next_pow2(sr * 0.0053) / 2, sr)); // ~256: attack detail
    for (auto& r : res_) {
      const int frames = int(len_ / size_t(r.hop)) + 1;
      frames_.push_back(frames);
      ref_.push_back(log_spec(r, ref, sr, frames));
      floor_.push_back(*std::max_element(ref_.back().begin(), ref_.back().end()) - 70.0f);
    }
  }
  double operator()(std::vector<double> x) const {
    x.resize(len_, 0.0);
    double total = 0;
    for (size_t k = 0; k < res_.size(); ++k) {
      const auto s = log_spec(res_[k], x, sr_, frames_[k]);
      const float fl = floor_[k];
      double sum = 0; long n = 0;
      for (size_t i = 0; i < s.size(); ++i) {
        const float a = std::max(ref_[k][i], fl), b = std::max(s[i], fl);
        if (a <= fl && b <= fl) continue;
        sum += std::abs(a - b); ++n;
      }
      total += n ? sum / double(n) : 0.0;
    }
    return total / double(res_.size());
  }

 private:
  double sr_;
  size_t len_;
  std::vector<Res> res_;
  std::vector<int> frames_;
  std::vector<std::vector<float>> ref_;
  std::vector<float> floor_;
};

// ---------- Nelder-Mead ----------
template <class F>
std::vector<double> nelder_mead(F f, std::vector<double> x0, const std::vector<double>& step, int max_evals,
                                const std::function<void(int)>& tick) {
  const size_t d = x0.size();
  std::vector<std::vector<double>> s(d + 1, x0);
  std::vector<double> fv(d + 1);
  for (size_t i = 0; i < d; ++i) s[i + 1][i] += step[i];
  int evals = 0;
  auto eval = [&](const std::vector<double>& x) { ++evals; if (tick) tick(evals); return f(x); };
  for (size_t i = 0; i <= d; ++i) fv[i] = eval(s[i]);
  while (evals < max_evals) {
    std::vector<size_t> idx(d + 1);
    std::iota(idx.begin(), idx.end(), 0);
    std::sort(idx.begin(), idx.end(), [&](size_t a, size_t b) { return fv[a] < fv[b]; });
    std::vector<std::vector<double>> s2; std::vector<double> f2;
    for (size_t i : idx) { s2.push_back(s[i]); f2.push_back(fv[i]); }
    s = s2; fv = f2;
    if (fv[d] - fv[0] < 1e-3) break;
    std::vector<double> c(d, 0.0);
    for (size_t i = 0; i < d; ++i) for (size_t j = 0; j < d; ++j) c[j] += s[i][j] / double(d);
    auto lerp = [&](double t) { std::vector<double> x(d); for (size_t j = 0; j < d; ++j) x[j] = c[j] + t * (s[d][j] - c[j]); return x; };
    auto xr = lerp(-1); const double fr = eval(xr);
    if (fr < fv[0]) {
      auto xe = lerp(-2); const double fe = eval(xe);
      if (fe < fr) { s[d] = xe; fv[d] = fe; } else { s[d] = xr; fv[d] = fr; }
    } else if (fr < fv[d - 1]) {
      s[d] = xr; fv[d] = fr;
    } else {
      auto xc = lerp(fr < fv[d] ? -0.5 : 0.5); const double fc = eval(xc);
      if (fc < std::min(fr, fv[d])) { s[d] = xc; fv[d] = fc; }
      else {
        for (size_t i = 1; i <= d; ++i) { for (size_t j = 0; j < d; ++j) s[i][j] = s[0][j] + 0.5 * (s[i][j] - s[0][j]); fv[i] = eval(s[i]); }
      }
    }
  }
  size_t best = 0;
  for (size_t i = 1; i <= d; ++i) if (fv[i] < fv[best]) best = i;
  return s[best];
}

double rms(const std::vector<double>& v) {
  double s = 0;
  for (double x : v) s += x * x;
  return v.empty() ? 0 : std::sqrt(s / double(v.size()));
}

}  // namespace

double spectral_distance(const std::vector<double>& a, const std::vector<double>& b, double sr) {
  return Distance(a, sr)(b);
}

std::string distance_report(const std::vector<double>& ref, const std::vector<double>& x, double sr) {
  // where does the synth differ? signed mean dB difference (synth - sample) by time and frequency region,
  // on the long-window resolution, only where either is above the floor
  const Res r = make_res(next_pow2(sr * 0.043), next_pow2(sr * 0.043) / 4, sr);
  const int frames = int(ref.size() / size_t(r.hop)) + 1, M = int(r.filt.size());
  std::vector<double> xx(x); xx.resize(ref.size(), 0.0);
  const auto a = log_spec(r, ref, sr, frames), b = log_spec(r, xx, sr, frames);
  const float fl = *std::max_element(a.begin(), a.end()) - 70;
  const int TB = 8, FB = 8;
  std::vector<double> ts(TB, 0), tn(TB, 0), fs(FB, 0), fn(FB, 0), ta(TB, 0), fa(FB, 0);
  for (int f = 0; f < frames; ++f) for (int m = 0; m < M; ++m) {
    const size_t i = size_t(f) * size_t(M) + size_t(m);
    const float u = std::max(a[i], fl), v = std::max(b[i], fl);
    if (u <= fl && v <= fl) continue;
    // time bins: 0-10, 10-25, 25-50, 50-100, 100-200, 200-400, 400-800, 800+ ms
    const double t = double(f) * r.hop / sr;
    const double edges[] = {0.01, 0.025, 0.05, 0.1, 0.2, 0.4, 0.8, 1e9};
    int tb = 0; while (t > edges[tb]) ++tb;
    const int fb = m * FB / M;
    ts[size_t(tb)] += v - u; ta[size_t(tb)] += std::abs(v - u); tn[size_t(tb)] += 1;
    fs[size_t(fb)] += v - u; fa[size_t(fb)] += std::abs(v - u); fn[size_t(fb)] += 1;
  }
  char buf[160];
  std::string out = "time   ";
  const char* tl[] = {"0-10ms", "-25", "-50", "-100", "-200", "-400", "-800", "800+"};
  for (int i = 0; i < TB; ++i) { std::snprintf(buf, sizeof buf, "%7s", tl[i]); out += buf; }
  out += "\n  err  ";
  for (int i = 0; i < TB; ++i) { std::snprintf(buf, sizeof buf, "%7.1f", tn[size_t(i)] ? ta[size_t(i)] / tn[size_t(i)] : 0.0); out += buf; }
  out += "\n  bias ";
  for (int i = 0; i < TB; ++i) { std::snprintf(buf, sizeof buf, "%+7.1f", tn[size_t(i)] ? ts[size_t(i)] / tn[size_t(i)] : 0.0); out += buf; }
  out += "\nfreq   ";
  for (int i = 0; i < FB; ++i) {
    const double lo = 30 * std::pow(std::min(16000.0, 0.47 * sr) / 30, i / double(FB));
    std::snprintf(buf, sizeof buf, "%7.0f", lo); out += buf;
  }
  out += "\n  err  ";
  for (int i = 0; i < FB; ++i) { std::snprintf(buf, sizeof buf, "%7.1f", fn[size_t(i)] ? fa[size_t(i)] / fn[size_t(i)] : 0.0); out += buf; }
  out += "\n  bias ";
  for (int i = 0; i < FB; ++i) { std::snprintf(buf, sizeof buf, "%+7.1f", fn[size_t(i)] ? fs[size_t(i)] / fn[size_t(i)] : 0.0); out += buf; }
  return out + "\n";
}

double match_score(const std::vector<double>& trimmed, const Patch& p, double sr) {
  if (trimmed.empty()) return 0;
  const double T = std::min(double(trimmed.size()) / sr, 2.5);
  const std::vector<double> ref(trimmed.begin(), trimmed.begin() + long(T * sr));
  // two renders that differ only in their random noise are this far apart; don't count that against the match
  const auto r1 = render_note(p, sr, T, p.root_note, 1), r2 = render_note(p, sr, T, p.root_note, 2);
  const double d0 = Distance(r1, sr)(r2);
  return match_from_distance(std::max(0.0, Distance(ref, sr)(r1) - d0));
}

double match_from_distance(double d) { return 100.0 * std::exp(-std::max(0.0, d) / 12.0); }

std::vector<double> trim_sample(const std::vector<double>& mono, double sr) {
  if (!(sr >= 8000 && sr <= 384000)) throw std::runtime_error("unsupported sample rate");
  double peak = 0;
  for (double v : mono) if (std::isfinite(v)) peak = std::max(peak, std::abs(v));
  if (peak < 1e-5) throw std::runtime_error("the sample is silent");

  // 1. trim: start 1 ms before the first sample above -34 dB of the peak; end where the sound has died away
  size_t onset = 0;
  while (onset < mono.size() && !(std::abs(mono[onset]) > peak * 0.02)) ++onset;
  onset = onset > size_t(0.001 * sr) ? onset - size_t(0.001 * sr) : 0;
  size_t end = mono.size();
  {
    const size_t win = std::max<size_t>(1, size_t(0.005 * sr));
    double acc = 0;
    size_t last_loud = onset;
    for (size_t i = onset; i < mono.size(); ++i) {
      const double v = std::isfinite(mono[i]) ? mono[i] : 0;
      acc += v * v;
      if (i >= onset + win) { const double o = mono[i - win]; acc -= std::isfinite(o) ? o * o : 0; }
      if (std::sqrt(std::max(0.0, acc) / double(win)) > peak * 3e-4) last_loud = i;  // -70 dB
    }
    end = std::min(mono.size(), last_loud + 1);
  }
  end = std::min(end, onset + size_t(6 * sr));
  std::vector<double> y(mono.begin() + long(onset), mono.begin() + long(end));
  for (double& v : y) if (!std::isfinite(v)) v = 0;
  {  // remove DC offset and sub-audio rumble (old samples often have some): 2nd-order high-pass at 12 Hz
    Biquad hp = Biquad::highpass(12, sr);
    for (double& v : y) v = hp(v);
  }
  if (y.size() < size_t(0.01 * sr)) y.resize(size_t(0.01 * sr), 0.0);

  return y;
}

Analysis analyze(const std::vector<double>& mono, double sr, const Progress& progress) {
  auto report = [&](double v) { if (progress && !progress(v)) throw std::runtime_error("cancelled"); };
  const std::vector<double> y = trim_sample(mono, sr);
  Analysis out;
  out.trimmed = y;
  Patch& P = out.patch;
  P.sample_seconds = double(y.size()) / sr;
  report(0.03);

  // 2a. rough pass: the lowest strong frequency sets the resolution needed to separate the partials
  const int N0 = next_pow2(sr * 0.09);
  double F_low = 0;
  {
    const Spec s0 = stft(y, sr, N0, N0 / 8, 2);
    double g = -300;
    for (float m : s0.mag) g = std::max(g, to_db(m));
    std::vector<double> lows;
    for (int f = 0; f < s0.frames; ++f) {
      auto pk = find_peaks(s0, f, g, 2);
      if (pk.empty() || pk[0].db < g - 30) continue;
      double lo = 1e9;
      for (const auto& p : pk) if (p.db > pk[0].db - 40 && p.prom > 15) lo = std::min(lo, p.hz);
      if (lo < 1e9) lows.push_back(lo);
    }
    // a low quarter rather than the median: a weak low partial that is there for part of the sound still counts
    if (!lows.empty()) {
      std::sort(lows.begin(), lows.end());
      F_low = lows[lows.size() / 4];
    }
  }
  int N = F_low > 0 ? next_pow2(5 * sr / std::max(F_low, 25.0)) : N0;
  N = std::clamp(N, next_pow2(sr * 0.0107), next_pow2(sr * 0.17));
  const int hop = std::max(N / 8, next_pow2(sr * 0.0015));
  const Spec S = stft(y, sr, N, hop, 2);
  report(0.1);

  // 2b. partial tracks
  std::vector<Track> tracks = track_partials(S, F_low, 2);
  report(0.18);
  double maxE = tracks.empty() ? 0 : tracks[0].energy;
  {
    std::vector<Track> keep;
    for (auto& t : tracks) if (t.energy >= maxE * 1e-5 && keep.size() < 96) keep.push_back(std::move(t));
    tracks = std::move(keep);
  }

  // 2c. root pitch: the lowest strong, long track
  double F = 0;
  PitchFit pitch;
  bool harmonic = false;
  if (!tracks.empty()) {
    const Track* root = nullptr;
    for (const auto& t : tracks) {
      if (t.energy < maxE * 10e-3 /* -20 dB */) continue;
      if (double(t.fr.size()) * hop / sr < 0.03) continue;
      if (!root || t.stable_hz() < root->stable_hz()) root = &t;
    }
    if (!root) root = &tracks[0];
    F = root->stable_hz();
    // pitch drop: the root track's frequency over time, plus zero crossings for low, dominant roots
    std::vector<double> ts, st;
    std::vector<double> zt, zh;
    if (F < 400 && root->energy >= 0.25 * maxE) zero_cross_pitch(y, sr, F, zt, zh);
    if (zh.size() >= 8) {  // the zero crossings must settle on the root, else they follow something else
      std::vector<double> late(zh.end() - long(zh.size() / 4), zh.end());
      if (std::abs(12 * std::log2(median(late) / F)) > 0.7) { zt.clear(); zh.clear(); }
    }
    const double zc_end = zt.size() >= 4 ? zt.back() : -1;
    for (size_t i = 0; i < zt.size(); ++i) { ts.push_back(zt[i]); st.push_back(12 * std::log2(zh[i] / F)); }
    for (size_t i = 0; i < root->fr.size(); ++i) {
      const double t = S.time(root->fr[i]);
      if (t <= zc_end) continue;
      ts.push_back(t); st.push_back(12 * std::log2(root->hz[i] / F));
    }
    pitch = fit_pitch(ts, st);
    // harmonic? share of the strong tracks' energy within 35 cents of a whole multiple of F
    double e_all = 0, e_harm = 0;
    for (const auto& t : tracks) {
      if (t.energy < maxE * 1e-3) continue;
      const double h = t.stable_hz() / F, k = std::round(h);
      e_all += t.energy;
      if (k >= 1 && std::abs(1200 * std::log2(h / k)) < 35) e_harm += t.energy;
    }
    harmonic = e_all > 0 && e_harm / e_all > 0.6;
  }
  if (F > 0) {
    P.root_note = std::clamp(69 + 12 * std::log2(F / 440), 0.0, 127.0);
    P.pitch_st = pitch.a1; P.pitch_ms = pitch.t1 * 1000; P.pitch2_st = pitch.a2; P.pitch2_ms = pitch.t2 * 1000;
  }
  report(0.22);

  // 2d. partials: merge tracks of the same partial (ratio after removing the pitch drop), fit envelopes
  struct Part { double ratio; std::vector<double> ts, amps; double energy; };
  std::vector<Part> parts;
  for (const auto& t : tracks) {
    if (F <= 0) break;
    std::vector<double> rs;
    for (size_t i = 0; i < t.fr.size(); ++i) rs.push_back(t.hz[i] / (F * std::exp2(pitch_at(pitch, S.time(t.fr[i])) / 12)));
    const double r = median(rs);
    Part* same = nullptr;
    for (auto& p : parts) if (std::abs(1200 * std::log2(r / p.ratio)) < 25) { same = &p; break; }
    if (!same) {
      if (parts.size() >= size_t(kMaxPartials)) continue;
      parts.push_back({r, {}, {}, 0});
      same = &parts.back();
    }
    for (size_t i = 0; i < t.fr.size(); ++i) {
      const double tt = S.time(t.fr[i]);
      auto it = std::find(same->ts.begin(), same->ts.end(), tt);
      if (it != same->ts.end()) { auto j = size_t(it - same->ts.begin()); same->amps[j] = std::max(same->amps[j], t.amp[i]); }
      else { same->ts.push_back(tt); same->amps.push_back(t.amp[i]); }
    }
    same->energy += t.energy;
  }
  // the pitch drop smears the partials' first frames: fit their envelopes after it has (nearly) settled
  double settle = 0;
  while (settle < 0.3 && std::abs(pitch_at(pitch, settle)) > 1) settle += 0.002;
  std::vector<Env> part_env;
  for (auto& p : parts) {
    std::vector<size_t> ord(p.ts.size());
    std::iota(ord.begin(), ord.end(), 0);
    std::sort(ord.begin(), ord.end(), [&](size_t a, size_t b) { return p.ts[a] < p.ts[b]; });
    std::vector<double> ts, as;
    for (size_t i : ord) { ts.push_back(p.ts[i]); as.push_back(p.amps[i]); }
    const Env e = fit_env(ts, as, double(N) / sr, settle > 0 ? settle : 0);
    P.partials.push_back({p.ratio, e.level, e.attack_ms, e.decay_s});
    part_env.push_back(e);
  }
  std::sort(P.partials.begin(), P.partials.end(), [](const Partial& a, const Partial& b) { return a.ratio < b.ratio; });
  report(0.3);

  // 3a. clap bursts: separate hits in the high-passed envelope during the first 120 ms
  {
    Biquad h1 = Biquad::highpass(1000, sr), h2 = Biquad::highpass(1000, sr);
    const double a = std::exp(-1 / (0.0012 * sr));
    const size_t step = std::max<size_t>(1, size_t(0.0005 * sr)), n = std::min(y.size(), size_t(0.12 * sr));
    std::vector<double> env;
    double e = 0;
    for (size_t i = 0; i < n; ++i) {
      const double v = h2(h1(y[i]));
      e = a * e + (1 - a) * v * v;
      if (i % step == 0) env.push_back(std::sqrt(e));
    }
    std::vector<size_t> pk;
    const double emax = env.empty() ? 0 : *std::max_element(env.begin(), env.end());
    for (size_t i = 1; i + 4 < env.size(); ++i) {
      bool is_max = env[i] > emax * 0.25;
      for (size_t j = i > 4 ? i - 4 : 0; j <= i + 4 && is_max; ++j) if (env[j] > env[i]) is_max = false;
      if (!is_max) continue;
      if (!pk.empty()) {
        const double dip = *std::min_element(env.begin() + long(pk.back()), env.begin() + long(i));
        if (dip > 0.32 * std::min(env[pk.back()], env[i])) {  // no 10 dB gap: the same hit
          if (env[i] > env[pk.back()]) pk.back() = i;
          continue;
        }
      }
      pk.push_back(i);
    }
    // hits within 6 dB of the loudest, in the first 60 ms; the last one carries the tail
    if (std::getenv("RESYNTH_DEBUG")) {
      for (size_t i : pk) std::fprintf(stderr, "hit candidate %.1f ms  %.1f dB\n", double(i) * step / sr * 1000, to_db(env[i] / emax));
    }
    // only when noise, not partials, makes up the high band (a plucked string's start can look like hits too)
    double tonal_hi = 0;
    for (const auto& q : P.partials) if (q.ratio * F > 800) tonal_hi += q.level * q.level / 2;
    if (tonal_hi > 0.25 * emax * emax) pk.clear();
    std::vector<size_t> hits;
    for (size_t i : pk) if (env[i] > emax * 0.5 && double(i) * step / sr < 0.06) hits.push_back(i);
    pk = hits;
    const size_t loud = pk.empty() ? 0 : pk.size() - 1;
    if (loud >= 2 && loud <= 5) {  // a clap has 3 or more hits
      const double spacing = double(pk[loud] - pk[0]) * step / sr / double(loud);
      bool regular = spacing > 0.004 && spacing < 0.035;
      for (size_t i = 1; i <= loud && regular; ++i) {
        const double d = double(pk[i] - pk[i - 1]) * step / sr;
        regular = d > 0.5 * spacing && d < 1.8 * spacing;
      }
      if (regular) { P.bursts = int(loud) + 1; P.burst_ms = spacing * 1000; }
    }
  }

  // 3b. noise bands from the spectrum with the partials masked out; bands under 400 Hz from a 4x longer window
  //     (the short one has too few bins down there, and the masks around low partials cover them)
  {
    std::array<Env, kBands> be{};
    for (int pass = 0; pass < 2; ++pass) {
    const int Nn = next_pow2(sr * 0.0213) * (pass ? 4 : 1), hopn = Nn / 4;
    const Spec Sn = stft(y, sr, Nn, hopn, 1);
    const int B = Sn.bins;
    const double df = Sn.df(), hi_hz = std::min(0.47 * sr, 18000.0);
    std::vector<std::vector<double>> H(kBands, std::vector<double>(size_t(B)));
    for (int k = 0; k < kBands; ++k) for (int b = 0; b < B; ++b) H[size_t(k)][size_t(b)] = band_power(k, b * df, sr);
    double max_level = 0;
    for (const auto& e : part_env) max_level = std::max(max_level, e.level);
    std::vector<std::vector<double>> g(kBands, std::vector<double>(size_t(Sn.frames), 0.0));
    std::vector<char> ok(static_cast<size_t>(B));
    for (int f = 0; f < Sn.frames; ++f) {
      if ((f & 15) == 0) report(0.3 + 0.05 * pass + 0.05 * f / Sn.frames);  // lets a cancel through quickly
      const double t = Sn.time(f);
      for (int b = 0; b < B; ++b) ok[size_t(b)] = b * df >= 20 && b * df <= hi_hz;
      for (size_t i = 0; i < P.partials.size(); ++i) {
        const Partial& q = P.partials[i];
        const Env e{q.level, q.attack_ms, q.decay_s};
        if (env_at(e, t) < 3e-5 && env_at(e, t + 0.5 * Nn / sr) < 3e-5) continue;
        const double fr = q.ratio * F * std::exp2(pitch_at(pitch, t) / 12);
        const double sweep = std::abs(q.ratio * F * (std::exp2(pitch_at(pitch, std::max(0.0, t - 0.5 * Nn / sr)) / 12) -
                                                     std::exp2(pitch_at(pitch, t + 0.5 * Nn / sr) / 12)));
        const int w = 3 + int(sweep / df);
        const int c = int(std::lround(fr / df));
        for (int b = std::max(0, c - w); b <= std::min(B - 1, c + w); ++b) ok[size_t(b)] = 0;
      }
      double ptot = 0; int nok = 0;
      for (int b = 0; b < B; ++b) if (ok[size_t(b)]) { const double v = Sn.at(f, b); ptot += v * v; ++nok; }
      if (nok == 0 || ptot <= 1e-20) continue;
      std::vector<double> G(kBands, ptot / nok / Sn.w2sum), support(kBands, 0.0);
      for (int k = 0; k < kBands; ++k) for (int b = 0; b < B; ++b) if (ok[size_t(b)]) support[size_t(k)] += H[size_t(k)][size_t(b)];
      std::vector<double> M(static_cast<size_t>(B));
      for (int it = 0; it < 40; ++it) {
        for (int b = 0; b < B; ++b) {
          if (!ok[size_t(b)]) continue;
          double m = 0;
          for (int k = 0; k < kBands; ++k) m += G[size_t(k)] * H[size_t(k)][size_t(b)];
          M[size_t(b)] = std::max(m * Sn.w2sum, 1e-30);
        }
        for (int k = 0; k < kBands; ++k) {
          if (support[size_t(k)] < 0.3) { G[size_t(k)] = 0; continue; }
          double num = 0;
          for (int b = 0; b < B; ++b) if (ok[size_t(b)]) { const double v = Sn.at(f, b); num += H[size_t(k)][size_t(b)] * v * v / M[size_t(b)]; }
          G[size_t(k)] *= num / support[size_t(k)];
        }
      }
      for (int k = 0; k < kBands; ++k) g[size_t(k)][size_t(f)] = std::sqrt(std::max(0.0, G[size_t(k)]));
      if (std::getenv("RESYNTH_DEBUG") && f == 4) {
        double pm = 0, mm = 0; int n = 0;
        for (int b = 0; b < B; ++b) if (ok[size_t(b)] && b * df > 3000 && b * df < 15000) { const double v = Sn.at(f, b); pm += v * v; mm += M[size_t(b)]; ++n; }
        std::fprintf(stderr, "frame %d t=%.3f  mean P %.3g  mean model %.3g  w2sum %.1f  G:", f, t, pm / n, mm / n, Sn.w2sum);
        for (int k = 10; k < kBands; ++k) std::fprintf(stderr, " %.3f", std::sqrt(G[size_t(k)]));
        std::fprintf(stderr, "\n");
      }
    }
    const double t0 = (P.bursts - 1) * P.burst_ms * 1e-3;
    const double win_n = double(Nn) / sr;
    for (int k = 0; k < kBands; ++k) {
      if ((band_center_hz(k) < 400) != (pass == 1)) continue;
      std::vector<double> ts, as;
      for (int f = 0; f < Sn.frames; ++f) {
        const double t = Sn.time(f) - t0;
        if (t < -0.5 * win_n) continue;
        ts.push_back(std::max(0.0, t)); as.push_back(g[size_t(k)][size_t(f)]);
      }
      be[size_t(k)] = fit_env(ts, as, win_n);
    }
    }  // passes
    double band_max = 0;
    for (const auto& e : be) band_max = std::max(band_max, e.level);
    for (int k = 0; k < kBands; ++k) {
      if (be[size_t(k)].level < band_max * 3e-3) continue;  // more than 50 dB under the loudest band
      P.bands[size_t(k)] = {be[size_t(k)].level, be[size_t(k)].attack_ms, be[size_t(k)].decay_s};
    }
  }
  report(0.4);

  // 3c. overall attack and end, from the waveform's loudness (5 ms steps)
  {
    const size_t w = std::max<size_t>(1, size_t(0.002 * sr));
    std::vector<double> env;  // 2 ms RMS, every 1 ms
    const size_t step = std::max<size_t>(1, size_t(0.001 * sr));
    for (size_t i = 0; i + w <= y.size(); i += step) {
      double e = 0;
      for (size_t j = i; j < i + w; ++j) e += y[j] * y[j];
      env.push_back(std::sqrt(e / double(w)));
    }
    if (env.size() > 20) {
      size_t pk = 0;
      for (size_t i = 0; i < std::min(env.size(), size_t(1000)); ++i) if (env[i] > env[pk]) pk = i;
      size_t t90 = 0;
      while (t90 < pk && env[t90] < 0.89 * env[pk]) ++t90;
      const double att = double(t90) - 2.0;  // ms, minus the 1 ms pre-roll and half the RMS window
      if (att >= 3 && P.bursts == 1) {
        P.attack_ms = att;
        // partials keep their own attack only when they clearly come in later than the whole sound
        for (auto& q : P.partials) q.attack_ms = q.attack_ms > att + 20 ? q.attack_ms - att : 0;
        for (auto& b : P.bands) b.attack_ms = b.attack_ms > att + 20 ? b.attack_ms - att : 0;
      }
      // the end: a fade-out or a cut that is steeper than the sound's own decay
      std::vector<double> db5;  // 5 ms frames
      for (size_t i = pk; i + 5 <= env.size(); i += 5) {
        double e = 0;
        for (size_t j = i; j < i + 5; ++j) e += env[j] * env[j];
        db5.push_back(to_db(std::sqrt(e / 5)));
      }
      const double top = db5.empty() ? -300 : db5[0];
      size_t e = 0;
      for (size_t i = 0; i < db5.size(); ++i) if (db5[i] > top - 60) e = i;
      double tail = 0;  // loudness of the file's last 10 ms: still loud there = the file was cut off
      const size_t nt = std::min(mono.size(), size_t(0.01 * sr));
      for (size_t i = mono.size() - nt; i < mono.size(); ++i) tail += std::isfinite(mono[i]) ? mono[i] * mono[i] : 0;
      tail = nt ? std::sqrt(tail / double(nt)) : 0;
      const bool cut = !db5.empty() && db5.back() > top - 40 && to_db(tail) > top - 40;
      if (cut) {  // the file ends while the sound is still loud
        P.length_ms = double(y.size()) / sr * 1000; P.release_ms = 10;
      } else if (e >= 30) {
        auto line = [&](size_t a, size_t b, double& slope, double& sse) {
          double mx = 0, my = 0; const double n = double(b - a);
          for (size_t i = a; i < b; ++i) { mx += double(i) / n; my += db5[i] / n; }
          double sxy = 0, sxx = 0;
          for (size_t i = a; i < b; ++i) { sxy += (double(i) - mx) * (db5[i] - my); sxx += (double(i) - mx) * (double(i) - mx); }
          slope = sxx > 0 ? sxy / sxx : 0; sse = 0;
          for (size_t i = a; i < b; ++i) { const double r = db5[i] - (my + slope * (double(i) - mx)); sse += r * r; }
        };
        double s_all, sse_all; line(1, e + 1, s_all, sse_all);
        double best = 1e300, s1b = 0, s2b = 0; size_t kb = 0;
        for (size_t k = 1 + (e * 3) / 10; k + 3 <= e; ++k) {
          double s1, e1, s2, e2; line(1, k, s1, e1); line(k, e + 1, s2, e2);
          if (e1 + e2 < best) { best = e1 + e2; s1b = s1; s2b = s2; kb = k; }
        }
        const double s1 = s1b * 200, s2 = s2b * 200;  // dB per second
        if (kb && s2 < -100 && s2 < 2.5 * std::min(s1, -1.0) && best < 0.5 * sse_all && db5[kb] - db5[e] >= 15) {
          P.length_ms = double(pk) + double(kb) * 5;
          P.release_ms = std::clamp(60 / -s2 * 1000, 5.0, 5000.0);
        }
      }
    }
  }

  // 4. fine-tune the global knobs against the sample
  const double T = std::min(double(y.size()) / sr, 2.5);
  const std::vector<double> ref(y.begin(), y.begin() + long(T * sr));
  const Distance dist(ref, sr);
  const Patch base = P;
  const bool tone = base.has_tone(), noise = base.has_noise(), drop = std::abs(base.pitch_st) + std::abs(base.pitch2_st) > 0.3;
  bool tone_att = false, noise_att = false;
  for (const auto& q : base.partials) tone_att |= q.attack_ms > 1;
  for (const auto& b : base.bands) noise_att |= b.level > 0 && b.attack_ms > 1;
  enum { ToneDb, NoiseDb, PSt, PMs, P2St, P2Ms, ToneDecay, NoiseDecay, Bright, NoiseTone, ToneAtt, NoiseAtt, AmpAtt, Length, Release, NumKnobs };
  std::vector<int> dims;
  if (tone) { dims.push_back(ToneDb); dims.push_back(ToneDecay); dims.push_back(Bright); }
  if (tone && tone_att) dims.push_back(ToneAtt);
  if (noise) { dims.push_back(NoiseDb); dims.push_back(NoiseDecay); dims.push_back(NoiseTone); }
  if (noise && noise_att) dims.push_back(NoiseAtt);
  if (tone && drop) { dims.push_back(PSt); dims.push_back(PMs); }
  if (tone && drop && std::abs(base.pitch2_st) > 0.3) { dims.push_back(P2St); dims.push_back(P2Ms); }
  if (base.attack_ms > 0) dims.push_back(AmpAtt);
  if (base.length_ms > 0) { dims.push_back(Length); dims.push_back(Release); }
  auto apply = [&](const std::vector<double>& v) {
    Patch p = base;
    for (size_t i = 0; i < dims.size(); ++i) {
      const double x = v[i];
      switch (dims[i]) {
        case ToneDb: p.tone_db = std::clamp(x, -40.0, 24.0); break;
        case NoiseDb: p.noise_db = std::clamp(x, -40.0, 24.0); break;
        case PSt: p.pitch_st = std::clamp(x, -48.0, 48.0); break;
        case PMs: p.pitch_ms = std::clamp(base.pitch_ms * std::exp(x), 0.5, 2000.0); break;
        case P2St: p.pitch2_st = std::clamp(x, -48.0, 48.0); break;
        case P2Ms: p.pitch2_ms = std::clamp(base.pitch2_ms * std::exp(x), 0.2, 2000.0); break;
        case ToneDecay: p.tone_decay = std::clamp(std::exp(x), 0.05, 20.0); break;
        case NoiseDecay: p.noise_decay = std::clamp(std::exp(x), 0.05, 20.0); break;
        case Bright: p.brightness = std::clamp(x, -12.0, 12.0); break;
        case NoiseTone: p.noise_tone = std::clamp(x, -12.0, 12.0); break;
        case ToneAtt: p.tone_attack = std::clamp(std::exp(x), 0.05, 20.0); break;
        case NoiseAtt: p.noise_attack = std::clamp(std::exp(x), 0.05, 20.0); break;
        case AmpAtt: p.attack_ms = std::clamp(base.attack_ms * std::exp(x), 0.0, 5000.0); break;
        case Length: p.length_ms = std::clamp(base.length_ms * std::exp(x), 1.0, 60000.0); break;
        case Release: p.release_ms = std::clamp(base.release_ms * std::exp(x), 1.0, 10000.0); break;
      }
    }
    return p;
  };
  std::vector<double> x0, step;
  for (int d : dims) {
    switch (d) {
      case ToneDb: case NoiseDb: x0.push_back(0); step.push_back(3); break;
      case PSt: x0.push_back(base.pitch_st); step.push_back(std::max(1.0, 0.25 * std::abs(base.pitch_st))); break;
      case P2St: x0.push_back(base.pitch2_st); step.push_back(std::max(1.0, 0.25 * std::abs(base.pitch2_st))); break;
      case Bright: case NoiseTone: x0.push_back(0); step.push_back(1.5); break;
      default: x0.push_back(0); step.push_back(0.35); break;  // log multipliers
    }
  }
  auto loss = [&](const std::vector<double>& v) { return dist(render_note(apply(v), sr, T)); };
  if (!dims.empty()) {
    const int max_evals = 40 + 18 * int(dims.size());
    auto best = nelder_mead(loss, x0, step, max_evals, [&](int e) { report(0.4 + 0.55 * std::min(1.0, e / double(max_evals))); });
    P = apply(best);
    // a second, smaller pass from the best point
    std::vector<double> step2(step);
    for (double& s : step2) s *= 0.3;
    best = nelder_mead(loss, best, step2, max_evals / 2, {});
    P = apply(best);
  }
  report(0.97);
  out.match = match_score(y, P, sr);

  // describe it
  Patch tone_only = P, noise_only = P;
  for (auto& b : tone_only.bands) b.level = 0;
  noise_only.partials.clear();
  const double rt = rms(render_note(tone_only, sr, T)), rn = rms(render_note(noise_only, sr, T));
  const double drop_st = std::abs(P.pitch_st + P.pitch2_st);
  if (!P.has_tone() || rt < 0.2 * rn) out.kind = P.bursts > 1 ? "clap" : "noise (hat, cymbal, shaker)";
  else if (drop_st >= 4 && F < 200) out.kind = "808 / kick (pitch drop)";
  else if (rn > 0.3 * rt) out.kind = "drum (tone + noise)";
  else out.kind = harmonic ? "melodic (harmonic)" : "tonal (bell-like)";
  report(1.0);
  return out;
}

}  // namespace resynth
