-- SPDX-License-Identifier: GPL-3.0-or-later
-- The waveform in the fade displays of the fade dialog and the crossfade editor (reference manual pp. 386, 389): the
-- peaks of a stretch of an audio event's clip, its channels in one, as a fade display's peaks attribute takes them.
FadeWaves = {}

local g_columns = 256

-- What a fade display needs of an audio event as project.get has it: its media, the clip frame it starts at, the
-- clip frames it plays for (a warped event's fadeRoom) and its clip's frames per millisecond.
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
	return {media = media, offset = event.offset, rate = rate / 1000,
		frames = event.fadeRoom or math.floor(event.length * rate / project.sampleRate + 0.5)}
end

-- Shows in a fade display the peaks of frames clip frames of the source from frame from after its start, within
-- what it plays; none if that is no frame or the file has no peaks.
function FadeWaves.show(display, source, from, frames)
	from = math.max(0, math.min(math.floor(from + 0.5), source.frames))
	frames = math.min(math.floor(frames + 0.5), source.frames - from)
	local columns = {}
	if source.media ~= nil and frames >= 1 then
		local ok, result = pcall(gnubase.media.peaks,
			{media = source.media, start = source.offset + from, frames = frames, pixels = math.min(g_columns, frames)})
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
	display:SetAttribute("peaks", table.concat(columns, " "))
end
