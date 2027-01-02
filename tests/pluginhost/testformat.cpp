// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginhost/testformat.h"

#include "plugin/extensions.h"
#include "plugin/remote/stub.h"
#include "plugins/common/testplugin.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#include "platform/winutf8.h"

#include <combaseapi.h>
#endif
#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#endif
#ifdef __linux__
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#endif

// Every test plugin defines pluginDescriptor() and createPlugin(); tests/plugins/CMakeLists.txt prefixes them with the
// plugin's name for this library, so all of them link into one program.
namespace gnubase::testplugins
{
	const Descriptor& analyzerPluginDescriptor();
	std::unique_ptr<TestPlugin> analyzerCreatePlugin(Host& host);
	const Descriptor& gainPluginDescriptor();
	std::unique_ptr<TestPlugin> gainCreatePlugin(Host& host);
	const Descriptor& synthPluginDescriptor();
	std::unique_ptr<TestPlugin> synthCreatePlugin(Host& host);
	const Descriptor& latencyPluginDescriptor();
	std::unique_ptr<TestPlugin> latencyCreatePlugin(Host& host);
	const Descriptor& paramstressPluginDescriptor();
	std::unique_ptr<TestPlugin> paramstressCreatePlugin(Host& host);
	const Descriptor& crashPluginDescriptor();
	std::unique_ptr<TestPlugin> crashCreatePlugin(Host& host);
	const Descriptor& hangPluginDescriptor();
	std::unique_ptr<TestPlugin> hangCreatePlugin(Host& host);
	const Descriptor& stateblobPluginDescriptor();
	std::unique_ptr<TestPlugin> stateblobCreatePlugin(Host& host);
	const Descriptor& sidechainPluginDescriptor();
	std::unique_ptr<TestPlugin> sidechainCreatePlugin(Host& host);
	const Descriptor& sidechaininstrumentPluginDescriptor();
	std::unique_ptr<TestPlugin> sidechaininstrumentCreatePlugin(Host& host);
}

namespace gnubase::testformat
{
	namespace
	{
		using namespace plugin;

		// The stub's audio connection, for test:flood: a plugin that scribbles over its host's memory asks nobody. An
		// explicit instantiation may name a private member.
		ipc::Connection& audioOf(remote::PluginStub& stub);
		template <ipc::Connection remote::PluginStub::* Member> struct AudioAccess
		{
			friend ipc::Connection& audioOf(remote::PluginStub& stub) { return stub.*Member; }
		};
		template struct AudioAccess<&remote::PluginStub::m_audio>;

		struct Entry
		{
			const char* name;
			const testplugins::Descriptor& (*descriptor)();
			std::unique_ptr<testplugins::TestPlugin> (*create)(testplugins::Host& host);
			bool hardRealtime = false; // the plugin's Render::hasHardRealtimeRequirement
			// What the test format's extension implementations report. 0 switches an extension off for the plugin.
			bool activatableWhileProcessing = false; // AudioPortsActivation
			uint32_t voiceParam = 0;                 // Voices: the parameter that says how many voices it plays
			uint32_t trackInfoParam = 0;             // TrackInfoListener: the parameter it writes the channels to
			uint32_t contextValueParam = 0;          // ContextMenu: the parameter its actions change
			uint32_t sidechainParam = 0;             // AudioPortsActivation: 1 while the side-chain is active
			bool sideChainInput = false;             // a second input port, a side-chain input
			uint32_t lowLatencyParam = 0;            // LowLatency: 1 while the low-latency mode is on
			bool remoteControls = true;              // RemoteControls extension
			bool customRemotePage = false;           // RemoteControls: remotePage instead of the first 8 parameters
			std::array<uint32_t, 8> remotePage{};    // the page's parameter ids, 0 for an unused control
			// Two further outputs, "Bass" (stereo) and "Click" (mono), which play the main one's signal at a half and
			// at minus a quarter while they are active, and are inactive until the host activates them.
			bool moreOutputs = false;
			// The outputs it flags as main ones, which are active from the start.
			std::array<bool, 3> mainOutputs{true, false, false};
			double maximumRate = 0.0; // activate refuses a higher sample rate, unless 0
			uint32_t channels = 2;    // of each main port
			uint32_t crashParam = 0;  // AudioPortsActivation: switching a port crashes while this parameter is 1
			// The channels its outputs report while it is active, where not 0: other ones than it was made with.
			std::array<uint32_t, 3> activeOutputChannels{};
			bool secondSideChain = false; // a second side-chain input after the first, added at a half to the output
		};

		// test:stall's parameters.
		constexpr uint32_t g_stallId = 1;         // Stall, in ms
		constexpr uint32_t g_valueId = 2;         // Value, which does nothing
		constexpr uint32_t g_resetsId = 3;        // Resets, which counts the plugin's resets
		constexpr uint32_t g_rescanId = 4;        // Rescan: 1 makes every stall end with a values rescan
		constexpr uint32_t g_offlineId = 5;       // Offline: 1 while the host's process mode is offline
		constexpr uint32_t g_notePortsId = 6;     // Note Ports: 1 asks for a names rescan, 2 for all
		constexpr uint32_t g_notePortNameId = 7;  // Note Port Name: 1 adds " B" to the note port's name
		constexpr uint32_t g_voiceCountId = 8;    // Voices: how many voices the plugin reports
		constexpr uint32_t g_trackChannelsId = 9; // Track Channels: what its TrackInfoListener read
		constexpr uint32_t g_sidechainId = 10;    // Side-chain: 1 while its side-chain is active
		constexpr uint32_t g_lowLatencyId = 11;   // Low Latency: 1 while its low-latency mode is on
		constexpr uint32_t g_portMaskId = 12;
		constexpr uint32_t g_refusePortId = 13;

		class SideChainProbe final : public testplugins::TestPlugin
		{
		public:
			SideChainProbe()
				: TestPlugin({{g_sidechainId, "Side-chain"}, {g_portMaskId, "Constant side-chain"},
					  {g_refusePortId, "Refuse next port switch"}})
			{
			}

		protected:
			void render(const testplugins::ProcessBlock& block, uint32_t from, uint32_t to) override
			{
				testplugins::ProcessBlock sideChain = block;
				sideChain.inputs = block.sidechain;
				sideChain.inputChannels = block.sidechainChannels;
				TestPlugin::render(sideChain, from, to);
			}
		};

		const testplugins::Descriptor& sideChainProbeDescriptor()
		{
			static const testplugins::Descriptor descriptor{"org.gnubase.test.sidechainprobe",
				"GNUbase Side-Chain Probe", "Plays its side-chain and records port switching and the constant mask",
				false};
			return descriptor;
		}

		std::unique_ptr<testplugins::TestPlugin> createSideChainProbe(testplugins::Host& /*host*/)
		{
			return std::make_unique<SideChainProbe>();
		}

		// test:stall, only in this format: passes its input through, and setting Stall to more than 0 ms makes the
		// plugin take that long once, on the thread that sets it. A parameter event while processing makes that block
		// late, like a transient overrun. Value and Resets show in its state which parameter changes and resets
		// reached it, Offline which process mode.
		class Stall final : public testplugins::TestPlugin
		{
		public:
			explicit Stall(testplugins::Host& host)
				: TestPlugin({param(g_stallId, "Stall", 10000.0, "ms", 0.0), param(g_valueId, "Value", 1.0, "", 0.0),
					  param(g_resetsId, "Resets", 1.0e9, "", 0.0), param(g_rescanId, "Rescan", 1.0, "", 0.0),
					  param(g_offlineId, "Offline", 1.0, "", 0.0), param(g_notePortsId, "Note Ports", 2.0, "", 0.0),
					  param(g_notePortNameId, "Note Port Name", 1.0, "", 0.0),
					  param(g_voiceCountId, "Voices", 32.0, "", 16.0),
					  param(g_trackChannelsId, "Track Channels", 32.0, "", 0.0),
					  param(g_sidechainId, "Side-chain", 1.0, "", 0.0),
					  param(g_lowLatencyId, "Low Latency", 1.0, "", 0.0)}),
				  m_host(host)
			{
			}

			void setOffline(bool offline) { setParam(g_offlineId, offline ? 1.0 : 0.0); }

			std::string notePortName() const override
			{
				double name = 0.0;
				paramValue(g_notePortNameId, name);
				return name > 0.0 ? "Notes B" : "Notes";
			}

			void resetState() override
			{
				double resets = 0.0;
				paramValue(g_resetsId, resets);
				setParam(g_resetsId, resets + 1.0);
			}

		protected:
			void paramChanged(uint32_t id, double value) override
			{
				if (id == g_notePortsId && value >= 1.0)
					m_host.requestNotePortRescan(static_cast<uint32_t>(value));
				if (id == g_voiceCountId)
					m_host.requestVoiceInfoChanged();
				if (id != g_stallId || value <= 0.0)
					return;
				std::this_thread::sleep_for(std::chrono::duration<double, std::milli>(value));
				double rescan = 0.0;
				paramValue(g_rescanId, rescan);
				if (rescan > 0.0)
					m_host.requestValuesRescan();
			}

		private:
			static testplugins::ParamInfo param(
				uint32_t id, const char* name, double maximum, const char* unit, double defaultValue)
			{
				testplugins::ParamInfo info;
				info.id = id;
				info.name = name;
				info.maxValue = maximum;
				info.defaultValue = defaultValue;
				info.unit = unit;
				return info;
			}

			testplugins::Host& m_host;
		};

		const testplugins::Descriptor& stallDescriptor()
		{
			static const testplugins::Descriptor descriptor{"org.gnubase.test.stall", "GNUbase Test Stall",
				"Takes longer once when its Stall parameter is set", false};
			return descriptor;
		}

		std::unique_ptr<testplugins::TestPlugin> createStall(testplugins::Host& host)
		{
			return std::make_unique<Stall>(host);
		}

		// test:textstall's parameters.
		constexpr uint32_t g_textHangId = 1; // Hang texts, 0 off, 1 on
		constexpr uint32_t g_textHangCount = 12;

		// test:textstall, only in this format: reports parameters with value texts, and once Hang texts is set it
		// stops answering value-text queries on the host's main thread for good. Tests use it to hold a host while a
		// command asks its plugin for the texts of its reported parameters.
		class TextStall final : public testplugins::TestPlugin
		{
		public:
			TextStall() : TestPlugin(params()) {}

			bool valueToText(uint32_t id, double value, char* text, size_t size) const override
			{
				double hang = 0.0;
				if (paramValue(g_textHangId, hang) && hang >= 0.5)
					testplugins::hangNow();
				return TestPlugin::valueToText(id, value, text, size);
			}

		private:
			static std::vector<testplugins::ParamInfo> params()
			{
				static const std::vector<std::string> names = []
				{
					std::vector<std::string> list;
					list.reserve(g_textHangCount);
					for (uint32_t i = 0; i < g_textHangCount; ++i)
						list.push_back("Parameter " + std::to_string(i + 1));
					return list;
				}();
				std::vector<testplugins::ParamInfo> list;
				testplugins::ParamInfo hang;
				hang.id = g_textHangId;
				hang.name = "Hang texts";
				hang.maxValue = 1.0;
				list.push_back(hang);
				for (uint32_t i = 0; i < g_textHangCount; ++i)
				{
					testplugins::ParamInfo info;
					info.id = 2 + i;
					info.name = names[i].c_str();
					info.maxValue = 1.0;
					list.push_back(info);
				}
				return list;
			}
		};

		const testplugins::Descriptor& textStallDescriptor()
		{
			static const testplugins::Descriptor descriptor{"org.gnubase.test.textstall", "GNUbase Test Text Stall",
				"Holds its value-text queries on demand", false};
			return descriptor;
		}

		std::unique_ptr<testplugins::TestPlugin> createTextStall(testplugins::Host& /*host*/)
		{
			return std::make_unique<TextStall>();
		}

		// Waits on the plugin's own thread until the condition is true, for the time at most.
		template <typename Condition>
		void waitFor(const Condition& condition, std::chrono::duration<double, std::milli> atMost)
		{
			const auto start = std::chrono::steady_clock::now();
			while (!condition() && std::chrono::steady_clock::now() - start < atMost)
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}

		// test:flood, only in this format (testformat.h).
		constexpr uint32_t g_floodStallId = 1;
		constexpr uint32_t g_floodId = 2;

		class Flood final : public testplugins::TestPlugin
		{
		public:
			explicit Flood(testplugins::Host& host) : TestPlugin(params()), m_host(host) {}

		protected:
			void paramChanged(uint32_t id, double value) override
			{
				if (id == g_floodStallId && value > 0.0)
					std::this_thread::sleep_for(std::chrono::duration<double, std::milli>(value));
				if (id == g_floodId && value > 0.0)
					m_host.floodAnswers();
			}

		private:
			static std::vector<testplugins::ParamInfo> params()
			{
				testplugins::ParamInfo stall;
				stall.id = g_floodStallId;
				stall.name = "Stall";
				stall.maxValue = 10000.0;
				stall.defaultValue = 0.0;
				stall.unit = "ms";
				testplugins::ParamInfo flood;
				flood.id = g_floodId;
				flood.name = "Flood";
				flood.defaultValue = 0.0;
				return {stall, flood};
			}

			testplugins::Host& m_host;
		};

		const testplugins::Descriptor& floodDescriptor()
		{
			static const testplugins::Descriptor descriptor{"org.gnubase.test.flood", "GNUbase Test Flood",
				"Writes late answers to its host's shared memory", false};
			return descriptor;
		}

		std::unique_ptr<testplugins::TestPlugin> createFlood(testplugins::Host& host)
		{
			return std::make_unique<Flood>(host);
		}

		// test:touch, only in this format (testformat.h).
		constexpr uint32_t g_touchId = 1;
		constexpr uint32_t g_touchValueId = 2;
		constexpr uint32_t g_touchStallId = 3;
		constexpr uint32_t g_touchHoldId = 4;
		constexpr uint32_t g_touchTurnId = 5;

		class Touch final : public testplugins::TestPlugin
		{
		public:
			explicit Touch(testplugins::Host& host) : TestPlugin(params()), m_host(host) {}

			bool valueToText(uint32_t id, double value, char* text, size_t size) const override
			{
				if (id == g_touchHoldId)
					m_released = value;
				if (id != g_touchValueId)
					return TestPlugin::valueToText(id, value, text, size);
				std::snprintf(text, size, "Text %d", m_texts.fetch_add(1));
				return true;
			}

			void process(const testplugins::ProcessBlock& block) override
			{
				m_inBlock = true;
				TestPlugin::process(block);
				m_inBlock = false;
				if (block.outEvents != nullptr)
					turnKnob(*block.outEvents);
			}

