// SPDX-License-Identifier: GPL-3.0-or-later
// Side-chain instrument: an instrument whose output is its side-chain input, so tests can check that an instrument
// with only a side-chain input receives the source's audio there.
#include "testplugin.h"

namespace gnubase::testplugins
{
	namespace
	{
		class SidechainInstrument : public TestPlugin
		{
		public:
			SidechainInstrument() : TestPlugin({{1, "Gate with notes", 0.0, 1.0, 0.0, true}}) {}
			void resetState() override { m_held = false; }

		protected:
			void handleEvent(const Event& event) override
			{
				if (event.type == EventType::NoteOn || event.type == EventType::NoteOff)
					m_held = event.type == EventType::NoteOn;
				else
					TestPlugin::handleEvent(event);
			}

			void render(const ProcessBlock& block, uint32_t from, uint32_t to) override
			{
				double gate = 0.0;
				paramValue(1, gate);
				for (uint32_t c = 0; c < block.outputChannels; ++c)
					for (uint32_t i = from; i < to; ++i)
					{
						float value = 0.0f;
						if (block.sidechain != nullptr && (gate == 0.0 || m_held))
						{
							const uint32_t source = block.sidechainChannels == 1 ? 0 : c;
							if (source < block.sidechainChannels)
								value = block.sidechain[source][i];
						}
						block.outputs[c][i] = value;
					}
			}

		private:
			bool m_held = false;
		};
	}

	const Descriptor& pluginDescriptor()
	{
		static const Descriptor descriptor{"org.gnubase.test.sidechaininstrument", "GNUbase Test Side-chain Instrument",
			"Outputs its side-chain input", true, false, true};
		return descriptor;
	}

	std::unique_ptr<TestPlugin> createPlugin(Host& /*host*/)
	{
		return std::make_unique<SidechainInstrument>();
	}
}
