-- SPDX-License-Identifier: GPL-3.0-or-later
-- What the audio process dialog (audio-process.rml) and the offline processing window (offline-processing.rml) share:
-- the settings of each process and the controls that show them, the sections of clips that a process works on, and
-- which of them other events use too (docs/features/offline-processing.md).
-- last has the settings each process was last used with (p. 576), by the ids of its fields.
AudioProcessForms = {last = AudioProcessForms and AudioProcessForms.last or {}}
local forms = AudioProcessForms

function forms.text(id)
	return gnubase.ui.translate{id = id}
end

function forms.escape(value)
	return (tostring(value):gsub('[&<>"]', {["&"] = "&amp;", ["<"] = "&lt;", [">"] = "&gt;", ['"'] = "&quot;"}))
end

function forms.enable(target, on)
	if on then
		target:RemoveAttribute("disabled")
	else
		target:SetAttribute("disabled", "")
	end
end

local function copyTable(value)
	if type(value) ~= "table" then return value end
	local copied = {}
	for key, item in pairs(value) do copied[key] = copyTable(item) end
	return copied
end

local curveShapes = {{"linear", "autoFades.shapeLinear"}, {"exponential", "autoFades.shapeExponential"},
	{"logarithmic", "autoFades.shapeLogarithmic"}, {"sCurve", "autoFades.shapeSCurve"},
	{"equalPower", "autoFades.equalPower"}}
local curveInterpolations = {{"spline", "fadeEditor.interpolationSpline"},
	{"dampedSpline", "fadeEditor.interpolationDampedSpline"}, {"linear", "fadeEditor.interpolationLinear"}}

-- The settings of each process that has some: a drop-down list with choices, a number with min and max, or a check
-- box. key is the setting it gives, id without one; when = {field, value} is what another must show. A field with
-- show isn't a setting: show(shown, source) is what it shows for the form's main field and the audio, and with min it
-- can be edited too: main(value, shown, source) is what the main field is then. One with start isn't one either, but
-- a number of its own that starts there. A field with curve is a curve editor: a fade's curve or an envelope's, with
-- the Curve Type buttons and the Presets menu (reference manual pp. 589-590).
local function preset(when)
	return {id = "preset", when = when, label = "audioProcess.preset", default = "quality",
		choices = {{"quality", "audioProcess.presetQuality"}, {"efficient", "audioProcess.presetEfficient"},
			{"drums", "audioProcess.presetDrums"}, {"plucked", "audioProcess.presetPlucked"},
			{"pads", "audioProcess.presetPads"}, {"vocals", "audioProcess.presetVocals"},
			{"mix", "audioProcess.presetMix"}, {"solo", "audioProcess.presetSolo"},
			{"spectral", "audioProcess.presetSpectral"}, {"smear", "audioProcess.presetSmear"}}}
end
local lengths = 100000000000 -- as many sample frames as a length field takes
local corrected = {"timeCorrection", true}
local fadeCurve = {id = "curve", curve = "fade", label = "audioProcess.curveShape"}
local envelopeCurve = {id = "curve", curve = "envelope", label = "audioProcess.envelopeCurve"}

