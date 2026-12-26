// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <lilv/lilv.h>
#include <lv2/urid/urid.h>

#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace gnubase::pluginhost::lv2
{
	struct NodeFree
	{
		void operator()(LilvNode* node) const { lilv_node_free(node); }
	};
	using Node = std::unique_ptr<LilvNode, NodeFree>;

	// The numbers for URIs that plugins, their UIs and the adapter exchange (LV2's urid extension), one table for the
	// whole process: a number stays valid for as long as it runs.
	class Urids
	{
	public:
		static Urids& instance();

		// [any but audio]
		LV2_URID map(const char* uri);
		const char* unmap(LV2_URID urid);

		LV2_URID_Map* mapFeature() { return &m_mapFeature; }
		LV2_URID_Unmap* unmapFeature() { return &m_unmapFeature; }

	private:
		Urids();

		std::mutex m_mutex;
		std::unordered_map<std::string, LV2_URID> m_urids;
		std::vector<const std::string*> m_uris; // by number - 1; the map's keys, which don't move
		LV2_URID_Map m_mapFeature{};
		LV2_URID_Unmap m_unmapFeature{};
	};

	// A loaded .lv2 bundle: what its Turtle files say. Main thread.
	class Bundle
	{
	public:
		// Throws std::runtime_error if the path is no bundle.
		explicit Bundle(const std::string& path);

		LilvWorld* world() const { return m_world.get(); }
		const LilvPlugins* plugins() const { return lilv_world_get_all_plugins(m_world.get()); }
		Node uri(const char* uri) const { return Node(lilv_new_uri(m_world.get(), uri)); }

		// What this bundle, those next to it and every installed one (LV2_PATH) say, for presets, which are often in
		// bundles of their own. Read on the first call.
		LilvWorld* installed();

	private:
		struct WorldFree
		{
			void operator()(LilvWorld* world) const { lilv_world_free(world); }
		};
		using World = std::unique_ptr<LilvWorld, WorldFree>;

		World load() const;

		std::string m_path;
		World m_world;
		World m_installed;
	};

	// A node's text, or empty for no node; the second frees the node.
	std::string textOf(const LilvNode* node);
	std::string takeText(LilvNode* node);

	// The path of a file URI, or empty.
	std::string pathOf(const LilvNode* uri);

	// Loads a plugin's or an editor's library for as long as the process runs, and returns its handle, or null and logs
	// why. Not all of them can be loaded a second time, such as those whose libraries register types with GLib.
	void* openLibrary(const std::string& path);

	// The first of the nodes, or null; frees the others.
	Node takeNode(LilvNodes* nodes);
}
