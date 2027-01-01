-- SPDX-License-Identifier: GPL-3.0-or-later
-- The studio setup dialog's Mackie Control page (#194, docs/features/mackie-control.md, reference manual pp. 1079-1081):
-- the devices with their name, MIDI input and output ports and Enable Auto Select, with Add Device, Remove Device and
-- Reset, and the user commands of the device's buttons (p. 1082). The page keeps a copy of the engine's list
-- (mackieControl.list), which Apply and OK send.
local setup = StudioSetup
local widgets = setup.widgets
local escape, option, checkbox, field = widgets.escape, widgets.option, widgets.checkbox, widgets.field
local valueOf, checked = widgets.valueOf, widgets.checked

local mackie = {selected = 1, button = 1}
setup.mackie = mackie

local function select(id, options, title, change)
	return '<select id="' .. id .. '" title="' .. escape(title) .. '" onchange="' .. change .. '">' ..
		table.concat(options) .. "</select>"
end

local function button(id, action, text)
	return '<button id="mackie-' .. id .. '" onclick="StudioSetup.mackie.' .. action .. '">' .. escape(text) ..
		"</button>"
end

-- The device list: every device by its name, the selected one chosen.
local function showDevices(document)
	local options = {}
	for index, device in ipairs(mackie.state.devices) do
		options[#options + 1] = option(tostring(index), device.name, index == mackie.selected, true)
	end
	document:GetElementById("mackie-device-field").inner_rml = select("mackie-device", options,
		gnubase.ui.translate{id = "studioSetup.mackieDevices"}, "StudioSetup.mackie.deviceChanged(document, element)")
end

-- The buttons that a user command can be assigned to, as the engine names them.
local buttons = {}
for _, prefix in ipairs({"F", "Shift+F"}) do
	for number = 1, 8 do
		buttons[#buttons + 1] = prefix .. number
	end
end
buttons[#buttons + 1], buttons[#buttons + 2] = "FootSwitch1", "FootSwitch2"

-- The device's assignment of the button chosen on the page and its index, or nil.
local function assigned(device, button)
	for index, each in ipairs(device.commands) do
		if each.button == button then
			return each, index
		end
	end
end

local function areaOf(target)
	return target.command:match("^([^.]+)")
end

-- The user commands: a button with the command it runs, and the category and command to choose for it. A list that
-- was just changed isn't built again.
local function showCommands(document, changed)
	local device = mackie.state.devices[mackie.selected]
	if device == nil then
		return
	end
	local commands, areas = setup.generic.commandList()
	local target = (assigned(device, buttons[mackie.button]) or {}).target
	if changed ~= "button" then
		local options = {}
		for index, button in ipairs(buttons) do
			local each = assigned(device, button)
			options[index] = option(tostring(index), button .. (each and " - " .. each.target.command or ""),
				index == mackie.button, true)
		end
		document:GetElementById("mackie-button-field").inner_rml = select("mackie-button", options,
			gnubase.ui.translate{id = "studioSetup.userButton"}, "StudioSetup.mackie.buttonChanged(document, element)")
	end
	if changed ~= "category" then
		local options = {option("", gnubase.ui.translate{id = "studioSetup.none"}, target == nil)}
		for _, area in ipairs(areas) do
			options[#options + 1] = option(area, area, target ~= nil and area == areaOf(target), true)
		end
		document:GetElementById("mackie-category-field").inner_rml = select("mackie-category", options,
			gnubase.ui.translate{id = "studioSetup.commandCategory"},
			"StudioSetup.mackie.categoryChanged(document, element)")
	end
	if changed ~= "command" then
		local options, found = {}, false
		if target ~= nil then
			local key = setup.generic.keyOf(target)
			for index, entry in ipairs(commands[areaOf(target)] or {}) do
				local chosen = setup.generic.keyOf(entry.target) == key
				found = found or chosen
				options[index] = option(tostring(index), entry.text, chosen, true)
			end
			if not found then -- one that no key can run here, e.g. of a script that is gone
				options[#options + 1] = option("", target.command, true, true)
			end
		end
		document:GetElementById("mackie-command-field").inner_rml = target ~= nil and select("mackie-command", options,
			gnubase.ui.translate{id = "studioSetup.command"}, "StudioSetup.mackie.commandChanged(document, element)") or ""
	end
end

-- The selected device's fields: its name, ports, Enable Auto Select and user commands.
local function showFields(document)
	local device = mackie.state.devices[mackie.selected]
	local fields = ""
	if device ~= nil then
		local change = ' onchange="StudioSetup.mackie.fieldsChanged(document)"'
		fields = field(gnubase.ui.translate{id = "studioSetup.mackieDeviceField"},
			'<input type="text" id="mackie-name" value="' .. escape(device.name) .. '"' .. change .. "/>") ..
			field(gnubase.ui.translate{id = "studioSetup.midiInput"},
				widgets.portSelect("mackie-input", setup.midiPorts, device.input, true, change)) ..
			field(gnubase.ui.translate{id = "studioSetup.midiOutput"},
				widgets.portSelect("mackie-output", setup.midiPorts, device.output, false, change)) ..
			'<div class="remote-row">' .. checkbox('id="mackie-auto-select"' .. change, device.autoSelect) ..
			'<span class="flag">' .. escape(gnubase.ui.translate{id = "studioSetup.autoSelect"}) .. "</span>" ..
			checkbox('id="mackie-relay-click"' .. change, device.relayClick) ..
			'<span class="flag">' .. escape(gnubase.ui.translate{id = "studioSetup.relayClick"}) .. "</span></div>" ..
			field(gnubase.ui.translate{id = "studioSetup.smartSwitchDelay"},
				'<input type="text" id="mackie-smart-switch" value="' .. escape(device.smartSwitchDelay or 0) .. '"' ..
					change .. "/>") ..
			'<div class="remote-row"><span class="label">' ..
			escape(gnubase.ui.translate{id = "studioSetup.userCommands"}) .. '</span><div id="mackie-button-field"/>' ..
			'<div id="mackie-category-field"/><div id="mackie-command-field"/></div>'
	end
	document:GetElementById("mackie-fields").inner_rml = fields
	local building = mackie.building
	mackie.building = true
	showCommands(document)
	mackie.building = building
end

-- Builds the page from its copy of the engine's list.
local function showPage(document)
	mackie.selected = math.max(1, math.min(mackie.selected, math.max(1, #mackie.state.devices)))
	mackie.building = true
	document:GetElementById("page-mackie-control").inner_rml =
		'<div class="remote-row"><span class="label">' ..
		escape(gnubase.ui.translate{id = "studioSetup.mackieDevices"}) .. '</span><div id="mackie-device-field"/>' ..
		'</div><div class="remote-row">' ..
		button("add", "add(document)", gnubase.ui.translate{id = "studioSetup.mackieAddDevice"}) ..
		button("remove", "remove(document)", gnubase.ui.translate{id = "studioSetup.mackieRemoveDevice"}) ..
		button("reset", "reset(document)", gnubase.ui.translate{id = "studioSetup.mackieResetDevice"}) ..
		'</div><div id="mackie-fields"/>'
	showDevices(document)
	showFields(document)
	mackie.building = false
end

-- Shows the engine's list, dropping what the page changed.
function mackie.show(document, state)
	mackie.state, mackie.dirty = state, false
	showPage(document)
end

-- The dialog loads its pages again after Apply, Reset and an OK that failed: what the engine doesn't have yet stays on
-- the page.
function mackie.load(document)
	if mackie.dirty then
		showPage(document)
	else
		mackie.show(document, gnubase.mackieControl.list())
	end
end

-- The MIDI ports changed: their lists show them, with what the page has chosen, and the rest of the page stays.
function mackie.showPorts(document)
	if mackie.state ~= nil then
		showFields(document)
	end
end

-- The engine's list changed elsewhere, e.g. another client: the page follows unless the user is editing. Only the
-- list and the fields are rebuilt, not the whole page: a button of it may be what runs.
function mackie.changed(event)
	local document = setup.document
	if document == nil or mackie.dirty or mackie.state == nil then
		return
	end
	mackie.state = event.data
	showDevices(document)
	showFields(document)
end

function mackie.deviceChanged(document, element)
	if document == nil or mackie.building then
		return -- a field that shows its first value while the page is built
	end
	mackie.selected = tonumber(element:GetAttribute("value")) or 1
	showFields(document)
end

function mackie.fieldsChanged(document)
	if document == nil or mackie.building then
		return -- a field that shows its first value while the page is built
	end
	local device = mackie.state.devices[mackie.selected]
	if device == nil then
		return
	end
	-- A page without devices has no fields yet.
	local name = document:GetElementById("mackie-name")
	local input = document:GetElementById("mackie-input")
	local output = document:GetElementById("mackie-output")
	local autoSelect = document:GetElementById("mackie-auto-select")
	local relayClick = document:GetElementById("mackie-relay-click")
	local smartSwitch = document:GetElementById("mackie-smart-switch")
	if name ~= nil then
		device.name = valueOf(name) or device.name
	end
	if input ~= nil then
		device.input = valueOf(input) or device.input
	end
	if output ~= nil then
		device.output = valueOf(output) or device.output
	end
	if autoSelect ~= nil then
		device.autoSelect = checked(autoSelect)
	end
	if relayClick ~= nil then
		device.relayClick = checked(relayClick)
	end
	if smartSwitch ~= nil then
		local delay = valueOf(smartSwitch)
		device.smartSwitchDelay = math.tointeger(tonumber(delay)) or delay
	end
	mackie.dirty = true
end

function mackie.buttonChanged(document, element)
	if document == nil or mackie.building then
		return
	end
	mackie.button = tonumber(valueOf(element)) or 1
	mackie.building = true
	showCommands(document, "button")
	mackie.building = false
end

-- Assigns a target to the chosen button, or nothing for nil.
local function assign(document, target, changed)
	local device = mackie.state.devices[mackie.selected]
	local button = buttons[mackie.button]
	local _, index = assigned(device, button)
	if target ~= nil then
		device.commands[index or #device.commands + 1] = {button = button, target = target}
	elseif index ~= nil then
		table.remove(device.commands, index)
	end
	mackie.dirty, mackie.building = true, true
	showCommands(document, changed)
	mackie.building = false
end

function mackie.categoryChanged(document, element)
	if document == nil or mackie.building then
		return
	end
	local commands = setup.generic.commandList()[valueOf(element)]
	assign(document, commands ~= nil and commands[1].target or nil, "category")
end

function mackie.commandChanged(document, element)
	if document == nil or mackie.building then
		return
	end
	local current = assigned(mackie.state.devices[mackie.selected], buttons[mackie.button])
	local entry = current and
		setup.generic.commandList()[areaOf(current.target)][math.tointeger(tonumber(valueOf(element)))]
	if entry ~= nil then
		assign(document, entry.target, "command")
	end
end

function mackie.add(document)
	mackie.fieldsChanged(document)
	local devices = mackie.state.devices
	devices[#devices + 1] = {id = 0, name = gnubase.ui.translate{id = "studioSetup.mackieDeviceName",
		arguments = {number = tostring(#devices + 1)}}, input = "", output = "", autoSelect = false,
		relayClick = false, smartSwitchDelay = 0, commands = {}}
	mackie.selected, mackie.dirty = #devices, true
	-- Not the whole page: its buttons are what runs this, and replacing them would end the handler.
	showDevices(document)
	showFields(document)
end

function mackie.remove(document)
	mackie.fieldsChanged(document)
	local devices = mackie.state.devices
	if devices[mackie.selected] ~= nil then
		table.remove(devices, mackie.selected)
		mackie.dirty = true
	end
	mackie.selected = math.max(1, math.min(mackie.selected, math.max(1, #devices)))
	showDevices(document)
	showFields(document)
end

-- Reset sends the device everything it shows again, as after the communication with it was interrupted.
function mackie.reset(document)
	local errors = {}
	if mackie.apply(document, errors) then
		local device = mackie.state.devices[mackie.selected]
		if device ~= nil and device.id ~= 0 then
			widgets.call(errors, gnubase.mackieControl.reset, {device = device.id})
		end
	end
	widgets.report(document, errors)
end

-- Sends the page's list: adds the devices without an id, then changes those whose fields differ from the engine's and
-- removes those the page no longer has. Adds what is wrong to errors and returns whether the engine has the list.
function mackie.apply(document, errors)
	mackie.fieldsChanged(document)
	if not mackie.dirty then
		return true
	end
	local count = #errors
	local function inRange(value, first, last)
		return math.type(value) == "integer" and value >= first and value <= last
	end
	for _, device in ipairs(mackie.state.devices) do
		if not inRange(device.smartSwitchDelay or 0, 0, 10000) then
			errors[#errors + 1] = gnubase.ui.translate{id = "studioSetup.smartSwitchDelayInvalid"}
			return false
		end
	end
	for _, device in ipairs(mackie.state.devices) do
		if device.id == 0 then
			local ok, result = pcall(gnubase.mackieControl.add,
				{name = device.name, input = device.input, output = device.output, autoSelect = device.autoSelect,
					relayClick = device.relayClick, smartSwitchDelay = device.smartSwitchDelay,
					commands = device.commands})
			if not ok then
				errors[#errors + 1] = tostring(result)
			else
				device.id = result.devices[#result.devices].id
			end
		end
	end
	local engine = gnubase.mackieControl.list().devices
	local byId = {}
	for _, device in ipairs(engine) do
		byId[device.id] = device
	end
	local kept = {}
	for _, device in ipairs(mackie.state.devices) do
		local current = byId[device.id]
		if current ~= nil then
			local changes = {device = device.id}
			if current.name ~= device.name then
				changes.name = device.name
			end
			if current.input ~= device.input then
				changes.input = device.input
			end
			if current.output ~= device.output then
				changes.output = device.output
			end
			if current.autoSelect ~= device.autoSelect then
				changes.autoSelect = device.autoSelect
			end
			if current.relayClick ~= device.relayClick then
				changes.relayClick = device.relayClick
			end
			if current.smartSwitchDelay ~= device.smartSwitchDelay then
				changes.smartSwitchDelay = device.smartSwitchDelay
			end
			if setup.generic.keyOf(current.commands) ~= setup.generic.keyOf(device.commands) then
				changes.commands = device.commands
			end
			if next(changes) ~= nil then
				widgets.call(errors, gnubase.mackieControl.set, changes)
			end
			kept[#kept + 1] = device.id
		end
	end
	for _, device in ipairs(engine) do
		local there = false
		for _, id in ipairs(kept) do
			if id == device.id then
				there = true
			end
		end
		if not there then
			widgets.call(errors, gnubase.mackieControl.remove, {device = device.id})
		end
	end
	mackie.dirty = #errors > count
	if not mackie.dirty then
		mackie.state = gnubase.mackieControl.list()
	end
	return not mackie.dirty
end
