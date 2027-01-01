// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The FST header (ext/fst), a free description of the VST2-compatible plugin interface. Only the FST adapter and the
// FST test plugins include it.
#if defined(_WIN32) && defined(_M_ARM64) && !defined(__x86_64__)
// The header knows 64-bit Windows by the processor and would take pointers for 32 bits wide on ARM64.
#define __x86_64__ 1
#include <fst.h>
#undef __x86_64__
#else
#include <fst.h>
#endif

namespace gnubase::pluginhost::fst
{
	static_assert(sizeof(t_fstPtrInt) == sizeof(void*), "the interface passes pointers in it");

	// A plugin file's one export: makes the plugin for the host's callback.
	using EntryPoint = t_fstEffect* (*)(audioMasterCallback);
	inline constexpr const char* g_entryPointName = "VSTPluginMain";

	// The host call with which a plugin reports new inputs, outputs or a new latency. The header mentions its number
	// only in a comment.
	inline constexpr int g_hostIoChanged = 13;

	// The longest text a plugin may write. The interface allows much less, but plugins go over its limits.
	inline constexpr int g_textSize = 256;
}
