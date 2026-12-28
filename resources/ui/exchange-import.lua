-- SPDX-License-Identifier: GPL-3.0-or-later
-- What the import options dialogs of OMF and AAF files share (docs/features/omf.md, docs/features/aaf.md): app::AppUi
-- opens one with the path of the file. It lists the file's tracks, the audio tracks checked, and on OK sends the import
-- command with the options. Create Markers for Video Events is there for a file with video clips. The engine's message
-- shows when it refuses, and the dialog stays open.

-- prefix starts the ids of the document's elements, api has the engine's commands for the kind of file
-- (gnubase.omfFile), placement() gives the import command's placement and position, and loaded(listed), if there is
-- one, shows more of the result of the tracks command.
function createExchangeImport(prefix, api, placement, loaded)
	local dialog = {}

	local function escape(text)
		return (tostring(text):gsub('[&<>"]', {["&"] = "&amp;", ["<"] = "&lt;", [">"] = "&gt;", ['"'] = "&quot;"}))
	end

	function dialog.element(id)
		return dialog.document:GetElementById(prefix .. id)
	end

	function dialog.checked(id)
		return dialog.element(id):HasAttribute("checked")
	end

	local function show(message)
		dialog.element("-message").inner_rml = escape(message)
	end

	function dialog.load(document)
		dialog.document, dialog.path = document, tostring(document:GetAttribute("path"))
		local ok, listed = pcall(api.tracks, {file = dialog.path})
		dialog.tracks = ok and listed.tracks or {}
		local types = {
			audio = gnubase.ui.translate{id="exchange.typeAudio"},
			video = gnubase.ui.translate{id="exchange.typeVideo"},
			other = gnubase.ui.translate{id="exchange.typeOther"},
		}
		local rows, video = {}, false
		for index, track in ipairs(dialog.tracks) do
			rows[#rows + 1] = '<div class="exchange-track"><input type="checkbox" id="' .. prefix .. "-track-" ..
				(index - 1) .. '"' .. (track.type == "audio" and ' checked=""' or ' disabled=""') ..
				'/><span class="exchange-type">' .. escape(types[track.type]) ..
				'</span><span class="exchange-name" data-i18n-user="">' .. escape(track.name) .. "</span></div>"
			video = video or track.type == "video" and track.clips > 0
		end
		dialog.element("-tracks").inner_rml = table.concat(rows)
		if not video then
			dialog.element("-markers"):SetAttribute("disabled", "")
		end
		if not ok then
			dialog.element("-ok"):SetAttribute("disabled", "")
			show(listed)
		elseif loaded then
			loaded(listed)
		end
	end

	function dialog.selectAll()
		for index, track in ipairs(dialog.tracks) do
			if track.type == "audio" then
				dialog.element("-track-" .. (index - 1)):SetAttribute("checked", "")
			end
		end
	end

	function dialog.ok()
		local chosen = {}
		for index in ipairs(dialog.tracks) do
			if dialog.checked("-track-" .. (index - 1)) then
				chosen[#chosen + 1] = index - 1
			end
		end
		local options = {
			file = dialog.path,
			tracks = chosen,
			importAllMedia = dialog.checked("-all-media"),
			clipGainAsAutomation = dialog.checked("-gain"),
			videoMarkers = dialog.checked("-markers"),
		}
		options.placement, options.position = placement()
		local ok, problem = pcall(api.import, options)
		if ok then
			dialog.document:Close()
		else
			show(problem)
		end
	end

	return dialog
end
