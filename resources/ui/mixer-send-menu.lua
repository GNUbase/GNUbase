-- SPDX-License-Identifier: GPL-3.0-or-later
-- Send-slot menus for all mixer views (reference manual pp. 554, 556). Dispatch through the controls so their
-- existing engine binding, undo and Add Effect Track dialog behavior stay the same.
MixerSendMenu = MixerSendMenu or {nextRow = 0}

local function ancestor(element, class)
	while element do
		if element:IsClassSet(class) then return element end
		element = element.parent_node
	end
end

local function sendRow(event)
	local row = ancestor(event.target_element, "mixer-row")
	if row and row.parent_node and row.parent_node:IsClassSet("mixer-sends") then return row end
end

local function prepareRow(row)
	if not row:HasAttribute("send-menu-row") then
		MixerSendMenu.nextRow = MixerSendMenu.nextRow + 1
		row:SetAttribute("send-menu-row", tostring(MixerSendMenu.nextRow))
	end
	row:SetAttribute("contextmenu", "mixer-send-slot-menu")
	-- Controls can suppress their parent's context menu; give each control the slot's menu explicitly.
	for _, control in pairs(row:QuerySelectorAll("[param]")) do
		control:SetAttribute("contextmenu", "mixer-send-slot-menu")
	end
end

function MixerSendMenu.load(document)
	local menu = document:GetElementById("mixer-send-slot-menu")
	local function reset() menu:RemoveAttribute("source-row") end
	gnubase.on("project.reset", reset)
	document:AddEventListener("unload", function() gnubase.off("project.reset", reset) end)
	-- Strips are created after document load and rebuilt as tracks change. Resolve only the hovered row, without
	-- project reads or references to elements that may disappear.
	document:AddEventListener("mouseover", function(event)
		local row = sendRow(event)
		if row then prepareRow(row) end
	end, true)
	document:AddEventListener("mousedown", function(event)
		if event.parameters.button ~= 1 then return end
		local row = sendRow(event)
		if not row then return end
		local control = row:QuerySelector("[param]")
		local slot = control and control:GetAttribute("param"):match("^sends%.(%d+)%.")
		if not slot then return end
		prepareRow(row)
		local menu = document:GetElementById("mixer-send-slot-menu")
		local pre = row:QuerySelector('[param="sends.' .. slot .. '.preFader"]')
		local toPre = not pre:HasAttribute("checked")
		menu:SetAttribute("source-row", row:GetAttribute("send-menu-row"))
		menu:SetAttribute("send", slot)
		menu:SetAttribute("pre-fader", tostring(toPre))
		document:GetElementById("mixer-send-position").inner_rml =
			toPre and "Move to Pre-Fader" or "Move to Post-Fader"
	end, true)
end

local function controlOf(document, field)
	local menu = document:GetElementById("mixer-send-slot-menu")
	local key = menu:GetAttribute("source-row")
	local slot = menu:GetAttribute("send")
	if not key or not slot then return end
	local row = document:QuerySelector('[send-menu-row="' .. key .. '"]')
	-- A removed/rebuilt strip cancels the old row; project.reset also clears the menu's source above.
	if row then return row:QuerySelector('[param="sends.' .. slot .. '.' .. field .. '"]') end
end

function MixerSendMenu.position(document)
	local control = controlOf(document, "preFader")
	if control then
		local menu = document:GetElementById("mixer-send-slot-menu")
		control:DispatchEvent("change", {value = menu:GetAttribute("pre-fader") == "true"})
	end
end

function MixerSendMenu.addEffect(document)
	local control = controlOf(document, "destination")
	if control then control:DispatchEvent("change", {value = "add"}) end
end
