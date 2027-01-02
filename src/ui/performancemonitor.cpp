// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/performancemonitor.h"

#include "ui/canvas.h"
#include "ui/stringtable.h"
#include "ui/widgetutils.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <utility>

namespace gnubase::ui
{
	namespace
	{
		// The graph follows the engine ten times a second, the numbers twice, so that they can be read.
		constexpr int64_t g_graphMilliseconds = 100;
		constexpr int64_t g_numbersEvery = 5;
		// The loads the top of the graph can stand for: the lowest that has room for the highest peak in view.
		constexpr std::array<double, 5> g_scales{0.25, 0.5, 1.0, 2.0, 4.0};
		// Higher than the graph ever gets, which clips it.
		constexpr float g_dropoutHeight = 4000.0F;
	}

	PerformanceMonitor::PerformanceMonitor(
		EngineBinding& binding, const StringTable& strings, Rml::ElementDocument& document)
		: m_binding(binding), m_strings(strings), m_document(document.GetObserverPtr())
	{
		m_load = dynamic_cast<Curve*>(document.GetElementById("performance-graph-load"));
		m_peak = dynamic_cast<Curve*>(document.GetElementById("performance-graph-peak"));
		m_ahead = dynamic_cast<Curve*>(document.GetElementById("performance-graph-ahead"));
		m_dropouts = dynamic_cast<EventLanes*>(document.GetElementById("performance-graph-dropouts"));
		m_pluginList = document.GetElementById("performance-plugins");
		m_scaleText = text("performance-scale");
		m_loadText = text("performance-load");
		m_averageText = text("performance-average");
		m_peakText = text("performance-peak");
		m_overloadsText = text("performance-overloads");
		m_aheadText = text("performance-ahead");
		m_diskText = text("performance-disk");
		m_blockSizeText = text("performance-block-size");
		m_sampleRateText = text("performance-sample-rate");
		m_deadlineText = text("performance-deadline");
		m_jitterText = text("performance-jitter");
		m_maxJitterText = text("performance-max-jitter");
		m_inputLatencyText = text("performance-input-latency");
		m_outputLatencyText = text("performance-output-latency");
		m_timingSourceText = text("performance-timing-source");
		// No line where there is no measurement: before the first slice and after the last one.
		for (Curve* curve : {m_load, m_peak, m_ahead})
			if (curve != nullptr)
				curve->setVirginTerritory(true);

		m_subscriptions.push_back(m_binding.on("audio.changed", [this](const engine::Event&) { askDevice(); }));
		m_subscriptions.push_back(m_binding.on("audio.performanceReset", [this](const engine::Event&) { ask(true); }));
		m_watch = m_binding.watch<int64_t>(
			nullptr,
			[]
			{
				const auto now = std::chrono::steady_clock::now().time_since_epoch();
				return std::chrono::duration_cast<std::chrono::milliseconds>(now).count() / g_graphMilliseconds;
			},
			[this, last = std::optional<int64_t>()](int64_t tick) mutable
			{
				const int64_t numbers = tick / g_numbersEvery;
				if (ask(last != numbers))
					last = numbers;
			});
		drawGraph();
		askDevice();
	}

	PerformanceMonitor::~PerformanceMonitor()
	{
		*m_alive = false;
	}

	bool PerformanceMonitor::ask(bool numbers)
	{
		if (m_asked > 0)
			return false; // a busy engine gets no more to do
		query("audio.performanceHistory", engine::Json{{"since", m_next}}, &PerformanceMonitor::showHistory);
		if (!numbers)
			return true;
		query("audio.performance", engine::Json::object(), &PerformanceMonitor::showMeasurement);
		query("plugin.performance", engine::Json::object(), &PerformanceMonitor::showPlugins);
		return true;
	}

	void PerformanceMonitor::askDevice()
	{
		query("audio.get", engine::Json::object(), &PerformanceMonitor::showDevice);
	}

