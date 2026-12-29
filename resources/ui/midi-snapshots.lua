-- SPDX-License-Identifier: GPL-3.0-or-later
-- MIDI device snapshots' paths and names (docs/features/midi-devices.md): a typed "Folder/Name" path, with spaces
-- around the slashes trimmed and empty parts between them gone, and the numbering of unnamed snapshots within a
-- folder.
MidiSnapshots = {}

local function trim(text)
	return (text:gsub("^%s+", ""):gsub("%s+$", ""))
end

-- The folder and name that typed text gives: the parts before the last slash, trimmed and empty ones gone, and the
-- trimmed name after it; without a slash the folder is empty.
function MidiSnapshots.path(typed)
	local text = tostring(typed or "")
	local folderText, name = text:match("^(.*)/([^/]*)$")
	if folderText == nil then
		return "", trim(text)
	end
	local parts = {}
	for part in folderText:gmatch("[^/]+") do
		part = trim(part)
		if part ~= "" then
			parts[#parts + 1] = part
		end
	end
	return table.concat(parts, "/"), trim(name)
end

-- The folder and name to store under: the typed path, or when the name is left empty, a numbered name after the
-- snapshots of that folder only (so a name in another folder doesn't count). A typed name stays as it is.
function MidiSnapshots.name(typed, snapshots, base)
	local folder, name = MidiSnapshots.path(typed)
	if name == "" then
		local taken = {}
		for _, each in ipairs(snapshots or {}) do
			if (each.folder or "") == folder then
				taken[each.name] = true
			end
		end
		local number = 1
		repeat
			name = base .. " " .. number
			number = number + 1
		until not taken[name]
	end
	return folder, name
end
