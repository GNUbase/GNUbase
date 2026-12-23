-- SPDX-License-Identifier: GPL-3.0-or-later
-- The naming scheme of mixdown files (reference manual pp. 1486-1488) builds mixdown.export's namingScheme; its
-- preview comes from mixdown.namingPreview, asked for only while a scheme is in use.
local mixdown = ExportMixdown
local valueOf, checked, escape = mixdown.valueOf, mixdown.checked, mixdown.escape
local labels = {
	name = "mixdown.attributeName", freeText = "mixdown.attributeFreeText",
	channelNumber = "mixdown.attributeChannelNumber", channelType = "mixdown.attributeChannelType",
	channelName = "mixdown.attributeChannelName", projectName = "mixdown.attributeProjectName",
	counter = "mixdown.attributeCounter", cycleMarkerName = "mixdown.attributeCycleMarkerName",
	cycleMarkerId = "mixdown.attributeCycleMarkerId",
}

local function set(document, id, value) document:GetElementById(id):SetAttribute("value", tostring(value)) end
local function check(document, id, value)
	local control = document:GetElementById(id)
	if value then control:SetAttribute("checked", "") else control:RemoveAttribute("checked") end
end

-- The scheme as the engine takes it, or nil while the dialog doesn't use one (unless always: as built, to be saved).
function mixdown.namingScheme(document, always)
	local st = mixdown.queueState(document)
	if not (always or checked(document, "mixdown-scheme-use")) or #st.scheme == 0 then return nil end
	local attributes = {}
	for _, attribute in ipairs(st.scheme) do
		attributes[#attributes + 1] = {type = attribute.type, text = attribute.text}
	end
	return {attributes = attributes, separator = valueOf(document, "mixdown-scheme-separator"),
		counterStart = math.tointeger(tonumber(valueOf(document, "mixdown-scheme-counter"))) or 1,
		digits = math.tointeger(tonumber(valueOf(document, "mixdown-scheme-digits"))) or 1}
end

local function showResult(document)
	local parts = {}
	for _, attribute in ipairs(mixdown.queueState(document).scheme) do
		parts[#parts + 1] = attribute.type == "freeText"
			and '<span data-i18n-user="">' .. escape(attribute.text) .. "</span>"
			or escape(gnubase.ui.translate{id = labels[attribute.type]})
	end
	document:GetElementById("mixdown-scheme-result").inner_rml = table.concat(parts, " | ")
end

function mixdown.refreshScheme(document)
	local st = mixdown.queueState(document)
	if not st or not st.scheme then return end
	local preview = document:GetElementById("mixdown-scheme-preview")
	local scheme, channels = mixdown.namingScheme(document), {}
	for _, id in ipairs(st.channels) do
		if checked(document, "mixdown-channel-" .. id) then channels[#channels + 1] = id end
	end
	local name = valueOf(document, "mixdown-name")
	if not scheme or #channels == 0 or name == "" then preview.inner_rml = ""; return end
	local parameters = {name = name, channels = channels, namingScheme = scheme}
	for _, kind in ipairs({"cycleMarkers", "arrangerChains"}) do
		local ranges = mixdown.checkedRanges(document, kind)
		parameters[kind] = ranges and #ranges > 0 and ranges or nil
	end
	local ok, result = pcall(gnubase.mixdown.namingPreview, parameters)
	if not ok then preview.inner_rml = escape(result); return end
	local names = {}
	for _, entry in ipairs(result.names) do
		names[#names + 1] = '<span data-i18n-user="">' .. escape(entry.name) .. "</span>"
	end
	preview.inner_rml = table.concat(names, ", ")
end

local function edited(document)
	showResult(document)
	mixdown.refreshScheme(document)
	mixdown.changed(document)
end

function mixdown.schemeAdd(document)
	local st = mixdown.queueState(document)
	local attribute = {type = valueOf(document, "mixdown-scheme-attribute")}
	if attribute.type == "freeText" then attribute.text = valueOf(document, "mixdown-scheme-text") end
	st.scheme[#st.scheme + 1] = attribute
	edited(document)
end

function mixdown.schemeRemove(document)
	local scheme = mixdown.queueState(document).scheme
	scheme[#scheme] = nil
	edited(document)
end

function mixdown.schemeClear(document)
	mixdown.queueState(document).scheme = {}
	edited(document)
end

-- Shows a scheme (nil for none) in the panel.
local function showScheme(document, scheme)
	local st = mixdown.queueState(document)
	st.scheme = {}
	for _, attribute in ipairs(scheme and scheme.attributes or {}) do
		st.scheme[#st.scheme + 1] = {type = attribute.type, text = attribute.text}
	end
	check(document, "mixdown-scheme-use", scheme ~= nil)
	set(document, "mixdown-scheme-separator", scheme and scheme.separator or " - ")
	set(document, "mixdown-scheme-counter", scheme and scheme.counterStart or 1)
	set(document, "mixdown-scheme-digits", scheme and scheme.digits or 1)
	showResult(document)
	mixdown.refreshScheme(document)
end

-- Shows a saved job's scheme (none for an older one), without taking it for an edit.
function mixdown.applyScheme(document, settings)
	showScheme(document, settings.namingScheme)
	check(document, "mixdown-realtime", settings.realTime == true)
end

local function enable(document, id, value)
	local control = document:GetElementById(id)
	if value then control:RemoveAttribute("disabled") else control:SetAttribute("disabled", "") end
end

-- Saved naming schemes (reference manual p. 1487) are user settings, like the file format presets.
function mixdown.refreshSchemes(document, selected)
	local st = mixdown.queueState(document)
	selected = selected or valueOf(document, "mixdown-scheme-preset")
	local report = gnubase.mixdown.namingSchemes()
	st.schemes, st.schemesReadOnly, st.formatFilling = report.presets, report.readOnly, true
	local select = Element.As.ElementFormControlSelect(document:GetElementById("mixdown-scheme-preset"))
	select:RemoveAll()
	select:Add(escape(gnubase.ui.translate{id="mixdown.customScheme"}), "")
	local found = false
	for index, preset in ipairs(st.schemes) do
		local option = select:Add(escape(preset.name), preset.name)
		select.options[option + 1].element:SetAttribute("data-i18n-user", "")
		if preset.name == selected then select.selection = index + 1; found = true end
	end
	if not found then select.selection = 1 end
	enable(document, "mixdown-scheme-save", not report.readOnly)
	enable(document, "mixdown-scheme-delete", found and not report.readOnly)
	st.formatFilling = false
end

function mixdown.selectScheme(document)
	local st = mixdown.queueState(document)
	if not st or st.busy or st.formatFilling then return end
	local selected = valueOf(document, "mixdown-scheme-preset")
	for _, preset in ipairs(st.schemes) do
		if preset.name == selected then
			showScheme(document, preset.scheme)
			set(document, "mixdown-scheme-name", preset.name)
			check(document, "mixdown-scheme-use", true)
			enable(document, "mixdown-scheme-delete", not st.schemesReadOnly)
			mixdown.changed(document)
			return
		end
	end
	enable(document, "mixdown-scheme-delete", false)
end

local function schemeAction(document, command, parameters, selected)
	local ok, failure = pcall(gnubase.mixdown[command], parameters)
	document:GetElementById("mixdown-message").inner_rml = not ok and escape(failure) or ""
	if ok then mixdown.refreshSchemes(document, selected) end
end

-- Saves the scheme as it is built, whether or not Use Naming Scheme is checked.
function mixdown.saveScheme(document)
	local name = valueOf(document, "mixdown-scheme-name")
	local scheme = mixdown.namingScheme(document, true)
	if not scheme then
		document:GetElementById("mixdown-message").inner_rml = escape(gnubase.ui.translate{id="mixdown.errorScheme"})
		return
	end
	schemeAction(document, "saveNamingScheme", {name = name, scheme = scheme}, name)
end

function mixdown.deleteScheme(document)
	local name = valueOf(document, "mixdown-scheme-preset")
	schemeAction(document, "removeNamingScheme", {name = name}, "")
end

function mixdown.toggleNaming(document)
	local root = document:GetElementById("export-mixdown-dialog")
	root:SetClass("naming-open", not root:IsClassSet("naming-open"))
end

function mixdown.loadNaming(document)
	mixdown.queueState(document).scheme = {}
	showResult(document)
	mixdown.refreshSchemes(document)
end
