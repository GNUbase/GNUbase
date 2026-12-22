-- SPDX-License-Identifier: GPL-3.0-or-later
-- General mixdown controls operate on cached dialog state and narrow user settings and job queries.
local mixdown = ExportMixdown
local valueOf, checked, escape = mixdown.valueOf, mixdown.checked, mixdown.escape
local recentKey = "ui.mixdownRecentPaths"

local function pathKey(path)
	local key = path
	if package.config:sub(1, 1) == "\\" then key = key:gsub("\\", "/"):lower() end
	return key:gsub("/+", "/"):gsub("/$", "")
end

function mixdown.browseFolder() gnubase.ui.chooseMixdownFolder() end

function mixdown.refreshPaths(document)
	local st = mixdown.queueState(document)
	st.locationFilling = true
	local paths = gnubase.settings.get{key = recentKey}.value
	local select = Element.As.ElementFormControlSelect(document:GetElementById("mixdown-recent-paths"))
	select:RemoveAll()
	select:Add(escape(gnubase.ui.translate{id="mixdown.recentPaths"}), "")
	for _, path in ipairs(paths) do
		local index = select:Add(escape(path), path)
		select.options[index + 1].element:SetAttribute("data-i18n-user", "")
	end
	select.selection = 1
	local clear = document:GetElementById("mixdown-clear-paths")
	if #paths == 0 then clear:SetAttribute("disabled", "") else clear:RemoveAttribute("disabled") end
	st.locationFilling = false
end

local function rememberFolder(document, folder)
	if folder == "" or pathKey(folder) == pathKey(mixdown.queueState(document).defaultFolder) then return end
	local paths = {folder}
	for _, path in ipairs(gnubase.settings.get{key = recentKey}.value) do
		if pathKey(path) ~= pathKey(folder) then paths[#paths + 1] = path end
	end
	gnubase.settings.set{key = recentKey, value = paths}
	mixdown.refreshPaths(document)
end

function mixdown.folderChosen(document, event)
	local problem = event.parameters.error
	if problem and tostring(problem) ~= "" then
		document:GetElementById("mixdown-message").inner_rml = escape(problem)
		return
	end
	rememberFolder(document, valueOf(document, "mixdown-folder"))
	mixdown.changed(document)
end

function mixdown.selectRecentPath(document)
	local st = mixdown.queueState(document)
	if not st or st.locationFilling then return end
	local path = valueOf(document, "mixdown-recent-paths")
	if path == "" then return end
	document:GetElementById("mixdown-folder"):SetAttribute("value", path)
	mixdown.changed(document)
end

function mixdown.clearPaths(document)
	gnubase.settings.reset{key = recentKey}
	mixdown.refreshPaths(document)
end

function mixdown.openFolder(document)
	local ok, failure = pcall(gnubase.ui.openFolder, {path = valueOf(document, "mixdown-folder")})
	document:GetElementById("mixdown-message").inner_rml = not ok and escape(failure) or ""
end

function mixdown.filterChannels(document)
	local st = mixdown.queueState(document)
	if not st then return end
	local query = valueOf(document, "mixdown-channel-search"):lower()
	for _, id in ipairs(st.channels) do
		local box = document:GetElementById("mixdown-channel-" .. id)
		if box then
			local row = box.parent_node
			local name = tostring(row:GetAttribute("data-name") or
				gnubase.ui.translate{id="mixdown.missingChannel", arguments={id=tostring(id)}}):lower()
			row:SetClass("search-hidden", not name:find(query, 1, true))
		end
	end
end

-- Name and path shortcuts (reference manual pp. 1481-1482).
local function setField(document, id, value)
	document:GetElementById(id):SetAttribute("value", value)
	mixdown.changed(document)
end

function mixdown.nameFromProject(document)
	setField(document, "mixdown-name", gnubase.project.location().name)
end

-- The name's number, if it has one: Mix_07 is Mix_ and 07.
local function numbered(name) return name:match("^(.*_)(%d+)$") end

function mixdown.autoNameChanged(document)
	local name = valueOf(document, "mixdown-name")
	if checked(document, "mixdown-auto-name") and not numbered(name) then setField(document, "mixdown-name", name .. "_01") end
end

-- The name of the next export, if Auto Update Name is on: Mix_07 is followed by Mix_08, and Mix by Mix_01.
local function nextName(document)
	if not checked(document, "mixdown-auto-name") then return nil end
	local name = valueOf(document, "mixdown-name")
	local stem, digits = numbered(name)
	if not stem then return name .. "_01" end
	return stem .. string.format("%0" .. #digits .. "d", tonumber(digits) + 1)
end

-- Auto Update Name outlives the dialog: the project's next name, for the dialogs that follow while GNUbase runs.
local function projectKey()
	local location = gnubase.project.location()
	return (location.file or "") .. "|" .. location.name
end

-- The name and the option a new dialog starts with: the remembered ones for this project, else the project's own.
function mixdown.startName(name)
	local remembered = mixdown.remembered
	if remembered and remembered.key == projectKey() then return remembered.name, true end
	return name, false
end

function mixdown.useProjectFolder(document, audio)
	local location = gnubase.project.location()
	local folder = location.mediaFolder
	if not audio and location.folder then
		folder = location.folder .. package.config:sub(1, 1) .. "Mixdown"
	end
	if not folder then
		document:GetElementById("mixdown-message").inner_rml = escape(gnubase.ui.translate{id="mixdown.errorNoProject"})
		return
	end
	setField(document, "mixdown-folder", folder)
end

function mixdown.exportFinished(document, job)
	local st = mixdown.queueState(document)
	if st and job.id == st.exportJob and job.state ~= "running" then
		st.exportJob = nil
		document:GetElementById("mixdown-export"):RemoveAttribute("disabled")
	end
end

function mixdown.exportAccepted(document, result)
	local following = nextName(document)
	mixdown.remembered = following and {key = projectKey(), name = following} or nil
	if not checked(document, "mixdown-keep-open") then document:Close(); return end
	local st = mixdown.queueState(document)
	if following then setField(document, "mixdown-name", following) end
	st.exportJob = result.job.id
	document:GetElementById("mixdown-export"):SetAttribute("disabled", "")
	-- Keep the settings nonmodal so they do not block the progress dialog.
	document:Show(DocumentModal.None, DocumentFocus.None)
	-- A short export can finish before its starting command returns and before its id is known here.
	mixdown.exportFinished(document, gnubase.job.get{job = st.exportJob}.job)
end

function mixdown.loadGeneral(document)
	mixdown.queueState(document).defaultFolder = valueOf(document, "mixdown-folder")
	mixdown.refreshPaths(document)
end
