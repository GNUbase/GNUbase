-- SPDX-License-Identifier: GPL-3.0-or-later
-- The waveform in the fade displays of the fade dialog and the crossfade editor (reference manual pp. 386, 389): the
-- peaks of a stretch of an audio event's clip, its channels in one, as a fade display's peaks attribute takes them.
FadeWaves = {}

local g_columns = 256

-- What a fade display needs of an audio event as project.get has it: its media, the clip frame it starts at, the
-- frames its fades are measured in (a warped event's fadeRoom, else its length), the clip frames per such frame and
-- its clip's frames per millisecond.
function FadeWaves.source(project, event)
	local media = nil
	for _, clip in ipairs(project.clips) do
		if clip.id == event.clip then
			media = clip.media
		end
	end
	local rate = project.sampleRate
	for _, file in ipairs(project.media) do
		if file.id == media then
			rate = file.sampleRate
		end
	end
	local room = event.fadeRoom or event.length
	return {media = media, offset = event.offset, rate = rate / 1000, frames = room,
		scale = room > 0 and event.length / room or 1}
end

-- The peaks of frames fade frames of the source from frame from after its start, within what it plays, as a fade
-- display's peaks attribute takes them: "low:high" pairs; none if that is no frame or the file has no peaks.
function FadeWaves.peaks(source, from, frames)
	from = math.max(0, math.min(from, source.frames))
	frames = math.min(frames, source.frames - from)
	local start = math.floor(source.offset + from * source.scale + 0.5)
	local clipFrames = math.floor(source.offset + (from + frames) * source.scale + 0.5) - start
	local columns = {}
	if source.media ~= nil and clipFrames >= 1 then
		local ok, result = pcall(gnubase.media.peaks,
			{media = source.media, start = start, frames = clipFrames, pixels = math.min(g_columns, clipFrames)})
		if ok and #result.channels > 0 then
			for i = 1, #result.channels[1].min do
				local low, high = 32767, -32767
				for _, channel in ipairs(result.channels) do
					low = math.min(low, channel.min[i])
					high = math.max(high, channel.max[i])
				end
				columns[#columns + 1] = string.format("%d:%d", low, high)
			end
		end
	end
	return table.concat(columns, " ")
end

-- Shows those peaks in a fade display.
function FadeWaves.show(display, source, from, frames)
	display:SetAttribute("peaks", FadeWaves.peaks(source, from, frames))
end

-- Calls redraw when the media of one of the sources sources() gives gets new peaks (media.peaksReady), as a file
-- just recorded, imported or changed does once its peaks are made. Returns the handler, for FadeWaves.stop.
function FadeWaves.follow(sources, redraw)
	local handler = function(event)
		for _, source in ipairs(sources()) do
			if source.media ~= nil and event.data.media == source.media then
				redraw()
				return
			end
		end
	end
	gnubase.on("media.peaksReady", handler)
	return handler
end

function FadeWaves.stop(handler)
	if handler ~= nil then
		gnubase.off("media.peaksReady", handler)
	end
end
