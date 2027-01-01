// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/trackloop.h"

#include "engine/time/tempomap.h"

#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/StringUtilities.h>

#include <algorithm>
#include <cstdint>
#include <utility>

namespace gnubase::ui
{
	using engine::Json;

	std::string trackLoopControls()
	{
		return R"(<button class="key-input" setting="trackLoop" title="Independent Track Loop" )"
			   R"(data-i18n-title="trackLoop.independent" data-i18n="trackLoop.loop">Loop</button>)"
			   R"(<textdisplay class="track-loop-time" loop-field="trackLoopStart" title="Loop Start Time" )"
			   R"(data-i18n-title="trackLoop.startTime"/>)"
			   R"(<textdisplay class="track-loop-time" loop-field="trackLoopEnd" title="Loop End Time" )"
			   R"(data-i18n-title="trackLoop.endTime"/>)";
	}

	void showTrackLoop(Rml::Element& root, const Json& view, const TimeContext& time, TimeFormat format)
	{
		const bool on = view.value("trackLoop", false);
		if (Rml::Element* button = root.QuerySelector("[setting=trackLoop]"); button != nullptr)
			button->SetClass("checked", on);
		for (const auto& [field, status] :
			{std::pair{"trackLoopStart", "loopStart"}, std::pair{"trackLoopEnd", "loopEnd"}})
		{
			const std::string text = formatTime(format, time.tempo.toSeconds(view.value(field, int64_t{0})), time);
			if (Rml::Element* shown = root.QuerySelector(std::string("[loop-field=") + field + "]");
				shown != nullptr && shown->GetAttribute<Rml::String>("value", "") != text)
				shown->SetAttribute("value", text);
			const std::string rml = on ? Rml::StringUtilities::EncodeRml(text) : std::string();
			if (Rml::Element* shown = root.QuerySelector(std::string(".status-field[status=") + status + "]");
				shown != nullptr && shown->GetInnerRML() != rml)
				shown->SetInnerRML(rml);
		}
	}

	void showTrackLoop(Rml::Element& root, const Json& view, const Json& project, const TimeContext& time)
	{
		showTrackLoop(root, view, time, editorTimeFormat(view, project));
	}

	std::optional<Json> typedTrackLoop(
		const std::string& field, const std::string& typed, const TimeContext& time, TimeFormat format)
	{
		const std::optional<double> seconds = parseTime(format, Rml::StringUtilities::StripWhitespace(typed), time);
		if (!seconds)
			return std::nullopt;
		return Json{{field, std::max<int64_t>(0, time.tempo.toTicks(*seconds))}};
	}

	std::optional<Json> typedTrackLoop(const std::string& field, const std::string& typed, const Json& view,
		const Json& project, const TimeContext& time)
	{
		return typedTrackLoop(field, typed, time, editorTimeFormat(view, project));
	}
}
