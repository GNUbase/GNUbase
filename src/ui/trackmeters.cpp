// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/trackmeters.h"

#include "ui/metercolors.h"
#include "ui/meterpanel.h"
#include "ui/stringtable.h"
#include "ui/widgetutils.h"

#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/StringUtilities.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <utility>

namespace gnubase::ui
{
	using engine::Json;

	namespace
	{
		constexpr float g_silent = 0.001F; // -60 dB, where the bars end
		constexpr const char* g_clipped = "clipped";

		// The mixer's channel meters' scale (reference manual pp. 467-468).
		const MeterScale& scale()
		{
			static const MeterScale digital = meterScale("digital3");
			return digital;
		}

		void setAttribute(Rml::Element& element, const char* name, const std::string& value)
		{
			if (value.empty())
				element.RemoveAttribute(name);
			else
				element.SetAttribute(name, value);
		}
	}

	TrackMeters::TrackMeters(
		MeterReader& meters, EngineBinding& binding, Rml::Element& root, const StringTable& strings)
		: m_meters(meters), m_binding(binding), m_strings(strings), m_root(root.GetObserverPtr())
	{
		const auto transport = [this](const Json& status)
		{
			m_playing = status.value("playing", false);
			m_recording = status.value("recording", false);
		};
		const auto device = [this](const Json& status)
		{
			const Json& now = status.at("device");
			m_directMonitoring = now.is_object() && now.value("directMonitoring", false);
		};
		m_subscriptions.push_back(
			m_binding.on("transport.changed", [transport](const engine::Event& event) { transport(event.data); }));
		m_subscriptions.push_back(
			m_binding.on("audio.changed", [device](const engine::Event& event) { device(event.data); }));
		m_subscriptions.push_back(m_binding.on("settings.changed",
			[this](const engine::Event& event)
			{
				for (const auto& [key, value] : event.data.at("values").items())
					setting(key, value);
			}));
		m_subscriptions.push_back(m_binding.on("meter.reset",
			[this](const engine::Event& event)
			{
				if (event.data.value("meters", "channels") == "channels")
					for (auto& entry : m_shown)
						entry.second.clipped = false;
			}));
		m_subscriptions.push_back(
			m_binding.on("project.reset", [this](const engine::Event&) { m_shown.clear(); })); // its ids are others
		const auto ask = [this](const char* command, Json parameters, std::function<void(const Json&)> then)
		{
			m_binding.send(command, std::move(parameters),
				[then = std::move(then), alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
				{
					if (!alive.expired() && result.ok())
						then(result.value);
				});
		};
		ask("transport.get", Json::object(), transport);
		ask("audio.get", Json::object(), device);
		for (const char* key : {"audio.autoMonitoring", "meter.fallback", "meter.colorHandles"})
			ask("settings.get", {{"key", key}}, [this, key](const Json& result) { setting(key, result.at("value")); });
	}

	void TrackMeters::setting(const std::string& key, const Json& value)
	{
		if (key == "audio.autoMonitoring")
		{
			m_autoMonitoring = engine::autoMonitoringFromName(value.get<std::string>());
		}
		else if (key == "meter.fallback")
		{
			m_fallback = value.get<double>();
		}
		else if (key == "meter.colorHandles")
		{
			m_handles = meterHandleText(meterHandles(value, "digital3"));
			for (const Strip& strip : m_strips)
				for (int i = 1; strip.element && i < strip.element->GetNumChildren(); ++i)
					setAttribute(*strip.element->GetChild(i), "handles", m_handles);
		}
	}

	void TrackMeters::show(const std::vector<Row>& rows)
	{
		m_strips.clear();
		for (const Row& row : rows)
		{
			const Json& channel = *row.channel;
			Strip strip;
			strip.element = row.element->GetObserverPtr();
			strip.channel = channel.at("id").get<uint64_t>();
			const int channels = channel.at("channels").get<int>();
			strip.bars = channels == 2 ? 2 : 1;
			strip.wide = channels > 2;
			strip.input = channel.at("input").get<uint64_t>();
			if (const Json& single = channel.at("inputChannel"); single.is_number())
				strip.inputChannel = single.get<int>();
			strip.monitor = channel.at("monitor").get<bool>();
			strip.recordEnable = channel.at("recordEnable").get<bool>();
			if (row.element->GetNumChildren() != strip.bars + 1)
			{
				std::string rml = R"(<div class="track-clip" keepselection="" title=")" +
					Rml::StringUtilities::EncodeRml(m_strings.text("trackList.clippingIndicator")) + R"("/>)";
				for (int bar = 0; bar < strip.bars; ++bar)
					rml += "<meter min=\"" + widgets::format(scale().min) + "\" max=\"" + widgets::format(scale().max) +
						"\" value=\"" + meterValue(0.0F) + "\"" +
						(m_handles.empty() ? std::string() : " handles=\"" + m_handles + "\"") + "/>";
				row.element->SetInnerRML(rml);
			}
			m_strips.push_back(std::move(strip));
		}
		// The watch keeps the shell stepping once a frame, so only while there are meters.
		if (m_strips.empty())
		{
			m_watch.reset();
			m_channels.reset();
		}
		else if (!m_watch)
		{
			m_channels = m_meters.show(); // before the watch, so that the reader reads first
			m_watch = m_binding.watch<uint64_t>(
				m_root.get(),
				[this]
				{
					draw(read());
					return m_changes;
				},
				[](uint64_t) {}); // draws the window
		}
	}

	void TrackMeters::resetClips()
	{
		m_binding.send("meter.reset", {{"meters", "channels"}});
	}

	uint64_t TrackMeters::sourceOf(const Strip& strip) const
	{
		if (strip.input == 0)
			return strip.channel;
		const bool monitors =
			engine::Monitoring{strip.monitor, strip.recordEnable, m_autoMonitoring}.active(m_playing, m_recording);
		// The device plays a directly monitored input past the channel.
		const bool input = monitors ? m_directMonitoring : strip.recordEnable;
		return input ? strip.input : strip.channel;
	}

	std::vector<std::string> TrackMeters::read()
	{
		const auto now = std::chrono::steady_clock::now();
		const auto fall = static_cast<float>(
			std::pow(10.0, -m_fallback * std::chrono::duration<double>(now - m_read).count() / 20.0));
		m_read = now;
		m_channels->clear();
		std::vector<std::string> values;
		for (const Strip& strip : m_strips)
		{
			const uint64_t source = sourceOf(strip);
			m_channels->push_back(source); // for the next frame
			const bool input = source != strip.channel;
			const engine::LevelReading* level = m_meters.level(source);
			Shown& shown = m_shown[strip.channel];
			shown.bars.resize(static_cast<size_t>(strip.bars));
			for (int bar = 0; bar < strip.bars; ++bar)
			{
				float peak = 0.0F;
				float clip = 0.0F;
				for (int c = 0; level != nullptr && c < level->channels; ++c)
				{
					// A track records its input's channel with the number of its own, the last one if there is none, or
					// the one it takes. The channel's own meter is as wide as what it plays: a mono track's bar shows
					// the louder side.
					const int wanted = input && strip.inputChannel >= 0 ? strip.inputChannel : bar;
					const bool all = strip.wide || (!input && strip.bars == 1);
					if (!all && c != std::min(wanted, level->channels - 1))
						continue;
					const auto index = static_cast<size_t>(c);
					peak = std::max(peak, level->peak.at(index));
					// The input may have clipped before the track was armed.
					clip = std::max(clip, input ? level->peak.at(index) : level->peakMax.at(index));
				}
				float& height = shown.bars[static_cast<size_t>(bar)];
				height = std::max(peak, height * fall);
				if (height < g_silent)
					height = peak;
				values.push_back(meterValue(height));
				shown.clipped = shown.clipped || clip >= 1.0F;
			}
			values.emplace_back(shown.clipped ? g_clipped : "");
		}
		return values;
	}

	void TrackMeters::draw(const std::vector<std::string>& shown)
	{
		size_t next = 0;
		for (const Strip& strip : m_strips)
		{
			const size_t first = next;
			next += static_cast<size_t>(strip.bars) + 1;
			if (!strip.element || next > shown.size())
				continue;
			for (int bar = 0; bar < strip.bars; ++bar)
			{
				Rml::Element& meter = *strip.element->GetChild(bar + 1);
				const std::string& value = shown[first + static_cast<size_t>(bar)];
				if (meter.GetAttribute<Rml::String>("value", "") == value)
					continue;
				meter.SetAttribute("value", value);
				++m_changes;
			}
			Rml::Element& clip = *strip.element->GetChild(0);
			if (const bool clipped = shown[next - 1] == g_clipped; clip.IsClassSet(g_clipped) != clipped)
			{
				clip.SetClass(g_clipped, clipped);
				++m_changes;
			}
		}
	}
}
