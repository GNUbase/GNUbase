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
	gnubase.track.add{type = "audio", name = "Voice"}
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

	-- A name typed in the list renames the object in the engine.
	ui.click{window = window, selector = "#adm-obj-" .. object.id .. " .adm-name"}
	ui.key{window = window, keys = "Mod+A"}
	ui.text{window = window, text = "Dialogue"}
	ui.key{window = window, keys = "Enter"}
	test.equal(settled(function() return gnubase.adm.get().objects[1].name end, "Dialogue"), "Dialogue")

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

