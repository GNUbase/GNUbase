// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/engine.h"
#include "ui/enginebinding.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace gnubase::ui
{
	// How auto-scroll keeps the project cursor in view while playing (reference manual p. 316).
	enum class AutoScrollMode : uint8_t
	{
		Page,       // the view turns a page when the cursor leaves it
		Stationary, // the cursor stays in the middle and the timeline moves
	};

	// The user settings of auto-scroll (#2880): the project window's and the key and drum editors'.
	inline constexpr const char* g_autoScrollKey = "ui.autoScroll";
	inline constexpr const char* g_editorAutoScrollKey = "ui.editorAutoScroll";

	// Auto-scroll's state in one of these settings, so that it is the same after GNUbase starts again: reads it when
	// made and follows settings.changed. A change here counts at once and goes to the engine; the engine's news about
	// the setting waits until the changes sent are answered. Use it on the UI thread; the binding must outlive it.
	class AutoScroll
	{
	public:
		// changed runs when the setting changes from elsewhere, also when it is first read.
		AutoScroll(EngineBinding& binding, std::string key, std::function<void()> changed);

		bool on() const { return m_on; }
		AutoScrollMode mode() const { return m_mode; }
		bool suspendWhenEditing() const { return m_suspendWhenEditing; }
		void setOn(bool on);
		void setMode(AutoScrollMode mode);
		void setSuspendWhenEditing(bool suspend);

	private:
		void take(const engine::Json& value);
		void send();

		EngineBinding& m_binding;
		std::string m_key;
		std::function<void()> m_notify;
		bool m_on = false;
		AutoScrollMode m_mode = AutoScrollMode::Page;
		bool m_suspendWhenEditing = false;
		int m_sent = 0;       // settings.set commands not answered yet
		bool m_known = false; // changed here or by settings.changed before settings.get's answer
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true); // for answers that come after it went
		std::optional<Subscription> m_changed;
	};
}