			// The output events of a Turn or a Touch that changed, in a block or a flush.
			void turnKnob(testplugins::EventOutput& out)
			{
				testplugins::Event event;
				event.paramId = g_touchValueId;
				if (const double turned = m_turn.exchange(0.0); turned > 0.0)
				{
					setParam(g_touchValueId, turned);
					event.type = testplugins::EventType::ParamValue;
					event.value = turned / 2.0;
					out.push(event);
					event.value = turned;
					out.push(event);
				}
				const int touch = m_touch.exchange(0);
				if (touch == 0)
					return;
				if (touch == 2)
				{
					event.type = testplugins::EventType::GestureEnd;
					out.push(event);
					return;
				}
				setParam(g_touchValueId, 0.5);
				event.type = testplugins::EventType::GestureBegin;
				out.push(event);
				event.type = testplugins::EventType::ParamValue;
				event.value = 0.5;
				out.push(event);
			}

		protected:
			void paramChanged(uint32_t id, double value) override
			{
				if (id == g_touchStallId)
					std::this_thread::sleep_for(std::chrono::duration<double, std::milli>(value));
				if (id == g_touchHoldId && m_inBlock)
					waitFor([this, value] { return m_released > value; }, std::chrono::minutes(2));
				if (id == g_touchTurnId)
					m_turn = value;
				if (id != g_touchId)
					return;
				m_touch = value >= 0.5 ? 1 : 2;
				m_host.requestParamFlush();
			}

		private:
			static std::vector<testplugins::ParamInfo> params()
			{
				std::vector<testplugins::ParamInfo> list(5);
				list[0].id = g_touchId;
				list[0].name = "Touch";
				list[1].id = g_touchValueId;
				list[1].name = "Value";
				list[2].id = g_touchStallId;
				list[2].name = "Stall";
				list[2].maxValue = 10000.0;
				list[3].id = g_touchHoldId;
				list[3].name = "Hold";
				list[3].maxValue = 100.0;
				list[4].id = g_touchTurnId;
				list[4].name = "Turn";
				return list;
			}

			testplugins::Host& m_host;
			std::atomic<int> m_touch{0};     // 1: Touch went on, 2: off
			std::atomic<double> m_turn{0.0}; // what Turn was set to, until a block turned the knob
			std::atomic<bool> m_inBlock{false};
			mutable std::atomic<double> m_released{0.0}; // the last value of Hold whose text was asked for
			mutable std::atomic<int> m_texts{0};
		};

		const testplugins::Descriptor& touchDescriptor()
		{
			static const testplugins::Descriptor descriptor{
				"org.gnubase.test.touch", "GNUbase Test Touch", "Turns a knob of its own on demand", false};
			return descriptor;
		}

		std::unique_ptr<testplugins::TestPlugin> createTouch(testplugins::Host& host)
		{
			return std::make_unique<Touch>(host);
		}

		// test:rescan's parameters.
		constexpr uint32_t g_rescanCommandId = 1; // 1 renames Target and asks for an Info rescan, 2 changes its value
		constexpr uint32_t g_rescanTargetId = 2;  // renamed to "After" or set to 0.75

		// test:rescan, only in this format: its Command parameter (id 1) renames Target (id 2) and asks for an Info
		// rescan, or changes Target's value and asks for a Values rescan.
		class Rescan final : public testplugins::TestPlugin
		{
		public:
			explicit Rescan(testplugins::Host& host) : TestPlugin(params()), m_host(host) {}

			void onMainThread() override
			{
				const int command = m_command.exchange(0, std::memory_order_acq_rel);
				if (command == 0)
					return;
				if (command == 1)
				{
					for (testplugins::ParamInfo& info : mutableParams())
						if (info.id == g_rescanTargetId)
						{
							info.name = "After";
							info.module = "New";
							info.unit = "New unit";
						}
					m_host.requestInfoRescan();
				}
				else
				{
					setParam(g_rescanTargetId, 0.75);
					m_host.requestValuesRescan();
				}
			}

		protected:
			void paramChanged(uint32_t id, double value) override
			{
				if (id != g_rescanCommandId)
					return;
				const int command = static_cast<int>(std::lround(value));
				if (command < 1 || command > 2)
					return;
				m_command.store(command, std::memory_order_release);
				m_host.requestCallback();
			}

		private:
			static std::vector<testplugins::ParamInfo> params()
			{
				testplugins::ParamInfo command;
				command.id = g_rescanCommandId;
				command.name = "Command";
				command.maxValue = 2.0;
				testplugins::ParamInfo target;
				target.id = g_rescanTargetId;
				target.name = "Before";
				target.module = "Old";
				target.unit = "Old unit";
				target.maxValue = 1.0;
				return {command, target};
			}

			testplugins::Host& m_host;
			std::atomic<int> m_command{0};
		};

		const testplugins::Descriptor& rescanDescriptor()
		{
			static const testplugins::Descriptor descriptor{"org.gnubase.test.rescan", "GNUbase Test Rescan",
				"Changes a parameter and asks the host to read its parameters again", false};
			return descriptor;
		}

		std::unique_ptr<testplugins::TestPlugin> createRescan(testplugins::Host& host)
		{
			return std::make_unique<Rescan>(host);
		}

		// test:editor's parameters.
		constexpr uint32_t g_editorRequestId = 1;   // 1 resize, 2 show, 3 hide, 4 closed, 5 key
		constexpr uint32_t g_editorWidthId = 2;     // the width a resize asks for
		constexpr uint32_t g_editorHeightId = 3;    // the height a resize asks for
		constexpr uint32_t g_editorDestroyedId = 4; // whether closed says the plugin destroyed its editor
		constexpr uint32_t g_editorScancodeId = 5;  // the scancode a key request sends
		constexpr uint32_t g_editorCharacterId = 6; // its character
		constexpr uint32_t g_editorModifiersId = 7; // its modifiers
		constexpr uint32_t g_editorKeyFlagsId = 8;  // 1 for a key release, 2 for a repeat (bits: up, repeat)
		constexpr uint32_t g_editorAttachId = 9;    // how long the editor takes to build its view in a parent, in ms
		constexpr uint32_t g_editorScaleId = 10; // its scale: 0 takes one and keeps its size, 1 follows it, 2 refuses
		// Where it makes its view: 0 in its parent, 1 in guiCreate, 2 there too, but only once.
		constexpr uint32_t g_editorEarlyId = 11;
		constexpr uint32_t g_editorSideId = 12;  // 1 makes a window beside the editor, which it keeps top-level
		constexpr uint32_t g_editorFixedId = 13; // 1 for an editor that can't be resized

		// test:editor, only in this format: asks its host to resize, show, hide or close its editor through the
		// HostGui extension when Request is set on its main thread.
		class EditorRequests final : public testplugins::TestPlugin
		{
		public:
			explicit EditorRequests(testplugins::Host& host) : TestPlugin(params()), m_host(host) {}

			void onMainThread() override
			{
				const int request = m_request.exchange(0, std::memory_order_acq_rel);
				if (request == 0)
					return;
				if (request == 1)
				{
					double width = 0.0;
					double height = 0.0;
					paramValue(g_editorWidthId, width);
					paramValue(g_editorHeightId, height);
					m_host.requestEditorResize(
						static_cast<uint32_t>(std::lround(width)), static_cast<uint32_t>(std::lround(height)));
				}
				else if (request == 2)
				{
					m_host.requestEditorShow();
				}
				else if (request == 3)
				{
					m_host.requestEditorHide();
				}
				else if (request == 4)
				{
					double destroyed = 0.0;
					paramValue(g_editorDestroyedId, destroyed);
					m_host.requestEditorClosed(destroyed >= 0.5);
				}
				else if (request == 5)
				{
					double scancode = 0.0;
					double character = 0.0;
					double modifiers = 0.0;
					double flags = 0.0;
					paramValue(g_editorScancodeId, scancode);
					paramValue(g_editorCharacterId, character);
					paramValue(g_editorModifiersId, modifiers);
					paramValue(g_editorKeyFlagsId, flags);
					const auto bits = static_cast<uint32_t>(std::lround(flags));
					m_host.requestEditorKey(static_cast<uint32_t>(std::lround(scancode)),
						static_cast<uint32_t>(std::lround(character)), static_cast<uint32_t>(std::lround(modifiers)),
						(bits & 1u) == 0, (bits & 2u) != 0);
				}
			}

		protected:
			void paramChanged(uint32_t id, double value) override
			{
				if (id != g_editorRequestId)
					return;
				const int request = static_cast<int>(std::lround(value));
				if (request < 1 || request > 5)
					return;
				m_request.store(request, std::memory_order_release);
				m_host.requestCallback();
			}

		private:
			static testplugins::ParamInfo param(uint32_t id, const char* name, double maximum, double defaultValue)
			{
				testplugins::ParamInfo info;
				info.id = id;
				info.name = name;
				info.maxValue = maximum;
				info.defaultValue = defaultValue;
				info.stepped = true;
				return info;
			}

			static std::vector<testplugins::ParamInfo> params()
			{
				return {param(g_editorRequestId, "Request", 5.0, 0.0), param(g_editorWidthId, "Width", 4096.0, 640.0),
					param(g_editorHeightId, "Height", 4096.0, 480.0), param(g_editorDestroyedId, "Destroyed", 1.0, 0.0),
					param(g_editorScancodeId, "Scancode", 1024.0, 0.0),
					param(g_editorCharacterId, "Character", 1114111.0, 0.0),
					param(g_editorModifiersId, "Modifiers", 15.0, 0.0),
					param(g_editorKeyFlagsId, "Key flags", 3.0, 0.0),
					param(g_editorAttachId, "Attach time", 10000.0, 0.0), param(g_editorScaleId, "Scale", 2.0, 0.0),
					param(g_editorEarlyId, "Early view", 2.0, 0.0), param(g_editorSideId, "Side window", 1.0, 0.0),
					param(g_editorFixedId, "Fixed size", 1.0, 0.0)};
			}

			testplugins::Host& m_host;
			std::atomic<int> m_request{0};
		};

		const testplugins::Descriptor& editorDescriptor()
		{
			static const testplugins::Descriptor descriptor{"org.gnubase.test.editor", "GNUbase Test Editor",
				"Asks its host to resize, show, hide and close its editor", false};
			return descriptor;
		}

		std::unique_ptr<testplugins::TestPlugin> createEditorRequests(testplugins::Host& host)
		{
			return std::make_unique<EditorRequests>(host);
		}

		// test:menu, only in this format: runs entries of its host's menu when Ask (id 1) is set on its main thread.
		// 1 runs entries 1 and 2 from onMainThread, so outside a request as from an editor, and tells the host nothing
		// after that; 2 only marks its state as changed; 3 runs entry 3 at once, in the request that sets it.
		class MenuAsker final : public testplugins::TestPlugin
		{
		public:
			explicit MenuAsker(testplugins::Host& host) : TestPlugin({askParam()}), m_host(host) {}

			void onMainThread() override
			{
				if (!m_ask.exchange(false))
					return;
				m_host.performHostMenuAction(1);
				m_host.performHostMenuAction(2);
			}

		protected:
			void paramChanged(uint32_t /*id*/, double value) override
			{
				if (value == 1.0)
				{
					m_ask = true;
					m_host.requestCallback();
				}
				else if (value == 2.0)
				{
					m_host.requestStateDirty();
				}
				else if (value == 3.0)
				{
					m_host.performHostMenuAction(3);
				}
			}

		private:
			static testplugins::ParamInfo askParam()
			{
				testplugins::ParamInfo info;
				info.id = 1;
				info.name = "Ask";
				info.maxValue = 3.0;
				info.stepped = true;
				return info;
			}

			testplugins::Host& m_host;
			std::atomic<bool> m_ask{false};
		};

		const testplugins::Descriptor& menuDescriptor()
		{
			static const testplugins::Descriptor descriptor{
				"org.gnubase.test.menu", "GNUbase Test Menu", "Runs entries of its host's menu", false};
			return descriptor;
		}

		std::unique_ptr<testplugins::TestPlugin> createMenuAsker(testplugins::Host& host)
		{
			return std::make_unique<MenuAsker>(host);
		}

		// test:hostmenu, only in this format: asks its host's parameter menu (HostContextMenu and HostMenuPopup) for
		// Gain (id 3) on its main thread, once Ask (id 1) is set: 1 populates it, 2 and 3 toggle read and write
		// automation, 4 adds Gain to the next empty quick control, 5 to quick control 3, 6 opens the Remote Control
		// Editor, 7 pops GNUbase's own menu up and 8 its menu with the plugin's own entries. Result (id 2) says in its
		// text what came of those and of the last popup closing.
		class HostMenuPlugin final : public testplugins::TestPlugin
		{
		public:
			explicit HostMenuPlugin(testplugins::Host& host)
				: TestPlugin({askParam(), resultParam(), gainParam()}), m_host(host)
			{
			}

			void onMainThread() override
			{
				const int value = m_ask.exchange(0);
				const int ask = value >= 10 ? value % 10 : value;
				if (ask <= 0)
					return;
				switch (ask)
				{
				case 1:
				{
					testplugins::HostMenuItem items[32];
					const uint32_t count = m_host.hostMenuPopulate(3, items, 32);
					m_populateCount = count;
					uint32_t disabled = 0;
					uint32_t checked = 0;
					uint32_t entries = 0;
					for (uint32_t i = 0; i < std::min<uint32_t>(count, 32); ++i)
					{
						if (items[i].kind == 0)
							++entries;
						if (!items[i].enabled)
							++disabled;
						if (items[i].checked)
							++checked;
					}
					m_populateEntries = entries;
					m_populateDisabled = disabled;
					m_populateChecked = checked;
					m_lastPerform = m_host.hostMenuCanPopup() ? 1u : 0u;
					break;
				}
				case 2:
					perform(1);
					break;
				case 3:
					perform(2);
					break;
				case 4:
					perform(4);
					break;
				case 5:
					perform(102);
					break;
				case 6:
					perform(3);
					break;
				case 7:
					m_lastPopup = m_host.hostMenuPopup(3, 12, 34) ? 1u : 0u;
					break;
				case 8:
					m_lastPopupWith = m_host.hostMenuPopUpWith(3, 56, 78);
					break;
				default:
					break;
				}
			}

			void hostMenuClosed(uint32_t popup, bool chosen, uint32_t action) override
			{
				++m_closedCount;
				m_closedPopup = popup;
				m_closedChosen = chosen ? 1u : 0u;
				m_closedAction = action;
				m_host.requestInfoRescan(); // its text changed
			}

