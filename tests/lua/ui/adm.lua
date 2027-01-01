-- SPDX-License-Identifier: GPL-3.0-or-later
-- The ADM authoring window (#189, docs/features/object-audio.md, reference manual pp. 848-853): window.admAuthoring
-- opens it in a window of its own, its list follows the engine's object structure, and its controls edit it through
-- the engine API.
local test = gnubase.test
local ui = gnubase.ui

local function step()
	pcall(ui.wait, {selector = "#no-such-element", seconds = 0.05})
end

local function admWindow()
	for _, window in ipairs(ui.windows().windows) do
		if not window.main then return window.id end
	end
end

test.before(function()
	gnubase.project.new()
	for _ = 1, 50 do
		if not admWindow() then break end
		step()
	end
end)

local function openedWindow()
	for _ = 1, 50 do
		local window = admWindow()
		if window then return window end
		step()
	end
end

local function settled(read, want)
	local value
	for _ = 1, 50 do
		value = read()
		if value == want then return value end
		step()
	end
	return value
end

local function close()
	if #ui.windows().windows > 1 then ui.command{command = "window.admAuthoring"} end
	step()
end

test.case("the ADM authoring window adds, renames and removes objects and the bed", function()
	test.cleanup(close)
	local voice = gnubase.track.add{type = "audio", name = "Voice"}.track.id
	gnubase.track.add{type = "group", name = "Bed"}
	ui.command{command = "window.admAuthoring"}
	local window = openedWindow()
	test.ok(window)
	ui.wait{window = window, selector = "#adm-rows"}
	test.equal(ui.dom{window = window, selector = "#adm-format", depth = 0}.elements[1].text, "Dolby Atmos")

	ui.click{window = window, selector = "#adm-add-objects"}
	test.equal(settled(function() return #gnubase.adm.get().objects end, 1), 1)
	local object = gnubase.adm.get().objects[1]
	test.equal(object.name, "Object 1")
	test.equal(object.objectId, 1)
	ui.wait{window = window, selector = "#adm-obj-" .. object.id}
	test.equal(ui.dom{window = window, selector = "#adm-obj-" .. object.id .. " .adm-name"}.elements[1].value,
		"Object 1")

	ui.click{window = window, selector = "#adm-add-bed"}
	test.equal(settled(function() return #gnubase.adm.get().objects end, 2), 2)
	local bed
	for _, each in ipairs(gnubase.adm.get().objects) do
		if each.bed then bed = each end
	end
	test.ok(bed)
	test.equal(bed.name, "Bed")
	ui.wait{window = window, selector = "#adm-obj-" .. bed.id}

	-- A name typed letter by letter goes to the engine only on Enter, as one undo step, and a refresh while typing
	-- leaves the field alone.
	local nameField = "#adm-obj-" .. object.id .. " .adm-name"
	local stepsBefore = #gnubase.history.get().steps
	ui.click{window = window, selector = nameField}
	ui.key{window = window, keys = "Mod+A"}
	local typed = "Dialogue"
	for index = 1, #typed do
		ui.text{window = window, text = string.sub(typed, index, index)}
		if index == 4 then gnubase.track.set{track = voice, name = "Voice Renamed"} end
	end
	test.equal(ui.dom{window = window, selector = nameField}.elements[1].value, "Dialogue")
	test.equal(gnubase.adm.get().objects[1].name, "Object 1")
	test.equal(#gnubase.history.get().steps, stepsBefore + 1) -- only the track rename
	ui.key{window = window, keys = "Enter"}
	test.equal(settled(function() return gnubase.adm.get().objects[1].name end, "Dialogue"), "Dialogue")
	test.equal(#gnubase.history.get().steps, stepsBefore + 2)
	gnubase.history.undo()
	test.equal(settled(function() return gnubase.adm.get().objects[1].name end, "Object 1"), "Object 1")
	test.equal(settled(function() return ui.dom{window = window, selector = nameField}.elements[1].value end, "Object 1"),
		"Object 1")

	-- An empty name is refused on Enter: its message shows and the old name comes back.
	ui.click{window = window, selector = nameField}
	ui.key{window = window, keys = "Mod+A"}
	ui.key{window = window, keys = "Backspace"}
	test.equal(ui.dom{window = window, selector = nameField}.elements[1].value, "")
	ui.key{window = window, keys = "Enter"}
	test.equal(settled(function()
		return ui.dom{window = window, selector = nameField}.elements[1].value
	end, "Object 1"), "Object 1")
	test.equal(settled(function()
		local message = ui.dom{window = window, selector = "#adm-message", depth = 0}.elements[1]
		return message ~= nil and message.text ~= nil and message.text:find("name", 1, true) ~= nil
	end, true), true)

	-- Clicking a row's type selects it, and Remove removes the selected object.
	ui.click{window = window, selector = "#adm-obj-" .. object.id .. " .adm-kind"}
	test.equal(ui.dom{window = window, selector = "#adm-obj-" .. object.id .. ".selected"}.elements[1] ~= nil, true)
	ui.click{window = window, selector = "#adm-remove"}
	test.equal(settled(function() return #gnubase.adm.get().objects end, 1), 1)
	test.equal(gnubase.adm.get().objects[1].bed, true)
	ui.wait{window = window, selector = "#adm-obj-" .. object.id, visible = false}

	ui.command{command = "window.admAuthoring"}
	step()
	test.equal(admWindow(), nil)
end)

test.case("a focused ADM name and object ID field follow an undo elsewhere", function()
	test.cleanup(close)
	gnubase.track.add{type = "audio", name = "Voice"}
	ui.command{command = "window.admAuthoring"}
	local window = openedWindow()
	test.ok(window)
	ui.wait{window = window, selector = "#adm-rows"}
	ui.click{window = window, selector = "#adm-add-objects"}
	test.equal(settled(function() return #gnubase.adm.get().objects end, 1), 1)
	local object = gnubase.adm.get().objects[1]
	local nameField = "#adm-obj-" .. object.id .. " .adm-name"
	local idField = "#adm-obj-" .. object.id .. " .adm-object-id"

	-- A name changed by another client while its field has the focus but wasn't edited: the undo reaches the field,
	-- and leaving it doesn't put the old name back.
	gnubase.adm.set{object = object.id, name = "Dialogue"}
	local steps = #gnubase.history.get().steps
	test.equal(settled(function()
		return ui.dom{window = window, selector = nameField}.elements[1].value
	end, "Dialogue"), "Dialogue")
	ui.click{window = window, selector = nameField}
	gnubase.history.undo()
	test.equal(settled(function() return gnubase.adm.get().objects[1].name end, "Object 1"), "Object 1")
	test.equal(settled(function()
		return ui.dom{window = window, selector = nameField}.elements[1].value
	end, "Object 1"), "Object 1")
	ui.click{window = window, selector = "#adm-count"}
	step()
	test.equal(gnubase.adm.get().objects[1].name, "Object 1")
	test.equal(#gnubase.history.get().steps, steps)

	-- The same for its Object ID field.
	gnubase.adm.set{object = object.id, objectId = 7}
	steps = #gnubase.history.get().steps
	test.equal(settled(function()
		return ui.dom{window = window, selector = idField}.elements[1].value
	end, "7"), "7")
	ui.click{window = window, selector = idField}
	gnubase.history.undo()
	test.equal(settled(function() return gnubase.adm.get().objects[1].objectId end, 1), 1)
	test.equal(settled(function()
		return ui.dom{window = window, selector = idField}.elements[1].value
	end, "1"), "1")
	ui.click{window = window, selector = "#adm-count"}
	step()
	test.equal(gnubase.adm.get().objects[1].objectId, 1)
	test.equal(#gnubase.history.get().steps, steps)
end)

test.case("a focused ADM field leaves no extra undo step when the rows are made again", function()
	test.cleanup(close)
	gnubase.track.add{type = "audio", name = "Voice"}
	ui.command{command = "window.admAuthoring"}
	local window = openedWindow()
	test.ok(window)
	ui.wait{window = window, selector = "#adm-rows"}
	ui.click{window = window, selector = "#adm-add-objects"}
	test.equal(settled(function() return #gnubase.adm.get().objects end, 1), 1)
	local object = gnubase.adm.get().objects[1]
	local nameField = "#adm-obj-" .. object.id .. " .adm-name"
	local idField = "#adm-obj-" .. object.id .. " .adm-object-id"

	-- Rename object 1, add a second object, focus object 1's name and undo both steps at once: the rows are made
	-- again without the second one, and the blur of the focused field must neither set its old name nor drop the
	-- redo steps.
	gnubase.adm.set{object = object.id, name = "Dialogue"}
	test.equal(settled(function()
		return ui.dom{window = window, selector = nameField}.elements[1].value
	end, "Dialogue"), "Dialogue")
	ui.click{window = window, selector = "#adm-add-objects"}
	test.equal(settled(function() return #gnubase.adm.get().objects end, 2), 2)
	local history = gnubase.history.get()
	local position = history.position
	local steps = #history.steps
	ui.click{window = window, selector = nameField}
	gnubase.history.undo{steps = 2}
	test.equal(settled(function() return gnubase.adm.get().objects[1].name end, "Object 1"), "Object 1")
	test.equal(settled(function() return #gnubase.adm.get().objects end, 1), 1)
	test.equal(settled(function()
		return ui.dom{window = window, selector = nameField}.elements[1].value
	end, "Object 1"), "Object 1")
	step()
	history = gnubase.history.get()
	test.equal(history.position, position - 2)
	test.equal(#history.steps, steps)
	gnubase.history.redo{steps = 2}
	test.equal(settled(function() return #gnubase.adm.get().objects end, 2), 2)
	test.equal(settled(function() return gnubase.adm.get().objects[1].name end, "Dialogue"), "Dialogue")
	test.equal(settled(function()
		return ui.dom{window = window, selector = nameField}.elements[1].value
	end, "Dialogue"), "Dialogue")

	-- The same for its Object ID field.
	gnubase.adm.set{object = object.id, objectId = 7}
	test.equal(settled(function()
		return ui.dom{window = window, selector = idField}.elements[1].value
	end, "7"), "7")
	ui.click{window = window, selector = "#adm-add-objects"}
	test.equal(settled(function() return #gnubase.adm.get().objects end, 3), 3)
	history = gnubase.history.get()
	position = history.position
	steps = #history.steps
	ui.click{window = window, selector = idField}
	gnubase.history.undo{steps = 2}
	test.equal(settled(function() return gnubase.adm.get().objects[1].objectId end, 1), 1)
	test.equal(settled(function() return #gnubase.adm.get().objects end, 2), 2)
	test.equal(settled(function()
		return ui.dom{window = window, selector = idField}.elements[1].value
	end, "1"), "1")
	step()
	history = gnubase.history.get()
	test.equal(history.position, position - 2)
	test.equal(#history.steps, steps)
	gnubase.history.redo{steps = 2}
	test.equal(settled(function() return #gnubase.adm.get().objects end, 3), 3)
	test.equal(settled(function() return gnubase.adm.get().objects[1].objectId end, 7), 7)
	test.equal(settled(function()
		return ui.dom{window = window, selector = idField}.elements[1].value
	end, "7"), "7")
end)

test.case("the ADM authoring window's Source Track lists follow track moves and undos", function()
	test.cleanup(close)
	local first = gnubase.track.add{type = "audio", name = "First"}.track.id
	local second = gnubase.track.add{type = "audio", name = "Second"}.track.id
	ui.command{command = "window.admAuthoring"}
	local window = openedWindow()
	test.ok(window)
	ui.wait{window = window, selector = "#adm-rows"}
	ui.click{window = window, selector = "#adm-add-objects"}
	test.equal(settled(function() return #gnubase.adm.get().objects end, 1), 1)
	local object = gnubase.adm.get().objects[1]
	local list = "#adm-obj-" .. object.id .. " .adm-track"
	local function trackOrder()
		local options = ui.dom{window = window, selector = list}.elements[1].options
		local values = {}
		for index = 2, #options do values[#values + 1] = tostring(options[index].value) end
		return table.concat(values, ",")
	end
	test.equal(settled(trackOrder, first .. "," .. second), first .. "," .. second)
	local moved = second .. "," .. first
	gnubase.track.move{track = second, parent = 0, index = 0}
	test.equal(settled(trackOrder, moved), moved)
	gnubase.history.undo()
	test.equal(settled(trackOrder, first .. "," .. second), first .. "," .. second)
	gnubase.history.redo()
	test.equal(settled(trackOrder, moved), moved)
end)

test.case("the ADM authoring window sets an object ID of two digits only on Enter", function()
	test.cleanup(close)
	gnubase.track.add{type = "audio", name = "Voice"}
	ui.command{command = "window.admAuthoring"}
	local window = openedWindow()
	test.ok(window)
	ui.wait{window = window, selector = "#adm-rows"}
	ui.click{window = window, selector = "#adm-add-objects"}
	test.equal(settled(function() return #gnubase.adm.get().objects end, 1), 1)
	ui.click{window = window, selector = "#adm-add-objects"}
	test.equal(settled(function() return #gnubase.adm.get().objects end, 2), 2)
	local second = gnubase.adm.get().objects[2]
	test.equal(second.objectId, 2)
	local field = "#adm-obj-" .. second.id .. " .adm-object-id"
	ui.click{window = window, selector = field}
	ui.key{window = window, keys = "Mod+A"}
	ui.text{window = window, text = "1"}
	test.equal(gnubase.adm.get().objects[2].objectId, 2)
	test.equal(ui.dom{window = window, selector = field}.elements[1].value, "1")
	ui.text{window = window, text = "2"}
	test.equal(gnubase.adm.get().objects[2].objectId, 2)
	test.equal(ui.dom{window = window, selector = field}.elements[1].value, "12")
	ui.key{window = window, keys = "Enter"}
	test.equal(settled(function() return gnubase.adm.get().objects[2].objectId end, 12), 12)
	test.equal(settled(function() return ui.dom{window = window, selector = field}.elements[1].value end, "12"), "12")
	gnubase.history.undo()
	test.equal(settled(function() return gnubase.adm.get().objects[2].objectId end, 2), 2)
	test.equal(settled(function() return ui.dom{window = window, selector = field}.elements[1].value end, "2"), "2")
end)

