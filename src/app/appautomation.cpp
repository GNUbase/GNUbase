// SPDX-License-Identifier: GPL-3.0-or-later
// The automation commands for the whole project (#2877, docs/features/automation-panel.md, reference manual pp.
// 871-874, 885): Read and Write for All Tracks, which the toolbars' buttons run too, and Automation Follows Events.
#include "app/appui.h"

#include <RmlUi/Core/Element.h>

#include <string>

namespace gnubase::app
{
	using engine::Json;

	void AppUi::addAutomationCommands()
	{
		// The toolbars' buttons light while any track reads or writes: from there a click turns all off, else all on.
		const auto toggle = [this](const std::string& what)
		{
			m_projectReads.read(
				[this, what](const engine::Result& project)
				{
					if (project.ok())
						m_binding.send("automation.switchAll", {{what, !ui::anyAutomation(project.value, what)}});
				});
		};
		m_keys.add({"automation.readAll",
			"Activate/Deactivate Read for All Tracks: turns the reading of all automation off while any track reads, "
			"else on.",
			[toggle](ui::Window& /*window*/, Rml::Element* /*zone*/) { toggle("read"); }});
		m_keys.add({"automation.writeAll",
			"Activate/Deactivate Write for All Tracks: turns the writing of automation off on all tracks while any "
			"writes, else on; while automation is being written, punches out instead, and the tracks stay "
			"write-enabled.",
			[this, toggle](ui::Window& /*window*/, Rml::Element* /*zone*/)
			{
				// As a track's own W (p. 872).
				m_binding.send("automation.get", Json::object(),
					[this, toggle](const engine::Result& automation)
					{
						if (automation.ok() && !automation.value.at("writingLanes").empty())
							m_binding.send("automation.punchOut", Json::object());
						else
							toggle("write");
					});
			}});
		const auto follows = [this] { return m_eventDisplay != nullptr && m_eventDisplay->automationFollowsEvents(); };
		m_keys.add({"automation.followsEvents",
			"Automation Follows Events: switches whether the automation of moved events and parts moves along.",
			[this, follows](ui::Window& /*window*/, Rml::Element* /*zone*/)
			{ m_binding.send("automation.set", {{"followsEvents", !follows()}}); }});
		m_keys.checkWhen("automation.followsEvents", [follows](const Json&) { return follows(); });
	}
}