			bool valueToText(uint32_t id, double value, char* text, size_t size) const override
			{
				if (id != 2)
					return TestPlugin::valueToText(id, value, text, size);
				const int written = std::snprintf(text, size,
					"populate %u/%u/%u/%u; popup %u/%u; perform %u/%u; closed %u p%u c%u a%u", m_populateCount.load(),
					m_populateEntries.load(), m_populateDisabled.load(), m_populateChecked.load(), m_lastPopup.load(),
					m_lastPopupWith.load(), m_lastPerform.load(), m_lastAction.load(), m_closedCount.load(),
					m_closedPopup.load(), m_closedChosen.load(), m_closedAction.load());
				return written >= 0 && static_cast<size_t>(written) < size;
			}

		protected:
			void paramChanged(uint32_t id, double value) override
			{
				if (id != 1 || value <= 0.0)
					return;
				m_ask = static_cast<int>(value);
				m_host.requestCallback();
			}

		private:
			void perform(uint32_t action)
			{
				m_lastPerform = m_host.hostMenuPerform(3, action) ? 1u : 0u;
				m_lastAction = action;
			}

			static testplugins::ParamInfo askParam()
			{
				testplugins::ParamInfo info;
				info.id = 1;
				info.name = "Ask";
				info.maxValue = 10000.0;
				info.stepped = true;
				return info;
			}
			static testplugins::ParamInfo resultParam()
			{
				testplugins::ParamInfo info;
				info.id = 2;
				info.name = "Result";
				info.maxValue = 1000000.0;
				return info;
			}
			static testplugins::ParamInfo gainParam()
			{
				testplugins::ParamInfo info;
				info.id = 3;
				info.name = "Gain";
				info.defaultValue = 0.5;
				return info;
			}

			testplugins::Host& m_host;
			std::atomic<int> m_ask{0};
			std::atomic<uint32_t> m_populateCount{0};
			std::atomic<uint32_t> m_populateEntries{0};
			std::atomic<uint32_t> m_populateDisabled{0};
			std::atomic<uint32_t> m_populateChecked{0};
			std::atomic<uint32_t> m_lastPopup{0};
			std::atomic<uint32_t> m_lastPopupWith{0};
			std::atomic<uint32_t> m_lastPerform{0};
			std::atomic<uint32_t> m_lastAction{0};
			std::atomic<uint32_t> m_closedCount{0};
			std::atomic<uint32_t> m_closedPopup{0};
			std::atomic<uint32_t> m_closedChosen{0};
			std::atomic<uint32_t> m_closedAction{0};
		};

		const testplugins::Descriptor& hostMenuDescriptor()
		{
			static const testplugins::Descriptor descriptor{
				"org.gnubase.test.hostmenu", "GNUbase Test Host Menu", "Asks its host's menu for a parameter", false};
			return descriptor;
		}

		std::unique_ptr<testplugins::TestPlugin> createHostMenuPlugin(testplugins::Host& host)
		{
			return std::make_unique<HostMenuPlugin>(host);
		}

		// test:latencyinstrument and test:plaininstrument, only in this format: instruments that play a steady tone
		// while a note is held, one delayed by its reported latency and one not, for latency compensation tests.
		constexpr uint32_t g_latencyInstrumentId = 1;

		class LatencyInstrument final : public testplugins::TestPlugin
		{
		public:
			LatencyInstrument(testplugins::Host& host, double defaultLatency)
				: TestPlugin({latencyParam(defaultLatency)}), m_host(host)
			{
			}

			void activate(double sampleRate, uint32_t maxFrames) override
			{
				TestPlugin::activate(sampleRate, maxFrames);
				double samples = 0.0;
				paramValue(g_latencyInstrumentId, samples);
				m_latency = static_cast<uint32_t>(samples);
				m_line.assign(m_latency, 0.0f);
				m_position = 0;
				m_active.store(true);
			}

			void deactivate() override { m_active.store(false); }

			void resetState() override
			{
				std::fill(m_line.begin(), m_line.end(), 0.0f);
				m_position = 0;
				m_sounding = false;
			}

			uint32_t latency() const override { return m_latency; }

		protected:
			void paramChanged(uint32_t id, double value) override
			{
				if (id == g_latencyInstrumentId && m_active.load() && static_cast<uint32_t>(value) != m_latency)
					m_host.requestRestart();
			}

			void handleEvent(const testplugins::Event& event) override
			{
				if (event.type == testplugins::EventType::NoteOn)
					m_sounding = true;
				else if (event.type == testplugins::EventType::NoteOff)
					m_sounding = false;
				else
					TestPlugin::handleEvent(event);
			}

			void render(const testplugins::ProcessBlock& block, uint32_t from, uint32_t to) override
			{
				const float tone = m_sounding ? 0.25f : 0.0f;
				if (m_latency == 0 || m_line.empty())
				{
					for (uint32_t c = 0; c < block.outputChannels; ++c)
						std::fill(block.outputs[c] + from, block.outputs[c] + to, tone);
					return;
				}
				for (uint32_t i = from; i < to; ++i)
				{
					const float out = m_line[m_position];
					m_line[m_position] = tone;
					m_position = m_position + 1 == m_latency ? 0 : m_position + 1;
					for (uint32_t c = 0; c < block.outputChannels; ++c)
						block.outputs[c][i] = out;
				}
			}

		private:
			static testplugins::ParamInfo latencyParam(double defaultValue)
			{
				testplugins::ParamInfo info;
				info.id = g_latencyInstrumentId;
				info.name = "Latency";
				info.minValue = 0.0;
				info.maxValue = 48000.0;
				info.defaultValue = defaultValue;
				info.stepped = true;
				info.unit = "samples";
				return info;
			}

			testplugins::Host& m_host;
			std::atomic<bool> m_active{false};
			uint32_t m_latency = 0;
			uint32_t m_position = 0;
			bool m_sounding = false;
			std::vector<float> m_line;
		};

		// test:slownote, only in this format: an instrument that takes 300 ms for a note at full velocity, as one that
		// loads its sounds then, and that keeps its voices when it is reset or activated again.
		class SlowNote final : public testplugins::TestPlugin
		{
		public:
			SlowNote() : TestPlugin({}) {}

		protected:
			void handleEvent(const testplugins::Event& event) override
			{
				if (event.type == testplugins::EventType::NoteOn)
				{
					if (event.value >= 1.0)
						std::this_thread::sleep_for(std::chrono::milliseconds(300));
					m_sounding = true;
				}
				else if (event.type == testplugins::EventType::NoteOff)
				{
					m_sounding = false;
				}
			}

			void render(const testplugins::ProcessBlock& block, uint32_t from, uint32_t to) override
			{
				for (uint32_t c = 0; c < block.outputChannels; ++c)
					std::fill(block.outputs[c] + from, block.outputs[c] + to, m_sounding ? 0.25f : 0.0f);
			}

		private:
			bool m_sounding = false;
		};

		const testplugins::Descriptor& slowNoteDescriptor()
		{
			static const testplugins::Descriptor descriptor{"org.gnubase.test.slownote", "GNUbase Test Slow Note",
				"Plays a steady tone while a note is held, and takes 300 ms for one at full velocity", true};
			return descriptor;
		}

		std::unique_ptr<testplugins::TestPlugin> createSlowNote(testplugins::Host& /*host*/)
		{
			return std::make_unique<SlowNote>();
		}

		const testplugins::Descriptor& latencyInstrumentDescriptor()
		{
			static const testplugins::Descriptor descriptor{"org.gnubase.test.latencyinstrument",
				"GNUbase Test Latency Instrument", "Plays a steady tone while a note is held, delayed by its latency",
				true};
			return descriptor;
		}

		std::unique_ptr<testplugins::TestPlugin> createLatencyInstrument(testplugins::Host& host)
		{
			return std::make_unique<LatencyInstrument>(host, 128.0);
		}

		// test:multioutput: the latency instrument with two further outputs (Entry::moreOutputs).
		const testplugins::Descriptor& multiOutputDescriptor()
		{
			static const testplugins::Descriptor descriptor{"org.gnubase.test.multioutput", "GNUbase Test Multi Output",
				"Plays a steady tone on its active outputs while a note is held", true};
			return descriptor;
		}

		// The same with other outputs flagged as main ones (Entry::mainOutputs): all, as many VST3 instruments do,
		// none, or the second.
		const testplugins::Descriptor& allMainDescriptor()
		{
			static const testplugins::Descriptor descriptor{"org.gnubase.test.multioutputallmain",
				"GNUbase Test All Main", "Multi Output with every output flagged as a main one", true};
			return descriptor;
		}

		const testplugins::Descriptor& noMainDescriptor()
		{
			static const testplugins::Descriptor descriptor{"org.gnubase.test.multioutputnomain",
				"GNUbase Test No Main", "Multi Output with no output flagged as a main one", true};
			return descriptor;
		}

		const testplugins::Descriptor& secondMainDescriptor()
		{
			static const testplugins::Descriptor descriptor{"org.gnubase.test.multioutputsecondmain",
				"GNUbase Test Second Main", "Multi Output with its second output flagged as the main one", true};
			return descriptor;
		}

		const testplugins::Descriptor& plainInstrumentDescriptor()
		{
			static const testplugins::Descriptor descriptor{"org.gnubase.test.plaininstrument",
				"GNUbase Test Plain Instrument", "Plays a steady tone while a note is held, with no latency", true};
			return descriptor;
		}

		std::unique_ptr<testplugins::TestPlugin> createPlainInstrument(testplugins::Host& host)
		{
			return std::make_unique<LatencyInstrument>(host, 0.0);
		}

		// test:reportedlatency, only in this format: an effect that passes its input through and reports the latency
		// its parameter had when it was activated, whatever number that is. It delays nothing and allocates nothing by
		// it, so it can report more than any host takes.
		class ReportedLatency final : public testplugins::TestPlugin
		{
		public:
			ReportedLatency() : TestPlugin({latencyParam()}) {}

			void activate(double sampleRate, uint32_t maxFrames) override
			{
				TestPlugin::activate(sampleRate, maxFrames);
				double samples = 0.0;
				paramValue(g_latencyInstrumentId, samples);
				m_latency = static_cast<uint32_t>(samples);
			}

			uint32_t latency() const override { return m_latency; }

		private:
			static testplugins::ParamInfo latencyParam()
			{
				testplugins::ParamInfo info;
				info.id = g_latencyInstrumentId;
				info.name = "Latency";
				info.minValue = 0.0;
				info.maxValue = 4294967295.0;
				info.defaultValue = 64.0;
				info.stepped = true;
				info.unit = "samples";
				return info;
			}

			uint32_t m_latency = 0;
		};

		const testplugins::Descriptor& reportedLatencyDescriptor()
		{
			static const testplugins::Descriptor descriptor{"org.gnubase.test.reportedlatency",
				"GNUbase Test Reported Latency", "Reports the latency its parameter says, without delaying anything",
				false};
			return descriptor;
		}

		std::unique_ptr<testplugins::TestPlugin> createReportedLatency(testplugins::Host& /*host*/)
		{
			return std::make_unique<ReportedLatency>();
		}

		// test:gateinstrument, only in this format: an instrument that lets its side-chain input through only while a
		// note is held.
		class GateInstrument final : public testplugins::TestPlugin
		{
		public:
			GateInstrument() : TestPlugin({}) {}

			void resetState() override { m_open = false; }

		protected:
			void handleEvent(const testplugins::Event& event) override
			{
				if (event.type == testplugins::EventType::NoteOn)
					m_open = true;
				else if (event.type == testplugins::EventType::NoteOff)
					m_open = false;
				else
					TestPlugin::handleEvent(event);
			}

			void render(const testplugins::ProcessBlock& block, uint32_t from, uint32_t to) override
			{
				for (uint32_t c = 0; c < block.outputChannels; ++c)
					if (m_open && block.sidechain != nullptr && c < block.sidechainChannels)
						std::copy(block.sidechain[c] + from, block.sidechain[c] + to, block.outputs[c] + from);
					else
						std::fill(block.outputs[c] + from, block.outputs[c] + to, 0.0f);
			}

		private:
			bool m_open = false;
		};

		const testplugins::Descriptor& gateInstrumentDescriptor()
		{
			static const testplugins::Descriptor descriptor{"org.gnubase.test.gateinstrument",
				"GNUbase Test Gate Instrument", "Outputs its side-chain input while a note is held", true, false, true};
			return descriptor;
		}

		std::unique_ptr<testplugins::TestPlugin> createGateInstrument(testplugins::Host& /*host*/)
		{
			return std::make_unique<GateInstrument>();
		}

		// test:remotepage and test:noremote: instruments with three parameters, the first with a remote controls page
		// of its own (Gamma, none, Alpha), the second without the extension (its first 8 parameters are used).
		std::vector<testplugins::ParamInfo> remoteControlParams()
		{
			const auto param = [](uint32_t id, const char* name, double defaultValue)
			{
				testplugins::ParamInfo info;
				info.id = id;
				info.name = name;
				info.maxValue = 1.0;
				info.defaultValue = defaultValue;
				return info;
			};
			return {param(1, "Alpha", 0.25), param(2, "Beta", 0.5), param(3, "Gamma", 0.75)};
		}

		std::unique_ptr<testplugins::TestPlugin> createRemotePage(testplugins::Host& /*host*/)
		{
			return std::make_unique<testplugins::TestPlugin>(remoteControlParams());
		}

		const testplugins::Descriptor& remotePageDescriptor()
		{
			static const testplugins::Descriptor descriptor{"org.gnubase.test.remotepage", "GNUbase Test Remote Page",
				"An instrument with a remote controls page", true};
			return descriptor;
		}

		const testplugins::Descriptor& noRemoteDescriptor()
		{
			static const testplugins::Descriptor descriptor{
				"org.gnubase.test.noremote", "GNUbase Test No Remote", "An instrument without remote controls", true};
			return descriptor;
		}

		// test:notutf8, only in this format: an instrument whose every text has a Latin-1 byte, which is no valid
		// UTF-8, as an old plugin's may. Its vendor, a feature and the texts that this format gives every plugin itself
		// have one too (isLatin1).
		class NotUtf8 final : public testplugins::TestPlugin
		{
		public:
			NotUtf8() : TestPlugin({param()}) {}

			std::string notePortName() const override { return "T\xF6ne"; }
			bool valueToText(uint32_t /*id*/, double /*value*/, char* text, size_t size) const override
			{
				return std::snprintf(text, size, "%s", "gro\xDF") > 0;
			}
			std::vector<testplugins::Preset> presets() const override
			{
				// The second one's key isn't valid either, so no text can name it.
				return {{"H\xF6rner", "horns", "Bl\xE4ser"}, {"Fl\xF6ten", "fl\xF6ten", "Bl\xE4ser"}};
			}

