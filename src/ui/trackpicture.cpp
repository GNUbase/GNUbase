// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/trackpicture.h"

#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <iomanip>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>

namespace gnubase::ui
{
	namespace
	{
		using engine::Json;

		bool endsWithSvg(const std::string& picture)
		{
			if (picture.size() < 4)
				return false;
			const std::string_view tail(picture.data() + picture.size() - 4, 4);
			return std::equal(tail.begin(), tail.end(), ".svg",
				[](char a, char b) { return std::tolower(static_cast<unsigned char>(a)) == b; });
		}

		std::string number(double value)
		{
			std::ostringstream out;
			out << std::setprecision(3) << value;
			return out.str();
		}

		// The color's channels as 0 to 255, or nullopt for something that isn't #rrggbb.
		std::optional<std::array<int, 3>> rgbChannels(const std::string& color)
		{
			if (color.size() != 7 || color[0] != '#')
				return std::nullopt;
			const auto hex = [](char c) -> int
			{
				const int lower = std::tolower(static_cast<unsigned char>(c));
				if (lower >= '0' && lower <= '9')
					return lower - '0';
				return lower >= 'a' && lower <= 'f' ? lower - 'a' + 10 : -1;
			};
			std::array<int, 3> channels{};
			for (size_t i = 0; i < channels.size(); ++i)
			{
				const int high = hex(color.at(1 + (2 * i)));
				const int low = hex(color.at(2 + (2 * i)));
				if (high < 0 || low < 0)
					return std::nullopt;
				channels.at(i) = (high * 16) + low;
			}
			return channels;
		}

		std::string rgba(const std::string& color, double alpha)
		{
			const auto channels = rgbChannels(color);
			if (!channels.has_value())
				return {};
			std::array<char, 64> text{};
			std::snprintf(text.data(), text.size(), "rgba(%d, %d, %d, %.3f)", channels->at(0), channels->at(1),
				channels->at(2), alpha);
			return text.data();
		}
	}

	void showTrackPicture(Rml::Element& box, const std::string& picture, const Json& settings, const std::string& color)
	{
		if (box.GetAttribute<Rml::String>("picture", "") != picture)
		{
			box.SetAttribute("picture", picture);
			while (box.GetNumChildren() > 0)
				box.RemoveChild(box.GetFirstChild());
			if (!picture.empty())
			{
				Rml::ElementDocument* document = box.GetOwnerDocument();
				if (document != nullptr)
				{
					Rml::Element* image =
						box.AppendChild(document->CreateElement(endsWithSvg(picture) ? "svg" : "img"));
					image->SetAttribute("src", picture);
					Rml::Element* overlay = box.AppendChild(document->CreateElement("div"));
					overlay->SetClass("picture-overlay", true);
				}
			}
		}
		Rml::Element* image = box.QuerySelector("img, svg");
		if (image == nullptr)
			return;
		const auto field = [&settings](const char* name, double fallback)
		{
			const auto found = settings.find(name);
			return found != settings.end() && found->is_number() && std::isfinite(found->get<double>())
				? found->get<double>()
				: fallback;
		};
		const int rotation = static_cast<int>(std::lround(std::clamp(field("rotation", 0.0), 0.0, 359.0)));
		const double zoom = std::clamp(field("zoom", 1.0), 1.0, 8.0);
		const double offsetX = std::clamp(field("offsetX", 0.0), -1.0, 1.0);
		const double offsetY = std::clamp(field("offsetY", 0.0), -1.0, 1.0);
		if (rotation == 0 && zoom == 1.0 && offsetX == 0.0 && offsetY == 0.0)
		{
			image->RemoveProperty("transform");
		}
		else
		{
			const double x = offsetX * (zoom - 1.0) * 50.0;
			const double y = offsetY * (zoom - 1.0) * 50.0;
			image->SetProperty("transform",
				"translate(" + number(x) + "%, " + number(y) + "%) rotate(" + std::to_string(rotation) + "deg) scale(" +
					number(zoom) + ")");
		}
		Rml::Element* overlay = box.QuerySelector(".picture-overlay");
		if (overlay == nullptr)
			return;
		const int intensity = static_cast<int>(std::lround(std::clamp(field("intensity", 0.0), 0.0, 100.0)));
		if (const std::string tint = intensity > 0 ? rgba(color, static_cast<double>(intensity) / 100.0 * 0.75) : "";
			!tint.empty())
		{
			overlay->SetProperty("background-color", tint);
		}
		else
		{
			overlay->RemoveProperty("background-color");
		}
	}
}
