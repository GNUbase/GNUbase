// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "plugin/remote/hostconnection.h"
#include "plugin/remote/protocol.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <optional>
#include <string>

namespace gnubase::engine::plugins
{
	// Scans one plugin file in a plugin host process, with a timeout: the host loads and initializes each plugin of the
	// file and reports its descriptors, so a plugin that crashes or hangs while it loads takes only that process down
	// (#66, docs/architecture.md).
	class PluginScanner
	{
	public:
		struct Result
		{
			std::optional<plugin::remote::ScanResult> found; // what the file has, when the scan finished
			std::string error;                               // why it failed: "crashed", "hung", or what the host said
			bool hostFailed = false; // no host process could be started, so the failure says nothing about the file
			bool bridged = false;    // the file was scanned in a bridge (bridgeFor)

			bool ok() const { return found.has_value(); }
		};

		// 'executable' is gnubase-pluginhost. A file for another architecture is scanned in its bridge (bridgeFor).
		// A host process may take launchTimeout to start and connect.
		explicit PluginScanner(std::filesystem::path executable,
			std::chrono::milliseconds launchTimeout = plugin::remote::LaunchOptions().timeout);

		// [not real-time] Scans one file, waiting 'timeout' for the plugins to load. The host first gets the time any
		// host has to start, so a slow start on a busy machine doesn't count against the plugins. A host that ended is
		// "crashed"; one that doesn't answer in time is "hung". With stop, the scan ends early as "cancelled" when
		// *stop is true.
		Result scan(
			const std::string& path, std::chrono::milliseconds timeout, const std::atomic<bool>* stop = nullptr) const;

	private:
		std::filesystem::path m_executable;
		std::chrono::milliseconds m_launchTimeout;
	};
}