		private:
			static testplugins::ParamInfo param()
			{
				testplugins::ParamInfo info;
				info.id = 1;
				info.name = "H\xF6he";
				info.unit = "\xB5s";
				info.module = "Ger\xE4t";
				return info;
			}
		};

		const testplugins::Descriptor& notUtf8Descriptor()
		{
			static const testplugins::Descriptor descriptor{
				"org.gnubase.test.notutf8", "GNUbase Test Fl\xFCgel", "Has texts that aren't UTF-8", true};
			return descriptor;
		}

		std::unique_ptr<testplugins::TestPlugin> createNotUtf8(testplugins::Host& /*host*/)
		{
			return std::make_unique<NotUtf8>();
		}

		// test:activatecrash: crashes while it is activated for a sample rate below 48 kHz, and refuses one above. Its
		// state is how often it was activated, which loading a state doesn't change.
		class ActivateCrash final : public testplugins::TestPlugin
		{
		public:
			ActivateCrash() : TestPlugin({}) {}

			void activate(double sampleRate, uint32_t maxFrames) override
			{
				if (sampleRate < 48000.0)
					testplugins::crashNow();
				TestPlugin::activate(sampleRate, maxFrames);
				++m_activations;
			}
			std::vector<uint8_t> saveState() const override { return {m_activations}; }
			bool loadState(const uint8_t* /*data*/, size_t /*size*/) override { return true; }

		private:
			uint8_t m_activations = 0;
		};

		const testplugins::Descriptor& activateCrashDescriptor()
		{
			static const testplugins::Descriptor descriptor{"org.gnubase.test.activatecrash",
				"GNUbase Test Activate Crash", "Crashes while it is activated below 48 kHz", false};
			return descriptor;
		}

		std::unique_ptr<testplugins::TestPlugin> createActivateCrash(testplugins::Host& /*host*/)
		{
			return std::make_unique<ActivateCrash>();
		}

		// test:manyparams: more parameters than a block or a flush has room for (remote::g_maxEvents). The parameters
		// 1 to 5000 do nothing; Stall (id 0) set in a block makes the block wait until the plugin's state was saved
		// once, for that many milliseconds at most.
		class ManyParams final : public testplugins::TestPlugin
		{
		public:
			ManyParams() : TestPlugin(params()) {}

			void process(const testplugins::ProcessBlock& block) override
			{
				m_inBlock = true;
				TestPlugin::process(block);
				m_inBlock = false;
			}
			std::vector<uint8_t> saveState() const override
			{
				std::vector<uint8_t> state = TestPlugin::saveState();
				m_saved = true;
				return state;
			}

		protected:
			void paramChanged(uint32_t id, double value) override
			{
				if (id == 0 && m_inBlock)
					waitFor([this] { return m_saved.load(); }, std::chrono::duration<double, std::milli>(value));
			}

		private:
			static std::vector<testplugins::ParamInfo> params()
			{
				std::vector<testplugins::ParamInfo> params(5001);
				for (uint32_t i = 0; i < params.size(); ++i)
				{
					params[i].id = i;
					params[i].name = i == 0 ? "Stall" : "Parameter";
					params[i].maxValue = 10000.0;
				}
				return params;
			}

			std::atomic<bool> m_inBlock{false};
			mutable std::atomic<bool> m_saved{false};
		};

		const testplugins::Descriptor& manyParamsDescriptor()
		{
			static const testplugins::Descriptor descriptor{
				"org.gnubase.test.manyparams", "GNUbase Test Many Parameters", "Has 5001 parameters", false};
			return descriptor;
		}

		std::unique_ptr<testplugins::TestPlugin> createManyParams(testplugins::Host& /*host*/)
		{
			return std::make_unique<ManyParams>();
		}

		// test:lateparams: its state has the parameter values its last block had, as a VST3 processor's does. Hold
		// (id 8) makes one call on its main thread slow: 1 the next saveState, and 2 a values rescan it asks for; both
		// ask to be processed, which tells a test that they began, and wait for the next block with audio. Hold 3 in a
		// block holds that block until the host asks for the text of Hold above 3, and a state may name a file after
		// the values, in UTF-8, and the plugin saves the name with its own: loading such a state waits until the file
		// is gone, for 2 minutes at most, and creates a file next to it that says loading began.
		class LateParams final : public testplugins::TestPlugin
		{
		public:
			explicit LateParams(testplugins::Host& host) : TestPlugin(params()), m_host(host) {}

			void process(const testplugins::ProcessBlock& block) override
			{
				TestPlugin::process(block);
				int held = 3;
				if (m_hold.compare_exchange_strong(held, 0))
					waitFor(
						[this] { return m_released.load(std::memory_order_acquire) > 3.0; }, std::chrono::minutes(2));
				takeOver();
				++m_blocks;
			}
			bool valueToText(uint32_t id, double value, char* text, size_t size) const override
			{
				if (id == 8)
					m_released.store(value, std::memory_order_release);
				return TestPlugin::valueToText(id, value, text, size);
			}
			std::vector<uint8_t> saveState() const override
			{
				hold(1);
				std::vector<uint8_t> state(m_processed.begin(), m_processed.end());
				state.insert(state.end(), m_gate.begin(), m_gate.end());
				return state;
			}
			bool loadState(const uint8_t* data, size_t size) override
			{
				if (size < m_processed.size())
					return false;
				for (uint32_t i = 0; i < m_processed.size(); ++i)
					setParam(i + 1, data[i]);
				m_hold = 0;
				takeOver();
				m_gate.assign(data + m_processed.size(), data + size);
				if (!m_gate.empty())
				{
					const std::filesystem::path path = std::filesystem::u8path(m_gate);
					const std::filesystem::path entered = std::filesystem::u8path(m_gate + ".entered");
					std::error_code error;
					if (std::filesystem::exists(path, error))
						std::ofstream(entered, std::ios::binary).close();
					waitFor(
						[path]
						{
							std::error_code check;
							return !std::filesystem::exists(path, check);
						},
						std::chrono::minutes(2));
					std::filesystem::remove(entered, error);
				}
				return true;
			}
			// What a rescan reads after the parameter values.
			uint32_t latency() const override
			{
				hold(2);
				return 0;
			}

		protected:
			void paramChanged(uint32_t id, double value) override
			{
				if (id != 8)
					return;
				m_hold = static_cast<int>(value);
				if (m_hold == 2)
					m_host.requestValuesRescan();
			}

		private:
			void hold(int what) const
			{
				if (!m_hold.compare_exchange_strong(what, 0))
					return;
				const uint32_t blocks = m_blocks;
				m_host.requestProcess();
				waitFor([this, blocks] { return m_blocks != blocks; }, std::chrono::seconds(10));
			}
			static std::vector<testplugins::ParamInfo> params()
			{
				std::vector<testplugins::ParamInfo> params(8);
				for (uint32_t i = 0; i < params.size(); ++i)
				{
					params[i].id = i + 1;
					params[i].name = i == 7 ? "Hold" : "Parameter";
					params[i].maxValue = 255.0;
				}
				return params;
			}
			void takeOver()
			{
				for (uint32_t i = 0; i < m_processed.size(); ++i)
				{
					double value = 0.0;
					paramValue(i + 1, value);
					m_processed[i] = static_cast<uint8_t>(value);
				}
			}

			testplugins::Host& m_host;
			std::array<std::atomic<uint8_t>, 8> m_processed{};
			std::atomic<uint32_t> m_blocks{0};
			mutable std::atomic<int> m_hold{0};
			mutable std::atomic<double> m_released{0.0};
			std::string m_gate; // main thread: the file whose removal ends the loading of its state, or none
		};

		const testplugins::Descriptor& lateParamsDescriptor()
		{
			static const testplugins::Descriptor descriptor{"org.gnubase.test.lateparams",
				"GNUbase Test Late Parameters", "Saves the parameter values of its last block", false};
			return descriptor;
		}

		std::unique_ptr<testplugins::TestPlugin> createLateParams(testplugins::Host& host)
		{
			return std::make_unique<LateParams>(host);
		}

		// test:reorder: parameters listed in an order that isn't by id, and a state load that changes the list to
		// another such order. Stall (id 20) over 0 makes one block take longer than the test's offline deadline.
		class Reorder final : public testplugins::TestPlugin
		{
		public:
			Reorder() : TestPlugin(params()) {}

			void process(const testplugins::ProcessBlock& block) override
			{
				TestPlugin::process(block);
				double stall = 0.0;
				if (paramValue(g_stallId, stall) && stall >= 1.0)
				{
					setParam(g_stallId, 0.0);
					std::this_thread::sleep_for(std::chrono::milliseconds(300));
				}
			}
			bool loadState(const uint8_t* data, size_t size) override
			{
				if (data == nullptr || size != 2 * sizeof(double))
					return false;
				double first = 0.0;
				double second = 0.0;
				std::memcpy(&first, data, sizeof(double));
				std::memcpy(&second, data + sizeof(double), sizeof(double));
				mutableParams().resize(2); // the list becomes 50, then 10
				setParam(g_firstId, first);
				setParam(g_secondId, second);
				return true;
			}

		private:
			static constexpr uint32_t g_firstId = 50;  // Value
			static constexpr uint32_t g_secondId = 10; // Other
			static constexpr uint32_t g_stallId = 20;  // Stall

			static std::vector<testplugins::ParamInfo> params()
			{
				auto param = [](uint32_t id, const char* name, double maximum)
				{
					testplugins::ParamInfo info;
					info.id = id;
					info.name = name;
					info.maxValue = maximum;
					return info;
				};
				return {param(g_firstId, "Value", 100.0), param(g_secondId, "Other", 100.0),
					param(g_stallId, "Stall", 1.0)};
			}
		};

		const testplugins::Descriptor& reorderDescriptor()
		{
			static const testplugins::Descriptor descriptor{"org.gnubase.test.reorder", "GNUbase Test Reorder",
				"Changes the order of its parameters when it loads a state", false};
			return descriptor;
		}

		std::unique_ptr<testplugins::TestPlugin> createReorder(testplugins::Host& /*host*/)
		{
			return std::make_unique<Reorder>();
		}

		// Whether this thread is a COM apartment for windows, which file dialogs and drag and drop need. Always true
		// where there is no COM.
		bool hasComApartment()
		{
#ifdef _WIN32
			APTTYPE type = APTTYPE_CURRENT;
			APTTYPEQUALIFIER qualifier = APTTYPEQUALIFIER_NONE;
			return CoGetApartmentType(&type, &qualifier) == S_OK && (type == APTTYPE_STA || type == APTTYPE_MAINSTA);
#else
			return true;
#endif
		}

