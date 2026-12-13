# RESYNTH notes
- User's request (2026-12-13): "a synth plugin where you drop audio samples in (e.g. an 808); the plugin
  builds the sound using just synth parameters ... as close as possible to the original sample".
  Decisions: drums + 808s AND melodic one-shots; Mac + Windows (same GitHub Actions setup as Tonebox);
  A/B button only (the sound played is 100% synth, no sample blending).
- Engine (engine/): Patch = partials + 16 noise bands + global knobs; Voice renders it; analyze() measures a
  patch; match_score() = 100*exp(-(d - d_noise)/12), d = mean |dB| difference on two log-frequency spectrograms.
  Each noise band has its OWN white-noise source (one shared source made neighbouring bands cancel: -6 dB).
- Test set: TidalCycles Dirt-Samples (808bd, 808sd, hh, cp, pluck, gtr, ...) downloaded to the scratchpad only,
  not in the repo. Average match on 20 of them: 87.8% (kicks 95-97, claps 86-89, melodic 75-89).
  engine_tests round-trips synthetic patches (808, snare, hat, clap, pluck, bell) and must all pass.
- Plug-in (plugin/): knobs = APVTS params (Params.h), the measured detail (partials/bands/root/pitch shape) is
  hidden state; buildPatch() combines them per block. State = params + detail JSON + the sample (16-bit, <= 20 s)
  for A/B and the live match. Live match: LiveScore thread in Editor.cpp, 250 ms after the last knob move.
- No compilers on the host: ./build.sh uses Tonebox's tonebox-dev image. xvfb-run hangs in that image: the
  plug-in test starts Xvfb itself (tools/plugin_test.sh).
- Commit as jackysheitan <jackysheitan@users.noreply.github.com>.
