// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/plugins/pluginscanner.h"

#include "engine/plugins/pluginbinary.h"
#include "plugin/remote/hostconnection.h"

#include <memory>
#include <utility>

namespace gnubase::engine::plugins
{
	namespace remote = plugin::remote;

	PluginScanner::PluginScanner(std::filesystem::path executable, std::chrono::milliseconds launchTimeout)
		: m_executable(std::move(executable)), m_launchTimeout(launchTimeout)
	{
	}

	PluginScanner::Result PluginScanner::scan(
		const std::string& path, std::chrono::milliseconds timeout, const std::atomic<bool>* stop) const
	{
		if (stop != nullptr && stop->load(std::memory_order_acquire))
			return {std::nullopt, "cancelled"};
		remote::LaunchOptions options;
		options.logFile = "gnubase-plugin-scan.log";
		options.scanPath = path;
		options.timeout = m_launchTimeout;

		const std::string bridge = bridgeFor(std::filesystem::u8path(path));
		std::shared_ptr<remote::HostConnection> host;
		try
		{
			options.executable = hostExecutable(m_executable, bridge);
			host = remote::HostConnection::launch(options);
		}
		catch (const remote::LaunchError& error)
		{
			return {std::nullopt, error.what(), true};
		}

		remote::Writer request;
		request.string(path);
		const remote::HostConnection::Reply reply =
			host->request(remote::Message::Scan, 0, request.data(), timeout, stop);
		if (!reply.ok)
		{
			if (stop != nullptr && stop->load(std::memory_order_acquire))
			{
				host->kill();
				return {std::nullopt, "cancelled"};
			}
			if (host->exited())
				return {std::nullopt, "crashed"};
			if (reply.late || host->hung())
				return {std::nullopt, "hung"};
			return {std::nullopt, reply.error};
		}

		remote::Reader reader(reply.body);
		remote::ScanResult result;
		if (!remote::readScanResult(reader, result))
			return {std::nullopt, "the plugin host sent an invalid scan result"};
		return {std::move(result), {}, false, !bridge.empty()};
	}
}
