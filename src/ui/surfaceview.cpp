// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/surfaceview.h"

#include "ui/keycommands.h"
#include "ui/stringtable.h"
#include "ui/widgetutils.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/Property.h>
#include <RmlUi/Core/StringUtilities.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <limits>
#include <map>
#include <string_view>

namespace gnubase::ui
{
	using engine::Json;

	namespace
	{
		// The gap between controls and the smallest size a control may take, in dp; a control never grows past its
		// place in the surface, so small controls don't overlap. g_fallbackUnit is used until the canvas has a size.
		constexpr double g_gap = 4.0;
		constexpr double g_minControl = 12.0;
		constexpr double g_padding = 4.0;
		constexpr double g_fallbackUnit = 56.0;

		Rml::Property dp(double value)
		{
			return {static_cast<float>(value), Rml::Unit::DP};
		}

		struct Layout
		{
			std::vector<SurfacePlace> places;
			double minX = 0.0;
			double minY = 0.0;
			double maxX = 1.0;
			double maxY = 1.0;
		};

		// Where the controls of a surface are: the places the script gave them, or a grid when it gave none.
		Layout layoutOf(const Json& controls)
		{
			Layout layout;
			const bool placed = std::any_of(controls.begin(), controls.end(),
				[](const Json& control)
				{
					return control.contains("x") || control.contains("y") || control.contains("width") ||
						control.contains("height");
				});
			const auto columns = std::clamp<size_t>(
				static_cast<size_t>(std::ceil(std::sqrt(static_cast<double>(controls.size())))), 1, 8);
			for (size_t i = 0; i < controls.size(); ++i)
			{
				const size_t column = i % columns;
				const size_t row = i / columns;
				layout.places.push_back(placed
						? surfacePlace(controls.at(i))
						: SurfacePlace{static_cast<double>(column), static_cast<double>(row), 1.0, 1.0});
			}
			if (layout.places.empty())
				return layout;
			layout.minX = layout.minY = std::numeric_limits<double>::max();
			layout.maxX = layout.maxY = std::numeric_limits<double>::lowest();
			for (const SurfacePlace& place : layout.places)
			{
				layout.minX = std::min(layout.minX, place.x);
				layout.minY = std::min(layout.minY, place.y);
				layout.maxX = std::max(layout.maxX, place.x + place.width);
				layout.maxY = std::max(layout.maxY, place.y + place.height);
			}
			return layout;
		}

		// Where the first sentence of a description ends: at its first ". " outside parentheses, but not the one of an
		// abbreviation.
		size_t sentenceEnd(const std::string& text)
		{
			constexpr std::array<std::string_view, 6> abbreviations = {"Max", "Exp", "e.g", "i.e", "p", "pp"};
			int depth = 0;
			for (size_t i = 0, word = 0; i < text.size(); ++i)
			{
				const char c = text[i];
				if (c == ')')
					depth = std::max(0, depth - 1);
				else if (c == '(')
					++depth;
				else if (c == '.' && depth == 0 && text.compare(i, 2, ". ") == 0 &&
					std::find(abbreviations.begin(), abbreviations.end(),
						std::string_view(text).substr(word, i - word)) == abbreviations.end())
					return i;
				if (c == ' ' || c == '(')
					word = i + 1;
			}
			return text.size();
		}

		// Takes the citations of the reference manual out of a description: they tell a user nothing.
		void removeCitations(std::string& text)
		{
			constexpr std::string_view citation = " (reference manual p";
			for (size_t start = text.find(citation); start != std::string::npos; start = text.find(citation, start))
			{
				const size_t end = text.find(')', start);
				text.erase(start, end == std::string::npos ? end : end + 1 - start);
			}
		}
	}

	std::string encodeRml(const std::string& text)
	{
		std::string rml;
		for (const char c : Rml::StringUtilities::EncodeRml(text))
			if (c == '{')
				rml += "&#123;";
			else if (c == '}')
				rml += "&#125;";
			else
				rml += c;
		return rml;
	}

	SurfacePlace surfacePlace(const Json& control)
	{
		SurfacePlace place;
		place.x = control.value("x", 0.0);
		place.y = control.value("y", 0.0);
		place.width = control.value("width", 1.0);
		place.height = control.value("height", 1.0);
		if (place.width <= 0.0)
			place.width = 1.0;
		if (place.height <= 0.0)
			place.height = 1.0;
		return place;
	}

	const Json* activePage(const Json& surface)
	{
		const std::string active = surface.value("page", std::string());
		for (const Json& page : surface.at("pages"))
			if (page.value("name", std::string()) == active)
				return &page;
		return nullptr;
	}

	const Json* activeMapping(const Json& surface, const std::string& control)
	{
		const Json* page = activePage(surface);
		if (page == nullptr)
			return nullptr;
		const Json& mappings = page->at("mappings");
		const auto found = mappings.find(control);
		return found != mappings.end() ? &*found : nullptr;
	}

	std::pair<double, double> surfaceRoom(Rml::Element& area)
	{
		const Rml::Context* context = area.GetContext();
		const double ratio = context != nullptr ? context->GetDensityIndependentPixelRatio() : 1.0;
		if (ratio <= 0.0)
			return {0.0, 0.0};
		return {std::max(0.0, (area.GetClientWidth() / ratio) - (2.0 * g_padding)),
			std::max(0.0, (area.GetClientHeight() / ratio) - (2.0 * g_padding))};
	}

