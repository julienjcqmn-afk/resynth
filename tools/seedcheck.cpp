// How far apart are two renders of the same patch with different noise? (calibrates the match score)
#include <cstdio>
#include <fstream>
#include <sstream>
#include "../engine/resynth.h"
using namespace resynth;
int main(int argc, char** argv) {
  for (int i = 1; i < argc; ++i) {
    std::ifstream f(argv[i]); std::stringstream ss; ss << f.rdbuf();
    const Patch p = from_json(ss.str());
    const double T = std::min(2.5, std::max(0.3, p.sample_seconds));
    const auto a = render_note(p, 44100, T, p.root_note, 1), b = render_note(p, 44100, T, p.root_note, 7);
    const double d = spectral_distance(a, b, 44100);
    std::printf("%-40s distance %.2f dB  match %.1f%%\n", argv[i], d, match_from_distance(d));
  }
}
