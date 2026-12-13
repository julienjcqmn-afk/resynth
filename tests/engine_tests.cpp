// Engine tests: render known patches, analyse the result, check the analysis finds them again.
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <locale>
#include <string>
#include "../engine/resynth.h"

using namespace resynth;

static int failures = 0;
static void check(bool ok, const std::string& what) {
  std::printf("  %s %s\n", ok ? "PASS" : "FAIL", what.c_str());
  if (!ok) ++failures;
}

static Patch kick808() {
  Patch p;
  p.root_note = 33;  // A1, 55 Hz
  p.partials = {{1, 0.8, 0, 1.6}, {2, 0.12, 0, 0.6}, {3, 0.05, 0, 0.4}};
  p.pitch_st = 20; p.pitch_ms = 25;
  p.bands[12] = {0.05, 0, 0.02}; p.bands[13] = {0.04, 0, 0.015};
  return p;
}
static Patch snare() {
  Patch p;
  p.root_note = 54.5;  // ~190 Hz
  p.partials = {{1, 0.4, 0, 0.18}, {1.62, 0.2, 0, 0.12}};
  p.pitch_st = 3; p.pitch_ms = 15;
  for (int k = 7; k < 15; ++k) p.bands[size_t(k)] = {0.3, 0, 0.22};
  return p;
}
static Patch hat() {
  Patch p;
  for (int k = 11; k < 16; ++k) p.bands[size_t(k)] = {0.35, 0, 0.09};
  return p;
}
static Patch clap() {
  Patch p;
  for (int k = 8; k < 14; ++k) p.bands[size_t(k)] = {0.3, 0, 0.3};
  p.bursts = 3; p.burst_ms = 11;
  return p;
}
static Patch pluck() {
  Patch p;
  p.root_note = 57;  // A3
  for (int h = 1; h <= 14; ++h) p.partials.push_back({double(h), 0.35 / h, 1, 1.8 / std::sqrt(double(h))});
  return p;
}
static Patch bell() {
  Patch p;
  p.root_note = 72;
  const double r[] = {1, 2.0, 2.76, 5.4, 8.93};
  for (int i = 0; i < 5; ++i) p.partials.push_back({r[i], 0.3 / (1 + i * 0.5), 2, 3.0 / (1 + i)});
  return p;
}

static void roundtrip(const char* name, const Patch& p, double min_match, bool tonal) {
  std::printf("%s\n", name);
  const double sr = 48000;
  const auto x = render_note(p, sr, 2.5, p.root_note, 99);  // other noise than the analysis renders use
  const Analysis a = analyze(x, sr);
  int np = 0, nb = 0;
  for (const auto& q : a.patch.partials) np += q.level > 0;
  for (const auto& b : a.patch.bands) nb += b.level > 0;
  std::printf("    match %.1f%%  kind '%s'  root %.2f  drop %.1f st / %.0f ms  partials %d  bands %d  bursts %d\n", a.match,
              a.kind.c_str(), a.patch.root_note, a.patch.pitch_st + a.patch.pitch2_st, a.patch.pitch_ms, np, nb, a.patch.bursts);
  if (std::getenv("RESYNTH_REPORT")) {
    std::vector<double> ref(a.trimmed.begin(), a.trimmed.begin() + long(std::min<size_t>(a.trimmed.size(), size_t(2.5 * sr))));
    std::printf("%s", distance_report(ref, render_note(a.patch, sr, ref.size() / sr), sr).c_str());
    for (int k = 0; k < kBands; ++k)
      std::printf("    band %2d %6.0f Hz  true %.3f/%.3fs  found %.3f/%.3fs\n", k, band_center_hz(k), p.bands[size_t(k)].level,
                  p.bands[size_t(k)].decay_s, a.patch.bands[size_t(k)].level * std::pow(10, a.patch.noise_db / 20),
                  a.patch.bands[size_t(k)].decay_s * a.patch.noise_decay);
  }
  check(a.match >= min_match, "match >= " + std::to_string(int(min_match)));
  if (tonal) check(std::abs(a.patch.root_note - p.root_note) < 0.3, "root pitch within 30 cents");
  if (p.bursts > 1) check(a.patch.bursts == p.bursts, "burst count");
  if (!tonal) check(std::abs(a.patch.pitch_st) + std::abs(a.patch.pitch2_st) < 1, "no pitch drop invented");
}

int main(int argc, char** argv) {
  const std::string only = argc > 1 ? argv[1] : "";
  if (only.empty()) {
    std::printf("voice\n");
    Patch p; p.root_note = 69; p.partials = {{1, 0.5, 0, 30}};
    auto zc = [](const std::vector<double>& v, double sr) {
      int n = 0; for (size_t i = 1; i < v.size(); ++i) n += v[i - 1] < 0 && v[i] >= 0;
      return n / (v.size() / sr);
    };
    check(std::abs(zc(render_note(p, 48000, 1, 69), 48000) - 440) < 2, "root note plays 440 Hz");
    check(std::abs(zc(render_note(p, 48000, 1, 81), 48000) - 880) < 2, "an octave up plays 880 Hz");
    p.key_track = 0;
    check(std::abs(zc(render_note(p, 48000, 1, 81), 48000) - 440) < 2, "key tracking off keeps 440 Hz");
    const Patch q = from_json(to_json(kick808()));
    check(q.partials.size() == 3 && std::abs(q.pitch_st - 20) < 1e-6 && std::abs(q.bands[12].level - 0.05) < 1e-9, "JSON round trip");
    {  // a host whose locale writes numbers with a comma must not break saving/loading
      struct Comma : std::numpunct<char> { char do_decimal_point() const override { return ','; } };
      const std::locale before = std::locale::global(std::locale(std::locale::classic(), new Comma));
      const Patch r = from_json(to_json(kick808()));
      std::locale::global(before);
      check(std::abs(r.partials[1].level - 0.12) < 1e-9 && std::abs(r.pitch_ms - 25) < 1e-9, "JSON ignores a comma locale");
    }
    bool threw = false;
    try { from_json("{\"partials\": [[1, 2"); } catch (const std::exception&) { threw = true; }
    check(threw, "broken JSON is refused");
    threw = false;
    try { analyze(std::vector<double>(48000, 0.0), 48000); } catch (const std::exception&) { threw = true; }
    check(threw, "silence is refused");
  }
  struct Case { const char* name; Patch p; double min; bool tonal; };
  const Case cases[] = {{"808", kick808(), 90, true}, {"snare", snare(), 85, true}, {"hat", hat(), 85, false},
                        {"clap", clap(), 85, false}, {"pluck", pluck(), 90, true}, {"bell", bell(), 90, true}};
  for (const auto& c : cases)
    if (only.empty() || only == c.name) roundtrip(c.name, c.p, c.min, c.tonal);
  std::printf(failures ? "%d FAILED\n" : "all passed\n", failures);
  return failures ? 1 : 0;
}