		// test:mainloop, only in this format: posts work to its main thread when it is made, as a message to a window
		// of its own on Windows and a block for the main run loop on macOS, and sets its parameter once that ran.
		class MainLoop final : public testplugins::TestPlugin
		{
		public:
			explicit MainLoop(testplugins::Host& host) : TestPlugin({ranParam()}), m_host(host)
			{
#ifdef _WIN32
				WNDCLASSEXW window = {};
				window.cbSize = sizeof(window);
				window.lpfnWndProc = &MainLoop::procedure;
				window.hInstance = GetModuleHandleW(nullptr);
				window.lpszClassName = L"GNUbaseTestMainLoop";
				RegisterClassExW(&window); // fails for the second plugin, which uses the first one's
				m_window = CreateWindowExW(
					0, window.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, window.hInstance, nullptr);
				SetWindowLongPtrW(m_window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
				PostMessageW(m_window, WM_APP, 0, 0);
#endif
#ifdef __APPLE__
				const std::weak_ptr<MainLoop*> self = m_self;
				CFRunLoopPerformBlock(CFRunLoopGetMain(), kCFRunLoopDefaultMode, ^{
				  if (const std::shared_ptr<MainLoop*> plugin = self.lock())
					  (*plugin)->ran();
				});
#endif
			}

			~MainLoop() override
			{
#ifdef _WIN32
				DestroyWindow(m_window);
#endif
			}

			MainLoop(const MainLoop&) = delete;
			MainLoop& operator=(const MainLoop&) = delete;
			MainLoop(MainLoop&&) = delete;
			MainLoop& operator=(MainLoop&&) = delete;

		private:
			static testplugins::ParamInfo ranParam()
			{
				testplugins::ParamInfo info;
				info.id = 1;
				info.name = "Ran";
				return info;
			}

			void ran()
			{
				setParam(1, 1.0);
				m_host.requestValuesRescan();
			}

#ifdef _WIN32
			static LRESULT CALLBACK procedure(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
			{
				if (message != WM_APP)
					return DefWindowProcW(window, message, wParam, lParam);
				reinterpret_cast<MainLoop*>(GetWindowLongPtrW(window, GWLP_USERDATA))->ran();
				return 0;
			}

			HWND m_window = nullptr;
#endif
#ifdef __APPLE__
			std::shared_ptr<MainLoop*> m_self =
				std::make_shared<MainLoop*>(this); // for the block, which may outlive it
#endif
			testplugins::Host& m_host;
		};

		// test:patch and test:patchsynth, only in this format: an effect and an instrument that choose another patch
		// each time their editor is shown, as a user does there. The patch is no parameter: the plugin only marks its
		// state as changed. It also sets the plugin's level, without telling the host. The state is "P", the patches
		// chosen so far as a byte each, then the level in percent. The output is a constant, the level for each patch
		// chosen. The synth names one key after the patch chosen last (NoteNames), and tells that only with
		// HostNoteNames. Shown as a floating window, the editor chooses no patch: it turns the level's knob to 0.75,
		// which the next block tells the host.
		class Patch final : public testplugins::TestPlugin
		{
		public:
			explicit Patch(testplugins::Host& host) : TestPlugin({levelParam()}), m_host(host) {}

			void choose()
			{
				m_patches.push_back(static_cast<uint8_t>(m_patches.size() + 1));
				m_chosen = static_cast<int>(m_patches.size());
				setParam(1, 0.25);
				m_host.requestStateDirty();
			}

			void turn()
			{
				setParam(1, g_patchTurned);
				m_turned = true;
			}

			int chosen() const { return m_chosen.load(); }

			void process(const testplugins::ProcessBlock& block) override
			{
				TestPlugin::process(block);
				if (block.outEvents == nullptr || !m_turned.exchange(false))
					return;
				testplugins::Event event;
				event.type = testplugins::EventType::ParamValue;
				event.paramId = 1;
				event.value = g_patchTurned;
				block.outEvents->push(event);
			}

			std::vector<uint8_t> saveState() const override
			{
				std::vector<uint8_t> state{'P'};
				state.insert(state.end(), m_patches.begin(), m_patches.end());
				double level = 0.0;
				paramValue(1, level);
				state.push_back(static_cast<uint8_t>(std::lround(level * 100.0)));
				return state;
			}

			bool loadState(const uint8_t* data, size_t size) override
			{
				if (size < 2 || data[0] != 'P')
					return false;
				m_patches.assign(data + 1, data + size - 1);
				m_chosen = static_cast<int>(m_patches.size());
				setParam(1, data[size - 1] / 100.0);
				return true;
			}

		protected:
			void render(const testplugins::ProcessBlock& block, uint32_t from, uint32_t to) override
			{
				double level = 0.0;
				paramValue(1, level);
				for (uint32_t channel = 0; channel < block.outputChannels; ++channel)
					std::fill(block.outputs[channel] + from, block.outputs[channel] + to,
						static_cast<float>(level * m_chosen.load()));
			}

		private:
			static constexpr double g_patchTurned = 0.75;

			static testplugins::ParamInfo levelParam()
			{
				testplugins::ParamInfo info;
				info.id = 1;
				info.name = "Level";
				info.defaultValue = 0.5;
				return info;
			}

			testplugins::Host& m_host;
			std::vector<uint8_t> m_patches;
			std::atomic<int> m_chosen{0}; // how many, for the audio thread
			std::atomic<bool> m_turned{false};
		};

		const testplugins::Descriptor& patchDescriptor()
		{
			static const testplugins::Descriptor descriptor{
				"org.gnubase.test.patch", "GNUbase Test Patch", "Chooses a patch when its editor is shown", false};
			return descriptor;
		}

		const testplugins::Descriptor& patchSynthDescriptor()
		{
			static const testplugins::Descriptor descriptor{"org.gnubase.test.patchsynth", "GNUbase Test Patch Synth",
				"Chooses a patch when its editor is shown", true};
			return descriptor;
		}

		std::unique_ptr<testplugins::TestPlugin> createPatch(testplugins::Host& host)
		{
			return std::make_unique<Patch>(host);
		}

		const testplugins::Descriptor& mainLoopDescriptor()
		{
			static const testplugins::Descriptor descriptor{
				"org.gnubase.test.mainloop", "GNUbase Test Main Loop", "Posts work to its main thread", false};
			return descriptor;
		}

		std::unique_ptr<testplugins::TestPlugin> createMainLoop(testplugins::Host& host)
		{
			return std::make_unique<MainLoop>(host);
		}

		const std::array g_entries{
			Entry{"analyzer", testplugins::analyzerPluginDescriptor, testplugins::analyzerCreatePlugin},
			Entry{"gain", testplugins::gainPluginDescriptor, testplugins::gainCreatePlugin},
			Entry{"synth", testplugins::synthPluginDescriptor, testplugins::synthCreatePlugin},
			Entry{"latency", testplugins::latencyPluginDescriptor, testplugins::latencyCreatePlugin},
			Entry{"paramstress", testplugins::paramstressPluginDescriptor, testplugins::paramstressCreatePlugin},
			Entry{"crash", testplugins::crashPluginDescriptor, testplugins::crashCreatePlugin},
			Entry{"hang", testplugins::hangPluginDescriptor, testplugins::hangCreatePlugin},
			Entry{"stateblob", testplugins::stateblobPluginDescriptor, testplugins::stateblobCreatePlugin},
			Entry{"stall", stallDescriptor, createStall, true, true, g_voiceCountId, g_trackChannelsId, g_valueId,
				g_sidechainId, false, g_lowLatencyId},
			Entry{"textstall", textStallDescriptor, createTextStall},
			Entry{"flood", floodDescriptor, createFlood},
			Entry{"sidechain", testplugins::sidechainPluginDescriptor, testplugins::sidechainCreatePlugin, false, false,
				0, 0, 0, 0, true},
			Entry{"sidechainprobe", sideChainProbeDescriptor, createSideChainProbe, false, false, 0, 0, 0,
				g_sidechainId, true},
			Entry{"sidechainprobelive", sideChainProbeDescriptor, createSideChainProbe, false, true, 0, 0, 0,
				g_sidechainId, true},
			Entry{"sidechaininstrument", testplugins::sidechaininstrumentPluginDescriptor,
				testplugins::sidechaininstrumentCreatePlugin, false, false, 0, 0, 0, 0, true},
			Entry{"twosidechains", testplugins::sidechainPluginDescriptor, testplugins::sidechainCreatePlugin, false,
				false, 0, 0, 0, 0, true, 0, true, false, {}, false, {true, false, false}, 0.0, 2, 0, {}, true},
			Entry{"twosidechaininstrument", testplugins::sidechaininstrumentPluginDescriptor,
				testplugins::sidechaininstrumentCreatePlugin, false, false, 0, 0, 0, 0, true, 0, true, false, {}, false,
				{true, false, false}, 0.0, 2, 0, {}, true},
			Entry{"gateinstrument", gateInstrumentDescriptor, createGateInstrument, false, false, 0, 0, 0, 0, true},
			Entry{"rescan", rescanDescriptor, createRescan},
			Entry{"activatecrash", activateCrashDescriptor, createActivateCrash, false, false, 0, 0, 0, 0, false, 0,
				true, false, {}, false, {true, false, false}, 48000.0},
			Entry{"manyparams", manyParamsDescriptor, createManyParams},
			Entry{"lateparams", lateParamsDescriptor, createLateParams},
			Entry{"reorder", reorderDescriptor, createReorder},
			Entry{"toowide", testplugins::gainPluginDescriptor, testplugins::gainCreatePlugin, false, false, 0, 0, 0, 0,
				false, 0, true, false, {}, false, {true, false, false}, 0.0, 300},
			Entry{"mainloop", mainLoopDescriptor, createMainLoop},
			Entry{"patch", patchDescriptor, createPatch},
			Entry{"patchsynth", patchSynthDescriptor, createPatch},
			Entry{"touch", touchDescriptor, createTouch},
			Entry{"editor", editorDescriptor, createEditorRequests},
			Entry{"menu", menuDescriptor, createMenuAsker},
			Entry{"hostmenu", hostMenuDescriptor, createHostMenuPlugin},
			Entry{"latencyinstrument", latencyInstrumentDescriptor, createLatencyInstrument},
			Entry{"plaininstrument", plainInstrumentDescriptor, createPlainInstrument},
			Entry{"slownote", slowNoteDescriptor, createSlowNote},
			Entry{"remotepage", remotePageDescriptor, createRemotePage, false, false, 0, 0, 0, 0, false, 0, true, true,
				{3, 0, 1, 0, 0, 0, 0, 0}},
			Entry{"noremote", noRemoteDescriptor, createRemotePage, false, false, 0, 0, 0, 0, false, 0, false},
			Entry{"multioutput", multiOutputDescriptor, createLatencyInstrument, false, false, 0, 0, 0, 0, false, 0,
				true, false, {}, true},
			Entry{"switchcrash", multiOutputDescriptor, createLatencyInstrument, false, false, 0, 0, 0, 0, false, 0,
				true, false, {}, true, {true, false, false}, 0.0, 2, g_latencyInstrumentId},
			Entry{"multioutputallmain", allMainDescriptor, createLatencyInstrument, false, false, 0, 0, 0, 0, false, 0,
				true, false, {}, true, {true, true, true}},
			Entry{"multioutputnomain", noMainDescriptor, createLatencyInstrument, false, false, 0, 0, 0, 0, false, 0,
				true, false, {}, true, {false, false, false}},
			Entry{"multioutputsecondmain", secondMainDescriptor, createLatencyInstrument, false, false, 0, 0, 0, 0,
				false, 0, true, false, {}, true, {false, true, false}},
			Entry{"reportedlatency", reportedLatencyDescriptor, createReportedLatency},
			Entry{"notutf8", notUtf8Descriptor, createNotUtf8},
			// 0xffffffff + 2 + 1 channels: 2 for a sum of 32 bits.
			Entry{"wrapports", multiOutputDescriptor, createLatencyInstrument, false, false, 0, 0, 0, 0, false, 0, true,
				false, {}, true, {true, false, false}, 0.0, 0xffffffff},
			// 2 + 2 + 1 channels until it is activated, then 0xffffffff + 2 + 4: 5 again for a sum of 32 bits.
			Entry{"wrapactiveports", multiOutputDescriptor, createLatencyInstrument, false, false, 0, 0, 0, 0, false, 0,
				true, false, {}, true, {true, false, false}, 0.0, 2, 0, {0xffffffff, 2, 4}},
		};

		bool isLatin1(const Entry& entry)
		{
			return entry.create == createNotUtf8;
		}

		Descriptor describe(const Entry& entry)
		{
			const testplugins::Descriptor& own = entry.descriptor();
			Descriptor descriptor;
			descriptor.id = std::string("test:") + entry.name;
			descriptor.format = "test";
			descriptor.formatId = own.id;
			descriptor.name = own.name;
			descriptor.vendor = "GNUbase";
			descriptor.version = "1";
			if (own.instrument)
				descriptor.features = {"instrument"};
			else if (own.analyzer)
				descriptor.features = {"analyzer"};
			else
				descriptor.features = {"audio-effect"};
			if (isLatin1(entry))
			{
				descriptor.vendor = "Kl\xE4nge";
				descriptor.version = "1\xBD";
				descriptor.features.emplace_back("fl\xFCgel");
			}
			// The gain says that it supports 64-bit float processing, which hosts ask of an instance (#117).
			descriptor.doublePrecision = std::string_view(entry.name) == "gain";
			return descriptor;
		}

		bool isPerNote(const Event& event)
		{
			return event.noteId != -1 || event.key != -1;
		}

		EventType noteType(testplugins::EventType type)
		{
			switch (type)
			{
			case testplugins::EventType::NoteOn:
				return EventType::NoteOn;
			case testplugins::EventType::NoteOff:
				return EventType::NoteOff;
			default:
				return EventType::NoteEnd;
			}
		}

		// The block's events as the test plugins see them.
		class EventInput final : public testplugins::EventInput
		{
		public:
			explicit EventInput(const EventList& events) : m_events(events) {}

			uint32_t size() const override { return static_cast<uint32_t>(m_events.size()); }

			bool get(uint32_t index, testplugins::Event& event) const override
			{
				const Event& from = m_events[index];
				if (from.space != g_coreEventSpace)
					return false;
				event.time = from.offset;
				switch (from.type)
				{
				case EventType::NoteOn:
				case EventType::NoteOff:
					event.type = from.type == EventType::NoteOn ? testplugins::EventType::NoteOn
																: testplugins::EventType::NoteOff;
					event.noteId = from.noteId;
					event.port = from.port;
					event.channel = from.channel;
					event.key = from.key;
					event.value = from.value;
					return true;
				case EventType::ParamValue:
					if (isPerNote(from))
						return false;
					event.type = testplugins::EventType::ParamValue;
					event.paramId = from.param;
					event.value = from.value;
					return true;
				default:
					return false;
				}
			}

		private:
			const EventList& m_events;
		};

		class EventOutput final : public testplugins::EventOutput
		{
		public:
			explicit EventOutput(EventList& events) : m_events(events) {}

			bool push(const testplugins::Event& event) override
			{
				Event to;
				to.offset = event.time;
				switch (event.type)
				{
				case testplugins::EventType::NoteOn:
				case testplugins::EventType::NoteOff:
				case testplugins::EventType::NoteEnd:
					to.type = noteType(event.type);
					to.noteId = event.noteId;
					to.port = event.port;
					to.channel = event.channel;
					to.key = event.key;
					to.value = event.value;
					break;
				case testplugins::EventType::ParamValue:
					to.type = EventType::ParamValue;
					to.param = event.paramId;
					to.value = event.value;
					break;
				case testplugins::EventType::GestureBegin:
				case testplugins::EventType::GestureEnd:
					to.type = event.type == testplugins::EventType::GestureBegin ? EventType::ParamGestureBegin
																				 : EventType::ParamGestureEnd;
					to.param = event.paramId;
					break;
				}
				return m_events.push(to);
			}

		private:
			EventList& m_events;
		};

#ifdef __linux__
		// An editor's X11 window, as plugins make them: over a connection to the X server of its own, whose file
		// descriptor the host watches. It paints an orange area with a blue square in its bottom right corner, once the
		// host says that the server asked for that. A parent makes it a view in that window; without one it is a
		// floating editor's own, where no monitor shows it.
		class X11View
		{
		public:
			X11View(const WindowHandle& parent, const std::string& title, uint32_t width, uint32_t height,
				HostFileDescriptors* host)
				: m_display(XOpenDisplay(nullptr)), m_host(host), m_width(width), m_height(height)
			{
				if (m_display == nullptr)
					return; // the host has no frames either then
				XSetWindowAttributes attributes = {};
				attributes.event_mask = ExposureMask;
				attributes.override_redirect = True;
				const bool floating = parent.handle == 0;
				const int position = floating ? -32000 : 0;
				m_window = XCreateWindow(m_display,
					floating ? DefaultRootWindow(m_display) : static_cast<Window>(parent.handle), position, position,
					width, height, 0, CopyFromParent, InputOutput, nullptr, CWEventMask | CWOverrideRedirect,
					&attributes);
				XStoreName(m_display, m_window, title.c_str());
				if (!floating)
					XMapWindow(m_display, m_window);
				// Tests look for the window over a connection of their own, whose requests can overtake this one's.
				XSync(m_display, False);
				if (m_host != nullptr)
					m_host->registerFileDescriptor(ConnectionNumber(m_display), FileDescriptorRead);
				handleEvents(); // that came with the answer: the file descriptor no longer tells of them
			}
			~X11View()
			{
				if (m_display == nullptr)
					return;
				if (m_host != nullptr)
					m_host->unregisterFileDescriptor(ConnectionNumber(m_display));
				XCloseDisplay(m_display); // and with it the window
			}
			X11View(const X11View&) = delete;
			X11View& operator=(const X11View&) = delete;
			X11View(X11View&&) = delete;
			X11View& operator=(X11View&&) = delete;

			void resize(uint32_t width, uint32_t height)
			{
				if (m_display == nullptr)
					return;
				m_width = width;
				m_height = height;
				XResizeWindow(m_display, m_window, width, height);
				XFlush(m_display);
			}

			void setOwner(const WindowHandle& owner)
			{
				if (m_display == nullptr)
					return;
				XSetTransientForHint(m_display, m_window, static_cast<Window>(owner.handle));
				XFlush(m_display);
			}

			void show(bool shown)
			{
				if (m_display == nullptr)
					return;
				if (shown)
					XMapWindow(m_display, m_window);
				else
					XUnmapWindow(m_display, m_window);
				XSync(m_display, False);
			}

			void handleEvents()
			{
				while (m_display != nullptr && XPending(m_display) > 0)
				{
					XEvent event = {};
					XNextEvent(m_display, &event);
					if (event.type != Expose || event.xexpose.count != 0)
						continue;
					GC context = DefaultGC(m_display, DefaultScreen(m_display));
					XSetForeground(m_display, context, 0xFF8000);
					XFillRectangle(m_display, m_window, context, 0, 0, m_width, m_height);
					XSetForeground(m_display, context, 0x0040FF);
					XFillRectangle(m_display, m_window, context, static_cast<int>(m_width) - 32,
						static_cast<int>(m_height) - 32, 32, 32);
					XFlush(m_display);
				}
			}

		private:
			Display* m_display = nullptr;
			Window m_window = None;
			HostFileDescriptors* m_host = nullptr;
			uint32_t m_width = 0;
			uint32_t m_height = 0;
		};
#endif

		// A test plugin as a plugin of the plugin API.
		// NOLINTNEXTLINE(misc-multiple-inheritance): a plugin implements the API's extensions by inheriting them
		class TestPlugin final : public Plugin,
								 public AudioPorts,
								 public ConfigurableAudioPorts,
								 public AudioPortsActivation,
								 public NotePorts,
								 public NoteNames,
								 public Params,
								 public State,
								 public Presets,
								 public Latency,
								 public Tail,
								 public Render,
								 public KeySwitches,
								 public NoteExpressions,
								 public Voices,
								 public LowLatency,
								 public ContextMenu,
								 public MenuPopup,
								 public RemoteControls,
								 public Gui,
								 public FileDescriptors,
								 public TrackInfoListener,
								 private testplugins::Host
		{
		public:
			TestPlugin(const Entry& entry, plugin::Host& host, bool triggerOnScan)
				: m_descriptor(describe(entry)), m_entry(entry), m_instrument(entry.descriptor().instrument),
				  m_hardRealtime(entry.hardRealtime), m_triggerOnScan(triggerOnScan), m_host(host),
				  m_core(entry.create(*this))
			{
			}

			const Descriptor& descriptor() const override { return m_descriptor; }

			bool init() override
			{
				m_hostLatency = plugin::extension<HostLatency>(m_host);
				m_hostParams = plugin::extension<HostParams>(m_host);
				m_hostNotePorts = plugin::extension<HostNotePorts>(m_host);
				m_hostAudioPorts = plugin::extension<HostAudioPorts>(m_host);
				m_hostVoices = plugin::extension<HostVoices>(m_host);
				m_hostTrackInfo = plugin::extension<HostTrackInfo>(m_host);
				m_hostGui = plugin::extension<HostGui>(m_host);
				trackInfoChanged(); // as a plugin may, it reads its channel's info while it initializes
				if (m_triggerOnScan)
					m_core->setParam(1, 1.0); // the crash and hang plugins' trigger, on the scan host's main thread
				return true;
			}

			bool activate(double sampleRate, uint32_t /*minFrames*/, uint32_t maxFrames) override
			{
				if (m_entry.maximumRate > 0.0 && sampleRate > m_entry.maximumRate)
					return false;
				m_core->activate(sampleRate, maxFrames);
				// As a CLAP plugin does: a latency that changed is reported while activating.
				const uint32_t latency = m_core->latency();
				if (latency != m_reportedLatency && m_hostLatency != nullptr)
					m_hostLatency->latencyChanged();
				m_reportedLatency = latency;
				m_active = true;
				return true;
			}

			bool setProcessMode(ProcessMode mode) override
			{
				if (auto* stall = dynamic_cast<Stall*>(m_core.get()))
					stall->setOffline(mode == ProcessMode::Offline);
				return true;
			}

			void deactivate() override
			{
				m_core->deactivate();
				m_active = false;
			}
			bool startProcessing() noexcept override { return true; }
			void stopProcessing() noexcept override {}
			void reset() noexcept override { m_core->resetState(); }

			ProcessStatus process(const Process& process) noexcept override
			{
				if (process.audioOutputCount < 1 || (!m_instrument && process.audioInputCount < 1))
					return ProcessStatus::Error;
				const EventInput in(process.eventsIn);
				EventOutput out(process.eventsOut);
				testplugins::ProcessBlock block;
				if (!m_instrument)
				{
					block.inputs = process.audioInputs[0].channels;
					block.inputChannels = process.audioInputs[0].channelCount;
				}
				if (m_entry.sideChainInput)
				{
					const uint32_t port = m_instrument ? 0 : 1;
					if (process.audioInputCount > port)
					{
						const AudioBuffer& sideChain = process.audioInputs[port];
						double active = 1.0;
						if (m_entry.sidechainParam != 0)
						{
							m_core->paramValue(m_entry.sidechainParam, active);
							m_core->setParam(g_portMaskId, (sideChain.constantMask & 3u) == 3u ? 1.0 : 0.0);
						}
						if (active != 0.0)
						{
							block.sidechain = sideChain.channels;
							block.sidechainChannels = sideChain.channelCount;
						}
					}
				}
				block.outputs = process.audioOutputs[0].channels;
				block.outputChannels = process.audioOutputs[0].channelCount;
				process.audioOutputs[0].constantMask = 0;
				block.frames = process.frames;
				block.events = &in;
				block.outEvents = &out;
				m_core->process(block);
				if (const uint32_t second = m_instrument ? 1 : 2;
					m_entry.secondSideChain && process.audioInputCount > second)
				{
					const AudioBuffer& sideChain = process.audioInputs[second];
					for (uint32_t c = 0; c < std::min(block.outputChannels, sideChain.channelCount); ++c)
						for (uint32_t i = 0; i < process.frames; ++i)
							block.outputs[c][i] += 0.5f * sideChain.channels[c][i];
				}
				for (uint32_t port = 1; port < process.audioOutputCount; ++port)
				{
					AudioBuffer& output = process.audioOutputs[port];
					float gain = port == 1 ? 0.5f : -0.25f;
					if (!m_activeOutputs[port])
						gain = 0.0f;
					output.constantMask = 0;
					for (uint32_t c = 0; c < output.channelCount; ++c)
						for (uint32_t i = 0; i < process.frames; ++i)
							output.channels[c][i] = block.outputs[0][i] * gain;
				}
				return ProcessStatus::Continue;
			}

			void* extension(std::string_view id) override
			{
				if (id == Presets::extensionId() && m_core->presets().empty())
					return nullptr;
				if (id == RemoteControls::extensionId() && !m_entry.remoteControls)
					return nullptr;
				return provide<AudioPorts, ConfigurableAudioPorts, AudioPortsActivation, NotePorts, NoteNames, Params,
					State, Presets, Latency, Tail, Render, KeySwitches, Voices, ContextMenu, MenuPopup, RemoteControls,
					Gui, FileDescriptors, TrackInfoListener, LowLatency, NoteExpressions>(this, id);
			}

			// AudioPorts: one stereo output, one stereo input for effects, and a side-chain input if the entry asks
			// for one. ConfigurableAudioPorts changes the channel counts and layouts while inactive.
			uint32_t audioPortCount(bool input) const override
			{
				if (!input && m_entry.moreOutputs)
					return 3;
				const uint32_t sideChains = (m_entry.sideChainInput ? 1U : 0U) + (m_entry.secondSideChain ? 1U : 0U);
				if (input && m_instrument)
					return sideChains;
				return input ? 1 + sideChains : 1;
			}

			bool audioPortInfo(bool input, uint32_t index, AudioPortInfo& info) const override
			{
				if (index >= audioPortCount(input))
					return false;
				info = AudioPortInfo{};
				if (!input)
					info.name = "Main Out";
				else if (m_instrument)
					info.name = "Side-chain In";
				else
					info.name = index == 0 ? "Main In" : "Side-chain In";
				if (input && m_entry.secondSideChain && index + 1 == audioPortCount(true))
				{
					info.id = index;
					info.name = "Second Side-chain";
				}
				if (isLatin1(m_entry))
					info.name = "Ausg\xE4nge";
				info.channelCount = input ? m_inputChannels : m_outputChannels;
				info.layout = input ? m_inputLayout : m_outputLayout;
				if (!input && index > 0)
				{
					info.id = index;
					info.name = index == 1 ? "Bass" : "Click";
					info.channelCount = index == 1 ? 2 : 1;
					info.layout = index == 1 ? ChannelLayout::Stereo : ChannelLayout::Mono;
				}
				if (!input && m_active && m_entry.activeOutputChannels.at(index) != 0)
					info.channelCount = m_entry.activeOutputChannels.at(index);
				const bool main = input ? index == 0 && !m_instrument : m_entry.mainOutputs[index];
				info.flags = main ? AudioPortInfo::Main : AudioPortInfo::Optional;
				return true;
			}

			// ConfigurableAudioPorts: the main ports only, mono or stereo, all requests or none.
			bool applyAudioPortRequests(const std::vector<AudioPortRequest>& requests) override
			{
				for (const AudioPortRequest& request : requests)
				{
					if (request.input && m_instrument && !m_entry.sideChainInput)
						return false;
					if (request.index >= (request.input ? audioPortCount(true) : 1) || request.channelCount == 0 ||
						request.channelCount > 2)
						return false;
					if (request.layout != (request.channelCount == 1 ? ChannelLayout::Mono : ChannelLayout::Stereo))
						return false;
				}
				for (const AudioPortRequest& request : requests)
				{
					if (request.input)
					{
						m_inputChannels = request.channelCount;
						m_inputLayout = request.layout;
					}
					else
					{
						m_outputChannels = request.channelCount;
						m_outputLayout = request.layout;
					}
				}
				if (m_hostAudioPorts != nullptr)
					m_hostAudioPorts->rescanAudioPorts();
				return true;
			}

			// AudioPortsActivation: a test plugin that says it can switch ports while processing, as CLAP plugins
			// can. The side-chain's state lands in a parameter, so tests can read it through the plugin's state.
			bool audioPortsActivatableWhileProcessing() const override { return m_entry.activatableWhileProcessing; }

			bool setAudioPortActive(bool input, uint32_t index, bool active) override
			{
				double crash = 0.0;
				if (m_entry.crashParam != 0 && m_core->paramValue(m_entry.crashParam, crash) && crash == 1.0)
					testplugins::crashNow();
				if (!input && index < m_activeOutputs.size())
					m_activeOutputs[index] = active;
				if (m_entry.sidechainParam != 0)
					m_core->setParam(m_entry.sidechainParam, active ? 1.0 : 0.0);
				return true;
			}

			bool setAudioPortActiveWhileProcessing(bool /*input*/, uint32_t /*index*/, bool active) noexcept override
			{
				if (!m_entry.activatableWhileProcessing)
					return false;
				double refuse = 0.0;
				if (m_core->paramValue(g_refusePortId, refuse) && refuse == 1.0)
				{
					m_core->setParam(g_refusePortId, 0.0);
					return false;
				}
				if (m_entry.sidechainParam != 0)
					m_core->setParam(m_entry.sidechainParam, active ? 1.0 : 0.0);
				return true;
			}

			// Voices
			bool voiceInfo(VoiceInfo& info) const override
			{
				double voices = 16.0;
				if (m_entry.voiceParam != 0)
					m_core->paramValue(m_entry.voiceParam, voices);
				info = VoiceInfo{};
				info.voiceCount = static_cast<uint32_t>(voices);
				info.voiceCapacity = 32;
				return true;
			}

			// ContextMenu
			bool populateContextMenu(uint32_t param, std::vector<MenuItem>& items) override
			{
				items.clear();
				if (isLatin1(m_entry))
				{
					items.push_back(MenuItem{MenuItem::Kind::Entry, 1, "L\xF6schen", true, false});
					return true;
				}
				if (param == g_noParam)
				{
					items.push_back(MenuItem{MenuItem::Kind::Entry, 1, "Reset Value", true, false});
					items.push_back(MenuItem{MenuItem::Kind::Separator, 0, "", true, false});
					items.push_back(MenuItem{MenuItem::Kind::Entry, 2, "Set Value", true, false});
					return true;
				}
				if (param != m_entry.contextValueParam)
					return false;
				items.push_back(MenuItem{MenuItem::Kind::Entry, 3, "Max", true, false});
				return true;
			}

			bool performContextMenuAction(uint32_t /*param*/, uint32_t action) override
			{
				if (m_entry.contextValueParam == 0)
					return false;
				if (action == 1)
					m_core->setParam(m_entry.contextValueParam, 0.0);
				else if (action == 2 || action == 3)
					m_core->setParam(m_entry.contextValueParam, 1.0);
				else
					return false;
				return true;
			}

			// MenuPopup: tells the test plugin, and for a plugin with a ContextMenu runs the chosen entry there.
			void hostMenuClosed(uint32_t popup, bool chosen, uint32_t action) noexcept override
			{
				if (m_core)
					m_core->hostMenuClosed(popup, chosen, action);
				if (chosen)
					static_cast<void>(performContextMenuAction(g_noParam, action));
			}

			// RemoteControls: one page of the plugin's first parameters, as an editor offers them to a hardware
			// controller, or the entry's own page.
			std::vector<RemoteControlsPage> remoteControlsPages() override
			{
				if (!m_entry.remoteControls)
					return {};
				RemoteControlsPage page;
				page.section = "Main";
				page.name = "Macros";
				if (isLatin1(m_entry))
					page.section = page.name = "Kn\xF6pfe";
				page.pageId = 7;
				page.forPreset = false;
				if (m_entry.customRemotePage)
				{
					for (size_t i = 0; i < page.params.size(); ++i)
						page.params[i] = m_entry.remotePage[i] == 0 ? g_noParam : m_entry.remotePage[i];
					RemoteControlsPage preset;
					preset.section = "Main";
					preset.name = "Preset";
					preset.pageId = 8;
					preset.forPreset = true;
					preset.params.fill(g_noParam);
					preset.params[0] = 2;
					return {std::move(preset), std::move(page)};
				}
				const std::vector<testplugins::ParamInfo>& parameters = m_core->params();
				for (size_t i = 0; i < page.params.size(); ++i)
					page.params[i] = i < parameters.size() ? parameters[i].id : g_noParam;
				return {std::move(page)};
			}

			// FileDescriptors: the X11 view's connection.
			void fileDescriptorReady(int /*fd*/, uint32_t /*flags*/) noexcept override
			{
#ifdef __linux__
				if (m_x11View)
					m_x11View->handleEvents();
#endif
			}

			// Gui: a fake editor, so that the editor extension and the commands reach a plugin without any OS window.
			// It has a real one on Windows, and on Linux where an X server runs.
			bool guiIsApiSupported(WindowApi api, bool floating) const override
			{
				return api != WindowApi::Wayland || floating;
			}

			bool guiCreate(WindowApi api, bool floating) override
			{
				if (m_guiCreated || !guiIsApiSupported(api, floating))
					return false;
#ifdef _WIN32
				const double early = editorParam(g_editorEarlyId);
				if (early > 1.5 && std::exchange(m_viewMade, true))
					return false;
				if (early > 0.5 && !floating)
				{
					std::this_thread::sleep_for(std::chrono::milliseconds(std::lround(editorParam(g_editorAttachId))));
					m_view = CreateWindowExW(0, L"Static", L"", WS_POPUP, 0, 0, static_cast<int>(m_guiWidth),
						static_cast<int>(m_guiHeight), nullptr, nullptr, nullptr, nullptr);
					SetWindowLongPtrW(m_view, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&runLoop));
				}
				else if (floating)
				{
					// A floating editor's own window, with a view in it that tests send keys to.
					const std::wstring title = wide(m_descriptor.name);
					m_view = CreateWindowExW(WS_EX_TOOLWINDOW, L"Static", title.c_str(), WS_OVERLAPPEDWINDOW, -32000,
						-32000, static_cast<int>(m_guiWidth), static_cast<int>(m_guiHeight), nullptr, nullptr, nullptr,
						nullptr);
					if (m_view == nullptr)
						return false;
					SetWindowLongPtrW(m_view, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&runLoop));
					HWND view = CreateWindowExW(0, L"Static", L"", WS_CHILD | WS_VISIBLE, 0, 0,
						static_cast<int>(m_guiWidth), static_cast<int>(m_guiHeight), m_view, nullptr, nullptr, nullptr);
					if (view == nullptr)
					{
						DestroyWindow(m_view);
						m_view = nullptr;
						return false;
					}
					SetWindowLongPtrW(view, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&runLoop));
				}
#endif
#ifdef __linux__
				if (floating && api == WindowApi::X11)
					m_x11View = makeX11View({});
#endif
				m_guiCreated = true;
				m_guiFloating = floating;
				m_guiApi = api;
#ifdef _WIN32
				if (editorParam(g_editorSideId) > 0.5)
				{
					m_side = CreateWindowExW(0, L"Static", L"GNUbase Test Editor Side", WS_OVERLAPPEDWINDOW, -32000,
						-32000, 200, 100, nullptr, nullptr, nullptr, nullptr);
					if (m_side != nullptr)
						SetWindowLongPtrW(m_side, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&runLoop));
				}
#endif
				return true;
			}

