-- SPDX-License-Identifier: GPL-3.0-or-later
-- What a mixdown exports besides the locator range, and with which effects (reference manual pp. 1480-1484): cycle
-- markers and arranger chains, listed as the dialog's initial project read has them, and the question that Always Ask
-- asks about files that exist.
local mixdown = ExportMixdown
local valueOf, checked, escape = mixdown.valueOf, mixdown.checked, mixdown.escape
local kinds = {"cycleMarkers", "arrangerChains"}
local rangeLabels = {cycleMarkers = "mixdown.cycleMarkers", arrangerChains = "mixdown.arrangerChains"}
local processingLabels = {insertsAndStrip = "mixdown.insertsAndStrip", dry = "mixdown.dry",
	completeSignalPath = "mixdown.completeSignalPath",
	completeSignalPathMasterFx = "mixdown.completeSignalPathMasterFx"}

-- Lists the cycle markers and arranger chains, with those that settings export checked. One that is gone stays listed
-- and checked, so that Update Job cannot silently discard it.
local function showRanges(document, settings)
	local st = mixdown.queueState(document)
	st.rangeIds = {}
	for _, kind in ipairs(kinds) do
		local rows, ids, wanted = {}, {}, {}
		for _, id in ipairs(settings[kind] or {}) do wanted[id] = true end
		local function add(id, text)
			ids[#ids + 1] = id
			rows[#rows + 1] = '<div class="field channel"><input type="checkbox" id="mixdown-range-' .. id .. '"' ..
				(wanted[id] and " checked" or "") .. "/>" .. text .. "</div>"
			wanted[id] = nil
		end
		for _, range in ipairs(st.ranges[kind]) do
			add(range.id, '<span data-i18n-user="">' .. escape(range.name) .. "</span>")
		end
		for _, id in ipairs(settings[kind] or {}) do
			if wanted[id] then
				add(id, "<span>" ..
					escape(gnubase.ui.translate{id="mixdown.missingRange", arguments={id=tostring(id)}}) .. "</span>")
			end
		end
		st.rangeIds[kind] = ids
		document:GetElementById("mixdown-" .. kind).inner_rml = table.concat(rows)
	end
end

function mixdown.rangeChanged(document)
	local root = document:GetElementById("export-mixdown-dialog")
	for _, kind in ipairs(kinds) do root:SetClass(kind, valueOf(document, "mixdown-range") == kind) end
	-- Start, End and the locators are the first kind's.
	for _, id in ipairs({"mixdown-start", "mixdown-end", "mixdown-use-locators"}) do
		local control = document:GetElementById(id)
		if valueOf(document, "mixdown-range") == "locators" then control:RemoveAttribute("disabled")
		else control:SetAttribute("disabled", "") end
	end
end

-- The checked cycle markers or arranger chains, or nil while the dialog exports another kind of range.
function mixdown.checkedRanges(document, kind)
	if valueOf(document, "mixdown-range") ~= kind then return nil end
	local ids = {}
	for _, id in ipairs(mixdown.queueState(document).rangeIds[kind]) do
		if checked(document, "mixdown-range-" .. id) then ids[#ids + 1] = id end
	end
	return ids
end

-- Puts the range and the effects into an export's parameters, and returns what is wrong with them, if anything.
function mixdown.rangeParameters(document, parameters)
	parameters.start, parameters["end"] = nil, nil
	parameters.processing = valueOf(document, "mixdown-processing")
	if parameters.processing == "insertsAndStrip" then parameters.processing = nil else parameters.point = nil end
	local ranges
	for _, kind in ipairs(kinds) do
		parameters[kind] = mixdown.checkedRanges(document, kind)
		ranges = ranges or parameters[kind]
	end
	if ranges then return #ranges == 0 and gnubase.ui.translate{id="mixdown.errorRanges"} or nil end
	local start, finish = tonumber(valueOf(document, "mixdown-start")), tonumber(valueOf(document, "mixdown-end"))
	parameters.start, parameters["end"] = start and math.tointeger(start), finish and math.tointeger(finish)
	if not parameters.start or not parameters["end"] or parameters.start < 0 or
		parameters["end"] <= parameters.start then return gnubase.ui.translate{id="mixdown.errorRange"} end
end

-- Shows a saved job's range and effects.
function mixdown.applyRange(document, settings)
	local range = "locators"
	for _, kind in ipairs(kinds) do if settings[kind] then range = kind end end
	document:GetElementById("mixdown-range"):SetAttribute("value", range)
	document:GetElementById("mixdown-processing"):SetAttribute("value", settings.processing or "insertsAndStrip")
	showRanges(document, settings)
	mixdown.rangeChanged(document)
end

-- A saved job's cycle markers or arranger chains, such as "Cycle Markers: 2", or nil for a job with a start and end.
function mixdown.rangeLabel(settings)
	for _, kind in ipairs(kinds) do
		if settings[kind] then return gnubase.ui.translate{id=rangeLabels[kind]} .. ": " .. #settings[kind] end
	end
end

-- A saved job's Effects choice, or nil for one with a render point instead.
function mixdown.processingLabel(settings)
	return settings.processing and gnubase.ui.translate{id=processingLabels[settings.processing]}
end

function mixdown.loadRanges(document, project)
	local tracks, trackCount = {}, 0
	for _, track in ipairs(project.tracks) do
		if track.type == "marker" then tracks[track.id] = track.name; trackCount = trackCount + 1 end
	end
	local markers, chains = {}, {}
	for _, marker in ipairs(project.markers) do
		if marker.type == "cycle" then
			local name = marker.number .. " " .. marker.name
			if trackCount > 1 then name = tracks[marker.track] .. ": " .. name end
			markers[#markers + 1] = {id = marker.id, name = name}
		end
	end
	for _, chain in ipairs(project.arranger.chains) do chains[#chains + 1] = {id = chain.id, name = chain.name} end
	mixdown.queueState(document).ranges = {cycleMarkers = markers, arrangerChains = chains}
	showRanges(document, {})
	-- Only now: the select dispatches change while the document is parsed.
	document:GetElementById("mixdown-range"):SetAttribute("onchange", "ExportMixdown.rangeChanged(document)")
end

-- Always Ask (reference manual p. 1482): asks what to do with the files that exist and goes on with the answer,
-- overwrite or unique; go on at once if there are none.
function mixdown.askConflicts(document, parameters, goOn)
	mixdown.stopAsking(document)
	local ok, result = pcall(gnubase.mixdown.conflicts, parameters)
	document:GetElementById("mixdown-message").inner_rml = not ok and escape(result) or ""
	if not ok then return end
	if #result.files == 0 then goOn("unique"); return end
	document:GetElementById("mixdown-question").inner_rml = escape(gnubase.ui.translate{id="mixdown.filesExist"}) .. ' <span data-i18n-user="">' ..
		escape(table.concat(result.files, ", ")) .. "</span>"
	mixdown.queueState(document).goOn = goOn
	document:GetElementById("export-mixdown-dialog"):SetClass("asking", true)
end

-- Takes the question back: it was answered, or the settings or the queue changed.
function mixdown.stopAsking(document)
	local st = mixdown.queueState(document)
	if not st.goOn then return end
	st.goOn = nil
	document:GetElementById("export-mixdown-dialog"):SetClass("asking", false)
	document:GetElementById("mixdown-question").inner_rml = ""
end

function mixdown.answerConflicts(document, conflicts)
	local goOn = mixdown.queueState(document).goOn
	mixdown.stopAsking(document)
	if goOn then goOn(conflicts) end
end
