// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/schema.h"
#include "ui/enginebinding.h"
#include "ui/stringtable.h"
#include "ui/widgetutils.h"

#include <functional>
#include <memory>
#include <string>
#include <vector>

// The installed extensions (ARA plugins), which the Extensions menu, the info line's Extension field and the
// inspector's Select Extension share (docs/features/extensions.md, reference manual pp. 703-707).
namespace gnubase::ui
{
	// What the lists give for Make Extension Permanent, which no plugin's id is; No Extension is the empty value.
	inline constexpr const char* g_permanentExtension = "permanent";

	// The plugins that can be an extension, by name as plugins.get has them, read again when the plugins change. Use
	// it on the UI thread; the binding must outlive it.
	class ExtensionChoices
	{
	public:
		// changed runs after each read.
		ExtensionChoices(EngineBinding& binding, std::function<void()> changed);

		struct Installed
		{
			std::string id;
			std::string name;
			std::string format; // as plugins.get has it, "clap" or "vst3"
		};

		// The installed ones that are neither hidden nor on the blocklist.
		const std::vector<Installed>& installed() const { return m_installed; }
		// The options of a list for something with that extension ({plugin, name}, or null for none): No Extension,
		// the installed ones, the extension itself if it is no longer there, and with an extension Make Extension
		// Permanent.
		widgets::Options options(const StringTable& strings, const engine::Json& extension) const;

	private:
		void read();

		EngineBinding& m_binding;
		std::function<void()> m_changed;
		std::vector<Installed> m_installed;
		std::vector<Subscription> m_subscriptions;
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true); // for answers that come after it went
	};

	// The settings of the clip's extension, as project.get has the clip, or null for none.
	engine::Json extensionOf(const engine::Json& clip);
}