			void guiDestroy() override
			{
				m_guiCreated = false;
#ifdef _WIN32
				if (m_view != nullptr)
					DestroyWindow(m_view);
				m_view = nullptr;
				if (m_side != nullptr)
					DestroyWindow(m_side);
				m_side = nullptr;
#endif
#ifdef __linux__
				m_x11View = nullptr;
#endif
			}

			bool guiSetScale(double scale) override
			{
				const double kind = editorParam(g_editorScaleId);
				if (!m_guiCreated || !(scale > 0.0) || kind > 1.5)
					return false;
				if (kind > 0.5)
				{
					m_guiWidth = static_cast<uint32_t>(std::lround(640.0 * scale));
					m_guiHeight = static_cast<uint32_t>(std::lround(480.0 * scale));
				}
				return true;
			}

			bool guiSize(uint32_t& width, uint32_t& height) const override
			{
				if (!m_guiCreated)
					return false;
				width = m_guiWidth;
				height = m_guiHeight;
				return true;
			}

			bool guiCanResize() const override { return m_guiCreated && editorParam(g_editorFixedId) < 0.5; }

			bool guiAdjustSize(uint32_t& width, uint32_t& height) const override
			{
				if (!m_guiCreated)
					return false;
				width = ((width + 15) / 16) * 16;
				height = ((height + 15) / 16) * 16;
				return true;
			}

