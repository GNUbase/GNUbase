// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/engine.h"
#include "ui/enginebinding.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

// The names of MIDI controllers (#1870, docs/features/controller-names.md) as the views show them: the user setting
// midi.controllerNames and the MIDI devices' own names (midi.devices), which a view follows through settings.changed.
namespace gnubase::ui
{
	class ControllerNames
	{
	public:
		// changed runs when the names change, so that the view shows them again.
		explicit ControllerNames(EngineBinding& binding, std::function<void()> changed = {});

		// The label of a controller event type's controller with its number, "Vibrato (CC 1)", for the MIDI device by
		// its name (empty for none); empty for types that have no names but controller, registered and assignable.
		// With standard false only a name the user gave counts: lists that show every controller by its number keep the
		// number alone, "CC 1", for those that have none but a standard name.
		std::string label(
			const std::string& type, int number, const std::string& device = "", bool standard = true) const;
		// Its name alone, "Vibrato", empty without one.
		std::string name(const std::string& type, int number, const std::string& device = "") const;

		// The MIDI device that the track's channel names in a project as project.get returns it, empty for none.
		static std::string deviceOf(const engine::Json& project, uint64_t track);

	private:
		void take(const engine::Json& values);

		std::function<void()> m_changed;
		engine::Json m_names = engine::Json::object();   // midi.controllerNames
		engine::Json m_devices = engine::Json::object(); // midi.devices
		bool m_namesKnown = false;
		bool m_devicesKnown = false;
		std::vector<Subscription> m_subscriptions;
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true); // for answers that come after it's gone
	};
}
