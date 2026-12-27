# LV2 adapter test bundle

`adaptertest.lv2`, for the tests of the LV2 adapter (`tests/lv2_adapter_tests.cpp`, [docs/features/lv2-adapter.md](../../docs/features/lv2-adapter.md)). The library has three plugins and an editor, `adaptertest.ttl` describes them:

- `urn:gnubase:test:effect`: gain times the input plus the side-chain, with one control port of every kind the adapter tells apart, a latency that a control sets, atom ports that send back what they get, and an editor that opens no window.
- `urn:gnubase:test:synth`: outputs the velocity of the note that sounds, sends its MIDI on an octave higher and its system exclusive messages as they are, counts the transport positions it hears, and uses the worker and the state extension, with a default state. `gnubaseTestHooks()` lets the tests slow its calls down and see which overlap.
- `urn:gnubase:test:props`: the `patch:` properties of #3082 — it keeps what it is sent with `patch:Set`, says at which frame the last one came and how often `run()` came, answers `patch:Get` with `patch:Set`, and holds what it was sent in its state.
- `urn:gnubase:test:demanding`: needs a feature that no host has.

Two presets, one with port values and one with state.
