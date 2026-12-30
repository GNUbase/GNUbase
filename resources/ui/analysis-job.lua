-- SPDX-License-Identifier: GPL-3.0-or-later
-- A dialog owns one analysis job. Replacing it or closing the dialog cancels it; only its latest result is shown.
-- Capture pool clips as whole-clip sources, or the selected project events with their optional editor range.
function analysisSources(document)
	local wanted, sources, sections = {}, {}, {}
	local pool = tostring(document:GetAttribute("clips") or "")
	for id in (pool ~= "" and pool or tostring(document:GetAttribute("events") or "")):gmatch("%d+") do
		wanted[tonumber(id)] = true
	end
	for event, start, finish in tostring(document:GetAttribute("sections") or ""):gmatch("(%d+):(%d+):(%d+)") do
		sections[tonumber(event)] = {tonumber(start), tonumber(finish)}
	end
	local project = gnubase.project.get()
	local clips, media = {}, {}
	for _, item in ipairs(project.media) do media[item.id] = item end
	for _, clip in ipairs(project.clips) do
		clips[clip.id] = clip
		if pool ~= "" and wanted[clip.id] then
			sources[#sources + 1] = {clip = clip.id, media = clip.media, name = clip.name,
				offset = 0, length = media[clip.media].length, channels = media[clip.media].channels,
				sampleRate = media[clip.media].sampleRate, tempo = clip.warp.tempo}
		end
	end
	if pool == "" then
		for _, event in ipairs(project.audioEvents) do
			if wanted[event.id] then
				event.name, event.media = clips[event.clip].name, clips[event.clip].media
				event.channels, event.sampleRate = media[event.media].channels, media[event.media].sampleRate
				event.tempo = clips[event.clip].warp.tempo
				local section = sections[event.id]
				if section then event.offset, event.length = section[1], section[2] - section[1] end
				local start, finish = tonumber(document:GetAttribute("start")), tonumber(document:GetAttribute("end"))
				if start and finish then event.offset, event.length = start, finish - start end
				sources[#sources + 1] = event
			end
		end
	end
	return sources
end

-- texts replaces the analysis' own: progress(data) says how far a job.progress is, cancelled that the job was
-- cancelled. progress must not call gnubase, as it runs in the event handler.
function createAnalysisJob(message, texts)
	texts = texts or {}
	local pending, complete
	-- Translated once here: looking strings up from a job event handler would dispatch events again.
	local marker = "\1"
	local progressTemplate = gnubase.ui.translate{id="analysis.analyzing", arguments={percent=marker}}
	local cancelled = texts.cancelled or gnubase.ui.translate{id="analysis.cancelled"}
	local progressText = texts.progress or function(data)
		local percent = tostring(math.floor(data.progress * 100))
		return (progressTemplate:gsub(marker, function() return percent end))
	end
	local function cancel()
		local previous = pending
		pending = nil
		if previous then pcall(gnubase.job.cancel, {job = previous}) end
	end
	local function finish(job)
		if job.id ~= pending or job.state == "running" then return end
		pending = nil
		message("")
		complete(job.state == "done", job.state == "done" and job.result or job.error or cancelled)
	end
	local function progress(event)
		if event.data.job == pending then
			message(progressText(event.data))
		end
	end
	local function finished(event) finish(event.data.job) end
	gnubase.on("job.progress", progress)
	gnubase.on("job.finished", finished)
	return {
		cancel = cancel,
		-- Cancels the job but keeps following it, so that done hears that it was cancelled.
		stop = function()
			if pending then pcall(gnubase.job.cancel, {job = pending}) end
		end,
		start = function(command, parameters, done)
			cancel()
			complete = done
			message(progressText({progress = 0}))
			local ok, result = pcall(command, parameters)
			if not ok then message(""); done(false, result); return end
			pending = result.job.id
			-- A fast job can finish before start returns and before its id is known here.
			finish(gnubase.job.get{job = pending}.job)
		end,
		close = function()
			gnubase.off("job.progress", progress)
			gnubase.off("job.finished", finished)
			cancel()
		end
	}
end
