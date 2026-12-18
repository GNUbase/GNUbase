-- SPDX-License-Identifier: GPL-3.0-or-later
MetronomePatterns = {}
local p = MetronomePatterns
local function value(id) return tostring(p.document:GetElementById(id):GetAttribute("value") or "") end
local function escape(s)
	return (tostring(s):gsub('[&<>"]', {["&"] = "&amp;", ["<"] = "&lt;", [">"] = "&gt;", ['"'] = "&quot;"}))
end
local function copy(t) local r = {}; for i, a in ipairs(t) do r[i] = a end; return r end
local function signature()
	local n, d = p.key:match("^(%d+)/(%d+)$")
	return tonumber(n), tonumber(d)
end
local function defaultPattern()
	local n = signature()
	local result = {1}
	for i = 2, n do result[i] = 2 end
	return result
end
local function attempt(action)
	local ok, failure = pcall(action)
	p.document:GetElementById("metronome-message").inner_rml = ok and "" or escape(failure)
end
local function arguments(name)
	local n, d = signature()
	return {numerator = n, denominator = d, name = name}
end
local function fill(id, options, selected)
	local select = Element.As.ElementFormControlSelect(p.document:GetElementById(id))
	select:RemoveAll()
	for index, option in ipairs(options) do
		local added = select:Add(escape(option[2]), option[1])
		if option[3] then select.options[added + 1].element:SetAttribute("data-i18n-user", "") end
		if option[1] == selected then select.selection = index end
	end
