# LV2 adapter test bundle

`adaptertest.lv2`, for the tests of the LV2 adapter (`tests/lv2_adapter_tests.cpp`, [docs/features/lv2-adapter.md](../../docs/features/lv2-adapter.md)). The library has two plugins and an editor, `adaptertest.ttl` describes them:

- `urn:gnubase:test:effect`: gain times the input plus the side-chain, with one control port of every kind the adapter tells apart, a latency that a control sets, and an editor that opens no window.
- `urn:gnubase:test:synth`: outputs the velocity of the note that sounds, sends its MIDI on an octave higher, counts the transport positions it hears, and uses the worker and the state extension.
- `urn:gnubase:test:demanding`: needs a feature that no host has.

Two presets, one with port values and one with state.