forms.fields = {
	fadeIn = {fadeCurve},
	fadeOut = {fadeCurve},
	envelope = {envelopeCurve},
	gain = {{id = "gain", label = "audioProcess.gainDb", default = 0, min = -50, max = 20, step = 0.5, decimals = 2}},
	invertPhase = {{id = "channels", label = "audioProcess.channels", default = "all",
		choices = {{"all", "audioProcess.channelsAll"}, {"left", "audioProcess.channelsLeft"},
			{"right", "audioProcess.channelsRight"}}}},
	normalize = {
		{id = "mode", label = "audioProcess.reference", default = "peak",
			choices = {{"peak", "audioProcess.peak"}, {"loudness", "audioProcess.loudness"}}},
		{id = "peak", key = "level", when = {"mode", "peak"}, label = "audioProcess.peakLevel", default = 0,
			min = -50, max = 0, step = 0.5, decimals = 2},
		{id = "loudness", key = "level", when = {"mode", "loudness"}, label = "audioProcess.loudnessLevel",
			default = -23, min = -34, max = 0, step = 0.5, decimals = 2}},
	pitchShift = {
		{id = "semitones", label = "audioProcess.transpose", default = 0, min = -48, max = 48, step = 1, decimals = 0},
		{id = "cents", label = "audioProcess.fineTune", default = 0, min = -100, max = 100, step = 1, decimals = 0},
		{id = "timeCorrection", label = "audioProcess.timeCorrection", default = true},
		preset(corrected),
		{id = "formants", when = corrected, label = "audioProcess.formants", default = false},
		{id = "formantShift", when = corrected, label = "audioProcess.formantShift", default = 0, min = -24, max = 24,
			step = 1, decimals = 1},
		{id = "window", when = corrected, label = "audioProcess.window", default = 100, min = 10, max = 1000, step = 10,
			decimals = 0},
		{id = "smear", when = corrected, label = "audioProcess.smear", default = 50, min = 0, max = 100, step = 1,
			decimals = 0}},
	resample = {
		{id = "fileRate", label = "audioProcess.fileSampleRate",
			show = function(_, source) return string.format("%.0f", source.sampleRate) end},
		{id = "newRate", label = "audioProcess.newSampleRate", min = 100, max = 4000000, step = 100, decimals = 0,
			show = function(shown, source) return source.sampleRate * (1 + shown.difference / 100) end,
			main = function(value, _, source) return (value / source.sampleRate - 1) * 100 end},
		{id = "difference", main = true, label = "audioProcess.difference", default = 0, min = -90, max = 900, step = 1,
			decimals = 3}},
	stereoFlip = {{id = "mode", label = "audioProcess.mode", default = "flipLeftRight",
		choices = {{"flipLeftRight", "audioProcess.flipLeftRight"}, {"leftToStereo", "audioProcess.leftToStereo"},
			{"rightToStereo", "audioProcess.rightToStereo"}, {"merge", "audioProcess.merge"},
			{"subtract", "audioProcess.subtract"}}}},
	timeStretch = {
		{id = "originalSamples", label = "audioProcess.originalSamples",
			show = function(_, source) return string.format("%.0f", source.length) end},
		{id = "originalSeconds", label = "audioProcess.originalSeconds",
			show = function(_, source) return string.format("%.3f", source.length / source.sampleRate) end},
		{id = "originalTempo", label = "audioProcess.originalTempo", min = 1, max = 999, step = 1, decimals = 3,
			start = function(source) return source.tempo > 0 and source.tempo or 120 end},
		{id = "samples", label = "audioProcess.resultingSamples", min = 1, max = lengths, step = 1, decimals = 0,
			show = function(shown, source) return source.length * shown.ratio / 100 end,
			main = function(value, _, source) return value / source.length * 100 end},
		{id = "seconds", label = "audioProcess.resultingSeconds", min = 0.001, max = lengths, step = 0.1, decimals = 3,
			show = function(shown, source) return source.length / source.sampleRate * shown.ratio / 100 end,
			main = function(value, _, source) return value * source.sampleRate / source.length * 100 end},
		{id = "tempo", label = "audioProcess.resultingTempo", min = 0.1, max = 9990, step = 1, decimals = 3,
			show = function(shown) return shown.originalTempo * 100 / shown.ratio end,
			main = function(value, shown) return shown.originalTempo / value * 100 end},
		{id = "ratio", main = true, label = "audioProcess.ratio", default = 100, min = 10, max = 1000, step = 1,
			decimals = 3},
		preset()},
}

-- The form of a process for audio of source (analysisSources), its controls' ids starting with prefix.
-- Only stereo audio has channels to choose (p. 591).
local Form = {}
Form.__index = Form

function forms.new(document, prefix, process, stereo)
	local form = setmetatable({document = document, prefix = prefix, process = process}, Form)
	form.list = (process ~= "invertPhase" or stereo) and forms.fields[process] or {}
	return form
end

function Form:element(id)
	return self.document:GetElementById(self.prefix .. id)
end

