// SPDX-License-Identifier: GPL-3.0-or-later
// Side-chain: adds its side-chain input to its main input, so tests can check that the host delivers the source's
// audio to a plugin's side-chain bus, in process and through a host process.
#include "testplugin.h"

namespace gnubase::testplugins
{
	namespace
	{
		class Sidechain : public TestPlugin
		{
		public:
			Sidechain() : TestPlugin({}) {}

		protected:
			void render(const ProcessBlock& block, uint32_t from, uint32_t to) override
			{
				for (uint32_t c = 0; c < block.outputChannels; ++c)
					for (uint32_t i = from; i < to; ++i)
					{
						float value = c < block.inputChannels ? block.inputs[c][i] : 0.0f;
						if (block.sidechain != nullptr)
						{
							const uint32_t source = block.sidechainChannels == 1 ? 0 : c;
							if (source < block.sidechainChannels)
								value += block.sidechain[source][i];
						}
						block.outputs[c][i] = value;
					}
			}
		};
	}

	const Descriptor& pluginDescriptor()
	{
		static const Descriptor descriptor{"org.gnubase.test.sidechain", "GNUbase Test Side-chain",
			"Adds its side-chain input to its main input", false, false, true};
		return descriptor;
	}

	std::unique_ptr<TestPlugin> createPlugin(Host& /*host*/)
	{
		return std::make_unique<Sidechain>();
	}
}
