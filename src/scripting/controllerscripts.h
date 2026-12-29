// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/engine.h"

#include <condition_variable>
#include <mutex>
#include <thread>

namespace gnubase::scripting
{
	// Runs the controller scripts (#193, docs/features/controller-surfaces.md) on a thread of its own: every .lua file
	// directly in the folder of controllerSurface.list, now and whenever controllerSurface.reload asks for it. Each
	// script has a sandboxed runtime of its own with the engine's commands, defines its surfaces with
	// gnubase.controllerSurface.define and ends. Only the user's own folder is read: a project brings no scripts.
	class ControllerScripts
	{
	public:
		explicit ControllerScripts(engine::Engine& engine);
		// Waits for a script that runs, which has a time limit. Before the engine ends.
		~ControllerScripts();
		ControllerScripts(const ControllerScripts&) = delete;
		ControllerScripts& operator=(const ControllerScripts&) = delete;

	private:
		void run();
		void runScripts();
		bool stopping();

		engine::Engine& m_engine;
		std::mutex m_mutex;
		std::condition_variable m_wake;
		bool m_asked = true;
		bool m_stopping = false;
		engine::Listener m_listener;
		std::thread m_thread; // last: it uses the members above
	};
}
