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
local function message(document, value)
	document:GetElementById("mixdown-message").inner_rml = escape(value or "")
end

function mixdown.fileSettings(document)
	local settings = {format = valueOf(document, "mixdown-format"),
		sampleRate = tonumber(valueOf(document, "mixdown-sample-rate")),
		sampleFormat = valueOf(document, "mixdown-bit-depth"), channelMode = valueOf(document, "mixdown-channel-mode")}
	if settings.format == "wav" and checked(document, "mixdown-broadcast-wave") then
		settings.broadcastWave = {}
		for _, key in ipairs({"description", "author", "reference"}) do
			settings.broadcastWave[key] = valueOf(document, "mixdown-broadcast-" .. key)
		end
	end
	if settings.format == "wav" then
		settings.waveExtensible = not checked(document, "mixdown-no-extensible")
		settings.rf64 = not checked(document, "mixdown-no-rf64")
	elseif settings.format == "flac" then
		settings.flacCompression = tonumber(valueOf(document, "mixdown-flac-compression"))
	end
	if (settings.format == "wav" or settings.format == "aiff") and checked(document, "mixdown-ixml") then
		settings.ixml = {tempo = checked(document, "mixdown-ixml-tempo"),
			dualMono = checked(document, "mixdown-ixml-dual-mono")}
	end
	return settings
end

function mixdown.formatChanged(document)
	local wave = valueOf(document, "mixdown-format") == "wav"
	enable(document, "mixdown-broadcast-wave", wave)
	enable(document, "mixdown-no-extensible", wave)
	enable(document, "mixdown-no-rf64", wave)
	enable(document, "mixdown-flac-compression", valueOf(document, "mixdown-format") == "flac")
	enable(document, "mixdown-marker-chunk", wave)
	document:GetElementById("export-mixdown-dialog"):SetClass("markerChunk",
		wave and checked(document, "mixdown-marker-chunk"))
	local ixml = wave or valueOf(document, "mixdown-format") == "aiff"
	enable(document, "mixdown-ixml", ixml)
	for _, id in ipairs({"mixdown-ixml-tempo", "mixdown-ixml-dual-mono"}) do
		enable(document, id, ixml and checked(document, "mixdown-ixml"))
	end
	for _, key in ipairs({"description", "author", "reference"}) do
		enable(document, "mixdown-broadcast-" .. key, wave and checked(document, "mixdown-broadcast-wave"))
	end
end

function mixdown.applyFormat(document, settings)
	local st = mixdown.queueState(document)
	st.formatFilling = true
	for id, key in pairs({format = "format", ["bit-depth"] = "sampleFormat", ["channel-mode"] = "channelMode"}) do
		set(document, "mixdown-" .. id, settings[key])
	end
	local select = Element.As.ElementFormControlSelect(document:GetElementById("mixdown-sample-rate"))
	select:RemoveAll()
	local found = false
	for index, rate in ipairs(mixdown.sampleRates) do
		local value = mixdown.numberText(rate)
		select:Add(escape(gnubase.ui.translate{id="mixdown.hz", arguments={value=value}}), value)
		if rate == settings.sampleRate then select.selection = index; found = true end
	end
	if not found then
		local value = mixdown.numberText(settings.sampleRate)
		select:Add(escape(gnubase.ui.translate{id="mixdown.hz", arguments={value=value}}), value)
		select.selection = #mixdown.sampleRates + 1
	end
	check(document, "mixdown-no-extensible", settings.waveExtensible == false)
	check(document, "mixdown-no-rf64", settings.rf64 == false)
	set(document, "mixdown-flac-compression", settings.flacCompression or 5)
	check(document, "mixdown-ixml", settings.ixml ~= nil)
	check(document, "mixdown-ixml-tempo", settings.ixml and settings.ixml.tempo)
	check(document, "mixdown-ixml-dual-mono", settings.ixml and settings.ixml.dualMono)
	check(document, "mixdown-broadcast-wave", settings.broadcastWave ~= nil)
	if settings.broadcastWave then
		for _, key in ipairs({"description", "author", "reference"}) do
			set(document, "mixdown-broadcast-" .. key, settings.broadcastWave[key] or st.broadcastDefaults[key])
		end
	end
	mixdown.bitDepthChanged(document)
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
	for _, key in ipairs({"description", "author", "reference"}) do
		local preference = "audio.broadcast" .. key:sub(1, 1):upper() .. key:sub(2)
		st.broadcastDefaults[key] = gnubase.settings.get{key = preference}.value
		set(document, "mixdown-broadcast-" .. key, st.broadcastDefaults[key])
	end
	for _, id in ipairs({"mixdown-format", "mixdown-broadcast-wave", "mixdown-marker-chunk", "mixdown-ixml"}) do
		document:GetElementById(id):SetAttribute("onchange", "ExportMixdown.formatChanged(document)")
	end
	mixdown.formatChanged(document)
	mixdown.refreshFormatPresets(document)
end