			bool guiSetSize(uint32_t width, uint32_t height) override
			{
				if (!m_guiCreated || width == 0 || height == 0)
					return false;
				m_guiWidth = width;
				m_guiHeight = height;
#ifdef _WIN32
				noteAwareness();
#endif
#ifdef __linux__
				if (m_x11View)
					m_x11View->resize(width, height);
#endif
				return true;
			}

			bool guiSetParent(const WindowHandle& parent) override
			{
				const bool taken = m_guiCreated && !m_guiFloating && validWindow(parent);
#ifdef _WIN32
				// As a plugin does that makes its view in guiCreate: Windows refuses a parent of another DPI awareness.
				if (m_view != nullptr && editorParam(g_editorEarlyId) > 0.5)
				{
					auto* const frame = reinterpret_cast<HWND>(static_cast<uintptr_t>(parent.handle));
					SetWindowLongPtrW(m_view, GWL_STYLE, WS_CHILD);
					if (!taken || SetParent(m_view, frame) == nullptr)
						return false;
					SetWindowPos(m_view, nullptr, 0, 0, static_cast<int>(m_guiWidth), static_cast<int>(m_guiHeight),
						SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
					noteAwareness();
					return true;
				}
#endif
				std::this_thread::sleep_for(std::chrono::milliseconds(std::lround(editorParam(g_editorAttachId))));
#ifdef _WIN32
				// A view for tests to find in a real window, as large as that; the parent destroys it with itself.
				if (auto* const window = reinterpret_cast<HWND>(static_cast<uintptr_t>(parent.handle));
					taken && IsWindow(window) != FALSE)
				{
					RECT content = {};
					GetClientRect(window, &content);
					m_view = CreateWindowExW(0, L"Static", L"", WS_CHILD | WS_VISIBLE, 0, 0, content.right,
						content.bottom, window, nullptr, nullptr, nullptr);
					SetWindowLongPtrW(m_view, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&runLoop));
					noteAwareness();
				}
#endif
#ifdef __linux__
				if (taken && parent.api == WindowApi::X11)
					m_x11View = makeX11View(parent);
#endif
				return taken;
			}

			bool guiSetTransient(const WindowHandle& owner) override
			{
#ifdef __linux__
				if (m_x11View && m_guiFloating && validWindow(owner))
					m_x11View->setOwner(owner);
#endif
				return m_guiCreated && m_guiFloating && validWindow(owner);
			}

			bool guiShow() override
			{
				if (auto* patch = dynamic_cast<Patch*>(m_core.get()); patch != nullptr && m_guiCreated && m_guiFloating)
				{
					patch->turn();
				}
				else if (patch != nullptr && m_guiCreated)
				{
					patch->choose();
					if (auto* names = plugin::extension<HostNoteNames>(m_host); names != nullptr && m_instrument)
						names->noteNamesChanged();
				}
#ifdef _WIN32
				if (m_guiCreated && m_guiFloating && m_view != nullptr)
					ShowWindow(m_view, SW_SHOWNOACTIVATE);
#endif
#ifdef __linux__
				if (m_x11View && m_guiFloating)
					m_x11View->show(true);
#endif
				return m_guiCreated;
			}

			bool guiHide() override
			{
#ifdef _WIN32
				if (m_guiCreated && m_guiFloating && m_view != nullptr)
					ShowWindow(m_view, SW_HIDE);
#endif
#ifdef __linux__
				if (m_x11View && m_guiFloating)
					m_x11View->show(false);
#endif
				return m_guiCreated;
			}

			// TrackInfoListener: the engine tells the plugin that its channel changed; it reads the new info through
			// HostTrackInfo and writes the channel count to a parameter tests can see.
			void trackInfoChanged() override
			{
				TrackInfo info;
				if (m_entry.trackInfoParam == 0 || m_hostTrackInfo == nullptr || !m_hostTrackInfo->trackInfo(info))
					return;
				m_core->setParam(m_entry.trackInfoParam, info.channelCount);
			}

			// NotePorts: one input.
			uint32_t notePortCount(bool input) const override { return input ? 1 : 0; }

			bool notePortInfo(bool input, uint32_t index, NotePortInfo& info) const override
			{
				if (!input || index != 0)
					return false;
				info = NotePortInfo{};
				info.name = m_core->notePortName();
				info.dialects = NotePortInfo::Notes;
				return true;
			}

			// NoteNames: a drum kit for the instruments, so tests have names to compare; the Soft preset names another.
			std::vector<NoteName> noteNames() override
			{
				if (!m_instrument)
					return {};
				if (isLatin1(m_entry))
					return {NoteName{"B\xE4sse", -1, -1, 36}};
				if (const auto* patch = dynamic_cast<const Patch*>(m_core.get());
					patch != nullptr && patch->chosen() > 0)
				{
					const int chosen = patch->chosen();
					return {NoteName{"Patch " + std::to_string(chosen), -1, -1, static_cast<int16_t>(40 + chosen)}};
				}
				if (m_brushKit)
					return {NoteName{"Brush Kick", -1, -1, 36}, NoteName{"Rim", -1, -1, 37}};
				return {NoteName{"Kick", -1, -1, 36}, NoteName{"Snare", -1, -1, 38}};
			}

			// Params
			uint32_t paramCount() const override { return static_cast<uint32_t>(m_core->params().size()); }

			bool paramInfo(uint32_t index, ParamInfo& info) const override
			{
				if (index >= paramCount())
					return false;
				const testplugins::ParamInfo& param = m_core->params()[index];
				info = ParamInfo{};
				info.id = param.id;
				info.flags = ParamInfo::Automatable;
				if (param.stepped)
				{
					info.flags |= ParamInfo::Stepped;
					info.stepCount = static_cast<uint32_t>(std::lround(param.maxValue - param.minValue));
				}
				if (param.valueNames != nullptr)
					info.flags |= ParamInfo::Enum;
				info.name = param.name;
				info.module = param.module;
				info.unit = param.unit;
				info.minimum = param.minValue;
				info.maximum = param.maxValue;
				info.defaultValue = param.defaultValue;
				return true;
			}

			bool paramValue(uint32_t param, double& value) const override { return m_core->paramValue(param, value); }

			bool paramValueToText(uint32_t param, double value, std::string& text) const override
			{
				std::array<char, 64> buffer{};
				if (!m_core->valueToText(param, value, buffer.data(), buffer.size()))
					return false;
				text = buffer.data();
				return true;
			}

			bool paramTextToValue(uint32_t param, std::string_view text, double& value) const override
			{
				return m_core->textToValue(param, std::string(text).c_str(), value);
			}

			bool paramChangesInterpolated() const override { return false; }

			void flushParams(const EventList& in, EventList& out) noexcept override
			{
				for (const Event& event : in)
				{
					if (event.space == g_coreEventSpace && event.type == EventType::ParamValue && !isPerNote(event))
						m_core->setParam(event.param, event.value);
				}
				if (auto* touch = dynamic_cast<Touch*>(m_core.get()))
				{
					EventOutput output(out);
					touch->turnKnob(output);
				}
			}

			// State
			bool saveState(std::vector<uint8_t>& data, StateContext /*context*/) override
			{
				data = m_core->saveState();
				return true;
			}

			bool loadState(const uint8_t* data, size_t size, StateContext /*context*/) override
			{
				if (!m_core->loadState(data, size))
					return false;
				if (m_hostParams != nullptr)
					m_hostParams->rescanParams(HostParams::Values);
				return true;
			}

			// Presets: the test plugin's factory presets, inside the plugin.
			std::vector<PresetInfo> presets() override
			{
				std::vector<PresetInfo> result;
				for (const testplugins::Preset& preset : m_core->presets())
				{
					PresetInfo info;
					info.name = preset.name;
					info.key = preset.key;
					info.category = preset.category;
					info.flags = preset.factory ? PresetInfo::Factory : PresetInfo::User;
					result.push_back(std::move(info));
				}
				return result;
			}

			bool loadPreset(const PresetInfo& preset) override
			{
				if (!m_core->loadPreset(preset.key))
					return false;
				m_brushKit = preset.key == "soft"; // another kit, so tests have names that change
				if (m_hostParams != nullptr)
					m_hostParams->rescanParams(HostParams::Values);
				return true;
			}

			// Latency, Tail
			uint32_t latency() const override { return m_core->latency(); }
			uint32_t tail() const noexcept override { return 0; }

			// Render
			bool hasHardRealtimeRequirement() const override { return m_hardRealtime; }

			// KeySwitches: the instruments', other ones with the Soft preset, so tests see whose they get. An effect
			// has none, but the extension for the coverage tests.
			std::vector<KeySwitch> keySwitches() override
			{
				if (!m_instrument)
					return {};
				if (isLatin1(m_entry))
					return {KeySwitch{"D\xE4mpfer", 24}};
				if (m_brushKit)
					return {KeySwitch{"Pizzicato", 26}};
				return {KeySwitch{"Legato", 24}, KeySwitch{"Tremolo", 25}};
			}

			// NoteExpressions: a common one and one of its own that are right, among broken ones the proxy leaves out.
			std::vector<NoteExpressionInfo> noteExpressions(uint32_t /*port*/, uint32_t /*channel*/) override
			{
				constexpr double nan = std::numeric_limits<double>::quiet_NaN();
				constexpr double infinity = std::numeric_limits<double>::infinity();
				constexpr uint32_t own = g_firstPluginExpression;
				const auto info = [](uint32_t id, const char* name, double low, double high, double initial)
				{
					NoteExpressionInfo each;
					each.id = id;
					each.name = name;
					each.minValue = low;
					each.maxValue = high;
					each.defaultValue = initial;
					return each;
				};
				return {info(expressionId(NoteExpression::Pressure), "Pressure", 0.0, 1.0, 0.0),
					info(own, "No minimum", nan, 1.0, 0.5), info(own, "No maximum", 0.0, infinity, 0.5),
					info(own, "No default", 0.0, 1.0, nan), info(own, "Reversed", 1.0, 0.0, 0.5),
					info(own, "Empty", 0.5, 0.5, 0.5), info(own, "Default below", 0.0, 1.0, -0.1),
					info(own, "Default above", 0.0, 1.0, 1.1),
					info(expressionId(NoteExpression::MidiPitchBend), "The engine's", 0.0, 1.0, 0.0),
					info(own - 1, "Unassigned", 0.0, 1.0, 0.0),
					info(own, isLatin1(m_entry) ? "Schw\xE4rze" : "Own", -2.0, 2.0, 2.0)};
			}

