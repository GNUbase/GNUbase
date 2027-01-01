// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginhost/formats.h"

#include "platform/text.h"
#include "pluginhost/clap/clapformat.h"
#include "pluginhost/fst/fstformat.h"
#include "pluginhost/vst3/vst3format.h"
#ifdef __APPLE__
#include "pluginhost/au/auformat.h"
#endif
#ifdef __linux__
#include "pluginhost/lv2/lv2format.h"
#endif

#include <stdexcept>

namespace gnubase::pluginhost
{
	namespace
	{
		// What a plugin gets as its host while the scan creates and initializes it: nothing it asks for can be done.
		class ScanHost final : public plugin::Host
		{
		public:
			void requestRestart() override {}
			void requestProcess() override {}
			void requestCallback() override {}
			void* extension(std::string_view /*id*/) override { return nullptr; }
		};

		// The plugin's own id for one from the engine, which has it as Reader::text read it: that differs if the
		// plugin's isn't valid UTF-8 or is too long.
		std::string ownId(const plugin::Factory& factory, const std::string& id)
		{
			using plugin::remote::g_maxText;
			// Any other id is the plugin's own. Without this check an FST file would be loaded for its descriptors.
			if (id.find(text::g_replacementCharacter) == std::string::npos && id.size() + 4 <= g_maxText)
				return id;
			for (size_t i = 0; i < factory.count(); ++i)
				if (const std::string& own = factory.descriptor(i).id; text::validUtf8(own, g_maxText) == id)
					return own;
			return id;
		}
	}

	void Formats::add(std::unique_ptr<Format> format)
	{
		m_formats.push_back(std::move(format));
	}

	std::unique_ptr<plugin::Plugin> Formats::create(const std::string& id, const std::string& path, plugin::Host& host)
	{
		const std::string_view name = std::string_view(id).substr(0, id.find(':'));
		Format* format = nullptr;
		for (const std::unique_ptr<Format>& candidate : m_formats)
		{
			if (candidate->name() == name)
				format = candidate.get();
		}
		if (format == nullptr || name.size() == id.size())
			throw std::runtime_error("no plugin format for " + id);

		std::unique_ptr<plugin::Factory>& factory = m_factories[{std::string(name), path}];
		if (!factory)
			factory = format->load(path);
		std::unique_ptr<plugin::Plugin> plugin = factory ? factory->create(ownId(*factory, id), host) : nullptr;
		if (!plugin)
			throw std::runtime_error("no plugin " + id + (path.empty() ? std::string() : " in " + path));
		return plugin;
	}

	plugin::remote::ScanResult Formats::scan(const std::string& path)
	{
		Format* format = nullptr;
		for (const std::unique_ptr<Format>& candidate : m_formats)
			if (candidate->handles(path))
			{
				format = candidate.get();
				break;
			}
		if (format == nullptr)
			throw std::runtime_error("no plugin format handles " + path);

		std::unique_ptr<plugin::Factory> factory = format->load(path);
		if (!factory)
			throw std::runtime_error("no plugin factory in " + path);
		plugin::remote::ScanResult result;
		result.format = std::string(format->name());
		ScanHost host;
		for (size_t i = 0; i < factory->count(); ++i)
		{
			const plugin::Descriptor& descriptor = factory->descriptor(i);
			std::unique_ptr<plugin::Plugin> plugin = factory->create(descriptor.id, host);
			if (!plugin || !plugin->init())
				throw std::runtime_error("the plugin " + descriptor.id + " in " + path + " failed to initialize");
			result.plugins.push_back(plugin->descriptor()); // which now says what only an instance knows
		}
		return result;
	}

	Formats builtinFormats()
	{
		// Tests add a test format of their own (tests/pluginhost).
		Formats formats;
		formats.add(makeClapFormat());
		formats.add(makeVst3Format());
		formats.add(makeFstFormat());
#ifdef __linux__
		formats.add(makeLv2Format());
#endif
#ifdef __APPLE__
		formats.add(makeAuFormat());
#endif
		return formats;
	}
}
