-- SPDX-License-Identifier: GPL-3.0-or-later
-- File format presets are user settings; name, path, channels, range and processing stay in the dialog.
local mixdown = ExportMixdown
local valueOf, checked, escape = mixdown.valueOf, mixdown.checked, mixdown.escape
local function set(document, id, value) document:GetElementById(id):SetAttribute("value", tostring(value)) end
local function check(document, id, value)
	local control = document:GetElementById(id)
	if value then control:SetAttribute("checked", "") else control:RemoveAttribute("checked") end
end
local function enable(document, id, value)
	local control = document:GetElementById(id)
	if value then control:RemoveAttribute("disabled") else control:SetAttribute("disabled", "") end
end
local broadcastKeys = {"description", "author", "reference"}
local tagKeys = {"title", "artist", "album", "year", "genre", "track", "comment"}
-- MP3 has no higher sample rate, and these bit rates in kbit/s, not all at every sample rate: the engine says which.
local mp3HighestRate = 48000
local mp3Rates = {[8000] = true, [11025] = true, [12000] = true, [16000] = true, [22050] = true, [24000] = true,
	[32000] = true, [44100] = true, [48000] = true}
local mp3BitRates = {8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 192, 224, 256, 320}

-- Lists the offered sample rates up to highest (all without it), and rate itself, and selects rate.
local function fillRates(document, rate, highest)
	local st = mixdown.queueState(document)
	local filling = st.formatFilling
	st.formatFilling = true
	local select = Element.As.ElementFormControlSelect(document:GetElementById("mixdown-sample-rate"))
	select:RemoveAll()
	local rates, selection = {}, nil
	for _, value in ipairs(mixdown.sampleRates) do
		if not highest or value <= highest then rates[#rates + 1] = value end
		if value == rate and rates[#rates] == rate then selection = #rates end
	end
	if not selection then rates[#rates + 1] = rate; selection = #rates end
	for _, value in ipairs(rates) do
		local text = mixdown.numberText(value)
		select:Add(escape(gnubase.ui.translate{id="mixdown.hz", arguments={value=text}}), text)
	end
	select.selection = selection
	st.ratesUpTo, st.formatFilling = highest, filling
end

local function message(document, value)
	document:GetElementById("mixdown-message").inner_rml = escape(value or "")
end

function mixdown.lossy(format) return format == "mp3" or format == "ogg" end

function mixdown.bitRateText(rate)
	return gnubase.ui.translate{id="mixdown.kilobits", arguments={value=mixdown.numberText(rate)}}
end

-- What the export queue shows for a file's bit depth: of the lossy formats, the bit rate or the quality.
function mixdown.depthText(settings)
	if settings.format == "mp3" then return mixdown.bitRateText(settings.mp3BitRate) end
	if settings.format == "ogg" then
		return gnubase.ui.translate{id="mixdown.oggQualityValue",
			arguments={value=mixdown.numberText(settings.oggQuality)}}
	end
	return mixdown.choiceLabel(mixdown.bitDepths, settings.sampleFormat)
end

function mixdown.fileSettings(document)
	local settings = {format = valueOf(document, "mixdown-format"),
		sampleRate = tonumber(valueOf(document, "mixdown-sample-rate")),
		sampleFormat = valueOf(document, "mixdown-bit-depth"), channelMode = valueOf(document, "mixdown-channel-mode")}
	if settings.format == "wav" and checked(document, "mixdown-broadcast-wave") then
		settings.broadcastWave = {}
		for _, key in ipairs(broadcastKeys) do
			settings.broadcastWave[key] = valueOf(document, "mixdown-broadcast-" .. key)
		end
	end
	if settings.format == "wav" then
		settings.waveExtensible = not checked(document, "mixdown-no-extensible")
		settings.rf64 = not checked(document, "mixdown-no-rf64")
	elseif settings.format == "flac" then
		settings.flacCompression = tonumber(valueOf(document, "mixdown-flac-compression"))
	elseif settings.format == "mp3" then
		settings.mp3BitRate = tonumber(valueOf(document, "mixdown-mp3-bit-rate"))
		settings.mp3HighQuality = checked(document, "mixdown-mp3-high-quality")
	elseif settings.format == "ogg" then
		settings.oggQuality = tonumber(valueOf(document, "mixdown-ogg-quality"))
	end
	if mixdown.lossy(settings.format) and checked(document, "mixdown-tags") then
		settings.tags = {}
		for _, key in ipairs(tagKeys) do settings.tags[key] = valueOf(document, "mixdown-tag-" .. key) end
	end
	if (settings.format == "wav" or settings.format == "aiff") and checked(document, "mixdown-ixml") then
		settings.ixml = {tempo = checked(document, "mixdown-ixml-tempo"),
			dualMono = checked(document, "mixdown-ixml-dual-mono")}
	end
	return settings
end

function mixdown.formatChanged(document)
	local format = valueOf(document, "mixdown-format")
	local wave, mp3, lossy = format == "wav", format == "mp3", mixdown.lossy(format)
	-- The list offers MP3 only its rates; a higher one becomes 44.1 or 48 kHz, whichever it is a multiple of.
	-- High-Quality Mode shows the rate that the engine takes: the project's, or one of these two if MP3 lacks it.
	local st, highQuality = mixdown.queueState(document), mp3 and checked(document, "mixdown-mp3-high-quality")
	local selected = tonumber(valueOf(document, "mixdown-sample-rate"))
	local rate = highQuality and st.rate or selected
	if mp3 and rate and (rate > mp3HighestRate or highQuality and not mp3Rates[rate]) then
		rate = rate % 11025 == 0 and 44100 or mp3HighestRate
	end
	local highest = mp3 and mp3HighestRate or nil
	if st.ratesUpTo ~= highest or rate ~= selected then fillRates(document, rate, highest) end
	enable(document, "mixdown-sample-rate", not highQuality)
	enable(document, "mixdown-bit-depth", not lossy)
	mixdown.bitDepthChanged(document)
	enable(document, "mixdown-mp3-bit-rate", mp3)
	enable(document, "mixdown-mp3-high-quality", mp3)
	enable(document, "mixdown-ogg-quality", format == "ogg")
	enable(document, "mixdown-tags", lossy)
	for _, key in ipairs(tagKeys) do
		enable(document, "mixdown-tag-" .. key, lossy and checked(document, "mixdown-tags"))
	end
	enable(document, "mixdown-broadcast-wave", wave)
	enable(document, "mixdown-no-extensible", wave)
	enable(document, "mixdown-no-rf64", wave)
	enable(document, "mixdown-flac-compression", format == "flac")
	enable(document, "mixdown-marker-chunk", wave)
	document:GetElementById("export-mixdown-dialog"):SetClass("markerChunk",
		wave and checked(document, "mixdown-marker-chunk"))
	local ixml = wave or format == "aiff"
	enable(document, "mixdown-ixml", ixml)
	for _, id in ipairs({"mixdown-ixml-tempo", "mixdown-ixml-dual-mono"}) do
		enable(document, id, ixml and checked(document, "mixdown-ixml"))
	end
	for _, key in ipairs(broadcastKeys) do
		enable(document, "mixdown-broadcast-" .. key, wave and checked(document, "mixdown-broadcast-wave"))
	end
end

function mixdown.applyFormat(document, settings)
	local st = mixdown.queueState(document)
	st.formatFilling = true
	for id, key in pairs({format = "format", ["bit-depth"] = "sampleFormat", ["channel-mode"] = "channelMode"}) do
		set(document, "mixdown-" .. id, settings[key])
	end
	fillRates(document, settings.sampleRate, settings.format == "mp3" and mp3HighestRate or nil)
	check(document, "mixdown-no-extensible", settings.waveExtensible == false)
	check(document, "mixdown-no-rf64", settings.rf64 == false)
	set(document, "mixdown-flac-compression", settings.flacCompression or 5)
	check(document, "mixdown-ixml", settings.ixml ~= nil)
	check(document, "mixdown-ixml-tempo", settings.ixml and settings.ixml.tempo)
	check(document, "mixdown-ixml-dual-mono", settings.ixml and settings.ixml.dualMono)
	set(document, "mixdown-mp3-bit-rate", settings.mp3BitRate or 128)
	check(document, "mixdown-mp3-high-quality", settings.mp3HighQuality)
	set(document, "mixdown-ogg-quality", settings.oggQuality or 3)
	check(document, "mixdown-tags", settings.tags ~= nil)
	if settings.tags then
		for _, key in ipairs(tagKeys) do set(document, "mixdown-tag-" .. key, settings.tags[key] or "") end
	end
	check(document, "mixdown-broadcast-wave", settings.broadcastWave ~= nil)
	if settings.broadcastWave then
		for _, key in ipairs(broadcastKeys) do
			set(document, "mixdown-broadcast-" .. key, settings.broadcastWave[key] or st.broadcastDefaults[key])
		end
	end
	mixdown.formatChanged(document)
	st.formatFilling = false
end

function mixdown.refreshFormatPresets(document, selected)
	local st = mixdown.queueState(document)
	selected = selected or valueOf(document, "mixdown-format-preset")
	local report = gnubase.mixdown.formatPresets()
	st.formatPresets, st.formatFilling, st.formatReadOnly = report.presets, true, report.readOnly
	local select = Element.As.ElementFormControlSelect(document:GetElementById("mixdown-format-preset"))
	select:RemoveAll()
	select:Add(escape(gnubase.ui.translate{id="mixdown.customSettings"}), "")
	local found = false
	for index, preset in ipairs(st.formatPresets) do
		local option = select:Add(escape(preset.name), preset.name)
		select.options[option + 1].element:SetAttribute("data-i18n-user", "")
		if preset.name == selected then select.selection = index + 1; found = true end
	end
	if not found then select.selection = 1; st.formatPreset = nil end
	enable(document, "mixdown-preset-save", not report.readOnly)
	enable(document, "mixdown-preset-remove", found and not report.readOnly)
	enable(document, "mixdown-preset-rename", found and not report.readOnly)
	st.formatFilling = false
end

function mixdown.selectFormatPreset(document)
	local st = mixdown.queueState(document)
	if not st or st.busy or st.formatFilling then return end
	local selected = valueOf(document, "mixdown-format-preset")
	for _, preset in ipairs(st.formatPresets) do
		if preset.name == selected then
			mixdown.applyFormat(document, preset.settings)
			st.formatPreset = mixdown.fileSettings(document)
			set(document, "mixdown-preset-name", preset.name)
			enable(document, "mixdown-preset-remove", not st.formatReadOnly)
			enable(document, "mixdown-preset-rename", not st.formatReadOnly)
			mixdown.changed(document)
			return
		end
	end
	enable(document, "mixdown-preset-remove", false)
	enable(document, "mixdown-preset-rename", false)
	st.formatPreset = nil
end

function mixdown.saveFormatPreset(document)
	local name = valueOf(document, "mixdown-preset-name")
	local ok, failure = pcall(gnubase.mixdown.saveFormatPreset, {name = name, settings = mixdown.fileSettings(document)})
	message(document, not ok and failure or "")
	if ok then
		mixdown.refreshFormatPresets(document, name)
		mixdown.queueState(document).formatPreset = mixdown.fileSettings(document)
	end
end

function mixdown.renameFormatPreset(document)
	local oldName, newName = valueOf(document, "mixdown-format-preset"), valueOf(document, "mixdown-preset-name")
	local ok, failure = pcall(gnubase.mixdown.renameFormatPreset, {name = oldName, newName = newName})
	message(document, not ok and failure or "")
	if ok then mixdown.refreshFormatPresets(document, newName) end
end

function mixdown.removeFormatPreset(document)
	local name = valueOf(document, "mixdown-format-preset")
	local ok, failure = pcall(gnubase.mixdown.removeFormatPreset, {name = name})
	message(document, not ok and failure or "")
	if ok then mixdown.refreshFormatPresets(document) end
end

function mixdown.toggleFormatOptions(document)
	local root = document:GetElementById("export-mixdown-dialog")
	root:SetClass("format-options-open", not root:IsClassSet("format-options-open"))
end

function mixdown.loadFormatOptions(document)
	local st = mixdown.queueState(document)
	st.broadcastDefaults = {}
	for _, key in ipairs(broadcastKeys) do
		local preference = "audio.broadcast" .. key:sub(1, 1):upper() .. key:sub(2)
		st.broadcastDefaults[key] = gnubase.settings.get{key = preference}.value
		set(document, "mixdown-broadcast-" .. key, st.broadcastDefaults[key])
	end
	local bitRates = Element.As.ElementFormControlSelect(document:GetElementById("mixdown-mp3-bit-rate"))
	for index, rate in ipairs(mp3BitRates) do
		bitRates:Add(escape(mixdown.bitRateText(rate)), tostring(rate))
		if rate == 128 then bitRates.selection = index end
	end
	for _, id in ipairs({"mixdown-format", "mixdown-broadcast-wave", "mixdown-marker-chunk", "mixdown-ixml",
		"mixdown-mp3-high-quality", "mixdown-tags"}) do
		document:GetElementById(id):SetAttribute("onchange", "ExportMixdown.formatChanged(document)")
	end
	mixdown.formatChanged(document)
	mixdown.refreshFormatPresets(document)
end
