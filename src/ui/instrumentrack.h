// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ui/enginebinding.h"

#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/ObserverPtr.h>

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace gnubase::ui
{
	// The right zone's track instruments and standalone returns (#118), also shown in a separate window.
	// Reads and writes only through the engine API. The binding and shared project reads must outlive the rack.
	class InstrumentRack final : private Rml::EventListener
	{
	public:
		InstrumentRack(EngineBinding& binding, ProjectReads& reads, Rml::Element& element,
			std::function<void()> addTrack, std::function<void()> addRack,
			std::function<void(uint64_t)> editInstrument);
		~InstrumentRack() override;
		InstrumentRack(const InstrumentRack&) = delete;
		InstrumentRack& operator=(const InstrumentRack&) = delete;
		InstrumentRack(InstrumentRack&&) = delete;
		InstrumentRack& operator=(InstrumentRack&&) = delete;

	private:
		void ProcessEvent(Rml::Event& event) override;
		void processors();
		void request();
		void read(const engine::Json& project);
		void show();
		void message(const std::string& text);

		EngineBinding& m_binding;
		ProjectReads& m_reads;
		std::function<void()> m_addTrack;
		std::function<void()> m_addRack;
		std::function<void(uint64_t)> m_editInstrument;
		Rml::ObserverPtr<Rml::Element> m_view;
		Rml::ObserverPtr<Rml::Element> m_menu;
		engine::Json m_project = engine::Json::object();
		engine::Json m_entries = engine::Json::array();
		std::map<std::string, std::string> m_names;       // processor id to display name, from processor.list
		std::map<std::string, std::string> m_instruments; // offered instruments for the selector
		std::string m_shown;
		bool m_showing = false;
		ChannelSteps m_channelSteps; // only an instrument replacement changes the rack on a channel-only step
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
		std::vector<Subscription> m_changed;
	};
}
