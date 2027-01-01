// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginhost/fst/fstformat.h"

#include "platform/log.h"
#include "pluginhost/fst/fstplugin.h"
#include "pluginhost/library.h"

#include <charconv>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

namespace gnubase::pluginhost
{
	namespace
	{
		constexpr std::string_view g_idPrefix = "fst:";
#ifdef _WIN32
		constexpr std::string_view g_extension = ".dll";
#elif defined(__APPLE__)
		constexpr std::string_view g_extension = ".vst";
#else
		constexpr std::string_view g_extension = ".so";
#endif

		// The host of an instance that only describes its plugin: nothing it asks for can be done.
		class DescribingHost final : public plugin::Host
		{
		public:
			void requestRestart() override {}
			void requestProcess() override {}
			void requestCallback() override {}
			void* extension(std::string_view /*id*/) override { return nullptr; }
		};

		class FstFactory final : public plugin::Factory
		{
		public:
			explicit FstFactory(std::shared_ptr<const fst::Module> module) : m_module(std::move(module)) {}

			// Only an instance can describe an FST plugin, so the list is made when somebody asks for it: the scan.
			size_t count() const override { return descriptors().size(); }
			const plugin::Descriptor& descriptor(size_t index) const override { return descriptors().at(index); }

			std::unique_ptr<plugin::Plugin> create(std::string_view id, plugin::Host& host) override
			{
				if (m_module->entry == nullptr || id.substr(0, g_idPrefix.size()) != g_idPrefix)
					return nullptr;
				const std::string_view number = id.substr(g_idPrefix.size());
				uint32_t parsed = 0; // the plugins' interface has it signed, their ids as text don't
				const auto [end, error] = std::from_chars(number.data(), number.data() + number.size(), parsed);
				if (error != std::errc() || end != number.data() + number.size())
					return nullptr;
				const auto uniqueId = static_cast<int32_t>(parsed);
				auto plugin = std::make_unique<fst::FstPlugin>(m_module, uniqueId, host);
				if (!plugin->created() || plugin->uniqueId() != uniqueId)
					return nullptr;
				return plugin;
			}

		private:
			const std::vector<plugin::Descriptor>& descriptors() const
			{
				if (!m_descriptors)
					m_descriptors = list();
				return *m_descriptors;
			}

			std::vector<plugin::Descriptor> list() const
			{
				std::vector<plugin::Descriptor> result;
				if (m_module->entry == nullptr)
					return result;
				DescribingHost host;
				fst::FstPlugin plugin(m_module, 0, host);
				if (!plugin.created() || !plugin.init())
					throw std::runtime_error("the FST plugin failed to initialize: " + m_module->path);
				if (!plugin.isShell())
				{
					result.push_back(plugin.descriptor());
					return result;
				}
				for (const int32_t uniqueId : plugin.shellPlugins())
				{
					fst::FstPlugin member(m_module, uniqueId, host);
					if (member.created() && member.uniqueId() == uniqueId && member.init())
						result.push_back(member.descriptor());
					else
						logging::warning(
							"The plugin fst:{} of a shell failed to initialize", static_cast<uint32_t>(uniqueId));
				}
				return result;
			}

			std::shared_ptr<const fst::Module> m_module;
			mutable std::optional<std::vector<plugin::Descriptor>> m_descriptors;
		};

		class FstFormat final : public Format
		{
		public:
			std::string_view name() const override { return g_idPrefix.substr(0, g_idPrefix.size() - 1); }

			bool handles(std::string_view path) const override { return hasExtension(path, g_extension); }

			std::unique_ptr<plugin::Factory> load(const std::string& path) override
			{
				std::shared_ptr<void> library = loadLibrary(path, "FST");
				const auto entry =
					reinterpret_cast<fst::EntryPoint>(librarySymbol(library.get(), fst::g_entryPointName));
				return std::make_unique<FstFactory>(
					std::make_shared<const fst::Module>(fst::Module{std::move(library), entry, path}));
			}
		};
	}

	std::unique_ptr<Format> makeFstFormat()
	{
		return std::make_unique<FstFormat>();
	}

	std::unique_ptr<plugin::Factory> makeFstFactory(fst::EntryPoint entry, const std::string& path)
	{
		return std::make_unique<FstFactory>(std::make_shared<const fst::Module>(fst::Module{nullptr, entry, path}));
	}
}