	void PerformanceMonitor::query(
		const char* command, engine::Json parameters, bool (PerformanceMonitor::*apply)(const engine::Json&))
	{
		++m_asked;
		m_binding.sendQuietly(command, std::move(parameters),
			[this, apply, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !m_document)
					return;
				--m_asked;
				if (!result.ok() || !(this->*apply)(result.value))
					return;
				if (Rml::Context* context = m_document->GetContext())
					context->RequestNextUpdate(0);
			});
	}

	bool PerformanceMonitor::showHistory(const engine::Json& history)
	{
		m_next = history.at("next").get<uint64_t>();
		const engine::Json& slices = history.at("slices");
		if (slices.empty())
			return false;
		for (const engine::Json& slice : slices)
		{
			const auto seconds = slice.at("seconds").get<double>();
			m_slices.push_back({m_end, seconds, slice.at("load").get<double>(), slice.at("peak").get<double>(),
				slice.at("prefetchLoad").get<double>(),
				slice.at("overloads").get<uint64_t>() + slice.at("prefetchDropouts").get<uint64_t>() > 0});
			m_end += seconds;
		}
		while (m_slices.front().start + m_slices.front().seconds < m_end - g_graphSeconds)
			m_slices.pop_front();
		drawGraph();
		return true;
	}

	void PerformanceMonitor::drawGraph()
	{
		double highest = 0.0;
		for (const Slice& slice : m_slices)
			highest = std::max({highest, slice.peak, slice.ahead});
		const auto tooSmall = static_cast<size_t>(
			std::count_if(g_scales.begin(), g_scales.end(), [highest](double scale) { return scale < highest; }));
		m_scale = g_scales.at(std::min(tooSmall, g_scales.size() - 1));
		show(m_scaleText, percent(m_scale, 0));

		std::vector<CurvePoint> load;
		std::vector<CurvePoint> peak;
		std::vector<CurvePoint> ahead;
		std::vector<TimeSpan> dropouts;
		load.reserve(m_slices.size());
		peak.reserve(m_slices.size());
		ahead.reserve(m_slices.size());
		for (const Slice& slice : m_slices)
		{
			const double position = slice.start + slice.seconds;
			load.push_back({position, slice.load / m_scale});
			peak.push_back({position, slice.peak / m_scale});
			ahead.push_back({position, slice.ahead / m_scale});
			if (slice.dropout)
				dropouts.push_back({slice.start, slice.seconds});
		}
		for (Rml::Element* element : {static_cast<Rml::Element*>(m_load), static_cast<Rml::Element*>(m_peak),
				 static_cast<Rml::Element*>(m_ahead), static_cast<Rml::Element*>(m_dropouts)})
			if (element != nullptr)
			{
				element->SetAttribute("start", m_end - g_graphSeconds);
				element->SetAttribute("end", m_end);
			}
		if (m_load != nullptr)
			m_load->setPoints(std::move(load));
		if (m_peak != nullptr)
			m_peak->setPoints(std::move(peak));
		if (m_ahead != nullptr)
			m_ahead->setPoints(std::move(ahead));
		if (m_dropouts != nullptr)
			m_dropouts->setLanes({{g_dropoutHeight, std::move(dropouts)}});
	}

	bool PerformanceMonitor::showMeasurement(const engine::Json& performance)
	{
		bool changed = show(m_loadText, percent(performance.at("load").get<double>()));
		changed |= show(m_averageText, percent(performance.at("average").get<double>()));
		changed |= show(m_peakText, percent(performance.at("peak").get<double>()));
		changed |= show(m_jitterText, milliseconds(performance.at("jitter").get<double>()));
		changed |= show(m_maxJitterText, milliseconds(performance.at("maxJitter").get<double>()));
		// Without anticipative processing there are no threads that a load could be of.
		changed |= show(m_aheadText,
			performance.at("prefetchThreads").empty() ? m_strings.text("performanceMonitor.none")
													  : percent(performance.at("prefetchLoad").get<double>()));
		changed |= show(m_diskText, percent(performance.at("diskLoad").get<double>()));
		const auto overloads = performance.at("overloads").get<uint64_t>();
		changed |= show(m_overloadsText, std::to_string(overloads));
		// The indicators light until a reset (the themes color them).
		const auto light = [&changed](const Text& indicator, bool on)
		{
			if (indicator.element == nullptr || indicator.element->IsClassSet("overload") == on)
				return;
			indicator.element->SetClass("overload", on);
			changed = true;
		};
		light(m_overloadsText, overloads > 0);
		light(m_aheadText, performance.at("prefetchDropouts").get<uint64_t>() > 0);
		light(m_diskText, performance.at("diskDropouts").get<uint64_t>() > 0);
		return changed;
	}

	bool PerformanceMonitor::showDevice(const engine::Json& audio)
	{
		const engine::Json& device = audio.at("device");
		if (device.is_null())
		{
			const std::string none = m_strings.text("performanceMonitor.none");
			bool changed = false;
			for (Text* value : {&m_blockSizeText, &m_sampleRateText, &m_deadlineText, &m_inputLatencyText,
					 &m_outputLatencyText, &m_timingSourceText})
				changed |= show(*value, none);
			return changed;
		}
		const auto sampleRate = device.at("sampleRate").get<double>();
		const auto blockSize = device.at("blockSize").get<uint32_t>();
		const auto latency = [&](const char* name)
		{
			const auto frames = device.at(name).get<int64_t>();
			return m_strings.text("performanceMonitor.latency",
				{{"samples", std::to_string(frames)},
					{"time", milliseconds(static_cast<double>(frames) / sampleRate)}});
		};
		bool changed = show(
			m_blockSizeText, m_strings.text("performanceMonitor.samples", {{"samples", std::to_string(blockSize)}}));
		changed |= show(m_sampleRateText,
			m_strings.text("performanceMonitor.hertz", {{"rate", widgets::format(static_cast<float>(sampleRate), 0)}}));
		changed |= show(m_deadlineText, milliseconds(blockSize / sampleRate));
		changed |= show(m_inputLatencyText, latency("inputLatency"));
		changed |= show(m_outputLatencyText, latency("outputLatency"));
		// The clock that the device follows; most have none to choose, so the device itself is the source.
		const engine::Json& clock = device.at("clockSource");
		changed |= show(m_timingSourceText, (clock.is_string() ? clock : device.at("name")).get<std::string>());
		return changed;
	}

	bool PerformanceMonitor::showPlugins(const engine::Json& performance)
	{
		if (m_pluginList == nullptr)
			return false;
		auto plugins = performance.at("plugins").get<std::vector<engine::Json>>();
		// The most expensive first, compared as they are shown, so that rows don't change places for nothing.
		const auto shownLoad = [](const engine::Json& plugin)
		{ return std::round(plugin.at("load").get<double>() * 1e3); };
		std::stable_sort(plugins.begin(), plugins.end(),
			[&](const engine::Json& a, const engine::Json& b) { return shownLoad(a) > shownLoad(b); });
		bool changed = false;
		if (plugins.size() != m_plugins.size())
		{
			std::string rows;
			for (size_t i = 0; i < plugins.size(); ++i)
				rows += "<div class=\"performance-plugin\"><span class=\"name\" data-i18n-user=\"\"/>"
						"<span class=\"track\" data-i18n-user=\"\"/><span class=\"load\"/><span class=\"peak\"/></div>";
			m_pluginList->SetInnerRML(rows);
			m_plugins.clear();
			for (int i = 0; i < m_pluginList->GetNumChildren(); ++i)
			{
				const Rml::Element* row = m_pluginList->GetChild(i);
				m_plugins.push_back({{row->GetChild(0), std::nullopt}, {row->GetChild(1), std::nullopt},
					{row->GetChild(2), std::nullopt}, {row->GetChild(3), std::nullopt}});
			}
			if (Rml::Element* none = m_document->GetElementById("performance-no-plugins"))
				none->SetClass("hidden", !plugins.empty());
			changed = true;
		}
		for (size_t i = 0; i < m_plugins.size(); ++i)
		{
			const engine::Json& plugin = plugins[i];
			PluginRow& row = m_plugins[i];
			changed |= show(row.name, plugin.at("name").get<std::string>());
			changed |= show(row.track, plugin.at("trackName").get<std::string>());
			changed |= show(row.load, percent(plugin.at("load").get<double>()));
			changed |= show(row.peak, percent(plugin.at("peak").get<double>()));
		}
		return changed;
	}

	PerformanceMonitor::Text PerformanceMonitor::text(const char* id) const
	{
		return {m_document->GetElementById(id), std::nullopt};
	}

	bool PerformanceMonitor::show(Text& text, const std::string& value)
	{
		if (text.element == nullptr || text.shown == value)
			return false;
		text.shown = value;
		widgets::showText(*text.element, value);
		return true;
	}

	std::string PerformanceMonitor::percent(double share, int decimals) const
	{
		return m_strings.text(
			"performanceMonitor.percent", {{"value", widgets::format(static_cast<float>(share * 100.0), decimals)}});
	}

	std::string PerformanceMonitor::milliseconds(double seconds) const
	{
		return m_strings.text(
			"performanceMonitor.milliseconds", {{"value", widgets::format(static_cast<float>(seconds * 1e3), 2)}});
	}
}
