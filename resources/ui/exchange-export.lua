-- SPDX-License-Identifier: GPL-3.0-or-later
-- What the export options dialogs of OMF and AAF files share (docs/features/omf.md, docs/features/aaf.md): app::AppUi
-- opens one with the UI command of its export. It lists the audio tracks, all checked, and on OK hands the export
-- command's options to a function of gnubase.ui, which asks for the file and exports; a refused export shows in the
-- project error dialog.

-- prefix starts the ids of the document's elements, export is that function, addOptions(options) adds the options that
-- only this kind of file has, and update(), if there is one, enables their elements.
function createExchangeExport(prefix, export, addOptions, update)
	local dialog = {}

	local function escape(text)
		return (tostring(text):gsub('[&<>"]', {["&"] = "&amp;", ["<"] = "&lt;", [">"] = "&gt;", ['"'] = "&quot;"}))
	end

	local function element(id)
		return dialog.document:GetElementById(prefix .. id)
	end

	function dialog.checked(id)
		return element(id):HasAttribute("checked")
	end

	function dialog.value(id)
		local result = element(id):GetAttribute("value")
		return result ~= nil and tostring(result) or ""
	end

	function dialog.enable(id, on)
		if on then
			element(id):RemoveAttribute("disabled")
		else
			element(id):SetAttribute("disabled", "")
		end
	end

	function dialog.load(document)
		dialog.document, dialog.tracks = document, {}
		local rows = {}
		for _, track in ipairs(gnubase.project.get().tracks) do
			if track.type == "audio" then
				dialog.tracks[#dialog.tracks + 1] = track.id
				rows[#rows + 1] = '<div class="exchange-track"><input type="checkbox" id="' .. prefix .. "-track-" ..
					track.id .. '" checked=""/><span class="exchange-name" data-i18n-user="">' .. escape(track.name) ..
					"</span></div>"
			end
		end
		element("-tracks").inner_rml = table.concat(rows)
		dialog.update()
	end

	function dialog.selectAll()
		for _, id in ipairs(dialog.tracks) do
			element("-track-" .. id):SetAttribute("checked", "")
		end
	end

	-- What only applies with another option is disabled without it.
	function dialog.update()
		if dialog.document == nil then
			return -- the selects change while the document loads
		end
		dialog.enable("-handles", dialog.checked("-consolidate"))
		dialog.enable("-copy", dialog.value("-media") == "references")
		dialog.enable("-folder", dialog.value("-path") == "folder")
		dialog.enable("-browse", dialog.value("-path") == "folder")
		if update then
			update()
		end
	end

	function dialog.browse()
		gnubase.ui.chooseMediaFolder{field = prefix .. "-folder"}
	end

	function dialog.ok()
		local options = {
			tracks = {},
			embedMedia = dialog.value("-media") == "embedded",
			copyMedia = dialog.checked("-copy"),
			consolidate = dialog.checked("-consolidate"),
			quantizeToFrames = dialog.checked("-quantize"),
			sampleSize = math.tointeger(tonumber(dialog.value("-sample-size"))),
		}
		addOptions(options)
		for _, id in ipairs(dialog.tracks) do
			if dialog.checked("-track-" .. id) then
				options.tracks[#options.tracks + 1] = id
			end
		end
		local handles = tonumber(dialog.value("-handles"))
		local problem
		if #options.tracks == 0 then
			problem = "exchange.errorTracks"
		elseif options.consolidate and (handles == nil or handles < 0) then
			problem = "exchange.errorHandles"
		elseif dialog.value("-path") == "folder" and dialog.value("-folder") == "" then
			problem = "exchange.errorFolder"
		end
		if problem then
			element("-message").inner_rml = escape(gnubase.ui.translate{id=problem})
			return
		end
		options.handleLength = options.consolidate and handles or nil
		if dialog.value("-path") == "folder" then
			options.mediaFolder = dialog.value("-folder")
		end
		if dialog.checked("-locators") then
			local transport = gnubase.transport.get()
			options.range = {start = transport.left, ["end"] = transport.right}
		end
		export(options)
		dialog.document:Close()
	end

	return dialog
end
