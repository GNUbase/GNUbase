// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginhost/lv2/lv2world.h"

#include "platform/log.h"

#include <dlfcn.h>

#include <cstdlib>
#include <filesystem>
#include <new>
#include <set>
#include <sstream>
#include <stdexcept>

namespace gnubase::pluginhost::lv2
{
	namespace
	{
		// Where other bundles with presets for a bundle's plugins are: next to it and in LV2's usual folders.
		std::set<std::filesystem::path> bundleFolders(const std::string& bundle)
		{
			std::set<std::filesystem::path> folders{std::filesystem::u8path(bundle).parent_path()};
			const char* const configured = std::getenv("LV2_PATH");
			const char* const home = std::getenv("HOME");
			std::istringstream list(configured != nullptr && *configured != 0
					? configured
					: "~/.lv2:/usr/local/lib/lv2:/usr/lib/lv2:/usr/lib64/lv2");
			for (std::string folder; std::getline(list, folder, ':');)
			{
				if (folder.rfind("~/", 0) == 0 && home != nullptr)
					folder.replace(0, 1, home);
				if (!folder.empty())
					folders.insert(std::filesystem::u8path(folder));
			}
			return folders;
		}
	}

	Urids& Urids::instance()
	{
		static Urids urids;
		return urids;
	}

	Urids::Urids()
	{
		m_mapFeature = {
			this, [](LV2_URID_Map_Handle self, const char* uri) { return static_cast<Urids*>(self)->map(uri); }};
		m_unmapFeature = {
			this, [](LV2_URID_Unmap_Handle self, LV2_URID urid) { return static_cast<Urids*>(self)->unmap(urid); }};
	}

	LV2_URID Urids::map(const char* uri)
	{
		if (uri == nullptr)
			return 0;
		const std::scoped_lock lock(m_mutex);
		const auto [found, inserted] = m_urids.try_emplace(uri, static_cast<LV2_URID>(m_uris.size() + 1));
		if (inserted)
			m_uris.push_back(&found->first);
		return found->second;
	}

	const char* Urids::unmap(LV2_URID urid)
	{
		const std::scoped_lock lock(m_mutex);
		return urid == 0 || urid > m_uris.size() ? nullptr : m_uris[urid - 1]->c_str();
	}

	Bundle::Bundle(const std::string& path) : m_path(path)
	{
		std::error_code error;
		if (!std::filesystem::is_regular_file(std::filesystem::u8path(path) / "manifest.ttl", error))
			throw std::runtime_error("not an LV2 bundle (no manifest.ttl): " + path);
		m_world = load();
	}

	Bundle::World Bundle::load() const
	{
		World world(lilv_world_new());
		if (!world)
			throw std::bad_alloc();
		// A bundle's URI ends with a slash.
		const Node bundle(lilv_new_file_uri(world.get(), nullptr, (m_path + "/").c_str()));
		lilv_world_load_bundle(world.get(), bundle.get());
		return world;
	}

	LilvWorld* Bundle::installed()
	{
		if (!m_installed)
		{
			m_installed = load();
			// Not lilv_world_load_all, which also reads the LV2 specifications that are installed; nothing here needs
			// them, and it leaks a node where there are none.
			for (const std::filesystem::path& folder : bundleFolders(m_path))
			{
				std::error_code error;
				for (std::filesystem::directory_iterator it(folder, error), end; !error && it != end;
					it.increment(error))
				{
					std::error_code fileError;
					if (!std::filesystem::is_regular_file(it->path() / "manifest.ttl", fileError) ||
						std::filesystem::equivalent(it->path(), std::filesystem::u8path(m_path), fileError))
						continue;
					const Node bundle(
						lilv_new_file_uri(m_installed.get(), nullptr, (it->path().u8string() + "/").c_str()));
					lilv_world_load_bundle(m_installed.get(), bundle.get());
				}
			}
		}
		return m_installed.get();
	}

	std::string textOf(const LilvNode* node)
	{
		const char* text = node != nullptr ? lilv_node_as_string(node) : nullptr;
		return text != nullptr ? text : "";
	}

	std::string takeText(LilvNode* node)
	{
		return textOf(Node(node).get());
	}

	std::string pathOf(const LilvNode* uri)
	{
		char* const path = uri != nullptr ? lilv_node_get_path(uri, nullptr) : nullptr;
		std::string text = path != nullptr ? path : "";
		lilv_free(path);
		return text;
	}

	void* openLibrary(const std::string& path)
	{
		void* const library = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL | RTLD_NODELETE);
		if (library == nullptr)
		{
			const char* const error = dlerror();
			logging::error("Cannot load the LV2 library {}: {}", path, error != nullptr ? error : "unknown error");
		}
		return library;
	}

	Node takeNode(LilvNodes* nodes)
	{
		Node first(lilv_nodes_size(nodes) > 0 ? lilv_node_duplicate(lilv_nodes_get_first(nodes)) : nullptr);
		lilv_nodes_free(nodes);
		return first;
	}
}
