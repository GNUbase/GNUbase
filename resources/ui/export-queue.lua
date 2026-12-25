-- SPDX-License-Identifier: GPL-3.0-or-later
-- Saved queue controls use only the bounded queue API after the dialog's initial project read.
local mixdown = ExportMixdown
local escape, valueOf, checked = mixdown.escape, mixdown.valueOf, mixdown.checked
mixdown.queueStates = mixdown.queueStates or {}
local states = mixdown.queueStates
local queueEvents = {"mixdown.queueChanged", "mixdown.formatPresetsChanged", "mixdown.namingSchemesChanged",
	"project.changed", "project.reset", "tempo.changed", "signature.changed",
	"settings.changed", "job.finished"}

local function stateId(document)
	return tonumber(tostring(document:GetAttribute("export-queue-state") or ""))
end

local function state(document) return states[stateId(document)] end
mixdown.queueState = state

local function set(document, id, value)
	document:GetElementById(id):SetAttribute("value", tostring(value))
end

local function check(document, id, value)
	local control = document:GetElementById(id)
	if value then control:SetAttribute("checked", "") else control:RemoveAttribute("checked") end
end

local function enable(document, id, value)
	local control = document:GetElementById(id)
	if value then control:RemoveAttribute("disabled") else control:SetAttribute("disabled", "") end
end

local function message(document, text)
	document:GetElementById("mixdown-message").inner_rml = escape(text or "")
end

function mixdown.useLocators(document)
	local transport = gnubase.transport.get()
	mixdown.showRange(document, transport.left, transport.right)
	mixdown.changed(document)
end

