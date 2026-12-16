// SPDX-License-Identifier: GPL-3.0-or-later
// Analyzer: an analysis-only effect with the analyzer feature alone; its audio passes through unchanged.
#include "testplugin.h"

namespace gnubase::testplugins
{
	const Descriptor& pluginDescriptor()
	{
		static const Descriptor descriptor{"org.gnubase.test.analyzer", "GNUbase Test Analyzer",
			"Passes its input through unchanged as an analyzer", false, true};
		return descriptor;
	}

	std::unique_ptr<TestPlugin> createPlugin(Host& /*host*/)
	{
		return std::make_unique<TestPlugin>(std::vector<ParamInfo>{});
	}
}
