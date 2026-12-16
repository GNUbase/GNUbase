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

function mixdown.exportFinished(document, job)
	local st = mixdown.queueState(document)
	if st and job.id == st.exportJob and job.state ~= "running" then
		st.exportJob = nil
		document:GetElementById("mixdown-export"):RemoveAttribute("disabled")
	end
end

function mixdown.exportAccepted(document, result)
	if not checked(document, "mixdown-keep-open") then document:Close(); return end
	local st = mixdown.queueState(document)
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
