// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ui/enginebinding.h"

#include <RmlUi/Core/ObserverPtr.h>

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <vector>

// The audio performance monitor (#3335, reference manual pp. 1589-1592): Studio > Audio Performance Monitor opens it.
// It shows the processing load over time as a scrolling graph with the dropouts, the numbers of the measurement
// (audio.performance), the audio device's block size, latencies and timing source (audio.get), and the load of each
// plugin (plugin.performance). docs/features/performance.md describes the feature.

namespace Rml
{
	class Element;
	class ElementDocument;
}

namespace gnubase::ui
{
	class Curve;
	class EventLanes;
	class StringTable;

	class PerformanceMonitor final
	{
	public:
		// How much of the past the graph shows, in seconds of processing.
		static constexpr double g_graphSeconds = 30.0;

		PerformanceMonitor(EngineBinding& binding, const StringTable& strings, Rml::ElementDocument& document);
		~PerformanceMonitor();
		PerformanceMonitor(const PerformanceMonitor&) = delete;
		PerformanceMonitor& operator=(const PerformanceMonitor&) = delete;
		PerformanceMonitor(PerformanceMonitor&&) = delete;
		PerformanceMonitor& operator=(PerformanceMonitor&&) = delete;

		// The load at the top of the graph: 1 is the block's duration.
		double scale() const { return m_scale; }

	private:
		// An element's text, which is laid out only when it changes.
		struct Text
		{
			Rml::Element* element = nullptr;
			std::optional<std::string> shown;
		};

		// A stretch of the graph, as audio.performanceHistory returns them.
		struct Slice
		{
			double start = 0.0; // in seconds of processing since the first slice the monitor got
			double seconds = 0.0;
			double load = 0.0;
			double peak = 0.0;
			double ahead = 0.0; // the load of what is processed ahead of the device
			bool dropout = false;
		};

		struct PluginRow
		{
			Text name;
			Text track;
			Text load;
			Text peak;
		};

		// Asks for the slices that came since the last time, and with numbers also for the measurement and the
		// plugins, unless the last answers are still out. Returns whether it asked.
		bool ask(bool numbers);
		void askDevice();
		// Sends a query whose result apply shows; apply returns whether something changed, which draws the window.
		void query(
			const char* command, engine::Json parameters, bool (PerformanceMonitor::*apply)(const engine::Json&));
		bool showHistory(const engine::Json& history);
		bool showMeasurement(const engine::Json& performance);
		bool showPlugins(const engine::Json& performance);
		bool showDevice(const engine::Json& audio);
		void drawGraph();

		Text text(const char* id) const;
		static bool show(Text& text, const std::string& value);
		// A share as a percentage, and seconds as milliseconds.
		std::string percent(double share, int decimals = 1) const;
		std::string milliseconds(double seconds) const;

		EngineBinding& m_binding;
		const StringTable& m_strings;
		Rml::ObserverPtr<Rml::Element> m_document; // answers may come after its window closed
		Curve* m_load = nullptr;
		Curve* m_peak = nullptr;
		Curve* m_ahead = nullptr;
		EventLanes* m_dropouts = nullptr;
		Rml::Element* m_pluginList = nullptr;
		std::vector<PluginRow> m_plugins;
		Text m_scaleText;
		Text m_loadText;
		Text m_averageText;
		Text m_peakText;
		Text m_overloadsText;
		Text m_aheadText;
		Text m_diskText;
		Text m_blockSizeText;
		Text m_sampleRateText;
		Text m_deadlineText;
		Text m_jitterText;
		Text m_maxJitterText;
		Text m_inputLatencyText;
		Text m_outputLatencyText;
		Text m_timingSourceText;

		std::deque<Slice> m_slices; // those the graph shows, the oldest first
		double m_end = 0.0;         // where the newest ends
		uint64_t m_next = 0;        // audio.performanceHistory's next
		double m_scale = 1.0;
		size_t m_asked = 0; // queries of ask that aren't answered yet
		std::vector<Subscription> m_subscriptions;
		std::optional<Subscription> m_watch;                          // the clock
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true); // callbacks check it: the window may close first
	};
}
