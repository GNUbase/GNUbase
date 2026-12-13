// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginhost/clap/clapformat.h"

#include "pluginhost/clap/clapplugin.h"

#include <clap/clap.h>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace gnubase::pluginhost
{
	namespace
	{
		// The shared library of a plugin file: the file itself, or on macOS the bundle's executable, named as the
		// bundle.
		std::filesystem::path binaryOf(const std::string& path)
		{
			std::filesystem::path file = std::filesystem::u8path(path);
#ifdef __APPLE__
			std::error_code error;
			if (std::filesystem::is_directory(file, error))
				return file / "Contents" / "MacOS" / file.stem();
#endif
			return file;
		}

		// Loads the library and finds clap_entry. The returned pointer unloads the library when its last copy goes.
		std::shared_ptr<void> openLibrary(const std::string& path, const clap_plugin_entry_t*& entry)
		{
			const std::filesystem::path binary = binaryOf(path);
#ifdef _WIN32
			HMODULE handle = LoadLibraryW(binary.c_str());
			if (handle == nullptr)
				throw std::runtime_error(
					"cannot load the CLAP plugin " + path + ": error " + std::to_string(GetLastError()));
			std::shared_ptr<void> library(handle, [](void* h) { FreeLibrary(static_cast<HMODULE>(h)); });
			entry = reinterpret_cast<const clap_plugin_entry_t*>(GetProcAddress(handle, "clap_entry"));
#else
			void* handle = dlopen(binary.c_str(), RTLD_NOW | RTLD_LOCAL);
			if (handle == nullptr)
			{
				const char* error = dlerror();
				throw std::runtime_error(
					"cannot load the CLAP plugin " + path + ": " + (error != nullptr ? error : "unknown error"));
			}
			std::shared_ptr<void> library(handle, [](void* h) { dlclose(h); });
			entry = static_cast<const clap_plugin_entry_t*>(dlsym(handle, "clap_entry"));
#endif
			if (entry == nullptr)
				throw std::runtime_error("not a CLAP plugin (no clap_entry): " + path);
			return library;
		}

		class ClapFactory final : public plugin::Factory
		{
		public:
			explicit ClapFactory(std::shared_ptr<const clap::Module> module) : m_module(std::move(module))
			{
				const clap_plugin_factory_t& factory = m_module->factory();
				const uint32_t count = factory.get_plugin_count(&factory);
				for (uint32_t i = 0; i < count; ++i)
				{
					const clap_plugin_descriptor_t* clapDescriptor = factory.get_plugin_descriptor(&factory, i);
					if (clapDescriptor == nullptr || clapDescriptor->id == nullptr)
						continue;
					const auto text = [](const char* chars) { return std::string(chars != nullptr ? chars : ""); };
					plugin::Descriptor descriptor;
					descriptor.formatId = clapDescriptor->id;
					descriptor.id = "clap:" + descriptor.formatId;
					descriptor.format = "clap";
					descriptor.name = text(clapDescriptor->name);
					descriptor.vendor = text(clapDescriptor->vendor);
					descriptor.version = text(clapDescriptor->version);
					for (const char* const* feature = clapDescriptor->features;
						feature != nullptr && *feature != nullptr; ++feature)
						descriptor.features.emplace_back(*feature);
					m_descriptors.push_back(std::move(descriptor));
				}
			}

			size_t count() const override { return m_descriptors.size(); }
			const plugin::Descriptor& descriptor(size_t index) const override { return m_descriptors.at(index); }

			std::unique_ptr<plugin::Plugin> create(std::string_view id, plugin::Host& host) override
			{
				for (const plugin::Descriptor& descriptor : m_descriptors)
				{
					if (descriptor.id != id)
						continue;
					auto plugin = std::make_unique<clap::ClapPlugin>(m_module, descriptor, host);
					if (!plugin->created())
						return nullptr;
					return plugin;
				}
				return nullptr;
			}

		private:
			std::shared_ptr<const clap::Module> m_module;
			std::vector<plugin::Descriptor> m_descriptors;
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

		class ClapFormat final : public Format
		{
		public:
			std::string_view name() const override { return "clap"; }

			bool handles(std::string_view path) const override { return endsWith(path, ".clap"); }

			std::unique_ptr<plugin::Factory> load(const std::string& path) override
			{
				// A file's entry is initialized once while any of its factories or plugins lives, however many
				// formats load it.
				static std::mutex mutex;
				static std::map<std::string, std::weak_ptr<const clap::Module>> modules;
				const std::scoped_lock lock(mutex);
				std::shared_ptr<const clap::Module> module = modules[path].lock();
				if (!module)
				{
					const clap_plugin_entry_t* entry = nullptr;
					std::shared_ptr<void> library = openLibrary(path, entry);
					module = std::make_shared<const clap::Module>(std::move(library), *entry, path);
					modules[path] = module;
				}
				return std::make_unique<ClapFactory>(std::move(module));
			}
		};
	}

	std::unique_ptr<Format> makeClapFormat()
	{
		return std::make_unique<ClapFormat>();
	}

	std::unique_ptr<plugin::Factory> makeClapFactory(const clap_plugin_entry_t& entry, const std::string& path)
	{
		return std::make_unique<ClapFactory>(std::make_shared<const clap::Module>(nullptr, entry, path));
	}
}
