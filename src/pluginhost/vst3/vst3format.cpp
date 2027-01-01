// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginhost/vst3/vst3format.h"

#include "plugin/extensions.h"

#include "pluginhost/vst3/hostobjects.h"
#include "pluginhost/vst3/vst3ns.h"
#include "pluginhost/vst3/vst3plugin.h"

#include "pluginterfaces/vst/ivstaudioprocessor.h"
#include "public.sdk/source/vst/hosting/module.h"

#ifdef GNUBASE_PLUGINHOST_ARA
#include <ARA_API/ARAVST3.h>
#endif

#ifdef _WIN32
#include "platform/winutf8.h"

#include <filesystem>
#include <system_error>
#endif

#include <algorithm>
#include <cctype>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::pluginhost
{
	namespace
	{
		// CLAP's feature names for VST3's sub-categories ("Fx|Delay", "Instrument|Synth").
		std::vector<std::string> features(const std::vector<std::string>& subCategories)
		{
			static const std::pair<const char*, const char*> names[] = {{"Fx", "audio-effect"},
				{"Instrument", "instrument"}, {"Analyzer", "analyzer"}, {"Synth", "synthesizer"},
				{"Sampler", "sampler"}, {"Drum", "drum"}, {"EQ", "equalizer"}, {"Dynamics", "compressor"},
				{"Pitch Shift", "pitch-shifter"}, {"Tools", "utility"}, {"Spatial", "surround"}};
			std::vector<std::string> result;
			for (const std::string& category : subCategories)
			{
				std::string feature;
				for (const auto& [vst3Name, name] : names)
				{
					if (category == vst3Name)
						feature = name;
				}
				if (feature.empty())
				{
					for (const char c : category)
						feature += c == ' ' ? '-' : static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
				}
				if (!feature.empty() && std::find(result.begin(), result.end(), feature) == result.end())
					result.push_back(feature);
			}
			const bool typed = std::find(result.begin(), result.end(), "instrument") != result.end() ||
				std::find(result.begin(), result.end(), "audio-effect") != result.end();
			if (!typed)
				result.insert(result.begin(), "audio-effect");
			return result;
		}

		class Vst3Factory final : public plugin::Factory
		{
		public:
			explicit Vst3Factory(VST3::Hosting::Module::Ptr module) : m_module(std::move(module))
			{
				const VST3::Hosting::PluginFactory& factory = m_module->getFactory();
				factory.setHostContext(static_cast<vst::Vst::IHostApplication*>(&m_application));
				const std::string factoryVendor = factory.info().vendor();
				const VST3::Hosting::PluginFactory::ClassInfos classes = factory.classInfos();
				for (const VST3::Hosting::ClassInfo& info : classes)
				{
					if (info.category() != kVstAudioEffectClass)
						continue;
					plugin::Descriptor descriptor;
					descriptor.formatId = vst3::classIdText(info.ID());
					descriptor.id = "vst3:" + descriptor.formatId;
					descriptor.format = "vst3";
					descriptor.name = info.name();
					descriptor.vendor = info.vendor().empty() ? factoryVendor : info.vendor();
					descriptor.version = info.version();
					descriptor.features = features(info.subCategories());
#ifdef GNUBASE_PLUGINHOST_ARA
					// A plugin with ARA has a second class of the same name for it.
					if (std::any_of(classes.begin(), classes.end(), [&info](const VST3::Hosting::ClassInfo& other)
							{ return other.category() == kARAMainFactoryClass && other.name() == info.name(); }))
						descriptor.features.emplace_back(plugin::g_randomAccessFeature);
#endif
					m_descriptors.push_back(std::move(descriptor));
					m_classIds.push_back(info.ID());
				}
			}

			size_t count() const override { return m_descriptors.size(); }
			const plugin::Descriptor& descriptor(size_t index) const override { return m_descriptors.at(index); }

			std::unique_ptr<plugin::Plugin> create(std::string_view id, plugin::Host& host) override
			{
				for (size_t i = 0; i < m_descriptors.size(); ++i)
				{
					// "vst3:" and the class id, whose hex digits other programs may write in lower case.
					const std::string_view wanted = id;
					const std::string& have = m_descriptors[i].id;
					if (wanted.size() == have.size() && wanted.substr(0, 5) == have.substr(0, 5) &&
						vst3::sameClassId(wanted.substr(5), std::string_view(have).substr(5)))
						return std::make_unique<vst3::Vst3Plugin>(
							m_module, m_application, m_classIds[i], m_descriptors[i], host);
				}
				return nullptr;
			}

		private:
			// The factory holds the host application as its context until the module exits, when m_module goes: so
			// it is destroyed after the module.
			vst3::HostApplication m_application;
			VST3::Hosting::Module::Ptr m_module;
			std::vector<plugin::Descriptor> m_descriptors;
			std::vector<VST3::UID> m_classIds;
		};

		// Whether the name ends with the suffix, ASCII letters in any case.
		bool endsWith(const std::string_view name, const std::string_view suffix)
		{
			return name.size() >= suffix.size() &&
				std::equal(suffix.rbegin(), suffix.rend(), name.rbegin(),
					[](char a, char b)
					{
						return std::tolower(static_cast<unsigned char>(a)) ==
							std::tolower(static_cast<unsigned char>(b));
					});
		}

#ifdef _WIN32
		// A bundle's folders with a binary this process may load (Contents/<folder>/<bundle's name>), in the order the
		// SDK's loader tries them.
#if SMTG_PLATFORM_64 && SMTG_CPU_ARM_64EC
		constexpr const char* g_architectureFolders[] = {"arm64ec-win", "arm64x-win", "x86_64-win"};
#elif SMTG_PLATFORM_64 && SMTG_OS_WINDOWS_ARM
		constexpr const char* g_architectureFolders[] = {"arm64-win"};
#elif SMTG_PLATFORM_64
		constexpr const char* g_architectureFolders[] = {"x86_64-win"};
#elif SMTG_OS_WINDOWS_ARM
		constexpr const char* g_architectureFolders[] = {"arm-win"};
#else
		constexpr const char* g_architectureFolders[] = {"x86-win"};
#endif

		// The SDK's loader reads the path of a single file as UTF-8, but that of a bundle in the ANSI code page. So it
		// gets the path of the bundle's binary, which it loads in the same way. Its module then has the binary's path
		// and counts as no bundle; nothing here asks it for either. A folder in the binary's place never reaches the
		// loader, which would take it for a bundle.
		VST3::Hosting::Module::Ptr loadModule(const std::string& path, std::string& error)
		{
			const std::filesystem::path bundle = std::filesystem::u8path(path);
			std::error_code ignored;
			if (!std::filesystem::is_directory(bundle, ignored))
			{
				VST3::Hosting::Module::Ptr module = VST3::Hosting::Module::create(path, error);
				if (!module)
					error = moduleErrorToUtf8(error, path, CP_ACP);
				return module;
			}
			for (const char* folder : g_architectureFolders)
			{
				const std::filesystem::path file = bundle / "Contents" / folder / bundle.filename();
				const std::string binary = file.u8string();
				if (std::filesystem::is_directory(file, ignored))
				{
					if (error.empty())
						error = "the bundle's binary is a folder: " + binary;
					continue;
				}
				std::string binaryError;
				if (VST3::Hosting::Module::Ptr module = VST3::Hosting::Module::create(binary, binaryError))
					return module;
				// Like the SDK's loader: only a binary that Windows can't load leads to the next folder, and if none
				// loads, the error is the first folder's.
				const bool loaded = binaryError.rfind("LoadLibraryW failed", 0) != 0;
				if (loaded || error.empty())
					error = moduleErrorToUtf8(binaryError, binary, CP_ACP);
				if (loaded)
					break;
			}
			return nullptr;
		}
#else
		VST3::Hosting::Module::Ptr loadModule(const std::string& path, std::string& error)
		{
			return VST3::Hosting::Module::create(path, error);
		}
#endif

		class Vst3Format final : public Format
		{
		public:
			std::string_view name() const override { return "vst3"; }

			bool handles(std::string_view path) const override { return endsWith(path, ".vst3"); }

			std::unique_ptr<plugin::Factory> load(const std::string& path) override
			{
				std::string error;
				VST3::Hosting::Module::Ptr module = loadModule(path, error);
				if (!module)
					throw std::runtime_error("cannot load the VST3 module " + path + ": " + error);
				return std::make_unique<Vst3Factory>(std::move(module));
			}
		};
	}

	std::unique_ptr<Format> makeVst3Format()
	{
		return std::make_unique<Vst3Format>();
	}

#ifdef _WIN32
	std::string moduleErrorToUtf8(const std::string& error, const std::string& path, const unsigned codePage)
	{
		const size_t found = error.find(path);
		const size_t message = found == std::string::npos ? 0 : found + path.size();
		return error.substr(0, message) + utf8(wide(error.substr(message), codePage).c_str());
	}
#endif
}
