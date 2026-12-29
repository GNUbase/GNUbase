// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/audio/automation.h"
#include "engine/engine.h"
#include "ui/enginebinding.h"

#include <RmlUi/Core/ObserverPtr.h>

#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace Rml
{
	class Element;
}

namespace gnubase::ui
{
	class MeterReader;
	class StringTable;

	// The track list's level meters (#2891, docs/features/track-list.md): in each row's .track-meter a clip mark
	// (.track-clip, .clipped from 0 dBFS until clicked) over a <meter> per audio channel of a mono or stereo track, and
	// one with the loudest channel for others. They show the channel's meter; while an audio track that is
	// record-enabled doesn't monitor, or the device monitors it directly, what it records from its input instead. Only
	// the rows it is given are read, once a frame through the reader. Use it on the UI thread; the reader, the binding
	// and the string table must outlive it.
	class TrackMeters
	{
	public:
		TrackMeters(MeterReader& meters, EngineBinding& binding, Rml::Element& root, const StringTable& strings);

		// The rows in view: each one's .track-meter and its track's channel, as project.get has it.
		struct Row
		{
			Rml::Element* element = nullptr;
			const engine::Json* channel = nullptr;
		};
		void show(const std::vector<Row>& rows);

		// A click on a clip mark: resets the channels' maxima, as a click on the mixer's clipping indicators does.
		void resetClips();

	private:
		struct Strip
		{
			Rml::ObserverPtr<Rml::Element> element;
			uint64_t channel = 0;
			uint64_t input = 0;
			int inputChannel = -1; // the one channel of the input that it takes, or -1
			int bars = 1;
			bool wide = false; // more channels than bars: the loudest shows
			bool monitor = false;
			bool recordEnable = false;
		};
		// What a channel's meter showed last: its bars fall back from it, and its clip mark stays.
		struct Shown
		{
			std::vector<float> bars;
			bool clipped = false;
		};

		// The channel or bus whose meter a strip shows: its input's while its own channel doesn't let it through.
		uint64_t sourceOf(const Strip& strip) const;
		std::vector<std::string> read();                  // per strip its bars' values and whether it clipped
		void draw(const std::vector<std::string>& shown); // counts m_changes when an element changed
		void setting(const std::string& key, const engine::Json& value);

		MeterReader& m_meters;
		EngineBinding& m_binding;
		const StringTable& m_strings;
		Rml::ObserverPtr<Rml::Element> m_root;
		std::vector<Strip> m_strips;
		std::map<uint64_t, Shown> m_shown; // by channel
		std::chrono::steady_clock::time_point m_read;
		uint64_t m_changes = 0;
		engine::AutoMonitoring m_autoMonitoring = engine::AutoMonitoring::TapeMachine;
		bool m_playing = false;
		bool m_recording = false;
		bool m_directMonitoring = false;
		double m_fallback = 20.0; // meter.fallback, dB per second
		std::string m_handles;    // meter.colorHandles of the meters' scale, as <meter> takes them
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
		std::vector<Subscription> m_subscriptions;
		// While rows show meters: the reader's list of channels, and the watch that reads them, in this order.
		std::shared_ptr<std::vector<uint64_t>> m_channels;
		std::optional<Subscription> m_watch;
	};
}
