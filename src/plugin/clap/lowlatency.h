/* SPDX-License-Identifier: GPL-3.0-or-later */
/* GNUbase's CLAP extension for a low-latency mode (docs/plugin-extensions.md): how a CLAP plugin opts in to the plugin
   API's LowLatency. A C header like CLAP's own, so that plugins in any language can use it. */
#pragma once

#include <clap/clap.h>

#define CLAP_EXT_GNUBASE_LOW_LATENCY "org.gnubase.low-latency/1"

#ifdef __cplusplus
extern "C"
{
#endif

	/* A mode for playing live, without look-ahead and the like, so that the plugin's latency drops. The host turns it
	   on while the plugin is on a live path whose latency the user constrains, and off afterwards. The mode belongs to
	   the session: the plugin doesn't save it in its state, nor change it when a state is loaded. */
	/* NOLINTBEGIN(readability-identifier-naming,modernize-use-using): C, named like CLAP's own extensions */
	typedef struct clap_plugin_gnubase_low_latency
	{
		/* Turns the mode on or off and returns whether the plugin did so. The host reads the latency again after the
		   next activate().
		   [main-thread & !active] */
		bool(CLAP_ABI* set)(const clap_plugin_t* plugin, bool enabled);

		/* Whether the mode is on; it is off in a new instance.
		   [main-thread] */
		bool(CLAP_ABI* get)(const clap_plugin_t* plugin);
	} clap_plugin_gnubase_low_latency_t;
	/* NOLINTEND(readability-identifier-naming,modernize-use-using) */

#ifdef __cplusplus
}
#endif
