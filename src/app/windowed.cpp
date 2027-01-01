// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/windowed.h"

#include "app/appsafemode.h"
#include "app/appui.h"
#include "app/headless.h"
#include "app/resources.h"
#include "app/scripttool.h"
#include "app/uitools.h"
#include "engine/engine.h"
#include "engine/plugins/hostmanager.h"
#include "mcp/server.h"
#include "mcp/transport.h"
#include "platform/log.h"
#include "scripting/controllerscripts.h"
#include "ui/livereload.h"
#include "ui/sdlwindowsystem.h"
#include "ui/shell.h"
#include "ui/stringtable.h"

#include <chrono>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <memory>
#include <optional>
#include <ostream>
#include <stdexcept>
#include <string>

namespace gnubase::app
{
	namespace
	{
		// Debug builds load documents again when their RML or RCSS files change (ui/livereload.h).
#ifdef GNUBASE_LIVE_RELOAD
		constexpr bool g_liveReload = true;
#else
		constexpr bool g_liveReload = false;
#endif

		// The safe start mode's dialog (#163, reference manual pp. 1584-1586), as the OS's message boxes, since it
		// comes before the engine and the UI: the plugins, then the preferences. Its text comes from the string table
		// where the resources were found (docs/features/localization.md).
		void askSafeMode(Options& options, const SafeModeTexts& texts)
		{
			logging::info("Safe start mode");
			if (ui::SdlWindowSystem::ask(
					texts.title, texts.plugins, {texts.pluginButtons.begin(), texts.pluginButtons.end()}) == 1)
				options.noThirdPartyPlugins = true;
			const int preferences = ui::SdlWindowSystem::ask(
				texts.title, texts.preferences, {texts.preferenceButtons.begin(), texts.preferenceButtons.end()});
			if (preferences == 1)
				options.settingsMode = SafeSettings::Disable;
			else if (preferences == 2)
				options.settingsMode = SafeSettings::Delete;
		}

		// How long the UI has to quit by itself once the display server is gone.
		constexpr std::chrono::seconds g_quitWithoutDisplay{5};

		// Ends the process without ending the UI, whose windows went with the display server (#3408): what is left of
		// them may crash or wait forever for the server.
		[[noreturn]] void endWithoutUi(engine::Client& client, int exitCode)
		{
			client.call("audio.stop"); // also ends the notes that external instruments play
			logging::flush();
			std::_Exit(exitCode);
		}

		// Saves what ProjectFiles::quitOnSignal saves and ends the process, in place of a UI that doesn't although its
		// display server is gone.
		void quitWithoutUi(engine::Engine& engine)
		{
			logging::warning("The UI doesn't answer without its display server: quitting without it");
			// As long as they need: a large project, or a disk that is slow. The UI may have sent them too, and a
			// second auto save of the same changes does nothing.
			constexpr std::chrono::minutes patience{5};
			engine::Client client(engine, "display-lost");
			client.call("recording.finish", {{"confirmed", true}}, patience);
			if (const engine::Result saved = client.call("project.autoSave", engine::Json::object(), patience);
				!saved.ok())
				logging::error("Cannot auto save: {}", saved.error);
			endWithoutUi(client, g_exitOk);
		}

		// The safe mode questions' text: the table's, where the resources were found. The mode comes before the
		// language preference is read, so it asks in English and the table is there for the translations of the
		// texts it holds; without resources the English ones stay.
		SafeModeTexts safeModeMessageTexts()
		{
			const std::optional<std::filesystem::path> resources = findResources();
			if (!resources)
				return {};
			try
			{
				return safeModeTexts(ui::StringTable(*resources / "strings" / "en.json"));
			}
			catch (const std::runtime_error& error)
			{
				logging::warning("The safe mode questions stay English: {}", error.what());
				return {};
			}
		}

		// The UI couldn't be shown: says why, for the exit code g_exitSetup.
		int cannotShow(std::ostream& err, const std::exception& error)
		{
			err << "gnubase: cannot show the UI: " << error.what() << '\n';
			logging::error("Cannot show the UI: {}", error.what());
			return g_exitSetup;
		}
	}

	int runWindowed(const Options& options, std::ostream& out, std::ostream& err)
	{
		Options start = options;
		if (options.safeMode || safeModeKeysHeld())
			askSafeMode(start, safeModeMessageTexts());
		engine::Engine engine(audio::makeBackends(), safeSettingsDirectory(start), midi::makeBackends(),
			factorySettings(start), start.noThirdPartyPlugins);
		engine.pluginHosts().setVisibleEditors(true); // before a project loads plugins
		if (!setUpWindowedEngine(engine, options, err))
			return g_exitSetup;
		const std::optional<std::filesystem::path> resources = findResources();
		if (!resources)
		{
			err << "gnubase: cannot find its resources folder, which has the fonts and themes\n";
			logging::error("Cannot find the resources folder");
			return g_exitSetup;
		}
		logging::info("Resources from {}", resources->u8string());

		std::unique_ptr<AppUi> appUi;
		try
		{
			ui::WindowSpec main;
			main.size = {}; // 80 % of the primary monitor
			appUi = std::make_unique<AppUi>(
				engine, *resources, main, out, ui::g_defaultMsaaSamples, options.pseudoLocalized);
			appUi->windows().rescueFromLostDisplay(g_quitWithoutDisplay, [&engine] { quitWithoutUi(engine); });
			appUi->showProject();
			if (appUi->shell().windowSystem().hasSystemMenuBar())
				appUi->useSystemMenuBar();
			if (options.project.empty())
			{
				appUi->openStartup();
			}
			else
			{
				appUi->showMissingFiles(); // loaded before the UI was there to hear it open
				appUi->showMissingPorts();
			}
		}
		catch (const std::runtime_error& error)
		{
			return cannotShow(err, error);
		}
		catch (const std::invalid_argument& error) // e.g. a menu item with a command that doesn't exist (#446)
		{
			return cannotShow(err, error);
		}
		const scripting::ControllerScripts controllers(engine);
		ui::Shell& shell = appUi->shell();
		if (g_liveReload)
			shell.every(
				std::chrono::milliseconds(250), [&] { ui::reloadChangedDocuments(appUi->rmlui().files(), shell); });

		// MCP over HTTP with the UI tools, if asked for. Its tools use the shell, so it stops first.
		std::optional<mcp::Server> server;
		std::optional<mcp::HttpServer> http;
		if (options.transport == Transport::Http)
		{
			server.emplace(engine);
			addScriptTool(*server, engine);
			addUiTools(*server, shell);
			const std::string token = mcp::makeToken();
			http.emplace(*server, token, options.port);
			out << "MCP server: " << http->url() << "\nAccess token: " << token << '\n';
			out.flush();
			logging::info("Serving MCP on {}", http->url());
		}
		logging::info("UI on SDL's {} video driver, drawing through SDL_GPU {}", ui::SdlWindowSystem::driver(),
			appUi->renderer().driver());
		const int exitCode = shell.run();
		if (appUi->windows().isDisplayLost())
		{
			engine::Client client(engine, "display-lost");
			endWithoutUi(client, exitCode);
		}
		return exitCode;
	}
}