	void drawSurface(Rml::Element& canvas, const Json& surface, std::pair<double, double> available, double zoom,
		const std::function<std::string(const Json* mapping)>& describe,
		const std::function<std::string(const std::string& control)>& classes)
	{
		const Json& controls = surface.at("controls");
		const Layout layout = layoutOf(controls);
		const double extentWidth = layout.maxX - layout.minX;
		const double extentHeight = layout.maxY - layout.minY;
		double unit = g_fallbackUnit;
		if (available.first > 0.0 && available.second > 0.0)
			unit = std::min(available.first / extentWidth, available.second / extentHeight);
		const double scale = unit * zoom;
		const Json touched = surface.value("touched", Json());
		std::string rml = R"(<div class="midi-surface">)";
		for (size_t i = 0; i < controls.size(); ++i)
		{
			const Json& control = controls.at(i);
			const std::string name = control.value("name", std::string());
			const Json* mapping = activeMapping(surface, name);
			std::string all = "midi-control type-" + control.value("type", std::string());
			if (control.value("shape", std::string("rectangular")) == "circular")
				all += " shape-circular";
			if (mapping != nullptr)
				all += " mapped";
			if (touched.is_object() && touched.value("control", std::string()) == name)
				all += " touched";
			all += classes(name);
			const SurfacePlace& place = layout.places.at(i);
			if (place.width * scale < g_minControl || place.height * scale < g_minControl)
				all += " compact";
			rml += R"(<div class=")" + all + R"(" control=")" + encodeRml(name) + R"(" data-i18n-user="">)" +
				R"(<div class="midi-control-name text-label">)" + encodeRml(name) + R"(</div>)" +
				R"(<div class="midi-control-function text-small">)" + encodeRml(describe(mapping)) + R"(</div>)" +
				R"(<div class="midi-control-place text-small">)" +
				encodeRml(widgets::format(static_cast<float>(place.x)) + ", " +
					widgets::format(static_cast<float>(place.y)) + " · " +
					widgets::format(static_cast<float>(place.width)) + " × " +
					widgets::format(static_cast<float>(place.height))) +
				"</div></div>";
		}
		rml += "</div>";
		canvas.SetInnerRML(rml);
		Rml::Element* inner = canvas.QuerySelector(".midi-surface");
		if (inner == nullptr)
			return;
		inner->SetProperty(Rml::PropertyId::Width, dp(extentWidth * scale));
		inner->SetProperty(Rml::PropertyId::Height, dp(extentHeight * scale));
		std::map<std::string, const SurfacePlace*> byName;
		for (size_t i = 0; i < controls.size(); ++i)
			byName[controls.at(i).value("name", std::string())] = &layout.places.at(i);
		Rml::ElementList elements;
		inner->QuerySelectorAll(elements, ".midi-control");
		for (Rml::Element* element : elements)
		{
			const auto found = byName.find(std::string(element->GetAttribute<Rml::String>("control", "")));
			if (found == byName.end())
				continue;
			const SurfacePlace& place = *found->second;
			const double width = place.width * scale;
			const double height = place.height * scale;
			element->SetProperty(Rml::PropertyId::Left, dp((place.x - layout.minX) * scale));
			element->SetProperty(Rml::PropertyId::Top, dp((place.y - layout.minY) * scale));
			element->SetProperty(Rml::PropertyId::Width, dp(std::min(width, std::max(width - g_gap, g_minControl))));
			element->SetProperty(Rml::PropertyId::Height, dp(std::min(height, std::max(height - g_gap, g_minControl))));
		}
	}

	std::string commandText(const KeyCommands& keys, const std::string& command)
	{
		constexpr size_t longest = 120;
		std::string text = keys.description(command);
		if (text.empty())
			return command;
		text.erase(sentenceEnd(text));
		removeCitations(text);
		if (text.size() > longest)
		{
			size_t end = std::min(text.rfind(' ', longest), longest);
			while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0U) == 0x80U)
				--end; // not inside a character
			text.erase(end);
			text += "...";
		}
		return text;
	}

	std::string describeMapping(const StringTable& strings, const KeyCommands& keys, const Json* mapping,
		const std::function<std::string(const Json& target)>& parameterName)
	{
		if (mapping == nullptr || !mapping->is_object() || !mapping->contains("target"))
			return strings.text("midiRemote.unmapped");
		const Json& target = mapping->at("target");
		const std::string type = target.value("type", std::string());
		if (type == "parameter")
		{
			const auto channel = target.find("channel");
			const std::string name = parameterName(target);
			if (channel == target.end() || channel->is_null())
				return strings.text("midiRemote.focusedTrack") + ": " + name;
			return strings.text("midiRemote.channel", {{"number", std::to_string(channel->get<int>() + 1)}}) + ": " +
				name;
		}
		if (type == "page")
		{
			if (const auto page = target.find("page"); page != target.end() && page->is_string())
				return strings.text("midiRemote.pageFunction", {{"page", page->get<std::string>()}});
			return strings.text(
				target.value("step", 0) < 0 ? "midiRemote.previousPageFunction" : "midiRemote.nextPageFunction");
		}
		return commandText(keys, target.value("command", std::string()));
	}

	std::string commonParameterName(const StringTable& strings, const std::string& type)
	{
		for (const char* known : {"volume", "pan", "mute"})
			if (type == known)
				return strings.text(std::string("midiRemote.") + known);
		return type;
	}
}
