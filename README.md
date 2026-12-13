# RESYNTH

A synth plug-in (AU + VST3 on Mac, VST3 on Windows) that rebuilds a dropped sample from synth parts only,
so every aspect of the sound can be tweaked:

- **tone**: up to 32 sine partials (ratio, level, attack, decay) sharing a two-stage pitch drop, with drive
- **noise**: 16 band-pass noise bands (level, attack, decay), clap bursts
- **filter** (low-pass with envelope) and **amp** (attack, length, release, velocity, one-shot, mono)

The analysis (engine/analyze.cpp) tracks the sample's partials, fits the noise bands to what is left,
then fine-tunes the global knobs against the sample (Nelder-Mead on a two-resolution log-spectrogram distance).
MATCH shows how close the result is (100% = indistinguishable from the sample, counting only differences
beyond the noise's own randomness).

## Build and test (Linux, in Docker)

    ./build.sh                          # engine, CLI, tests (and the plug-in test tool)
    docker run --rm -v "$PWD":/src -w /src tonebox-dev ./build/engine_tests
    ./build/resynth analyze sample.wav synth.wav patch.json   # inside the container
    tools/plugin_test.sh /abs/sample.wav /abs/window.png      # whole plug-in: analysis, audio, state, screenshot

Mac and Windows plug-ins are built by GitHub Actions (.github/workflows); `publish.sh` copies the newest
builds to the hub page (~/projects/hub/site/resynth).
