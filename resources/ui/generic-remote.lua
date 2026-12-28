-- SPDX-License-Identifier: GPL-3.0-or-later
-- The studio setup dialog's Generic Remote page (#194, docs/features/generic-remote.md, reference manual pp. 1081,
-- 1091-1095): the ports and options, the table of controls with the selected control's fields below it, and the bank's
-- table of assignments with that control's below it. The page edits a copy of the engine's setup, which Apply and OK
-- send; Learn, Import and Export send it first, as the engine learns into and exports its own.
local setup = StudioSetup
local widgets = setup.widgets
local escape, option, checkbox, field = widgets.escape, widgets.option, widgets.checkbox, widgets.field
local valueOf, checked = widgets.valueOf, widgets.checked

local remote = {selected = 1}
setup.generic = remote

local statuses = {
	{"cc", gnubase.ui.translate{id="studioSetup.statusCc"}},
	{"noteOn", gnubase.ui.translate{id="studioSetup.statusNoteOn"}},
	{"noteOff", gnubase.ui.translate{id="studioSetup.statusNoteOff"}},
	{"polyPressure", gnubase.ui.translate{id="studioSetup.statusPolyPressure"}},
	{"programChange", gnubase.ui.translate{id="studioSetup.statusProgramChange"}},
	{"programChangeTrigger", gnubase.ui.translate{id="studioSetup.statusProgramChangeTrigger"}},
	{"channelPressure", gnubase.ui.translate{id="studioSetup.statusChannelPressure"}},
	{"pitchBend", gnubase.ui.translate{id="studioSetup.statusPitchBend"}},
	{"nrpn", gnubase.ui.translate{id="studioSetup.statusNrpn"}},
	{"rpn", gnubase.ui.translate{id="studioSetup.statusRpn"}}
}
local controlFlags = {
	{"receive", gnubase.ui.translate{id="studioSetup.flagReceive"}},
	{"transmit", gnubase.ui.translate{id="studioSetup.flagTransmit"}},
	{"relative", gnubase.ui.translate{id="studioSetup.flagRelative"}},
	{"pickup", gnubase.ui.translate{id="studioSetup.flagPickup"}}
}
local assignmentFlags = {
	{"pushButton", gnubase.ui.translate{id="studioSetup.flagPushButton"}},
	{"toggle", gnubase.ui.translate{id="studioSetup.flagToggle"}},
	{"notAutomated", gnubase.ui.translate{id="studioSetup.flagNotAutomated"}}
}
local devices = {
	{"none", gnubase.ui.translate{id="studioSetup.none"}},
	{"command", gnubase.ui.translate{id="studioSetup.deviceCommand"}},
	{"parameter", gnubase.ui.translate{id="studioSetup.deviceMixer"}},
	{"quickControl", gnubase.ui.translate{id="studioSetup.pageGlobalRemote"}}
}

local function textOf(list, value)
	for _, entry in ipairs(list) do
		if entry[1] == value then
			return entry[2]
		end
	end
	return ""
end