function mixdown.parameters(document)
	local st = state(document)
	local parameters = {}
	-- Preserve settings not yet offered by the dialog, such as render point and Broadcast Wave metadata.
	for key, value in pairs(st.base or {}) do parameters[key] = value end
	for _, key in ipairs({"name", "folder", "format", "channel-mode", "bit-depth"}) do
		local parameter = ({["channel-mode"] = "channelMode", ["bit-depth"] = "sampleFormat"})[key] or key
		parameters[parameter] = valueOf(document, "mixdown-" .. key)
	end
	parameters.sampleRate = tonumber(valueOf(document, "mixdown-sample-rate"))
	parameters.dither = checked(document, "mixdown-dither")
	parameters.normalize = checked(document, "mixdown-normalize") and tonumber(valueOf(document, "mixdown-peak")) or nil
	local fileSettings = mixdown.fileSettings(document)
	for _, key in ipairs({"broadcastWave", "ixml", "waveExtensible", "rf64", "flacCompression", "mp3BitRate",
		"mp3HighQuality", "oggQuality", "tags"}) do
		parameters[key] = fileSettings[key]
	end
	parameters.conflicts = valueOf(document, "mixdown-conflicts")
	parameters.namingScheme = mixdown.namingScheme(document)
	mixdown.generalParameters(document, parameters)
	local markerProblem
	parameters.markerChunk, markerProblem = mixdown.markerChunk(document)
	parameters.channels = {}
	for _, id in ipairs(st.channels) do
		if checked(document, "mixdown-channel-" .. id) then parameters.channels[#parameters.channels + 1] = id end
	end
	local rangeProblem = mixdown.rangeParameters(document, parameters)
	local problem
	if parameters.name == "" then problem = gnubase.ui.translate{id="mixdown.errorName"}
	elseif #parameters.channels == 0 then problem = gnubase.ui.translate{id="mixdown.errorChannel"}
	else problem = rangeProblem or markerProblem end
	return parameters, problem
end

local function same(a, b)
	if type(a) ~= type(b) then return false end
	if type(a) ~= "table" then return a == b end
	for key, value in pairs(a) do if not same(value, b[key]) then return false end end
	for key in pairs(b) do if a[key] == nil then return false end end
	return true
end

local function queueDetails(document, settings, projectSampleRate)
	local marker = "\x1f"
	local hz = function(value)
		return gnubase.ui.translate{id="mixdown.hz", arguments={value=mixdown.numberText(value)}}
	end
	local ranges = mixdown.rangeLabel(settings)
	local start, finish
	if not ranges then start, finish = mixdown.rangeText(document, settings, projectSampleRate) end
	local details = gnubase.ui.translate{id=ranges and "mixdown.queueRangeDetails" or "mixdown.queueDetails", arguments={
		folder = marker,
		format = mixdown.choiceLabel(mixdown.fileTypes, settings.format),
		sampleRate = hz(settings.sampleRate),
		bitDepth = mixdown.depthText(settings),
		channelMode = mixdown.choiceLabel(mixdown.channelModes, settings.channelMode),
		channels = gnubase.ui.translate{id="mixdown.channelCount", count=#settings.channels},
		start = start,
		["end"] = finish,
		ranges = ranges,
		point = mixdown.processingLabel(settings) or mixdown.pointLabel(settings.point),
	}}
	return (escape(details):gsub(marker, function()
		return '<span data-i18n-user="">' .. escape(settings.folder) .. "</span>"
	end))
end

local function showQueue(document)
	local st, rows = state(document), {}
	st.busy = true
	for index, entry in ipairs(st.entries) do
		local settings = entry.settings
		rows[#rows + 1] = '<listitem id="mixdown-job-' .. index .. '" value="' .. index .. '"' ..
			(st.selected == index and ' selected' or '') .. '>' .. index .. '. <span data-i18n-user="">' ..
			escape(settings.name) .. '</span><div class="queue-details">' ..
			queueDetails(document, settings, entry.projectSampleRate) .. '</div></listitem>'
	end
	document:GetElementById("mixdown-queue-list").inner_rml = table.concat(rows)
	document:GetElementById("mixdown-queue-count").inner_rml =
		escape(gnubase.ui.translate{id="mixdown.queueCount", arguments={count=tostring(#st.entries)}})
	enable(document, "mixdown-queue-add", #st.entries < 20)
	enable(document, "mixdown-queue-start", #st.entries > 0)
	enable(document, "mixdown-queue-clear", #st.entries > 0)
	for _, id in ipairs({"update", "remove"}) do enable(document, "mixdown-queue-" .. id, st.selected ~= nil) end
	document:GetElementById("mixdown-queue-update"):SetClass("primary", false)
	st.busy = false
end

function mixdown.changed(document, event)
	if event and mixdown.refreshScheme then mixdown.refreshScheme(document) end
	if event then
		local id = event.target_element.id
		if id == "mixdown-queue-list" or id == "mixdown-channel-search" or id == "mixdown-keep-open" or
			id == "mixdown-recent-paths" or id == "mixdown-scheme-attribute" or id == "mixdown-scheme-text" or
			id == "mixdown-scheme-name" or id == "mixdown-scheme-preset" or
			id == "mixdown-sync-selection" then return end
	end
	local st = state(document)
	if st then mixdown.stopAsking(document) end
	if not st or st.busy or st.formatFilling or st.locationFilling then return end
	if st.formatPreset and not same(st.formatPreset, mixdown.fileSettings(document)) then
		st.formatPreset = nil
		set(document, "mixdown-format-preset", "")
	end
	if st.selected then document:GetElementById("mixdown-queue-update"):SetClass("primary", true) end
end

-- Shows an export's settings but for a range in samples, with st.channels as the channels listed.
local function applySettings(document, settings)
	local st = state(document)
	for _, key in ipairs({"name", "folder"}) do set(document, "mixdown-" .. key, settings[key]) end
	st.formatPreset = nil
	set(document, "mixdown-format-preset", "")
	check(document, "mixdown-marker-chunk", settings.markerChunk ~= nil)
	mixdown.applyFormat(document, settings)
	set(document, "mixdown-conflicts", settings.conflicts or "unique")
	check(document, "mixdown-dither", settings.dither)
	check(document, "mixdown-normalize", settings.normalize ~= nil)
	set(document, "mixdown-peak", settings.normalize or -0.3)
	mixdown.bitDepthChanged(document)
	mixdown.applyRange(document, settings)
	mixdown.applyScheme(document, settings)
	mixdown.applyGeneral(document, settings)
	local wanted = {}
	for _, id in ipairs(settings.channels) do wanted[id] = true end
	for _, id in ipairs(st.channels) do check(document, "mixdown-channel-" .. id, wanted[id]) end
end

-- Shows the settings of the project's last export, if it has any. The range stays the locators', the name the next one
-- of Auto Update Name, and the main mix is checked if the channels are gone.
local function applyLastExport(document)
	local st, settings = state(document), gnubase.mixdown.lastExport().settings
	if not settings then return end
	st.busy = true
	if checked(document, "mixdown-auto-name") then settings.name = valueOf(document, "mixdown-name") end
	if #settings.channels == 0 then
		for _, id in ipairs(st.channels) do
			if checked(document, "mixdown-channel-" .. id) then settings.channels = {id} end
		end
	end
	applySettings(document, settings)
	st.busy = false
	mixdown.refreshScheme(document)
end

function mixdown.selectJob(document)
	local st = state(document)
	if not st or st.busy then return end
	local index = tonumber(valueOf(document, "mixdown-queue-list"))
	local entry = index and st.entries[index]
	if not entry then return end
	mixdown.stopAsking(document)
	st.busy, st.selected, st.base = true, index, entry.settings
	local settings = entry.settings
	local wanted = {}
	for _, id in ipairs(settings.channels) do wanted[id] = true end
	-- Keep stale references visible and checked so Update cannot silently discard a missing channel.
	local missing = {}
	st.channels = {}
	for _, id in ipairs(st.normalChannels) do st.channels[#st.channels + 1] = id; wanted[id] = nil end
	for id in pairs(wanted) do
		st.channels[#st.channels + 1] = id
		missing[#missing + 1] = '<div class="field channel"><input type="checkbox" id="mixdown-channel-' ..
			id .. '"/><span>' ..
			escape(gnubase.ui.translate{id="mixdown.missingChannel", arguments={id=tostring(id)}}) ..
			'</span></div>'
	end
	document:GetElementById("mixdown-missing-channels").inner_rml = table.concat(missing)
	applySettings(document, settings)
	if settings.start then
		mixdown.showRange(document, settings.start, settings["end"], entry.projectSampleRate)
	end
	st.busy = false
	mixdown.filterChannels(document)
	mixdown.refreshScheme(document)
	for _, id in ipairs({"update", "remove"}) do enable(document, "mixdown-queue-" .. id, true) end
	document:GetElementById("mixdown-queue-update"):SetClass("primary", false)
	message(document, "")
end

-- conflicts answers Always Ask for the queue's export.
function mixdown.queueAction(document, action, conflicts)
	local st = state(document)
	if action == "Export" and not conflicts then
		mixdown.askConflicts(document, {}, function(answer) mixdown.queueAction(document, action, answer) end)
		return
	end
	local parameters, problem = {conflicts = conflicts}, nil
	if action == "Add" or action == "Update" then
		parameters.settings, problem = mixdown.parameters(document)
	end
	if action == "Update" or action == "Remove" then
		if not st.selected then return end
		parameters.index = st.selected - 1
	end
	if problem then message(document, problem); return end
	st.busy = true
	local ok, result = pcall(gnubase.mixdown["queue" .. action], parameters)
	st.busy = false
	if not ok then message(document, result); return end
	if action == "Export" then
		for _, entry in ipairs(st.entries) do
			if entry.settings.afterExport == "createNewProject" then
				mixdown.openNewProject(result.job.id)
				break
			end
		end
		document:Close()
		return
	end
	mixdown.stopAsking(document)
	-- A fresh bounded read also includes concurrent changes from other clients.
	st.entries = gnubase.mixdown.queueGet().entries
	if not same(st.entries, result.entries) then st.selected = nil
	elseif action == "Add" then st.selected = #st.entries
	elseif action ~= "Update" then st.selected = nil end
	st.base = st.selected and st.entries[st.selected] and st.entries[st.selected].settings or nil
	showQueue(document)
	message(document, "")
end

function mixdown.toggleQueue(document)
	local root = document:GetElementById("export-mixdown-dialog")
	root:SetClass("queue-open", not root:IsClassSet("queue-open"))
end

function mixdown.queueDetails(document, expanded)
	document:GetElementById("export-mixdown-dialog"):SetClass("queue-details-open", expanded)
end

function mixdown.loadQueue(document, project, channels)
	local st = {normalChannels = channels, channels = channels, rate = project.sampleRate,
		entries = gnubase.mixdown.queueGet().entries}
	mixdown.nextQueueState = (mixdown.nextQueueState or 0) + 1
	document:SetAttribute("export-queue-state", mixdown.nextQueueState)
	states[mixdown.nextQueueState] = st
	mixdown.loadRanges(document, project)
	mixdown.useLocators(document)
	mixdown.loadFormatOptions(document)
	mixdown.loadGeneral(document, project)
	mixdown.loadNaming(document)
	local function timeChanged(changes)
		local busy, rate = st.busy, st.rate
		local update = document:GetElementById("mixdown-queue-update")
		local edited = update:IsClassSet("primary")
		st.busy = true -- the same range in another format is no edit of a selected job
		local changed = mixdown.timeChanged(document, changes)
		st.busy = busy
		if not changed then return end
		st.rate = st.time.sampleRate
		if st.rate ~= rate then mixdown.formatChanged(document) end -- MP3's High-Quality Mode follows the project's rate
		showQueue(document)
		update:SetClass("primary", edited)
	end
	st.follow = function(event)
		if event.name == "project.reset" then document:Close()
		elseif event.name == "mixdown.queueChanged" then
			if st.busy then return end
			local entries = gnubase.mixdown.queueGet().entries
			if same(st.entries, entries) then return end
			st.entries, st.selected, st.base = entries, nil, nil
			mixdown.stopAsking(document)
			showQueue(document)
		elseif event.name == "mixdown.formatPresetsChanged" then mixdown.refreshFormatPresets(document)
		elseif event.name == "mixdown.namingSchemesChanged" then mixdown.refreshSchemes(document)
		elseif event.name == "job.finished" then mixdown.exportFinished(document, event.data.job)
		elseif event.name == "settings.changed" then
			if event.data.values["ui.mixdownRecentPaths"] ~= nil then mixdown.refreshPaths(document) end
			timeChanged({userFramesPerSecond = event.data.values["transport.userFramesPerSecond"]})
		else -- the project's setup, tempo or signatures
			timeChanged(event.data)
		end
	end
	for _, name in ipairs(queueEvents) do gnubase.on(name, st.follow) end
	applyLastExport(document)
	showQueue(document)
end

function mixdown.closeQueue(document)
	local st = state(document)
	if not st then return end
	for _, name in ipairs(queueEvents) do gnubase.off(name, st.follow) end
	states[stateId(document)] = nil
end
