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

-- The channels selected in the mixers and those of the tracks selected in the project window.
local function selectedChannels(st)
	local selection, selected = gnubase.ui.projectSelection(), {}
	for _, id in ipairs(selection.channels) do selected[id] = true end
	for _, track in ipairs(selection.tracks) do
		if st.trackChannels[track] then selected[st.trackChannels[track]] = true end
	end
	return selected
end

-- Lists the channels that the search finds and, with Sync Selection to Channel/Track Selection, are selected.
function mixdown.filterChannels(document)
	local st = mixdown.queueState(document)
	if not st then return end
	local selected = checked(document, "mixdown-sync-selection") and selectedChannels(st)
	local query = valueOf(document, "mixdown-channel-search"):lower()
	for _, id in ipairs(st.channels) do
		local box = document:GetElementById("mixdown-channel-" .. id)
		if box then
			local row = box.parent_node
			local name = tostring(row:GetAttribute("data-name") or
				gnubase.ui.translate{id="mixdown.missingChannel", arguments={id=tostring(id)}}):lower()
			row:SetClass("search-hidden", not name:find(query, 1, true) or (selected and not selected[id]) or false)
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

-- After Export's Create New Project (reference manual p. 1485): opens the project that the job makes, a queue's first
-- one, once it is done, also after the dialog closed.
function mixdown.openNewProject(id)
	local ended = false
	local function follow(job)
		if ended or job.id ~= id or job.state == "running" then return end
		ended = true
		if job.state ~= "done" then return end
		local project = job.result.project
		for _, entry in ipairs(job.result.entries or {}) do project = project or entry.project end
		if project then gnubase.ui.openProject{path = project} end
	end
	local listener
	listener = function(event)
		follow(event.data.job)
		if ended then gnubase.off("job.finished", listener) end
	end
	gnubase.on("job.finished", listener)
	follow(gnubase.job.get{job = id}.job) -- a short export can be done already
end

function mixdown.exportAccepted(document, result, parameters)
	if parameters.afterExport == "createNewProject" then mixdown.openNewProject(result.job.id) end
	-- The next dialog opens with these, and still asks if this one did.
	parameters.conflicts = valueOf(document, "mixdown-conflicts")
	pcall(gnubase.mixdown.setLastExport, {settings = parameters})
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

local function check(document, id, value)
	local control = document:GetElementById(id)
	if value then control:SetAttribute("checked", "") else control:RemoveAttribute("checked") end
end

local function enable(document, id, value)
	local control = document:GetElementById(id)
	if value then control:RemoveAttribute("disabled") else control:SetAttribute("disabled", "") end
end

-- Real Time Export always updates the meters (reference manual p. 1486).
function mixdown.realTimeChanged(document)
	local realTime = checked(document, "mixdown-realtime")
	if realTime then check(document, "mixdown-update-display", true) end
	enable(document, "mixdown-update-display", not realTime)
end

-- After Export (p. 1485): only files that go into the pool have a pool folder.
function mixdown.afterExportChanged(document)
	local action = valueOf(document, "mixdown-after-export")
	enable(document, "mixdown-pool-folder", action == "insertToPool" or action == "createAudioTrack")
end

function mixdown.generalParameters(document, parameters)
	parameters.realTime = checked(document, "mixdown-realtime") or nil
	parameters.updateDisplay = checked(document, "mixdown-update-display") or nil
	local action = valueOf(document, "mixdown-after-export")
	parameters.afterExport = action ~= "nothing" and action or nil
	parameters.poolFolder = (action == "insertToPool" or action == "createAudioTrack") and
		math.tointeger(tonumber(valueOf(document, "mixdown-pool-folder"))) or nil
end

-- Lists the pool's folders by their paths, with the chosen one selected, also one that is gone.
local function showPoolFolders(document, chosen)
	local folders = mixdown.queueState(document).poolFolders
	local select = Element.As.ElementFormControlSelect(document:GetElementById("mixdown-pool-folder"))
	select:RemoveAll()
	select:Add(escape(gnubase.ui.translate{id="mixdown.poolRoot"}), "")
	select.selection = 1
	local found = chosen == nil
	for index, folder in ipairs(folders) do
		local option = select:Add(escape(folder.path), tostring(folder.id))
		select.options[option + 1].element:SetAttribute("data-i18n-user", "")
		if folder.id == chosen then select.selection = index + 1; found = true end
	end
	if not found then
		select:Add(escape(gnubase.ui.translate{id="mixdown.missingPoolFolder", arguments={id=tostring(chosen)}}),
			tostring(chosen))
		select.selection = #folders + 2
	end
end

-- Shows a saved job's general options.
function mixdown.applyGeneral(document, settings)
	check(document, "mixdown-realtime", settings.realTime)
	check(document, "mixdown-update-display", settings.updateDisplay)
	mixdown.realTimeChanged(document)
	document:GetElementById("mixdown-after-export"):SetAttribute("value", settings.afterExport or "nothing")
	showPoolFolders(document, settings.poolFolder)
	mixdown.afterExportChanged(document)
end

function mixdown.loadGeneral(document, project)
	local st = mixdown.queueState(document)
	st.defaultFolder = valueOf(document, "mixdown-folder")
	st.trackChannels = {}
	for _, track in ipairs(project.tracks) do st.trackChannels[track.id] = track.channel end
	local byId = {}
	for _, folder in ipairs(project.poolFolders) do byId[folder.id] = folder end
	local function path(folder)
		local parent = byId[folder.parent]
		return (parent and path(parent) .. "/" or "") .. folder.name
	end
	st.poolFolders = {}
	for _, folder in ipairs(project.poolFolders) do
		st.poolFolders[#st.poolFolders + 1] = {id = folder.id, path = path(folder)}
	end
	table.sort(st.poolFolders, function(a, b) return a.path < b.path end)
	mixdown.refreshPaths(document)
	showPoolFolders(document)
	mixdown.afterExportChanged(document)
	-- Only now: the select dispatches change while the document is parsed.
	document:GetElementById("mixdown-after-export"):SetAttribute("onchange", "ExportMixdown.afterExportChanged(document)")
end
