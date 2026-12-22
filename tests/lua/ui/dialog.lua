-- SPDX-License-Identifier: GPL-3.0-or-later
-- A UI test in Lua (#208). It drives GNUbase's UI with gnubase.ui, the MCP UI tools as functions, and reads the
-- engine with gnubase; the documents' own Lua (RmlUi's Lua plugin) reaches the engine through gnubase as well.
local test = gnubase.test
local ui = gnubase.ui

test.before(gnubase.project.new)

-- The main window's RmlUi context.
local main = rmlui.contexts[1]

-- Shows a document from tests/data/ui in the main window until the test case ends.
local function show(name)
	local document = main:LoadDocument("tests/data/ui/" .. name)
	test.ok(document, name)
	document:Show()
	test.cleanup(function() document:Close() end)
	return document
end

test.case("gnubase.ui has a function for every MCP UI tool", function()
	for _, name in ipairs{"windows", "dom", "screenshot", "wait", "move", "click", "drag", "wheel", "key", "text",
		"close"} do
		test.equal(type(ui[name]), "function", name)
	end
	local windows = ui.windows().windows
	test.equal(#windows, 1)
	test.ok(windows[1].main)
end)

test.case("a dialog renames a track: simulated input, the dialog's Lua and the engine", function()
	local track = gnubase.track.add{type = "audio"}.track
	local document = show("lua-track.rml")
	document:GetElementById("rename"):SetAttribute("track", tostring(track.id))

	ui.click{selector = "#rename"} -- the button's Lua opens the dialog
	local field = ui.wait{selector = "#name"}.elements[1]
	test.equal(field.value, "Audio 01") -- the dialog's data model has the name from the engine

	-- Text typed while no text field has the focus would never arrive from a user's keyboard.
	ui.click{selector = "#ok"}
	ui.wait{selector = "#name", visible = false}
	test.raises(function() ui.text{text = "Bass"} end, "text input is off")
	ui.click{selector = "#rename"}
	ui.wait{selector = "#name"}

	ui.click{selector = "#name"}
	ui.key{keys = "Mod+A"}
	ui.text{text = "Bass"}
	ui.click{selector = "#ok"}
	ui.wait{selector = "#name", visible = false}
	test.equal(gnubase.project.get().tracks[1].name, "Bass")
end)

test.case("closing the main window or quitting as the OS does asks about unsaved changes; Cancel keeps GNUbase", function()
	gnubase.track.add{type = "audio"}
	for _, request in ipairs{{quit = false}, {quit = true}} do
		ui.close(request) -- runs in the UI's next step, which ui.wait steps
		test.equal(#ui.dom{selector = "#discard-changes-dialog"}.elements, 0) -- not before that step
		ui.wait{selector = "#discard-changes-dialog"}
		ui.click{selector = "#discard-changes-dialog button[result=cancel]"}
		ui.wait{selector = "#discard-changes-dialog", visible = false}
	end
	test.equal(#ui.windows().windows, 1)
	test.equal(#gnubase.project.get().tracks, 1)
	test.raises(function() ui.close{window = 99} end, "no window 99")
end)

test.case("the functions check their parameters and fail like the MCP tools", function()
	show("automation.rml")
	test.raises(function() ui.click{selector = "#open", count = 9} end, "count")
	test.raises(function() ui.click{selector = "#nothing"} end, "no element matches #nothing")
	test.raises(function() ui.wait{selector = "#hidden", seconds = 0.05} end, "no visible element matches #hidden")
	test.equal(ui.dom{selector = "#search", depth = 0}.elements[1].tag, "input")

	-- A screenshot is a PNG file's bytes.
	local png = ui.screenshot{selector = "#open"}
	test.equal(png:sub(1, 4), "\x89PNG")
end)
