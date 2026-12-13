// Command-line front end for the RESYNTH engine.
//   resynth analyze in.wav [synth.wav] [patch.json]   measure a patch, print the match, write the synth's version
//   resynth render patch.json out.wav [note] [seconds]
//   resynth compare a.wav b.wav                         match score of b against a
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>
#include "../engine/resynth.h"

using namespace resynth;

static Audio mono(const std::vector<double>& v, int sr) { Audio a; a.sample_rate = sr; a.set_channels({v}); return a; }

int main(int argc, char** argv) {
  try {
    const std::string cmd = argc > 1 ? argv[1] : "";
    if (cmd == "analyze" && argc >= 3) {
      const Audio in = read_wav(argv[2]);
      const auto t0 = std::chrono::steady_clock::now();
      const Analysis a = analyze(in.samples, in.sample_rate);
      const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
      const Patch& p = a.patch;
      int parts = 0, bands = 0;
      for (const auto& q : p.partials) parts += q.level > 0;
      for (const auto& b : p.bands) bands += b.level > 0;
      std::printf("match %5.1f%%  %-26s root %.2f  drop %+.1f st/%.0f ms %+.1f st/%.1f ms  partials %d  bands %d  bursts %d  (%.1f s)\n",
                  a.match, a.kind.c_str(), p.root_note, p.pitch_st, p.pitch_ms, p.pitch2_st, p.pitch2_ms, parts, bands, p.bursts, secs);
      if (std::getenv("RESYNTH_REPORT")) {
        const double len = std::min(a.trimmed.size() / double(in.sample_rate), 2.5);
        std::vector<double> ref(a.trimmed.begin(), a.trimmed.begin() + long(len * in.sample_rate));
        std::printf("%s", distance_report(ref, render_note(p, in.sample_rate, len), in.sample_rate).c_str());
      }
      if (argc >= 4) {
        const double len = std::max(a.trimmed.size() / double(in.sample_rate), 0.2);
        write_wav(argv[3], mono(render_note(p, in.sample_rate, len), in.sample_rate));
      }
      if (argc >= 5) std::ofstream(argv[4]) << to_json(p);
      return 0;
    }
    if (cmd == "render" && argc >= 4) {
      std::ifstream f(argv[2]); std::stringstream ss; ss << f.rdbuf();
      const Patch p = from_json(ss.str());
      const double note = argc >= 5 ? std::atof(argv[4]) : p.root_note;
      const double secs = argc >= 6 ? std::atof(argv[5]) : std::max(0.5, p.sample_seconds);
      write_wav(argv[3], mono(render_note(p, 48000, secs, note), 48000));
      return 0;
    }
    if (cmd == "compare" && argc >= 4) {
      const Audio a = read_wav(argv[2]), b = read_wav(argv[3]);
      if (a.sample_rate != b.sample_rate) throw std::runtime_error("sample rates differ");
      const double d = spectral_distance(a.samples, b.samples, a.sample_rate);
      std::printf("distance %.2f dB  match %.1f%%\n", d, match_from_distance(d));
      return 0;
    }
    std::fprintf(stderr, "usage: resynth analyze in.wav [synth.wav] [patch.json] | render patch.json out.wav [note] [seconds] | compare a.wav b.wav\n");
    return 2;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "error: %s\n", e.what());
    return 1;
  }
}