end
function p.refresh(keepSignatures)
	if not p.document then return end
	p.groups, p.defaults = {}, {}
	local signatures = {}
	for _, group in ipairs(gnubase.metronome.patternLibrary().signatures) do
		local key = group.numerator .. "/" .. group.denominator
		p.groups[key] = group.patterns
		p.defaults[key] = group.default or ""
		signatures[#signatures + 1] = {key, key}
	end
	p.refreshing = true
	local signatureKeys = {}
	for _, option in ipairs(signatures) do signatureKeys[#signatureKeys + 1] = option[1] end
	local signatureOptions = table.concat(signatureKeys, ",")
	if keepSignatures ~= true and (signatureOptions ~= p.signatureOptions or value("pattern-signature") ~= p.key) then
		p.signatureOptions = signatureOptions
		fill("pattern-signature", signatures, p.key)
	end
	local options = {{"", gnubase.ui.translate{id="metronomeSetup.userPattern"}}}
	local defaults = {{"", gnubase.ui.translate{id="metronomeSetup.standardPattern"}}}
	local found = false
	for _, preset in ipairs(p.groups[p.key] or {}) do
		found = found or preset.name == p.preset
		options[#options + 1] = {preset.name, preset.name, true}
		defaults[#defaults + 1] = {preset.name, preset.name, true}
	end
	if not found then p.preset = "" end
	fill("pattern-preset", options, p.preset)
	fill("pattern-default", defaults, p.defaults[p.key] or "")
	p.refreshing = false
end
function p.setDefault()
	if p.refreshing then return end
	attempt(function()
		gnubase.metronome.setDefaultPattern(arguments(value("pattern-default")))
	end)
	p.refresh()
end
function p.draw()
	p.document:GetElementById("pattern-clicks"):SetAttribute("value", tostring(#p.current))
	local rows = {'<tr><th>' .. escape(gnubase.ui.translate{id="metronomeSetup.click"}) .. '</th>'}
	for i = 1, #p.current do rows[#rows + 1] = '<th>' .. i .. '</th>' end
	rows[#rows + 1] = '</tr>'
	local muteLabel = escape(gnubase.ui.translate{id="metronomeSetup.mute"})
	local accentLabels = {}
	for accent = 1, 4 do
		accentLabels[accent] = escape(gnubase.ui.translate{id="metronomeSetup.accentLabel",
			arguments={number=tostring(accent)}})
	end
	for _, accent in ipairs{1, 2, 3, 4, 0} do
		rows[#rows + 1] = '<tr><th>' .. (accent == 0 and muteLabel or accentLabels[accent]) .. '</th>'
		for i, selected in ipairs(p.current) do
			local tip = escape(gnubase.ui.translate{id="metronomeSetup.beatTip",
				arguments={click=tostring(i), accent=tostring(accent)}})
			rows[#rows + 1] = '<td><input type="radio" name="pattern-beat-' .. i .. '" id="pattern-beat-' ..
				i .. '-' .. accent .. '" title="' .. tip .. '"' ..
				(selected == accent and ' checked' or '') .. ' onclick="MetronomePatterns.pick(' .. i .. ', ' ..
				accent .. ')"/></td>'
		end
		rows[#rows + 1] = '</tr>'
	end
	p.document:GetElementById("pattern-grid").inner_rml = table.concat(rows)
end
local function changed(redraw)
	p.drafts[p.key] = copy(p.current)
	if redraw ~= false then p.draw() end
	MetronomeSetup.preview(p.document, false)
end
function p.pick(index, accent) p.current[index] = accent; changed(false) end
function p.validate()
	local count = math.tointeger(tonumber(value("pattern-clicks")))
	if not count or count < 1 or count > 64 then
		error(gnubase.ui.translate{id="metronomeSetup.clicksInvalid"}, 0)
	end
	if count ~= #p.current then
		for i = #p.current, count + 1, -1 do p.current[i] = nil end
		for i = #p.current + 1, count do p.current[i] = 2 end
		p.drafts[p.key] = copy(p.current)
		p.draw()
	end
	local result = {}
	for key, accents in pairs(p.drafts) do
		local n, d = key:match("^(%d+)/(%d+)$")
		result[#result + 1] = {numerator = tonumber(n), denominator = tonumber(d), accents = copy(accents)}
	end
	return result
end
function p.resize() attempt(function() p.validate(); MetronomeSetup.preview(p.document, false) end) end
function p.group()
	if p.refreshing then return end
	p.key, p.preset = value("pattern-signature"), ""
	p.current = copy(p.drafts[p.key] or defaultPattern())
	if not p.drafts[p.key] then
		for _, pattern in ipairs(p.settings.patterns) do
			if pattern.numerator .. "/" .. pattern.denominator == p.key then p.current = copy(pattern.accents) end
		end
	end
	p.refresh(true)
	p.draw()
end
function p.choose()
	if p.refreshing then return end
	p.preset = value("pattern-preset")
	for _, preset in ipairs(p.groups[p.key] or {}) do
		if preset.name == p.preset then
			p.current = copy(preset.accents)
			p.document:GetElementById("pattern-name"):SetAttribute("value", preset.name)
			changed()
			return
		end
	end
end
function p.addSignature()
	attempt(function()
		local n = math.tointeger(tonumber(value("pattern-numerator")))
		local d = math.tointeger(tonumber(value("pattern-denominator")))
		if not n or not d then error(gnubase.ui.translate{id="metronomeSetup.signatureWhole"}, 0) end
		gnubase.metronome.addPatternSignature{numerator = n, denominator = d}
		p.key = n .. "/" .. d
		p.refresh()
		p.group()
	end)
end
function p.library(action)
	attempt(function()
		p.validate()
		local name = value("pattern-name")
		local args = arguments((action == "rename" or action == "delete") and p.preset or name)
		if action == "rename" then
			args.name, args.newName = p.preset, name
			gnubase.metronome.renamePatternPreset(args)
		elseif action == "delete" then gnubase.metronome.removePatternPreset(args)
		else
			if action == "new" then
				name = "Untitled"
				local index, used = 1, {}
				for _, preset in ipairs(p.groups[p.key] or {}) do used[preset.name] = true end
				while used[name] do index = index + 1; name = "Untitled " .. index end
				p.current = defaultPattern()
				p.drafts[p.key] = copy(p.current)
			end
			args.name, args.accents = name, copy(p.current)
			gnubase.metronome.savePatternPreset(args)
		end
		p.preset = action == "delete" and "" or name
		p.document:GetElementById("pattern-name"):SetAttribute("value", name)
		p.refresh()
		p.draw()
		if action == "new" then MetronomeSetup.preview(p.document, false) end
	end)
end
function p.preview(patterns)
	local edits = p.validate()
	local result = {}
	for _, pattern in ipairs(patterns) do
		if not p.drafts[pattern.numerator .. "/" .. pattern.denominator] then result[#result + 1] = pattern end
	end
	for _, pattern in ipairs(edits) do result[#result + 1] = pattern end
	return result
end
function p.load(document, settings)
	p.document, p.settings, p.drafts, p.key, p.preset = document, settings, {}, "4/4", ""
	p.signatureOptions = nil
	p.current = defaultPattern()
	p.refresh()
	p.group()
	gnubase.on("metronome.patternLibraryChanged", p.refresh)
end
function p.close()
	p.document = nil
	gnubase.off("metronome.patternLibraryChanged", p.refresh)
end