local function control(id, field, value)
	id = 'id="' .. id .. '"'
	if field.choices then
		local options = {}
		for _, choice in ipairs(field.choices) do
			options[#options + 1] = '<option value="' .. choice[1] .. '"' .. (choice[1] == value and " selected" or "") ..
				">" .. forms.escape(forms.text(choice[2])) .. "</option>"
		end
		return "<select " .. id .. ">" .. table.concat(options) .. "</select>"
	elseif field.min then
		return string.format('<valuefield %s value="%s" min="%s" max="%s" step="%s" decimals="%s"/>', id, value,
			field.min, field.max, field.step, field.decimals)
	elseif field.show then
		return "<span " .. id .. ">" .. forms.escape(value) .. "</span>"
	end
	return '<input type="checkbox" ' .. id .. (value and " checked" or "") .. "/>"
end

local function normalizePoints(points, range)
	local from = range and range.from or 0
	local span = (range and range.to or 1) - from
	if span <= 0 then span = 1 end
	local normalized = {}
	for index, point in ipairs(points or {}) do
		local copy = copyTable(point)
		copy.position = ((point.position or 0) - from) / span
		copy.volume = point.volume or 0
		copy.curve = point.curve or 0
		normalized[index] = copy
	end
	return normalized
end

local function denormalizePoints(points, range)
	local from = range and range.from or 0
	local span = (range and range.to or 1) - from
	if span <= 0 then span = 1 end
	local absolute = {}
	for index, point in ipairs(points or {}) do
		local copy = copyTable(point)
		local position = from + ((point.position or 0) * span)
		local nearest = math.floor(position + 0.5)
		if math.abs(position - nearest) < 1e-6 then position = nearest end
		copy.position = position
		copy.volume = point.volume or 0
		copy.curve = point.curve or 0
		absolute[index] = copy
	end
	return absolute
end

-- The settings with an envelope's normalized points placed across a section from from to to.
function forms.placedSettings(settings, from, to)
	if settings == nil or settings.points == nil then return settings end
	local placed = {}
	for key, value in pairs(settings) do placed[key] = value end
	placed.points = denormalizePoints(settings.points, {from = from, to = to})
	return placed
end

local function defaultPoints()
	return {{position = 0, volume = 0, curve = 0}, {position = 1, volume = 0, curve = 0}}
end

local function fadePointsValue(curve)
	local parts = {}
	for _, point in ipairs(curve.points or {}) do
		parts[#parts + 1] = string.format("%.17g:%.17g", point.position, point.gain)
	end
	return table.concat(parts, " ")
end

local function envelopePointsValue(curve)
	local parts = {}
	for _, point in ipairs(curve.points or {}) do
		parts[#parts + 1] = string.format("%.17g:%.17g:%.17g", point.position, point.volume, point.curve or 0)
	end
	return table.concat(parts, " ")
end

local function parseFadePoints(text)
	local points = {}
	for position, gain in tostring(text or ""):gmatch("([^%s:]+):([^%s:]+)") do
		points[#points + 1] = {position = tonumber(position), gain = tonumber(gain)}
	end
	return #points > 0 and points or nil
end

-- The display's normalized envelope points, with each point that stayed where it was keeping its positionSilence.
local function parseEnvelopePoints(text, previous)
	local points = {}
	for position, volume, bend in tostring(text or ""):gmatch("([^%s:]+):([^%s:]+):([^%s:]+)") do
		points[#points + 1] = {position = tonumber(position), volume = tonumber(volume),
			curve = tonumber(bend) or 0}
	end
	local used = {}
	for _, point in ipairs(points) do
		for index, old in ipairs(previous or {}) do
			if not used[index] and old.positionSilence ~= nil and
				math.abs((old.position or 0) - (point.position or 0)) <= 1e-7 then
				point.positionSilence = copyTable(old.positionSilence)
				used[index] = true
				break
			end
		end
	end
	return points
end

-- The curve shown for a field with last: its saved shape, or default; an envelope's points normalized from 0 to 1.
local function curveShown(kind, last, range)
	if kind == "fade" then
		if last == nil then return {shape = "linear", interpolation = "spline"} end
		local curve = copyTable(last)
		curve.shape = curve.shape or "linear"
		curve.interpolation = curve.interpolation or "spline"
		return curve
	end
	if last == nil then return {interpolation = "spline", points = defaultPoints()} end
	local curve = copyTable(last)
	curve.interpolation = curve.interpolation or "linear"
	if not curve.normalized then curve.points = normalizePoints(curve.points, range) end
	if curve.points == nil or #curve.points == 0 then curve.points = defaultPoints() end
	curve.normalized = nil
	return curve
end

local function presetOptions(kind, chosen)
	local options = {}
	for _, entry in ipairs(forms.presets or {}) do
		if entry.type == kind then
			options[#options + 1] = '<option value="' .. forms.escape(entry.name) .. '"' ..
				(entry.name == chosen and " selected" or "") .. ' data-i18n-user="">' ..
				forms.escape(entry.name) .. "</option>"
		end
	end
	return table.concat(options)
end

local function presetSelect(form, field, chosen)
	local base = form.prefix .. field.id
	return '<select id="' .. base .. '-preset" onchange="AudioProcessForms.curveChanged(\'' .. form.prefix ..
		"', '" .. field.id .. "', event)\"><option value=\"\">" ..
		forms.escape(forms.text("audioProcess.preset")) .. "</option>" ..
		presetOptions(field.curve, chosen or "") .. "</select>"
end

local function curveControl(form, field)
	local base = form.prefix .. field.id
	local kind = field.curve
	local curve = form.shown[field.id]
	local handler = "AudioProcessForms.curveChanged('" .. form.prefix .. "', '" .. field.id .. "', event)"
	local ended = "AudioProcessForms.curveEnded('" .. form.prefix .. "', '" .. field.id .. "', event)"
	local parts = {'<div class="field curve-field"><span class="label">' ..
		forms.escape(forms.text(field.label)) .. '</span><div class="curve-editor" id="' .. base .. '">'}
	if kind == "fade" then
		local options = {}
		for _, choice in ipairs(curveShapes) do
			options[#options + 1] = '<option value="' .. choice[1] .. '"' ..
				(choice[1] == curve.shape and " selected" or "") .. ">" .. forms.escape(forms.text(choice[2])) ..
				"</option>"
		end
		local interpolations = {}
		for _, choice in ipairs(curveInterpolations) do
			interpolations[#interpolations + 1] = '<option value="' .. choice[1] .. '"' ..
				(choice[1] == curve.interpolation and " selected" or "") .. ">" ..
				forms.escape(forms.text(choice[2])) .. "</option>"
		end
		parts[#parts + 1] = '<div class="curve-controls"><select id="' .. base .. '-shape" onchange="' .. handler ..
			'">' .. table.concat(options) .. '</select><select id="' .. base .. '-interpolation" onchange="' ..
			handler .. '">' .. table.concat(interpolations) .. "</select></div>"
		parts[#parts + 1] = '<fadedisplay id="' .. base .. '-display" fade="' ..
			(form.process == "fadeOut" and "out" or "in") .. '" shape="' .. forms.escape(curve.shape or "linear") ..
			'" interpolation="' .. forms.escape(curve.interpolation or "spline") .. '" points="' ..
			forms.escape(fadePointsValue(curve)) .. '" onchange="' .. handler .. '" ongestureend="' .. ended .. '"/>'
	else
		local interpolations = {}
		for _, choice in ipairs(curveInterpolations) do
			interpolations[#interpolations + 1] = '<option value="' .. choice[1] .. '"' ..
				(choice[1] == curve.interpolation and " selected" or "") .. ">" ..
				forms.escape(forms.text(choice[2])) .. "</option>"
		end
		parts[#parts + 1] = '<div class="curve-controls"><select id="' .. base .. '-interpolation" onchange="' ..
			handler .. '">' .. table.concat(interpolations) .. "</select></div>"
		parts[#parts + 1] = '<envelopedisplay id="' .. base .. '-display" interpolation="' ..
			forms.escape(curve.interpolation or "linear") .. '" points="' ..
			forms.escape(envelopePointsValue(curve)) .. '" onchange="' .. handler .. '" ongestureend="' .. ended .. '"/>'
	end
	parts[#parts + 1] = '<div class="curve-presets"><span id="' .. base ..
		'-preset-field">' .. presetSelect(form, field, "") .. '</span><input type="text" id="' .. base ..
		'-preset-name"/><button id="' .. base .. '-preset-save" onclick="AudioProcessForms.curveSavePreset(\'' ..
		form.prefix .. "', '" .. field.id .. "')\">" .. forms.escape(forms.text("fadeEditor.savePreset")) ..
		'</button><button id="' .. base .. '-preset-remove" onclick="AudioProcessForms.curveRemovePreset(\'' ..
		form.prefix .. "', '" .. field.id .. "')\">" .. forms.escape(forms.text("fadeEditor.removePreset")) ..
		'</button></div><div class="curve-error" id="' .. base .. '-error"></div></div></div>'
	return table.concat(parts)
end

function forms.readPresets()
	local ok, result = pcall(gnubase.clip.processPresets, {})
	forms.presets = ok and result.presets or {}
end

local function fieldOf(form, fieldId)
	for _, field in ipairs(form.list) do
		if field.id == fieldId then return field end
	end
	return nil
end

function Form:showCurve(field)
	local base = self.prefix .. field.id
	local curve = self.shown[field.id]
	local display = self.document:GetElementById(base .. "-display")
	if display == nil then return end
	if field.curve == "fade" then
		display:SetAttribute("shape", curve.shape or "linear")
		display:SetAttribute("interpolation", curve.interpolation or "spline")
		display:SetAttribute("points", fadePointsValue(curve))
	else
		display:SetAttribute("interpolation", curve.interpolation or "linear")
		display:SetAttribute("points", envelopePointsValue(curve))
	end
end

-- Sets the controls to the curve shown; events that the controls send while they change aren't the user's.
function Form:syncCurve(field)
	local base = self.prefix .. field.id
	local curve = self.shown[field.id]
	local syncing = self.syncing
	self.syncing = true
	for _, entry in ipairs({{"-shape", curve.shape}, {"-interpolation", curve.interpolation}}) do
		local element = self.document:GetElementById(base .. entry[1])
		if element ~= nil and entry[2] ~= nil then element:SetAttribute("value", entry[2]) end
	end
	self:showCurve(field)
	self.syncing = syncing
end

function Form:refreshPresets(field, chosen)
	local element = self.document:GetElementById(self.prefix .. field.id .. "-preset-field")
	if element ~= nil then element.inner_rml = presetSelect(self, field, chosen) end
end

function Form:clearPreset(field)
	local select = self.document:GetElementById(self.prefix .. field.id .. "-preset")
	if select ~= nil then
		local syncing = self.syncing
		self.syncing = true
		select:SetAttribute("value", "")
		self.syncing = syncing
	end
end

function Form:setCurveError(field, message)
	local element = self.document:GetElementById(self.prefix .. field.id .. "-error")
	if element ~= nil then
		element.inner_rml = message ~= "" and '<span data-i18n-user="">' .. forms.escape(message) .. "</span>" or ""
	end
end

-- Shows the fields in target with last's values, by their ids, for the audio of source. range is the stretch of the
-- audio, in frames, that an envelope's curve spans.
function Form:show(target, last, source, range)
	self.source = source
	if range ~= nil then
		self.range = {from = range.from, to = range.to}
	elseif self.range == nil then
		local from = source.offset or 0
		self.range = {from = from, to = from + (source.length or 1)}
	end
	if self.range.to <= self.range.from then self.range.to = self.range.from + 1 end
	self.shown = {}
	self.filling = true -- filling the fields in sends changes that aren't the user's
	for _, field in ipairs(self.list) do
		if field.curve then forms.readPresets() end
	end
	for _, field in ipairs(self.list) do
		if field.curve then
			self.shown[field.id] = curveShown(field.curve, last[field.id], self.range)
		elseif field.start then
			self.shown[field.id] = field.start(source)
		elseif not field.show then
			self.shown[field.id] = last[field.id]
			if self.shown[field.id] == nil then self.shown[field.id] = field.default end
		end
	end
	local rows = {}
	for _, field in ipairs(self.list) do
		if field.curve then
			rows[#rows + 1] = curveControl(self, field)
		else
			local value = field.show and field.show(self.shown, source) or self.shown[field.id]
			rows[#rows + 1] = '<div class="field"><span class="label">' ..
				forms.escape(forms.text(field.label)) .. "</span>" ..
				control(self.prefix .. field.id, field, value) .. "</div>"
		end
	end
	target.inner_rml = table.concat(rows)
	self.filling = false
	forms.open = forms.open or {}
	forms.open[self.prefix] = self
	self:follow()
end

-- The same settings for other audio, as after a change of the processes before this one: what the fields show follows.
function Form:setSource(source)
	local tempo = self.source.tempo
	self.source = source
	self.filling = true
	for _, field in ipairs(self.list) do
		if field.start and source.tempo ~= tempo then
			self.shown[field.id] = field.start(source)
			self:element(field.id):SetAttribute("value", tostring(self.shown[field.id]))
		elseif field.show and not field.min then
			self:element(field.id).inner_rml = forms.escape(field.show(self.shown, source))
		end
	end
	self.filling = false
	self:follow()
end

-- Keeps the values shown as those the process was last used with: a copy, as the form goes on changing its own.
function Form:remember()
	local kept = {}
	for _, field in ipairs(self.list) do
		local value = copyTable(self.shown[field.id])
		if field.curve == "envelope" and type(value) == "table" then
			value.normalized = true
		end
		kept[field.id] = value
	end
	forms.last[self.process] = kept
end

function Form:applies(field)
	return field.when == nil or self.shown[field.when[1]] == field.when[2]
end

-- Enables the fields that apply, and has those that aren't settings follow, all but the one with the id except.
function Form:follow(except)
	self.filling = true
	for _, field in ipairs(self.list) do
		local target = self:element(field.id)
		if field.when then
			forms.enable(target, self:applies(field))
		elseif field.min and field.show and field.id ~= except then
			target:SetAttribute("value", tostring(field.show(self.shown, self.source)))
		end
	end
	self.filling = false
end

local function presetBy(name, kind)
	for _, entry in ipairs(forms.presets or {}) do
		if entry.name == name and entry.type == kind then return entry end
	end
	return nil
end

-- Takes a field's change in; returns whether a setting changed. The main field is kept as exact as the length or
-- tempo typed makes it, not as its own decimals show it.
function Form:change(target)
	if self.filling or self.shown == nil then return false end
	local id = target and target.id:sub(#self.prefix + 1)
	for _, field in ipairs(self.list) do
		if field.id == id and not field.curve then
			local value
			if field.choices then
				value = tostring(target:GetAttribute("value") or field.default)
			elseif field.min then
				value = tonumber(tostring(target:GetAttribute("value")))
				if value == nil then return false end
			else
				value = target:HasAttribute("checked")
			end
			local setting = field.start == nil
			local typed = id -- keeps what was typed, unless the main field can't be what it asks for
			if type(field.main) == "function" then
				value = field.main(value, self.shown, self.source)
				for _, main in ipairs(self.list) do
					if main.main == true then
						if value < main.min or value > main.max then typed = nil end
						value = math.max(main.min, math.min(main.max, value))
						setting = self.shown[main.id] ~= value
						self.shown[main.id] = value
						self.filling = true
						self:element(main.id):SetAttribute("value", tostring(value))
						self.filling = false
					end
				end
			else
				setting = setting and self.shown[id] ~= value
				self.shown[id] = value
			end
			self:follow(typed)
			return setting
		end
	end
	return false
end

-- The settings shown, as clip.addProcess takes them.
function Form:settings()
	local settings = {}
	for _, field in ipairs(self.list) do
		if not field.show and not field.start and self:applies(field) then
			if field.curve then
				local curve = self.shown[field.id]
				if field.curve == "fade" then
					settings.shape = curve.shape or "linear"
					if curve.points and #curve.points > 0 then
						settings.points = copyTable(curve.points)
						settings.interpolation = curve.interpolation or "spline"
					end
				else
					settings.points = copyTable(curve.points or {})
					settings.interpolation = curve.interpolation or "linear"
				end
			else
				settings[field.key or field.id] = self.shown[field.id]
			end
		end
	end
	return settings
end

-- What the fields show for a process's settings, for Form:show.
function forms.shown(process, settings)
	settings = settings or {}
	local shown = {}
	for _, field in ipairs(forms.fields[process] or {}) do
		if field.curve then
			if field.curve == "fade" then
				shown[field.id] = {shape = settings.shape or "linear",
					interpolation = settings.interpolation or "spline",
					points = settings.points and copyTable(settings.points) or nil}
			else
				shown[field.id] = {interpolation = settings.interpolation or "linear",
					points = copyTable(settings.points or {})}
			end
		elseif not field.show and not field.start then
			shown[field.id] = settings[field.key or field.id]
		end
	end
	-- Of two fields for one setting, only the one that applies has it.
	for _, field in ipairs(forms.fields[process] or {}) do
		if field.when and shown[field.when[1]] ~= field.when[2] and field.key then shown[field.id] = nil end
	end
	return shown
end

-- The curve editor's changes (reference manual pp. 589-590): points drawn, the shape or Curve Type chosen, or a preset.
function forms.curveChanged(prefix, fieldId, event)
	local form = forms.open and forms.open[prefix]
	if form == nil or form.filling or form.syncing or form.shown == nil then return end
	local field = fieldOf(form, fieldId)
	if field == nil or field.curve == nil then return end
	local target = event.target_element
	local base = prefix .. fieldId
	local id = target and target.id or ""
	local curve = form.shown[fieldId]
	local changed, dragging = false, false
	if id == base .. "-display" then
		local text = event.parameters and event.parameters.value or (target and target:GetAttribute("points")) or ""
		if field.curve == "fade" then
			curve.points = parseFadePoints(text)
		else
			curve.points = parseEnvelopePoints(text, curve.points)
		end
		changed, dragging = true, true
		form:clearPreset(field)
	elseif id == base .. "-shape" then
		local shape = tostring(target:GetAttribute("value") or "linear")
		if shape ~= curve.shape then
			curve.shape = shape
			curve.points = nil
			changed = true
			form:showCurve(field)
			form:clearPreset(field)
		end
	elseif id == base .. "-interpolation" then
		local interpolation = tostring(target:GetAttribute("value") or
			(field.curve == "fade" and "spline" or "linear"))
		if interpolation ~= curve.interpolation then
			curve.interpolation = interpolation
			changed = true
			form:showCurve(field)
			form:clearPreset(field)
		end
	elseif id == base .. "-preset" then
		local name = tostring(target:GetAttribute("value") or "")
		local entry = presetBy(name, field.curve)
		if entry ~= nil then
			local applied = copyTable(entry.settings or {})
			if field.curve == "fade" then
				applied.shape = applied.shape or "linear"
				applied.interpolation = applied.interpolation or "spline"
			else
				applied.interpolation = applied.interpolation or "linear"
				applied.points = normalizePoints(applied.points or {})
			end
			form.shown[fieldId] = applied
			form:setCurveError(field, "")
			form:syncCurve(field)
			changed = true
		end
	end
	if changed and form.onEdit then form.onEdit(dragging) end
end

-- The end of a drag in a curve display: the curve it drew is the one to take in now.
function forms.curveEnded(prefix, fieldId, event)
	local form = forms.open and forms.open[prefix]
	if form == nil or form.filling or form.syncing or form.shown == nil then return end
	local field = fieldOf(form, fieldId)
	if field == nil or field.curve == nil then return end
	local target = event.target_element
	if target == nil or target.id ~= prefix .. fieldId .. "-display" then return end
	if form.onEdit then form.onEdit(false) end
end

function forms.curveSavePreset(prefix, fieldId)
	local form = forms.open and forms.open[prefix]
	if form == nil or form.shown == nil then return end
	local field = fieldOf(form, fieldId)
	if field == nil or field.curve == nil then return end
	local base = prefix .. fieldId
	local nameElement = form.document:GetElementById(base .. "-preset-name")
	local name = nameElement and tostring(nameElement:GetAttribute("value") or "") or ""
	local curve = form.shown[fieldId]
	local settings
	if field.curve == "fade" then
		settings = {shape = curve.shape or "linear"}
		if curve.points and #curve.points > 0 then
			settings.points = copyTable(curve.points)
			settings.interpolation = curve.interpolation or "spline"
		end
	else
		settings = {points = copyTable(curve.points or {}), interpolation = curve.interpolation or "linear"}
	end
	local ok, result = pcall(gnubase.clip.saveProcessPreset, {name = name, type = field.curve, settings = settings})
	if not ok then
		form:setCurveError(field, tostring(result))
		return
	end
	form:setCurveError(field, "")
	forms.readPresets()
	form:refreshPresets(field, result.preset.name)
end

function forms.curveRemovePreset(prefix, fieldId)
	local form = forms.open and forms.open[prefix]
	if form == nil or form.shown == nil then return end
	local field = fieldOf(form, fieldId)
	if field == nil or field.curve == nil then return end
	local select = form.document:GetElementById(prefix .. fieldId .. "-preset")
	local name = select and tostring(select:GetAttribute("value") or "") or ""
	if name == "" then return end
	local ok, failure = pcall(gnubase.clip.removeProcessPreset, {name = name, type = field.curve})
	if not ok then
		form:setCurveError(field, tostring(failure))
		return
	end
	form:setCurveError(field, "")
	forms.readPresets()
	form:refreshPresets(field, "")
end

forms.processes = {"fadeIn", "fadeOut", "envelope", "gain", "invertPhase", "normalize", "pitchShift", "dcOffset",
	"resample", "reverse", "silence", "stereoFlip", "timeStretch"}

-- On Processing Shared Clips (reference manual pp. 1597-1598): "newVersion", "all" or nil when the preference asks in
-- the dialog.
function forms.sharedChoice()
	local value = gnubase.settings.get{key = "editing.onProcessingSharedClips"}.value
	if value == "createNewVersion" then return "newVersion" end
	if value == "processExistingClip" then return "all" end
	return nil
end

-- The clips of the selected events that something else uses too: another event, a sampler track or a drum pad. The
-- pool's clips (pool) are processed for all their users.
function forms.sharedClips(sources, pool)
	local selected, shared = {}, {}
	if pool then return shared end
	for _, source in ipairs(sources) do
		selected[source.clip] = (selected[source.clip] or 0) + 1
	end
	for _, clip in ipairs(gnubase.pool.get().clips) do
		shared[clip.id] = selected[clip.id] ~= nil and clip.used > selected[clip.id]
	end
	return shared
end

-- The processes that can change how long a section is, which moves the audio behind it.
forms.movesAudio = {pitchShift = true, resample = true, timeStretch = true}

-- The sections to process, by clip and start, or with lastFirst the last one of a clip first, for processes that move
-- the audio behind each. Sections of a clip that overlap, as shared copies of an event have,
-- become one, so that none is processed twice. Each event of a clip in versions gets a section, and a new version of
-- the clip, of its own.
function forms.sections(sources, versions, lastFirst)
	local sorted = {}
	for index, source in ipairs(sources) do
		sorted[index] = {id = source.id, clip = source.clip, name = source.name, offset = source.offset,
			finish = source.offset + source.length, sampleRate = source.sampleRate, event = versions[source.clip] and source.id or nil}
	end
	table.sort(sorted, function(a, b)
		if a.clip ~= b.clip then return a.clip < b.clip end
		return a.offset < b.offset
	end)
	local found = {}
	for _, section in ipairs(sorted) do
		local previous = found[#found]
		if previous and previous.clip == section.clip and not section.event and section.offset < previous.finish then
			previous.finish = math.max(previous.finish, section.finish)
		else
			found[#found + 1] = section
		end
	end
	if lastFirst then
		table.sort(found, function(a, b)
			if a.clip ~= b.clip then return a.clip < b.clip end
			return a.offset > b.offset
		end)
	end
	return found
end

-- Each clip, or with a version in versions each event, once: what a change of its processes works on.
function forms.clips(sources, versions)
	local seen, found = {}, {}
	for _, section in ipairs(forms.sections(sources, versions)) do
		if section.event or not seen[section.clip] then
			seen[section.clip] = true
			found[#found + 1] = section
		end
	end
	return found
end

-- Whether a section's event still plays its clip: in a shared copy of an audio part, it got its new version with its
-- counterpart in another copy.
function forms.current(section)
	for _, event in ipairs(section.event and gnubase.project.get().audioEvents or {}) do
		if event.id == section.event then
			return event.clip == section.clip
		end
	end
	return true
end
