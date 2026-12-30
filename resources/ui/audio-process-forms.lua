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

-- The settings of each process that has some: a drop-down list with choices, a number with min and max, or a check
-- box. key is the setting it gives, id without one; when = {field, value} is what another must show. A field with
-- show isn't a setting: show(shown, source) is what it shows for the form's main field and the audio, and with min it
-- can be edited too: main(value, shown, source) is what the main field is then. One with start isn't one either, but
-- a number of its own that starts there.
local shape = {id = "shape", label = "audioProcess.curveShape", default = "linear",
	choices = {{"linear", "autoFades.shapeLinear"}, {"exponential", "autoFades.shapeExponential"},
		{"logarithmic", "autoFades.shapeLogarithmic"}, {"sCurve", "autoFades.shapeSCurve"},
		{"equalPower", "autoFades.equalPower"}}}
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

forms.fields = {
	fadeIn = {shape},
	fadeOut = {shape},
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

-- Shows the fields in target with last's values, by their ids, for the audio of source.
function Form:show(target, last, source)
	self.source = source
	self.shown = {}
	self.filling = true -- filling the fields in sends changes that aren't the user's
	for _, field in ipairs(self.list) do
		if field.start then
			self.shown[field.id] = field.start(source)
		elseif not field.show then
			self.shown[field.id] = last[field.id]
			if self.shown[field.id] == nil then self.shown[field.id] = field.default end
		end
	end
	local rows = {}
	for _, field in ipairs(self.list) do
		local value = field.show and field.show(self.shown, source) or self.shown[field.id]
		rows[#rows + 1] = '<div class="field"><span class="label">' .. forms.escape(forms.text(field.label)) .. "</span>" ..
			control(self.prefix .. field.id, field, value) .. "</div>"
	end
	target.inner_rml = table.concat(rows)
	self.filling = false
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
	self:follow()
end

-- Keeps the values shown as those the process was last used with: a copy, as the form goes on changing its own.
function Form:remember()
	local kept = {}
	for id, value in pairs(self.shown) do kept[id] = value end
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

-- Takes a field's change in; returns whether a setting changed. The main field is kept as exact as the length or
-- tempo typed makes it, not as its own decimals show it.
function Form:change(target)
	if self.filling or self.shown == nil then return false end
	local id = target and target.id:sub(#self.prefix + 1)
	for _, field in ipairs(self.list) do
		if field.id == id then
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
			settings[field.key or field.id] = self.shown[field.id]
		end
	end
	return settings
end

-- What the fields show for a process's settings, for Form:show.
function forms.shown(process, settings)
	local shown = {}
	for _, field in ipairs(forms.fields[process] or {}) do
		if not field.show and not field.start then
			shown[field.id] = settings[field.key or field.id]
		end
	end
	-- Of two fields for one setting, only the one that applies has it.
	for _, field in ipairs(forms.fields[process] or {}) do
		if field.when and shown[field.when[1]] ~= field.when[2] and field.key then shown[field.id] = nil end
	end
	return shown
end

forms.processes = {"fadeIn", "fadeOut", "gain", "invertPhase", "normalize", "pitchShift", "dcOffset", "resample",
	"reverse", "silence", "stereoFlip", "timeStretch"}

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
