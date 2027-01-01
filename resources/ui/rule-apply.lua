-- SPDX-License-Identifier: GPL-3.0-or-later
-- Runs rules through the engine for the rule editors and the presets browser (docs/features/midi-rules.md,
-- project-rules.md, reference manual pp. 1405, 1424): the pre and post commands around the rules, and the project
-- window's selection, which project.findByRules and project.applyRules take as selected and whose cycle marker the
-- insideSelectedMarker condition tests.
RuleApply = {}

-- Key commands in order: an engine command through its Lua function, which returns once it ran, a UI command as its
-- keys would run it.
local function runCommands(commands)
	for _, command in ipairs(commands or {}) do
		local area, action = command.command:match("^([^.]+)%.(.+)$")
		local engine = area and area ~= "ui" and type(gnubase[area]) == "table" and gnubase[area][action]
		if type(engine) == "function" then
			engine(command.parameters or {})
		else
			gnubase.ui.command({command = command.command, parameters = command.parameters})
		end
	end
end

-- The project window's selected cycle marker, whose zone insideSelectedMarker tests: the engine finds nothing for a
-- marker that is no cycle marker, or for none.
local function marked(parameters, markers)
	if #(markers or {}) > 0 then
		parameters.marker = markers[1]
	end
end

-- The ids the project window selects, as the rules take them as selected, and its selected cycle marker.
local function projectSelection(parameters)
	local selection = gnubase.ui.projectSelection()
	local ids = {}
	for _, list in ipairs({selection.tracks or {}, selection.events or {}, selection.markers or {}}) do
		for _, id in ipairs(list) do
			ids[#ids + 1] = id
		end
	end
	if #ids > 0 then
		parameters.selected = ids
	end
	marked(parameters, selection.markers)
end

-- The rules' pre commands, the rules on the project window's selection as it is then, and their post commands.
-- rules is what the dialog shows or the preset holds, for the commands and the function.
function RuleApply.project(parameters, rules)
	rules = rules or parameters.rules or {}
	runCommands(rules.pre)
	projectSelection(parameters)
	if rules["function"] == "deselect" then
		gnubase.ui.selectInProject({})
	elseif rules["function"] == "select" then
		local found = gnubase.project.findByRules(parameters)
		gnubase.ui.selectInProject({tracks = found.tracks, events = found.events, markers = found.markers})
	else
		gnubase.project.applyRules(parameters)
	end
	runCommands(rules.post)
end

-- The rules on MIDI parts and notes, which parameters names: how many events midi.findByRules found for select, and
-- nothing for the functions that apply. A rule that tests where an event lies by a cycle marker finds the events in the
-- zone of the one the project window selects, so the rule editor and the presets browser both have it.
function RuleApply.midi(parameters, rules)
	rules = rules or parameters.rules or {}
	if parameters.marker == nil then
		marked(parameters, gnubase.ui.projectSelection().markers)
	end
	if rules["function"] == "select" then
		local found = gnubase.midi.findByRules(parameters)
		return #found.notes + #found.controllers
	end
	gnubase.midi.applyRules(parameters)
	return nil
end
