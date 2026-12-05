-- SPDX-License-Identifier: GPL-3.0-or-later
-- The automation panel's Automation Functions (docs/features/automation-panel.md, reference manual p. 889) through
-- the Lua API: filling the gaps of automation curves.
local test = gnubase.test

-- At the default 48 kHz one millisecond is 48 samples.
local ms = 48

-- A linear audio track with a volume lane: -6 dB at 0 ramping to -3 dB at 1 s, which ends the curve (a terminator),
-- a gap up to -10 dB at 2 s, then -20 dB at 3 s, the end of the curve.
local function trackWithGap()
	gnubase.project.new()
	local added = gnubase.track.add{type = "audio"}
	local track = added.track.id
	gnubase.track.set{track = track, timeBase = "linear"}
	local lane = gnubase.automationLane.add{track = track, target = {type = "volume"}}.lane.id
	gnubase.automationPoint.add{lane = lane, points = {
		{position = 0, value = -6},
		{position = 48000, value = -3, terminator = true},
		{position = 96000, value = -10},
		{position = 144000, value = -20, terminator = true},
	}}
	return track, added.channel.id
end

-- The lane's points as {position, value, shape, terminator} in order.
local function points(track)
	local list = {}
	for _, point in ipairs(gnubase.automationLane.list{track = track}.lanes[1].points) do
		list[#list + 1] = {point.position, point.value, point.shape, point.terminator or false}
	end
	return list
end

local function steps()
	return #gnubase.history.get().steps
end

test.case("Fill Gaps writes the value before a gap across it and ramps to the next section", function()
	local track = trackWithGap()
	local before = steps()
	test.equal(gnubase.automation.fillGaps{tracks = {track}}.gaps, 1)
	test.equal(points(track), {
		{0, -6, "linear", false},
		{48000, -3, "linear", false},
		{96000 - ms, -3, "linear", false},
		{96000, -10, "linear", false},
		{144000, -20, "linear", true}, -- the end of the curve has no next section to fill up to
	})
	test.equal(steps(), before + 1)
	gnubase.history.undo()
	test.equal(points(track)[2], {48000, -3, "linear", true})
	test.equal(#points(track), 4)
end)

test.case("Fill Gaps with Current Value writes the control's value across the gap", function()
	local track, channel = trackWithGap()
	gnubase.parameter.set{channel = channel, target = {type = "volume"}, value = -12}
	test.equal(gnubase.automation.fillGaps{tracks = {track}, currentValue = true}.gaps, 1)
	test.equal(points(track), {
		{0, -6, "linear", false},
		{48000, -3, "linear", false},
		{48000, -12, "linear", false}, -- the curve jumps to the current value where the gap started
		{96000 - ms, -12, "linear", false},
		{96000, -10, "linear", false},
		{144000, -20, "linear", true},
	})
end)

test.case("Fill Gaps leaves other tracks, and filling nothing leaves no undo step", function()
	local track = trackWithGap()
	local other = gnubase.track.add{type = "audio"}.track.id
	gnubase.track.set{track = other, timeBase = "linear"}
	local lane = gnubase.automationLane.add{track = other, target = {type = "volume"}}.lane.id
	gnubase.automationPoint.add{lane = lane, points = {{position = 0, value = 0}}}
	local before = steps()
	local revision = gnubase.project.revision().revision
	test.equal(gnubase.automation.fillGaps{tracks = {other}}.gaps, 0)
	test.equal(steps(), before)
	test.equal(gnubase.project.revision().revision, revision) -- the project isn't modified either
	test.equal(points(track)[2], {48000, -3, "linear", true})
	test.raises(function() gnubase.automation.fillGaps{tracks = {12345}} end, "12345")
	-- Without tracks, every track's.
	test.equal(gnubase.automation.fillGaps{}.gaps, 1)
	test.equal(points(track)[2], {48000, -3, "linear", false})
end)

test.case("Fill Gaps keeps a mute lane's steps", function()
	gnubase.project.new()
	local track = gnubase.track.add{type = "audio"}.track.id
	gnubase.track.set{track = track, timeBase = "linear"}
	local lane = gnubase.automationLane.add{track = track, target = {type = "mute"}}.lane.id
	gnubase.automationPoint.add{lane = lane, points = {
		{position = 0, value = 1, terminator = true},
		{position = 48000, value = 0},
	}}
	test.equal(gnubase.automation.fillGaps{tracks = {track}}.gaps, 1)
	test.equal(points(track), {{0, 1, "step", false}, {48000 - ms, 1, "step", false}, {48000, 0, "step", false}})
end)

test.case("Fill Gaps on a musical track ramps one millisecond before the next section in ticks", function()
	gnubase.project.new()
	local track = gnubase.track.add{type = "audio"}.track.id
	local lane = gnubase.automationLane.add{track = track, target = {type = "volume"}}.lane.id
	local quarter = 1720320 -- ticks; at the default 120 BPM a quarter note is 0.5 s
	gnubase.automationPoint.add{lane = lane, points = {
		{position = 0, value = -3, terminator = true},
		{position = 4 * quarter, value = -10},
	}}
	test.equal(gnubase.automation.fillGaps{tracks = {track}}.gaps, 1)
	-- One millisecond is 1720320 / 500 = 3440.64 ticks.
	test.equal(points(track), {{0, -3, "linear", false}, {4 * quarter - 3441, -3, "linear", false},
		{4 * quarter, -10, "linear", false}})
end)

test.case("Fill Gaps with Current Value gives a MIDI channel's CC 7 lane its MIDI volume, a pitch bend lane none", function()
	gnubase.project.new()
	local added = gnubase.track.add{type = "midi"}
	local track = added.track.id
	gnubase.track.set{track = track, timeBase = "linear"}
	gnubase.channel.set{channel = added.channel.id, midiVolume = 127}
	local gap = {{position = 0, value = 0.25, terminator = true}, {position = 48000, value = 0.5}}
	for _, target in ipairs({{type = "controller", number = 7, channel = 0}, {type = "pitchBend", channel = 0}}) do
		local lane = gnubase.automationLane.add{track = track, target = target}.lane.id
		gnubase.automationPoint.add{lane = lane, points = gap}
	end
	test.equal(gnubase.automation.fillGaps{tracks = {track}, currentValue = true}.gaps, 2)
	local lanes = {}
	for _, lane in ipairs(gnubase.automationLane.list{track = track}.lanes) do
		local list = {}
		for _, point in ipairs(lane.points) do
			list[#list + 1] = {point.position, point.value}
		end
		lanes[lane.target.type] = list
	end
	-- MIDI volume 127 is the controller's full value, 1.
	test.equal(lanes.controller, {{0, 0.25}, {0, 1}, {48000 - ms, 1}, {48000, 0.5}})
	test.equal(lanes.pitchBend, {{0, 0.25}, {48000 - ms, 0.25}, {48000, 0.5}})
end)

test.case("Fill Gaps with Current Value gives the MIDI volume to a CC 7 lane on the track's MIDI channel", function()
	gnubase.project.new()
	local added = gnubase.track.add{type = "midi"}
	local track = added.track.id
	gnubase.track.set{track = track, timeBase = "linear"}
	-- The track is set to MIDI channel 1 (from 0), so its CC 7 lane on channel 0, as automationLane.targets lists it,
	-- plays there too.
	gnubase.channel.set{channel = added.channel.id, midiChannel = 1, midiVolume = 127}
	local lane = gnubase.automationLane.add{track = track, target = {type = "controller", number = 7, channel = 0}}
	gnubase.automationPoint.add{lane = lane.lane.id,
		points = {{position = 0, value = 0.25, terminator = true}, {position = 48000, value = 0.5}}}
	test.equal(gnubase.automation.fillGaps{tracks = {track}, currentValue = true}.gaps, 1)
	local list = {}
	for _, point in ipairs(gnubase.automationLane.list{track = track}.lanes[1].points) do
		list[#list + 1] = {point.position, point.value}
	end
	test.equal(list, {{0, 0.25}, {0, 1}, {48000 - ms, 1}, {48000, 0.5}})
end)
