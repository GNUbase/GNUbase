// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/channelformat.h"
#include "engine/document/formatconverter.h"
#include "engine/engine.h"
#include "ui/enginebinding.h"
#include "ui/stringtable.h"

#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/ObserverPtr.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

// The format converter's panel (#188, docs/features/surround.md, reference manual pp. 833-835).
namespace gnubase::ui
{
	// The format converter's panel: resources/ui/formatconverter.rml's root, with the channel's name at its top, the
	// Input and Output sections, which their buttons show and hide and which are hidden until then, and the center
	// section with the input and the output channel configuration, the buttons that solo all front, surround, side or
	// top channels and the LFE channel, the two listens, the levels, the low-pass filter, the Lt/Rt matrix encoding and
	// its phase shift, and Reset Parameters. The app opens it from the place of the panner's miniature, where the
	// channel plays its format converter instead of a panner (p. 835), and calls show with the channel. It keeps the
	// channel and its destination, and fills the controls again when the project was read or changed, or when
	// channel.set answered a change with the channel it returns. Every change goes to channel.set as the channel's
	// converter, one undo step per click. Use it on the UI thread; the binding and the strings must outlive it.
	class FormatConverterPanel final : private Rml::EventListener
	{
	public:
		FormatConverterPanel(
			EngineBinding& binding, const StringTable& strings, ProjectReads& reads, Rml::Element& root);
		~FormatConverterPanel() override;
		FormatConverterPanel(const FormatConverterPanel&) = delete;
		FormatConverterPanel& operator=(const FormatConverterPanel&) = delete;
		FormatConverterPanel(FormatConverterPanel&&) = delete;
		FormatConverterPanel& operator=(FormatConverterPanel&&) = delete;

		// Which channel's converter the panel shows.
		void show(uint64_t channel);
		// A project read, as project.get returned it, and the loads that count its answers and the channels'
		// channel.changed: fills the controls again only when loads changed or show asked for it.
		void update(const engine::Json& project, uint64_t loads);

	private:
		void ProcessEvent(Rml::Event& event) override;
		void takeChannel(const engine::Json& project);
		// The channel as channel.set answered it, which that command returns, or a channel.changed brings it: the
		// panel takes it instead of reading the project again, so that a change and the one after it build on each
		// other.
		void takeChanged(const engine::Json& channel);
		// What a change of the converter never moves, from a project read: the channel's destination, its format and
		// its track's name. Its settings stay what channel.changed, as new as the engine, said.
		void takeDestination(const engine::Json& project);
		void fill();
		// Whether the channel plays the converter, so that the panel has settings to show.
		bool shows() const;
		engine::FormatConverter settings() const;
		// The input's or the output's channels as buttons, one per speaker, when their format changed.
		void buildSpeakers(const char* section, engine::ChannelFormat format);
		void fillSpeakers();
		void changeControl(Rml::Element& control, const Rml::Event& event);
		void clickSpeaker(Rml::Element& button, const Rml::Event& event);
		void toggleSection(const std::string& section);
		void resetSettings();
		// A click's change, one undo step.
		void send(engine::Json converter);
		// A knob's change: the steps of one drag are one undo step.
		void sendLevel(engine::Json converter, int gesture);
		std::string stepKey() const;

		EngineBinding& m_binding;
		const StringTable& m_strings;
		ProjectReads& m_reads;
		std::string m_stepOwner;
		Rml::ObserverPtr<Rml::Element> m_root;
		Subscription m_changed; // channel.changed: the channel's settings, as the engine has them
		Subscription m_reset;   // project.reset: the channel may be gone
		uint64_t m_channel = 0;
		engine::Json m_channelData; // the channel as the last read or change gave it, not the whole project
		std::string m_name;         // the name of the track it plays, which the top shows: a channel has none
		std::optional<engine::ChannelFormat> m_input;
		std::optional<engine::ChannelFormat> m_output;
		std::optional<engine::ChannelFormat> m_builtInput; // the formats the speakers' buttons were built for
		std::optional<engine::ChannelFormat> m_builtOutput;
		std::vector<Rml::Element*> m_inputSpeakers;
		std::vector<Rml::Element*> m_outputSpeakers;
		bool m_stale = true;
		uint64_t m_loads = 0;
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
	};
}
