// SPDX-License-Identifier: GPL-3.0-or-later
#include "scripting/controllerscripts.h"

#include "platform/log.h"
#include "scripting/runtime.h"

#include <algorithm>
#include <chrono>
#include <exception>
#include <filesystem>
#include <optional>
#include <sstream>
#include <string>
#include <system_error>
#include <vector>

namespace gnubase::scripting
{
	using engine::Json;

	namespace
	{
		constexpr std::chrono::seconds g_timeLimit{5};

		// The .lua files directly in the folder, by name.
		std::vector<std::filesystem::path> scriptsIn(const std::filesystem::path& folder)
		{
			std::vector<std::filesystem::path> files;
			std::error_code error;
			for (std::filesystem::directory_iterator file(folder, error), end; !error && file != end;
				file.increment(error))
				if (std::error_code unreadable; file->path().extension() == ".lua" && file->is_regular_file(unreadable))
					files.push_back(file->path());
			std::sort(files.begin(), files.end());
			return files;
		}

		// Runs a script; returns what controllerSurface.list shows of it.
		Json runScript(engine::Engine& engine, const std::filesystem::path& file)
		{
			const std::string name = file.stem().u8string();
			std::ostringstream output;
			Runtime lua(engine, Trust::Untrusted, output);
			lua.setTimeLimit(g_timeLimit);
			// The engine learns which script a surface is from.
			lua.addFunction("controllerSurface.scriptName", [&name](const Json&) { return Json(name); });
			std::optional<std::string> error = lua.run(R"(
				local commands = gnubase.controllerSurface
				local define, name = commands.define, commands.scriptName()
				commands.scriptName = nil
				commands.define = function(surface)
					if type(surface) == "table" then surface.script = name end
					return define(surface)
				end
			)",
				"controller scripts");
			if (!error)
				error = lua.runFile(file);
			if (error)
				logging::warning("Controller script {}: {}", name, *error);
			return {{"name", name}, {"file", file.u8string()}, {"error", error.value_or("")}, {"output", output.str()}};
		}
	}

	ControllerScripts::ControllerScripts(engine::Engine& engine)
		: m_engine(engine), m_listener(engine,
								[this](const engine::Event& event)
								{
									if (event.name != "controllerSurface.reload")
										return;
									const std::scoped_lock lock(m_mutex);
									m_asked = true;
									m_wake.notify_all();
								}),
		  m_thread([this] { run(); })
	{
	}

	ControllerScripts::~ControllerScripts()
	{
		{
			const std::scoped_lock lock(m_mutex);
			m_stopping = true;
		}
		m_wake.notify_all();
		m_thread.join();
	}

	bool ControllerScripts::stopping()
	{
		const std::scoped_lock lock(m_mutex);
		return m_stopping;
	}

	void ControllerScripts::run()
	{
		for (;;)
		{
			{
				std::unique_lock lock(m_mutex);
				m_wake.wait(lock, [this] { return m_asked || m_stopping; });
				if (m_stopping)
					return;
				m_asked = false;
			}
			try
			{
				runScripts();
			}
			catch (const std::exception& error)
			{
				logging::error("The controller scripts can't run: {}", error.what());
			}
		}
	}

	void ControllerScripts::runScripts()
	{
		engine::Client client(m_engine, "controller scripts");
		const engine::Result list = client.call("controllerSurface.list");
		if (!list.ok())
			throw engine::CommandError(list.error);
		const auto folder = list.value.at("folder").get<std::string>();
		if (folder.empty())
			return; // the settings are in memory only
		std::error_code error;
		std::filesystem::create_directories(std::filesystem::u8path(folder), error); // for the user to put scripts in
		client.call("controllerSurface.setScripts", {{"scripts", nullptr}});
		Json scripts = Json::array();
		for (const std::filesystem::path& file : scriptsIn(std::filesystem::u8path(folder)))
			if (!stopping())
				scripts.push_back(runScript(m_engine, file));
		client.call("controllerSurface.setScripts", {{"scripts", scripts}});
	}
}