-- The names of the flags that are on.
local function flagsText(list, values)
	local names = {}
	for _, flag in ipairs(list) do
		if values[flag[1]] then
			names[#names + 1] = flag[2]
		end
	end
	return table.concat(names, ", ")
end

-- A value from the engine as text that is the same for the same value.
local function keyOf(value)
	if type(value) ~= "table" then
		return tostring(value)
	end
	local names, parts = {}, {}
	for name in pairs(value) do
		names[#names + 1] = name
	end
	table.sort(names, function(a, b) return tostring(a) < tostring(b) end)
	for _, name in ipairs(names) do
		parts[#parts + 1] = tostring(name) .. "=" .. keyOf(value[name])
	end
	return "{" .. table.concat(parts, ",") .. "}"
end

-- What the Command device offers: every command a key can run, by area. The engine runs its own commands, and the
-- app the user interface's.
local function commandList()
	if remote.commands == nil then
		remote.commands, remote.areas = {}, {}
		for _, entry in ipairs(gnubase.ui.keyCommands().commands) do
			local area, action = entry.command:match("^([^.]+)%.(.+)$")
			if area ~= nil then
				local names, parts = {}, {}
				for name in pairs(entry.parameters) do
					names[#names + 1] = name
				end
				table.sort(names)
				for _, name in ipairs(names) do
					parts[#parts + 1] = name .. ": " .. tostring(entry.parameters[name])
				end
				local engine = type(gnubase[area]) == "table" and gnubase[area][action] ~= nil
				if remote.commands[area] == nil then
					remote.commands[area] = {}
					remote.areas[#remote.areas + 1] = area
				end
				local list = remote.commands[area]
				list[#list + 1] = {text = action .. (#parts > 0 and " (" .. table.concat(parts, ", ") .. ")" or ""),
					target = {type = engine and "command" or "uiCommand", command = entry.command,
						parameters = entry.parameters}}
			end
		end
	end
	return remote.commands, remote.areas
end
remote.commandList, remote.keyOf = commandList, keyOf -- for the Mackie Control page's user commands

local function areaOf(target)
	return target.command:match("^([^.]+)") or target.command
end

-- A MIDI channel's volume and pan and a bus's volume are no parameters of parameter.list (#3084).
local faders = {
	{name = gnubase.ui.translate{id="studioSetup.expressionVolume"}, target = {type = "volume"}},
	{name = gnubase.ui.translate{id="studioSetup.expressionPan"}, target = {type = "pan"}}
}

-- The parameters of the channel or bus an assignment names: its own, or for a channel that isn't there and for
-- Selected without a selected track, the first channel's.
local function parametersAt(target)
	if target.bus ~= nil then
		return {faders[1]}
	end
	local position = target.channel
	local channel = position ~= nil and remote.channels[position + 1] or nil
	if channel == nil then
		for _, each in ipairs(remote.channels) do
			if each.track == remote.state.track and position == nil then
				channel = each
			end
		end
	end
	channel = channel or remote.channels[1]
	if channel == nil then
		return {}
	end
	if channel.parameters == nil then
		local ok, result = pcall(gnubase.parameter.list, {channel = channel.id})
		channel.parameters = {}
		if channel.midi then
			table.move(faders, 1, #faders, 1, channel.parameters)
		end
		for _, parameter in ipairs(ok and result.parameters or {}) do
			channel.parameters[#channel.parameters + 1] = parameter
		end
	end
	return channel.parameters
end

-- The name of a channel's position, or of a bus's among those of its direction (bus, input or output).
local function channelName(position, bus)
	if position == nil then
		return gnubase.ui.translate{id="studioSetup.selectedChannel"}
	end
	local channel = (bus ~= nil and remote.busses[bus] or remote.channels)[position + 1]
	local arguments = {number=tostring(position + 1), name=channel ~= nil and channel.name or ""}
	if bus == "input" then
		return gnubase.ui.translate{id="studioSetup.categoryInput", arguments=arguments}
	elseif bus == "output" then
		return gnubase.ui.translate{id="studioSetup.categoryOutput", arguments=arguments}
	end
	return gnubase.ui.translate{id="studioSetup.categoryChannel", arguments=arguments}
end

local function parameterName(target)
	local key = keyOf(target.target)
	for _, parameter in ipairs(parametersAt(target)) do
		if keyOf(parameter.target) == key then
			return parameter.name
		end
	end
	return target.target.type
end

local function commandName(target)
	local key = keyOf(target)
	for _, entry in ipairs(commandList()[areaOf(target)] or {}) do
		if keyOf(entry.target) == key then
			return entry.text
		end
	end
	return target.command
end

local function quickControlName(slot)
	return gnubase.ui.translate{id="studioSetup.quickControl", arguments={number=tostring(slot + 1)}}
end

local function deviceOf(assignment)
	if not assignment then
		return "none"
	end
	return assignment.target.type == "uiCommand" and "command" or assignment.target.type
end

local function assignments()
	return remote.state.banks[remote.state.bank + 1].assignments
end

local function row(index, cells)
	local parts = {}
	for _, cell in ipairs(cells) do
		parts[#parts + 1] = '<td class="' .. cell[1] .. '" data-i18n-user="">' .. escape(cell[2]) .. "</td>"
	end
	return '<tr class="generic-row' .. (index == remote.selected and " selected" or "") .. '" control="' .. index ..
		'" onclick="StudioSetup.generic.choose(document, ' .. index .. ')">' .. table.concat(parts) .. "</tr>"
end

-- The text of both tables, from the copy.
local function showRows(document)
	local controls, assigned = {}, {}
	for index, control in ipairs(remote.state.controls) do
		controls[index] = row(index, {{"generic-name", control.name}, {"generic-status", textOf(statuses, control.status)},
			{"generic-channel", tostring(control.channel + 1)}, {"generic-address", tostring(control.address)},
			{"generic-max", tostring(control.maxValue)}, {"generic-flags", flagsText(controlFlags, control)}})
		local assignment = assignments()[index]
		local category, action = "", ""
		if assignment then
			local target = assignment.target
			if target.type == "parameter" then
				category, action = channelName(target.channel, target.bus), parameterName(target)
			elseif target.type == "quickControl" then
				category = gnubase.ui.translate{id="studioSetup.focusedInstrument"}
				action = quickControlName(target.slot)
			else
				category, action = areaOf(target), commandName(target)
			end
		end
		assigned[index] = row(index, {{"generic-name", control.name},
			{"generic-device", textOf(devices, deviceOf(assignment))},
			{"generic-category", category}, {"generic-action", action},
			{"generic-flags", assignment and flagsText(assignmentFlags, assignment) or ""}})
	end
	document:GetElementById("generic-controls").inner_rml = table.concat(controls)
	document:GetElementById("generic-assignments").inner_rml = table.concat(assigned)
end

local function select(id, options, title, change)
	return '<select id="' .. id .. '" title="' .. escape(title) .. '" onchange="' .. change .. '">' ..
		table.concat(options) .. "</select>"
end

local function flagBoxes(list, prefix, values, change)
	local parts = {}
	for _, flag in ipairs(list) do
		parts[#parts + 1] = checkbox('id="' .. prefix .. flag[1] .. '" onchange="StudioSetup.generic.' .. change ..
			"(document, '" .. flag[1] .. "', element)\"", values[flag[1]]) .. '<span class="flag">' .. escape(flag[2]) ..
			"</span>"
	end
	return '<div class="remote-row">' .. table.concat(parts) .. "</div>"
end

-- The selected assignment's Channel/Category and Value/Action lists. A change in the first one rebuilds only the
-- second, as the user may still be in the first.
local function showTarget(document, actionOnly)
	local assignment = assignments()[remote.selected]
	local categories, actions = {}, {}
	remote.targets = {}
	-- An action's value is its index in remote.targets, the assignment's own added if the list lacks it.
	local function add(target, text, key, userData)
		remote.targets[#remote.targets + 1] = target
		local chosen = keyOf(target) == key
		actions[#actions + 1] = option(#remote.targets, text, chosen, userData)
		return chosen
	end
	if assignment then
		local target = assignment.target
		local key = keyOf(target)
		local found = false
		if target.type == "parameter" then
			categories[1] = option("selected", channelName(nil), target.channel == nil)
			local function addPositions(count, bus)
				if target.bus == bus then
					count = math.max(count, (target.channel or 0) + 1)
				end
				for position = 0, count - 1 do
					categories[#categories + 1] = option(bus ~= nil and bus .. ":" .. position or position,
						channelName(position, bus), target.bus == bus and target.channel == position, true)
				end
			end
			addPositions(math.max(#remote.channels, 16))
			addPositions(#remote.busses.output, "output")
			addPositions(#remote.busses.input, "input")
			for _, parameter in ipairs(parametersAt(target)) do
				found = add({type = "parameter", bus = target.bus, channel = target.channel, target = parameter.target},
					parameter.name, key, true) or found
			end
			if not found then
				add(target, target.target.type, key, true)
			end
		elseif target.type == "quickControl" then
			categories[1] = option("instrument", gnubase.ui.translate{id="studioSetup.focusedInstrument"}, true)
			for slot = 0, 7 do
				add({type = "quickControl", slot = slot}, quickControlName(slot), key)
			end
		else
			local commands, areas = commandList()
			local current = areaOf(target)
			for _, area in ipairs(areas) do
				categories[#categories + 1] = option(area, area, area == current, true)
			end
			if commands[current] == nil then
				categories[#categories + 1] = option(current, current, true, true)
			end
			for _, entry in ipairs(commands[current] or {}) do
				found = add(entry.target, entry.text, key, true) or found
			end
			if not found then
				add(target, target.command, key, true)
			end
		end
	end
	if not actionOnly then
		document:GetElementById("generic-category-field").inner_rml = assignment and
			select("generic-category", categories, gnubase.ui.translate{id="studioSetup.channelCategory"},
				"StudioSetup.generic.categoryChanged(document, element)") or ""
	end
	document:GetElementById("generic-action-field").inner_rml = assignment and
		select("generic-action", actions, gnubase.ui.translate{id="studioSetup.valueAction"},
			"StudioSetup.generic.actionChanged(document, element)") or ""
end

local function showAssignment(document)
	local assignment = assignments()[remote.selected]
	document:GetElementById("generic-assignment-flags").inner_rml = assignment and
		flagBoxes(assignmentFlags, "generic-", assignment, "assignmentFlagChanged") or ""
	showTarget(document)
end

-- The selected control's fields below both tables.
local function showFields(document)
	local control = remote.state.controls[remote.selected]
	local fields, assigned = "", ""
	if control ~= nil then
		local kinds, channels, targets = {}, {}, {}
		for _, status in ipairs(statuses) do
			kinds[#kinds + 1] = option(status[1], status[2], status[1] == control.status)
		end
		for channel = 0, 15 do
			channels[#channels + 1] = option(channel, tostring(channel + 1), channel == control.channel)
		end
		local function text(id, key, title)
			return '<input type="text" id="' .. id .. '" title="' .. escape(title) .. '" value="' ..
				escape(control[key]) .. '" onchange="StudioSetup.generic.controlChanged(document, \'' .. key ..
				"', element)\"/>"
		end
		fields = '<div class="remote-row">' ..
			text("generic-control-name", "name", gnubase.ui.translate{id="studioSetup.controlName"}) ..
			select("generic-control-status", kinds, gnubase.ui.translate{id="studioSetup.midiStatus"},
				"StudioSetup.generic.controlChanged(document, 'status', element)") ..
			select("generic-control-channel", channels, gnubase.ui.translate{id="studioSetup.channel"},
				"StudioSetup.generic.controlChanged(document, 'channel', element)") ..
			text("generic-control-address", "address", gnubase.ui.translate{id="studioSetup.address"}) ..
			text("generic-control-max", "maxValue", gnubase.ui.translate{id="studioSetup.maxValue"}) .. "</div>" ..
			flagBoxes(controlFlags, "generic-", control, "controlFlagChanged")
		for _, device in ipairs(devices) do
			targets[#targets + 1] = option(device[1], device[2], device[1] == deviceOf(assignments()[remote.selected]))
		end
		assigned = '<div class="remote-row">' .. select("generic-device", targets,
			gnubase.ui.translate{id="studioSetup.device"}, "StudioSetup.generic.deviceChanged(document, element)") ..
			'<div id="generic-category-field"/><div id="generic-action-field"/></div>' ..
			'<div id="generic-assignment-flags"/>'
	end
	document:GetElementById("generic-control-fields").inner_rml = fields
	document:GetElementById("generic-assignment-fields").inner_rml = assigned
	if control ~= nil then
		showAssignment(document)
	end
end

-- The bank list and the current bank's name. The row's buttons stay: they run this from their own click.
local function showBanks(document)
	local options = {}
	for index, bank in ipairs(remote.state.banks) do
		options[index] = option(index, bank.name, index == remote.state.bank + 1, true)
	end
	document:GetElementById("generic-bank-field").inner_rml = select("generic-bank", options,
		gnubase.ui.translate{id="studioSetup.bank"}, "StudioSetup.generic.bankChanged(document, element)")
	document:GetElementById("generic-bank-name"):SetAttribute("value",
		remote.state.banks[remote.state.bank + 1].name)
	local delete = document:GetElementById("generic-delete-bank")
	if #remote.state.banks < 2 then
		delete:SetAttribute("disabled", "")
	else
		delete:RemoveAttribute("disabled")
	end
end

local function showTables(document)
	remote.selected = math.max(1, math.min(remote.selected, #remote.state.controls))
	showRows(document)
	showFields(document)
	showBanks(document)
end

local function header(...)
	local cells = {}
	for _, text in ipairs{...} do
		cells[#cells + 1] = "<td>" .. escape(text) .. "</td>"
	end
	return "<thead><tr>" .. table.concat(cells) .. "</tr></thead>"
end

local function button(id, action, text)
	return '<button id="generic-' .. id .. '" onclick="StudioSetup.generic.' .. action .. '">' .. escape(text) ..
		"</button>"
end

-- The MIDI Input and MIDI Output lists.
local function portFields()
	local change = ' onchange="StudioSetup.generic.optionChanged(document)"'
	return field(gnubase.ui.translate{id="studioSetup.midiInput"},
		widgets.portSelect("generic-input", setup.midiPorts, remote.state.input, true, change)) ..
		field(gnubase.ui.translate{id="studioSetup.midiOutput"},
			widgets.portSelect("generic-output", setup.midiPorts, remote.state.output, false, change))
end

-- The MIDI ports changed: their lists show them, with what the page has chosen, and the rest of the page stays.
function remote.showPorts(document)
	local fields = portFields()
	remote.building = true
	document:GetElementById("generic-ports").inner_rml = fields
	remote.building = false
end

-- Builds the page from its copy of the setup.
local function showPage(document)
	local state = remote.state
	local project = gnubase.project.get()
	remote.channels, remote.busses = {}, {input = {}, output = {}}
	for _, track in ipairs(project.tracks) do
		if (track.channel or 0) ~= 0 then
			remote.channels[#remote.channels + 1] = {id = track.channel, track = track.id, name = track.name,
				midi = track.type == "midi"}
		end
	end
	for _, bus in ipairs(project.busses) do
		if bus.parent == 0 then
			table.insert(remote.busses[bus.direction], bus)
		end
	end
	local change = ' onchange="StudioSetup.generic.optionChanged(document)"'
	remote.building = true
	document:GetElementById("page-generic-remote").inner_rml =
		'<div id="generic-ports">' .. portFields() .. '</div><div class="remote-row"><span class="label">' ..
		escape(gnubase.ui.translate{id="studioSetup.smartSwitchDelay"}) ..
		'</span><input type="text" id="generic-smart-switch" value="' .. escape(state.smartSwitchDelay) .. '"' ..
		change .. "/>" .. checkbox('id="generic-auto-select"' .. change, state.autoSelect) .. '<span class="flag">' ..
		escape(gnubase.ui.translate{id="studioSetup.autoSelect"}) .. "</span></div>" ..
		'<div class="remote-row">' ..
		button("import", "chooseImport(document)", gnubase.ui.translate{id="studioSetup.import"}) ..
		button("export", "chooseExport(document)", gnubase.ui.translate{id="studioSetup.export"}) ..
		button("add", "add(document)", gnubase.ui.translate{id="studioSetup.add"}) ..
		button("delete", "delete(document)", gnubase.ui.translate{id="studioSetup.delete"}) ..
		checkbox('id="generic-learn" onchange="StudioSetup.generic.learnChanged(document, element)"',
			remote.learnOn) .. '<span class="flag">' .. escape(gnubase.ui.translate{id="studioSetup.learn"}) ..
		'</span></div><div class="remote-table"><table class="remote-controls generic-controls">' ..
		header(gnubase.ui.translate{id="studioSetup.controlName"}, gnubase.ui.translate{id="studioSetup.midiStatus"},
			gnubase.ui.translate{id="studioSetup.channel"}, gnubase.ui.translate{id="studioSetup.address"},
			gnubase.ui.translate{id="studioSetup.maxValue"}, gnubase.ui.translate{id="studioSetup.flags"}) ..
		'<tbody id="generic-controls"/></table></div><div id="generic-control-fields"/>' ..
		'<div class="remote-row" id="generic-banks"><span class="label">' ..
		escape(gnubase.ui.translate{id="studioSetup.bank"}) ..
		'</span><div id="generic-bank-field"/><input type="text" id="generic-bank-name"/>' ..
		button("rename-bank", "renameBank(document)", gnubase.ui.translate{id="studioSetup.renameBank"}) ..
		button("add-bank", "addBank(document)", gnubase.ui.translate{id="studioSetup.addBank"}) ..
		button("delete-bank", "deleteBank(document)", gnubase.ui.translate{id="studioSetup.deleteBank"}) ..
		'</div><div class="remote-table"><table class="remote-controls generic-assignments">' ..
		header(gnubase.ui.translate{id="studioSetup.controlName"}, gnubase.ui.translate{id="studioSetup.device"},
			gnubase.ui.translate{id="studioSetup.channelCategory"}, gnubase.ui.translate{id="studioSetup.valueAction"},
			gnubase.ui.translate{id="studioSetup.flags"}) ..
		'<tbody id="generic-assignments"/></table></div><div id="generic-assignment-fields"/>'
	remote.building = false
	showTables(document)
end

-- Shows the engine's setup, dropping what the page changed.
function remote.show(document, state)
	remote.state, remote.dirty = state, false
	local count = #state.controls
	for _, bank in ipairs(state.banks) do
		-- An unassigned control is false here, as nil would leave holes, and null in the engine's setup.
		local list = {}
		for index = 1, count do
			list[index] = bank.assignments[index] or false
		end
		bank.assignments = list
	end
	showPage(document)
end

-- The dialog loads its pages again after Apply, Reset and an OK that failed: what the engine doesn't have yet, e.g.
-- because of a wrong number, stays on the page.
function remote.load(document)
	if remote.dirty then
		showPage(document)
	else
		remote.show(document, gnubase.genericRemote.setup())
	end
end

-- The ports and options as the page has them; an option the fields don't show yet stays as it is.
local function readOptions(document)
	local state = remote.state
	state.input = valueOf(document:GetElementById("generic-input")) or state.input
	state.output = valueOf(document:GetElementById("generic-output")) or state.output
	state.autoSelect = checked(document:GetElementById("generic-auto-select"))
	local delay = valueOf(document:GetElementById("generic-smart-switch"))
	state.smartSwitchDelay = math.tointeger(tonumber(delay)) or delay
end

local function changed(document)
	remote.dirty = true
	showRows(document)
end

function remote.optionChanged(document)
	if document == nil or remote.building then
		return -- a field that shows its first value while the page is built and other fields may be missing
	end
	local before = keyOf(remote.state)
	readOptions(document)
	remote.dirty = remote.dirty or keyOf(remote.state) ~= before
end

local function inRange(value, first, last)
	return math.type(value) == "integer" and value >= first and value <= last
end

-- Sends the page's setup if it changed. Adds what is wrong to errors and returns whether the engine has it.
function remote.apply(document, errors)
	remote.optionChanged(document)
	if not remote.dirty then
		return true
	end
	local state, count = remote.state, #errors
	if not inRange(state.smartSwitchDelay, 0, 10000) then
		errors[#errors + 1] = gnubase.ui.translate{id="studioSetup.smartSwitchDelayInvalid"}
	end
	local badAddress, badMax = false, false
	for _, control in ipairs(state.controls) do
		badAddress = badAddress or not inRange(control.address, 0, 16383)
		badMax = badMax or not inRange(control.maxValue, 1, 16383)
	end
	if badAddress then
		errors[#errors + 1] = gnubase.ui.translate{id="studioSetup.addressInvalid"}
	end
	if badMax then
		errors[#errors + 1] = gnubase.ui.translate{id="studioSetup.maxValueInvalid"}
	end
	if #errors > count then
		return false
	end
	local banks = {}
	for index, bank in ipairs(state.banks) do
		banks[index] = {name = bank.name, assignments = {}}
		for control, assignment in ipairs(bank.assignments) do
			banks[index].assignments[control] = assignment or gnubase.null
		end
	end
	local ok = widgets.call(errors, gnubase.genericRemote.set, {input = state.input, output = state.output,
		smartSwitchDelay = state.smartSwitchDelay, autoSelect = state.autoSelect, controls = state.controls,
		banks = banks, bank = state.bank})
	remote.dirty = not ok
	return ok
end

-- Runs action once the engine has the page's setup.
local function applied(document, action)
	local errors = {}
	if remote.apply(document, errors) then
		widgets.call(errors, action)
	end
	widgets.report(document, errors)
	return #errors == 0
end

function remote.choose(document, index)
	remote.selected = index
	showRows(document)
	showFields(document)
	if remote.learnOn then
		applied(document, function() gnubase.genericRemote.learn{control = index - 1} end)
	end
end

function remote.learnChanged(document, element)
	remote.learnOn = checked(element)
	if not remote.learnOn then
		remote.stopLearning()
	end
end

function remote.stopLearning()
	remote.learnOn = false
	if remote.state ~= nil and remote.state.learn ~= nil then
		pcall(gnubase.genericRemote.learn, {})
	end
end

-- The engine's setup changed: the page follows, unless the user changed it meanwhile; then only what was learned.
function remote.changed(event)
	local document = setup.document
	if document == nil or remote.state == nil then
		return
	end
	local learned = remote.state.learn
	if not remote.dirty then
		remote.show(document, event.data)
	else
		remote.state.learn, remote.state.track = event.data.learn, event.data.track
		if learned ~= nil and event.data.learn == nil and remote.state.controls[learned + 1] ~= nil then
			for _, key in ipairs{"status", "channel", "address", "maxValue"} do
				remote.state.controls[learned + 1][key] = event.data.controls[learned + 1][key]
			end
			showTables(document)
		end
	end
end

function remote.controlChanged(document, key, element)
	local control, value = remote.state.controls[remote.selected], valueOf(element)
	if control == nil or value == nil then
		return
	end
	if key ~= "name" and key ~= "status" then
		value = math.tointeger(tonumber(value)) or value
	end
	if control[key] ~= value then
		control[key] = value
		changed(document)
	end
end

function remote.controlFlagChanged(document, flag, element)
	local control = remote.state.controls[remote.selected]
	if control ~= nil and control[flag] ~= checked(element) then
		control[flag] = checked(element)
		changed(document)
	end
end

function remote.assignmentFlagChanged(document, flag, element)
	local assignment = assignments()[remote.selected]
	if assignment and assignment[flag] ~= checked(element) then
		assignment[flag] = checked(element)
		changed(document)
	end
end

function remote.deviceChanged(document, element)
	local device = valueOf(element)
	if device == nil or device == deviceOf(assignments()[remote.selected]) then
		return
	end
	local target = nil
	if device == "parameter" then
		target = {type = "parameter", target = {type = "volume"}}
	elseif device == "quickControl" then
		target = {type = "quickControl", slot = 0}
	elseif device == "command" then
		local commands, areas = commandList()
		target = commands[areas[1]][1].target
	end
	-- A button's release sends a message too, which would run a command once more.
	assignments()[remote.selected] = target ~= nil and
		{target = target, pushButton = device == "command", toggle = false, notAutomated = false}
	changed(document)
	showAssignment(document)
end

function remote.categoryChanged(document, element)
	local assignment, value = assignments()[remote.selected], valueOf(element)
	if not assignment or value == nil then
		return
	end
	local target = assignment.target
	if target.type == "parameter" then
		local bus, position = value:match("^(%a+):(%d+)$")
		local channel = math.tointeger(tonumber(position or value))
		if channel == target.channel and bus == target.bus then
			return
		end
		assignment.target = {type = "parameter", bus = bus, channel = channel,
			target = bus ~= nil and {type = "volume"} or target.target}
	elseif target.type == "quickControl" or value == areaOf(target) then
		return
	else
		assignment.target = commandList()[value][1].target
	end
	changed(document)
	showTarget(document, true)
end

function remote.actionChanged(document, element)
	local assignment = assignments()[remote.selected]
	local target = remote.targets[math.tointeger(tonumber(valueOf(element)))]
	if assignment and target ~= nil and keyOf(target) ~= keyOf(assignment.target) then
		assignment.target = target
		changed(document)
	end
end

function remote.add(document)
	local controls = remote.state.controls
	controls[#controls + 1] = {name = gnubase.ui.translate{id="studioSetup.controlNumber",
		arguments={number=tostring(#controls + 1)}}, status = "cc", channel = 0, address = 0, maxValue = 127,
		receive = true, transmit = false, relative = false, pickup = false}
	for _, bank in ipairs(remote.state.banks) do
		bank.assignments[#controls] = false
	end
	remote.selected, remote.dirty = #controls, true
	showTables(document)
end

function remote.delete(document)
	if remote.state.controls[remote.selected] == nil then
		return
	end
	table.remove(remote.state.controls, remote.selected)
	for _, bank in ipairs(remote.state.banks) do
		table.remove(bank.assignments, remote.selected)
	end
	remote.dirty = true
	showTables(document)
end

function remote.bankChanged(document, element)
	local bank = math.tointeger(tonumber(valueOf(element)))
	if bank ~= nil and bank ~= remote.state.bank + 1 then
		remote.state.bank, remote.dirty = bank - 1, true
		document:GetElementById("generic-bank-name"):SetAttribute("value", remote.state.banks[bank].name)
		showRows(document)
		showFields(document)
	end
end

function remote.renameBank(document)
	local name = valueOf(document:GetElementById("generic-bank-name")) or ""
	if name ~= "" then
		remote.state.banks[remote.state.bank + 1].name = name
		remote.dirty = true
		showBanks(document)
	end
end

function remote.addBank(document)
	local banks, empty = remote.state.banks, {}
	for index = 1, #remote.state.controls do
		empty[index] = false
	end
	banks[#banks + 1] = {name = gnubase.ui.translate{id="studioSetup.bankName",
		arguments={number=tostring(#banks + 1)}}, assignments = empty}
	remote.state.bank, remote.dirty = #banks - 1, true
	showTables(document)
end

function remote.deleteBank(document)
	if #remote.state.banks > 1 then
		table.remove(remote.state.banks, remote.state.bank + 1)
		remote.state.bank, remote.dirty = math.min(remote.state.bank, #remote.state.banks - 1), true
		showTables(document)
	end
end

function remote.chooseImport(document)
	applied(document, function() gnubase.ui.chooseRemoteSetup{save = false} end)
end

function remote.chooseExport(document)
	applied(document, function() gnubase.ui.chooseRemoteSetup{save = true} end)
end

-- The file dialog's answer (the events remotesetupopen and remotesetupsave), in the document's attribute file.
function remote.fileChosen(document, action)
	applied(document, function() action{path = document:GetAttribute("file")} end)
end
