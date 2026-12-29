-- SPDX-License-Identifier: GPL-3.0-or-later
-- The studio setup dialog's Joystick page (#194, docs/features/joystick.md, reference manual p. 1087): the connected
-- joysticks, each with its switch to activate or deactivate it. The page keeps a copy of the engine's list
-- (joystick.list), which Apply and OK send.
local setup = StudioSetup
local widgets = setup.widgets
local escape, checked = widgets.escape, widgets.checked

local joystick = {building = false}
setup.joystick = joystick

local function showPage(document)
	local rows = {}
	for _, device in ipairs(joystick.state.devices) do
		rows[#rows + 1] = '<div class="remote-row"><span class="label">' .. escape(device.name) ..
			'</span><input type="checkbox" class="joystick-enabled" device="' .. escape(device.id) .. '"' ..
			(device.enabled and " checked" or "") ..
			' onchange="StudioSetup.joystick.changed(document, element)"/><span class="flag">' ..
			escape(gnubase.ui.translate{id = "studioSetup.joystickEnabled"}) .. "</span></div>"
	end
	if #rows == 0 then
		rows[1] = '<div class="remote-row"><span class="label">' ..
			escape(gnubase.ui.translate{id = "studioSetup.noJoysticks"}) .. "</span></div>"
	end
	joystick.building = true
	document:GetElementById("page-joystick").inner_rml = table.concat(rows)
	joystick.building = false
end

-- Shows the engine's list, dropping what the page changed.
function joystick.show(document, state)
	joystick.state, joystick.dirty = state, false
	showPage(document)
end

-- The dialog loads its pages again after Apply, Reset and an OK that failed: what the engine doesn't have yet stays on
-- the page.
function joystick.load(document)
	if joystick.dirty then
		showPage(document)
	else
		joystick.show(document, gnubase.joystick.list())
	end
end

function joystick.changed(document, element)
	if document == nil or joystick.building then
		return
	end
	local id = element:GetAttribute("device")
	for _, device in ipairs(joystick.state.devices) do
		if device.id == id then
			device.enabled = checked(element)
			joystick.dirty = true
		end
	end
end

-- The engine's list changed elsewhere, e.g. the app reported a joystick: the page follows unless the user is editing.
function joystick.engineChanged(event)
	local document = setup.document
	if document == nil or joystick.dirty or joystick.state == nil then
		return
	end
	joystick.state = event.data
	showPage(document)
end

-- Sends the switches that changed, without adding to errors (a joystick that went away meanwhile is left out).
function joystick.apply(document, errors)
	if not joystick.dirty then
		return true
	end
	local count = #errors
	local engine = gnubase.joystick.list()
	local enabled = {}
	for _, box in ipairs(document:QuerySelectorAll("#page-joystick input.joystick-enabled")) do
		enabled[box:GetAttribute("device")] = checked(box)
	end
	for _, device in ipairs(engine.devices) do
		if enabled[device.id] ~= nil and enabled[device.id] ~= device.enabled then
			widgets.call(errors, gnubase.joystick.set, {device = device.id, enabled = enabled[device.id]})
		end
	end
	joystick.dirty = #errors > count
	if not joystick.dirty then
		joystick.state = gnubase.joystick.list()
	end
	return not joystick.dirty
end