			// LowLatency: passes the mode on and, on the stall plugin, shows it in a parameter and so in its state, for
			// tests.
			bool setLowLatency(bool enabled) override
			{
				m_core->setLowLatency(enabled);
				if (m_entry.lowLatencyParam != 0)
					m_core->setParam(m_entry.lowLatencyParam, enabled ? 1.0 : 0.0);
				return true;
			}

			bool lowLatency() const override { return m_core->lowLatency(); }

			void onMainThread() override
			{
				m_core->onMainThread();
				uint32_t rescan = 0;
				if (m_rescanValues.exchange(false))
					rescan |= HostParams::Values;
				if (m_rescanInfo.exchange(false))
					rescan |= HostParams::Info;
				if (rescan != 0 && m_hostParams != nullptr)
					m_hostParams->rescanParams(rescan);
				if (const uint32_t what = m_notePortRescan.exchange(0); what != 0 && m_hostNotePorts != nullptr)
					m_hostNotePorts->rescanNotePorts(what);
				if (m_voiceInfoChanged.exchange(false) && m_hostVoices != nullptr)
					m_hostVoices->voiceInfoChanged();
			}

		private:
#ifdef _WIN32
			// Keeps for tests how aware of the monitors' scales the thread is in this call, as the view's property
			// "awareness": 1 not at all, 2 per monitor (version 2), 3 otherwise.
			void noteAwareness() const
			{
				if (m_view == nullptr)
					return;
				const DPI_AWARENESS_CONTEXT context = GetThreadDpiAwarenessContext();
				uintptr_t awareness = 3;
				if (AreDpiAwarenessContextsEqual(context, DPI_AWARENESS_CONTEXT_UNAWARE) != FALSE)
					awareness = 1;
				else if (AreDpiAwarenessContextsEqual(context, DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2) != FALSE)
					awareness = 2;
				SetPropW(m_view, L"awareness", reinterpret_cast<HANDLE>(awareness));
			}

			// The view's window procedure. It paints an orange area with a blue square in its bottom right corner, for
			// tests of the editor's picture. On WM_APP it runs a message loop until the view is gone, as Windows does
			// while the user moves a window; the property "loop" tells tests that it runs. Tests set the property
			// "keys" to have it want every key, as plugin frameworks do: it uses the keys with 1 and sends them on to
			// its parent with 2. With 3 it sends them on too, but doesn't say that it wants them. With 4 it wants them
			// and sends them on with SendMessage.
			// On WM_APP + 1 its frame becomes the active window of this thread, which Windows opens menus only for, but
			// not the user's.
			static LRESULT CALLBACK runLoop(HWND view, UINT message, WPARAM wParam, LPARAM lParam)
			{
				if (message == WM_PAINT)
				{
					PAINTSTRUCT paint = {};
					const HDC context = BeginPaint(view, &paint);
					RECT area = {};
					GetClientRect(view, &area);
					const auto fill = [context](const RECT& rectangle, COLORREF color)
					{
						SetDCBrushColor(context, color);
						FillRect(context, &rectangle, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
					};
					fill(area, RGB(255, 128, 0));
					fill({area.right - 32, area.bottom - 32, area.right, area.bottom}, RGB(0, 64, 255));
					EndPaint(view, &paint);
					return 0;
				}
				const auto keys = reinterpret_cast<uintptr_t>(GetPropW(view, L"keys"));
				if (message == WM_GETDLGCODE && (keys == 1 || keys == 2 || keys == 4))
					return DLGC_WANTALLKEYS;
				if (message >= WM_KEYFIRST && message <= WM_KEYLAST && keys != 0)
				{
					if (keys != 1)
					{
						if (HWND parent = GetParent(view); parent != nullptr)
						{
							if (keys == 4)
								SendMessageW(parent, message, wParam, lParam);
							else
								PostMessageW(parent, message, wParam, lParam);
						}
					}
					return 0;
				}
				if (message == WM_APP + 1)
				{
					SetActiveWindow(GetAncestor(view, GA_ROOT));
					SetFocus(view);
					return 0;
				}
				if (message != WM_APP)
					return DefWindowProcW(view, message, wParam, lParam);
				SetPropW(view, L"loop", view);
				MSG next = {};
				while (IsWindow(view) != FALSE)
				{
					if (PeekMessageW(&next, nullptr, 0, 0, PM_REMOVE) != FALSE)
						DispatchMessageW(&next);
					else
						Sleep(1);
				}
				return 0;
			}
#endif

#ifdef __linux__
			std::unique_ptr<X11View> makeX11View(const WindowHandle& parent) const
			{
				return std::make_unique<X11View>(
					parent, m_descriptor.name, m_guiWidth, m_guiHeight, plugin::extension<HostFileDescriptors>(m_host));
			}
#endif

			// The value of one of test:editor's parameters; 0 for the other plugins.
			double editorParam(uint32_t id) const
			{
				double value = 0.0;
				if (m_entry.create == &createEditorRequests)
					m_core->paramValue(id, value);
				return value;
			}

			bool validWindow(const WindowHandle& window) const
			{
				if (window.api != m_guiApi)
					return false;
				return window.api == WindowApi::Wayland ? !window.exported.empty() : window.handle != 0;
			}

			// testplugins::Host
			void requestRestart() override { m_host.requestRestart(); }
			bool performHostMenuAction(uint32_t action) override
			{
				auto* menu = plugin::extension<HostContextMenu>(m_host);
				return menu != nullptr && menu->performHostContextMenuAction(g_noParam, action);
			}
			uint32_t hostMenuPopulate(uint32_t parameter, testplugins::HostMenuItem* items, uint32_t count) override
			{
				auto* menu = plugin::extension<HostContextMenu>(m_host);
				if (menu == nullptr)
					return 0;
				std::vector<plugin::MenuItem> list;
				if (!menu->populateHostContextMenu(parameter, list))
					return 0;
				for (size_t i = 0; i < list.size() && i < count; ++i)
				{
					testplugins::HostMenuItem& item = items[i];
					item.kind = static_cast<uint8_t>(list[i].kind);
					item.action = list[i].action;
					item.enabled = list[i].enabled;
					item.checked = list[i].checked;
				}
				return static_cast<uint32_t>(list.size());
			}
			bool hostMenuCanPopup() override
			{
				auto* menu = plugin::extension<HostContextMenu>(m_host);
				return menu != nullptr && menu->hostContextMenuCanPopup();
			}
			bool hostMenuPopup(uint32_t parameter, int32_t x, int32_t y) override
			{
				auto* menu = plugin::extension<HostContextMenu>(m_host);
				return menu != nullptr && menu->hostContextMenuPopup(parameter, x, y);
			}
			uint32_t hostMenuPopUpWith(uint32_t parameter, int32_t x, int32_t y) override
			{
				auto* popup = plugin::extension<HostMenuPopup>(m_host);
				if (popup == nullptr)
					return 0;
				const std::vector<plugin::MenuItem> items{{plugin::MenuItem::Kind::Entry, 5, "Own One", true, false},
					{plugin::MenuItem::Kind::Separator, 0, "", true, false},
					{plugin::MenuItem::Kind::Entry, 6, "Own Off", false, false},
					{plugin::MenuItem::Kind::BeginSubmenu, 0, "Own More", true, false},
					{plugin::MenuItem::Kind::Entry, 7, "Own Two", true, false},
					{plugin::MenuItem::Kind::EndSubmenu, 0, "", true, false}};
				return popup->popUpHostMenu(parameter, items, x, y);
			}
			bool hostMenuPerform(uint32_t parameter, uint32_t action) override
			{
				auto* menu = plugin::extension<HostContextMenu>(m_host);
				return menu != nullptr && menu->performHostContextMenuAction(parameter, action);
			}
			void floodAnswers() override
			{
				auto* const stub = dynamic_cast<remote::PluginStub*>(&m_host);
				if (stub == nullptr)
					return; // not in a plugin host process
				ipc::Connection& audio = audioOf(*stub);
				const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(60);
				while (audio.peerState() == ipc::PeerState::Attached && std::chrono::steady_clock::now() < end)
				{
					ipc::AudioBlock answer;
					if (audio.beginBlock(answer))
						audio.sendBlock(answer); // sequence number 0, before the engine's first
					else
						std::this_thread::yield();
				}
			}
			void requestStateDirty() override
			{
				if (auto* state = plugin::extension<HostState>(m_host))
					state->markStateDirty();
			}
			void requestValuesRescan() override
			{
				// HostParams is for the main thread only.
				m_rescanValues = true;
				m_host.requestCallback();
			}
			void requestInfoRescan() override
			{
				m_rescanInfo = true;
				m_host.requestCallback();
			}
			void requestCallback() override { m_host.requestCallback(); }
			void requestProcess() override { m_host.requestProcess(); }
			void requestEditorResize(uint32_t width, uint32_t height) override
			{
				if (m_hostGui != nullptr)
					static_cast<void>(m_hostGui->guiRequestResize(width, height));
			}
			void requestParamFlush() override
			{
				if (m_hostParams != nullptr)
					m_hostParams->requestParamFlush();
			}
			void requestEditorShow() override
			{
				if (m_hostGui != nullptr)
					static_cast<void>(m_hostGui->guiRequestShow());
			}
			void requestEditorHide() override
			{
				if (m_hostGui != nullptr)
					static_cast<void>(m_hostGui->guiRequestHide());
			}
			void requestEditorClosed(bool destroyed) override
			{
				if (m_hostGui != nullptr)
					m_hostGui->guiClosed(destroyed);
			}
			void requestEditorKey(
				uint32_t scancode, uint32_t character, uint32_t modifiers, bool down, bool repeat) override
			{
				if (m_hostGui == nullptr)
					return;
				plugin::KeyEvent key;
				key.scancode = scancode;
				key.character = character;
				key.modifiers = modifiers;
				key.down = down;
				key.repeat = repeat;
				m_hostGui->guiKeyUnhandled(key);
			}
			void requestNotePortRescan(uint32_t what) override
			{
				// HostNotePorts is for the main thread only.
				m_notePortRescan.fetch_or(what);
				m_host.requestCallback();
			}
			void requestVoiceInfoChanged() override
			{
				// HostVoices is for the main thread only.
				m_voiceInfoChanged = true;
				m_host.requestCallback();
			}

			Descriptor m_descriptor;
			Entry m_entry;
			bool m_instrument = false;
			bool m_hardRealtime = false;
			bool m_brushKit = false; // the Soft preset was loaded
			bool m_triggerOnScan = false;
			plugin::Host& m_host;
			HostLatency* m_hostLatency = nullptr;
			HostParams* m_hostParams = nullptr;
			HostNotePorts* m_hostNotePorts = nullptr;
			HostAudioPorts* m_hostAudioPorts = nullptr;
			HostVoices* m_hostVoices = nullptr;
			HostTrackInfo* m_hostTrackInfo = nullptr;
			HostGui* m_hostGui = nullptr;
			uint32_t m_reportedLatency = 0; // as for a CLAP host, no latency until the plugin says so
			bool m_active = false;
			uint32_t m_inputChannels = m_entry.channels;
			uint32_t m_outputChannels = m_entry.channels;
			std::array<bool, 3> m_activeOutputs{m_entry.mainOutputs}; // of the further outputs: setAudioPortActive
			ChannelLayout m_inputLayout = ChannelLayout::Stereo;
			ChannelLayout m_outputLayout = ChannelLayout::Stereo;
			std::unique_ptr<testplugins::TestPlugin> m_core;
			std::atomic<bool> m_rescanValues{false};
			std::atomic<bool> m_rescanInfo{false};
			std::atomic<uint32_t> m_notePortRescan{0};
			std::atomic<bool> m_voiceInfoChanged{false};
			// The fake editor's state.
#ifdef _WIN32
			HWND m_view = nullptr;   // the editor's view, or a floating editor's top-level window
			HWND m_side = nullptr;   // a window beside the editor, which stays top-level
			bool m_viewMade = false; // the one that is made only once
#endif
#ifdef __linux__
			std::unique_ptr<X11View> m_x11View; // the editor's view, or a floating editor's window
#endif
			bool m_guiCreated = false;
			bool m_guiFloating = false;
			WindowApi m_guiApi = WindowApi::Win32;
			uint32_t m_guiWidth = 640;
			uint32_t m_guiHeight = 480;
		};

		class TestFactory final : public Factory
		{
		public:
			TestFactory()
			{
				for (const Entry& entry : g_entries)
					add(entry);
			}

			// One plugin only, for a scan path that names it; 'triggerOnScan' makes the crash and hang plugins trigger.
			TestFactory(const Entry& entry, bool triggerOnScan) : m_triggerOnScan(triggerOnScan) { add(entry); }

			size_t count() const override { return m_descriptors.size(); }
			const Descriptor& descriptor(size_t index) const override { return m_descriptors.at(index); }
			std::unique_ptr<Plugin> create(std::string_view id, Host& host) override
			{
				return createTestPlugin(id, host, m_triggerOnScan);
			}

		private:
			void add(const Entry& entry)
			{
				m_entries.push_back(&entry);
				m_descriptors.push_back(describe(entry));
			}

			std::vector<const Entry*> m_entries;
			std::vector<Descriptor> m_descriptors;
			bool m_triggerOnScan = false;
		};

		class TestFormat final : public pluginhost::Format
		{
		public:
			std::string_view name() const override { return "test"; }
			bool handles(std::string_view path) const override
			{
				constexpr std::string_view suffix = ".test";
				return path.size() >= suffix.size() && path.substr(path.size() - suffix.size()) == suffix;
			}
			std::unique_ptr<Factory> load(const std::string& path) override
			{
				// In plugin hosts and scan hosts alike, which hosts of tests then notice as plugins that don't load.
				if (!hasComApartment())
					throw std::runtime_error("the host didn't initialize COM before it loads a plugin file");
				// A scan's path names the plugin in its file: "crash.test" is the crash plugin, and the scan triggers
				// it; a path that names none gives the whole format, as before the scan (#66).
				const std::string name = std::filesystem::path(path).stem().string();
				for (const Entry& entry : g_entries)
				{
					if (name != entry.name)
						continue;
					const bool trigger = name == "crash" || name == "hang";
					return std::make_unique<TestFactory>(entry, trigger);
				}
				return std::make_unique<TestFactory>();
			}
		};
	}

	std::unique_ptr<pluginhost::Format> makeTestFormat()
	{
		return std::make_unique<TestFormat>();
	}

	std::unique_ptr<plugin::Plugin> createTestPlugin(std::string_view id, plugin::Host& host, bool triggerOnScan)
	{
		for (const Entry& entry : g_entries)
		{
			if (id == std::string("test:") + entry.name)
				return std::make_unique<TestPlugin>(entry, host, triggerOnScan);
		}
		return nullptr;
	}
}
