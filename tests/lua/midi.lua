-- SPDX-License-Identifier: GPL-3.0-or-later
-- Sending MIDI into a track and receiving what its instrument played. tests/mcptools_tests.cpp does the same as an
-- MCP client.
local test = gnubase.test

test.case("MIDI Reset reaches instruments through Lua", function()
	gnubase.project.new()
	gnubase.audio.setDevice{blockSize = 64, inputChannels = 0}
	local channel = gnubase.track.add{type = "instrument"}.channel.id
	gnubase.channel.set{channel = channel, instrument = "testSynth"}
	gnubase.midi.capture{start = true}
	gnubase.midi.reset()
	gnubase.audio.render{frames = 64}
	local captured = gnubase.midi.capture().captured
	test.equal(#captured, 32)
	test.equal(captured[1].bytes, {0xB0, 123, 0})
	test.equal(captured[32].bytes, {0xBF, 121, 0})
end)

test.case("Reset on Stop wins over controller chase when returning to the start", function()
	gnubase.project.new()
	gnubase.audio.setDevice{blockSize = 64, inputChannels = 0}
	gnubase.settings.set{key = "midi.resetOnStop", value = true}
	local added = gnubase.track.add{type = "instrument"}
	gnubase.channel.set{channel = added.channel.id, instrument = "testSynth"}
	local part = gnubase.midiPart.add{track = added.track.id, position = 0, length = 960}.part.id
	gnubase.controller.add{part = part, controllers = {{position = 0, number = 64, value = 1}}}
	gnubase.transport.set{returnToStart = true}
	gnubase.transport.play()
	gnubase.audio.render{frames = 64}
	gnubase.midi.capture{start = true}
	gnubase.transport.stop()
	gnubase.audio.render{frames = 64}
	test.equal(#gnubase.midi.capture().captured, 32)
	gnubase.settings.reset{key = "midi.resetOnStop"}
end)

test.case("MIDI sent into an instrument track comes back with its frame positions and plays the test synth", function()
	gnubase.project.new()
	gnubase.audio.setDevice{blockSize = 128, inputChannels = 0, captureSeconds = 1}
	local synth = gnubase.track.add{type = "instrument"}.channel.id
	gnubase.channel.set{channel = synth, instrument = "testSynth"}

	-- A4 (440 Hz) from frame 1000 to 12000.
	gnubase.midi.inject{channel = synth, messages = {
		{position = 1000, bytes = {0x90, 69, 127}},
		{position = 12000, bytes = {0x80, 69, 0}},
	}}
	gnubase.audio.render{frames = 24000}

	local captured = gnubase.midi.capture()
	test.equal(captured.captured, {
		{channel = synth, position = 1000, bytes = {0x90, 69, 127}},
		{channel = synth, position = 12000, bytes = {0x80, 69, 0}},
	})
	test.equal(captured.dropped, 0)

	local playing = gnubase.audio.analyze{channels = {0}, start = 1000, frames = 11000, peaks = 1}
	test.near(playing.channels[1].spectrum.peaks[1].frequency, 440, 2)
	local after = gnubase.audio.analyze{channels = {0}, start = 16000, frames = 8000}
	test.ok(after.channels[1].peak < 1e-4, "silent after the note")
end)

test.case("a MIDI send's port output is reachable through Lua", function()
	gnubase.project.new()
	local channel = gnubase.track.add{type = "midi"}.channel.id
	local changed = gnubase.channel.set{channel = channel, midiSends = {slots = {
		{effect = "chordGenerator", output = "dummy/out/Synth"},
	}}}
	test.equal(changed.channel.midiSends.slots[1].output, "dummy/out/Synth")
	gnubase.history.undo()
	test.equal(gnubase.project.get().channels[1].midiSends.slots[1].output, 0)
end)
