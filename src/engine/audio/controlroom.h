// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/audio/meters.h"
#include "engine/document/channelformat.h"
#include "engine/document/document.h"
#include "engine/dsp/biquad.h"
#include "engine/graph/graph.h"
#include "platform/audio/device.h"
#include "platform/rt/triplebuffer.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace gnubase::engine
{
	class CommandContext;
	class Engine;
	struct RenderSnapshot;
}

namespace gnubase::engine::settings
{
	class Store;
}

// The control room (#191, reference manual pp. 520-532): what the engineer and the performers hear, on ports of its
// own, without touching the mix (docs/features/control-room.md).
namespace gnubase::engine
{
	// Where the control room's channels meet a graph and a device: built with the graph on the command thread, read on
	// the audio thread.
	struct ControlRoomRouting
	{
		static constexpr size_t g_externals = g_maxExternalInputs;
		static constexpr size_t g_monitors = 4;
		static constexpr size_t g_sources =
			1 + g_maxCueMixes + g_externals; // the mix, the cue mixes, the external inputs
		// The sections of the phase shift's branches: the front channels' branch, the longer one.
		static constexpr size_t g_turnSections = 3;

		// What an output can play: a bus of the graph, or device input ports. Neither: silence.
		struct Source
		{
			int node = -1;
			std::vector<int> ports;
		};

		// What plays the sources: device output ports, with each source's conversion to them, the listen bus's (in the
		// main mix's format) and the talkback's. The control room channel itself has no ports: it plays into room,
		// which the monitors play.
		struct Output
		{
			std::vector<int> ports;
			std::array<std::vector<float>, g_sources> sources;
			std::vector<float> listen;
			std::vector<float> talkback;
			std::vector<float> click; // the mono metronome click, centered, converted to the output's format
		};

		struct Monitor
		{
			std::vector<int> ports;
			// From the main mix's format to the monitor's speakers through its downmix preset's format, as plain gains:
			// the downmix levels scale them while mixing, as they change without a new graph.
			std::vector<float> gains;
			// The Lt/Rt encoding of a 5.1 main mix in a stereo preset (p. 835): the same gains, with each surround
			// channel in both outputs instead of the one on its side, at 1 and b / a and with opposite signs, so that
			// a decoder finds them again. Empty while the preset does not encode. Only the routing settles it, so a
			// switch of the encoding builds the graph again, as a change of the preset's format does.
			std::vector<float> encoded;
			// The preset's low-pass on the main mix's LFE channel (p. 835), its filter and the LFE channel's place in
			// the room, the room's size for none, and the phase shift's branches, each room channel's: 0 the front
			// ones, 1 the surround ones (p. 835), empty without the shift.
			dsp::Biquad lfeFilter;
			size_t lfe = 0;
			std::vector<uint8_t> branch;
			std::vector<dsp::Biquad> front;
			std::vector<dsp::Biquad> surround;
			// Audio thread: the room through the branches, a block per channel, and the LFE channel through the
			// low-pass. Their states are the control room's, across the graphs (ControlRoom::MonitorFilters).
			mutable std::vector<float> filtered;
			mutable std::vector<float> lowPassed;

			// The sections that a room channel goes through.
			const std::vector<dsp::Biquad>& sectionsOf(size_t channel) const
			{
				return branch[channel] != 0 ? surround : front;
			}
		};

		uint64_t number = 0;     // which channels, formats and ports it was built from (ControlRoom::m_number)
		bool monitoring = false; // a monitor channel takes the monitoring over from the main mix's ports
		ChannelFormat mainFormat = ChannelFormat::None; // the main mix's format
		bool phonesPreview = false;                     // auditions play on the phones (audio.controlRoomPhonesPreview)
		PanLaw panLaw = PanLaw::Minus3;                 // the click's pan on a stereo output
		int clickNode = -1; // the click bus's node in the graph this routing was built for: the metronome's click,
							// mono, as late as the device's output busses
		std::array<Source, g_sources> sources;
		std::vector<int> talkback; // its input port
		Output channel;            // the control room channel; its ports are room's channels
		Output phones;
		std::array<Output, g_maxCueMixes> cues;
		std::vector<Monitor> monitors;
		std::vector<bool> taken;         // the device output ports the control room plays, which no bus does
		mutable std::vector<float> room; // audio thread: the control room channel's audio, a block per channel
		mutable std::vector<float*> roomAudio;
	};

	// The Channels section's speaker solos (reference manual pp. 524-525), for this session only.
	struct ControlRoomSolo
	{
		bool leftRight = false;
		bool front = false;
		bool surround = false;
		bool lfe = false;
		bool center = false;
		bool surroundFront = false;
	};

	class ControlRoom
	{
	public:
		// The user settings are the engine's; only the command thread reads them.
		explicit ControlRoom(const settings::Store& settings);

		// Registers controlRoom.get, controlRoom.set, controlRoom.addChannel, controlRoom.setChannel and
		// controlRoom.removeChannel.
		void registerCommands(Engine& engine);

		// Command thread, after a command: takes audio.controlRoom if something else changed it, which it announces on
		// the engine, if there is one. True if the graph must be built again, as the channels, their formats or their
		// ports changed since the last call.
		bool sync(Engine* engine);

		// Command thread: the routing for a graph of the snapshot and a device with these ports, or null while the
		// control room is disabled. clickNode: the graph's click bus node, which the audio thread reads while this
		// routing's graph plays. sampleRate: the device's, which a monitor's filters follow.
		std::unique_ptr<const ControlRoomRouting> routing(const RenderSnapshot& snapshot, double centerGain,
			PanLaw panLaw, const std::vector<std::string>& inputs, const std::vector<std::string>& outputs,
			uint32_t blockSize, int clickNode, double sampleRate);

		// Command thread: the names of its enabled channels that use the device port.
		Json users(const std::string& port, bool input) const;

		// Command thread: what a track that records this channel plays instead of an input bus (reference manual
		// p. 522): the channel's format and the device channel each of its channels reads, from the ports it names;
		// false when the control room has no such channel, which leaves the track's input silent.
		bool input(const ControlRoomInput& which, const std::vector<std::string>& deviceInputs, ChannelFormat& format,
			std::vector<int>& ports) const;

		// Audio thread: the gain such a track's input applies, the channel's input gain and its phase, which
		// inverts it.
		float inputControl(const ControlRoomInput& which) const noexcept;

		// Any thread: whether it is enabled, and whether its listen bus taps the listening channels before their
		// fader and pan (PFL) instead of after them (AFL). PFL only while the control room is enabled: disabled, it
		// plays as if there were none.
		bool enabled() const { return m_enabled.load(std::memory_order_relaxed); }
		bool listenPreFader() const
		{
			return m_enabled.load(std::memory_order_relaxed) && m_preFader.load(std::memory_order_relaxed);
		}

		// Any thread: its meters, null while the control room is disabled: the signal meter of the control room
		// channel (channel) and each source's signal indicator (sources, by its name: mix, cue1 to cue8, external1
		// to external6; peak in dBFS, null for silence).
		Json meters() const;
		// Any thread: starts the meters over (meter.reset "controlRoom").
		void resetMeters();

		// What a block hands the control room besides the device's audio.
		struct Block
		{
			const graph::CompiledGraph& graph;
			float* const* listen; // the listen bus, without auditions while phonesPreview plays them
			int listenChannels = 0;
			float listenDim = 1.0f; // what the main mix is turned down to while channels listen, else 1
			bool playing = false;
			bool recording = false;
			int clickNode = -1;      // the click bus's node in the graph that plays: the click, mono, device-late
			double sampleRate = 0.0; // the device's
			const float* const* audition = nullptr; // auditions and previews, in the main mix's format, at their level
			int auditionChannels = 0;
		};

		// Audio thread, after the graph played: adds what the control room's channels play to the device's outputs.
		void process(const audio::DeviceBlock& device, const ControlRoomRouting& routing, const Block& block) noexcept;

	private:
		enum class AutoDisable : uint8_t
		{
			Off,
			Recording,
			Playback, // during playback and recording
		};

		// One output's source, as an index into ControlRoomRouting::sources, and its gain, 0 while it is off.
		struct Play
		{
			size_t source = 0;
			float gain = 0.0f;
			bool listen = false;
			float talkback = 0.0f;
			float click = 0.0f;    // the metronome click's gain, 0 while its switch is off
			float clickPan = 0.0f; // -1 to 1
		};

		// A monitor's downmix preset levels, as gains of the main mix's center, LFE, surround, side and top speakers
		// and of all of them together.
		struct DownmixLevels
		{
			float global = 1.0f;
			float center = 1.0f;
			float lfe = 1.0f;
			float surround = 1.0f;
			float side = 1.0f;
			float top = 1.0f;
		};

		// The values that change without a new graph, which the audio thread glides to over a block.
		struct Levels
		{
			uint64_t number = 0; // of the routing they belong to; until one as new plays, the last levels stay
			Play channel;
			Play phones;
			std::array<Play, g_maxCueMixes> cues;
			std::array<float, ControlRoomRouting::g_externals> externals{};
			std::array<float, ControlRoomRouting::g_monitors> monitors{}; // 0 but for the monitor selected
			std::array<DownmixLevels, ControlRoomRouting::g_monitors> downmix{};
			ControlRoomSolo solo;
			float talkback = 0.0f; // 0 while nobody talks
			float talkDim = 1.0f;
			bool dimCues = false;
			AutoDisable autoDisable = AutoDisable::Off;
		};

		// The gains an output's last block ended with (audio thread).
		struct Playing
		{
			std::array<float, ControlRoomRouting::g_sources> sources{};
			float listen = 0.0f;
			float talkback = 0.0f;
			float click = 0.0f;         // the click's level
			float clickPan[2] = {0, 0}; // its pan gains on a stereo output, left and right
			float audition = 0.0f;      // auditions and previews on the phones channel (phonesPreview)
		};

		// A monitor's filters (pp. 834-835) and their states across the graphs, which are the control room's: the
		// routing is new with every graph, and states that started over would cut the low-passed LFE channel and the
		// phase-shifted channels to zero for a moment, a click in the monitors. They start over only when the filters,
		// the main mix's format or the sample rate change.
		struct MonitorFilters
		{
			ChannelFormat room = ChannelFormat::None; // the main mix's format they were settled in
			double sampleRate = 0.0;
			bool lowPass = false;
			bool phaseShift = false;
			dsp::BiquadState lfe; // the low-pass's state
			// The room channels through the phase shift's branches, by channel and section, in the routing's order.
			std::array<dsp::BiquadState, g_maxFormatSpeakers * ControlRoomRouting::g_turnSections> states{};
		};

		void mix(const audio::DeviceBlock& device, const ControlRoomRouting& routing, const Block& block,
			const ControlRoomRouting::Output& output, float* const* to, int channels, const Play& play, float dim,
			float talking, Playing& playing, const float* soloFrom = nullptr, const float* soloTo = nullptr) noexcept;
		// Adds the metronome's click to an output, panned on a stereo one, gliding its gain over the block.
		static void click(const audio::DeviceBlock& device, const ControlRoomRouting& routing,
			const ControlRoomRouting::Output& output, float* const* to, int channels, const Block& block,
			const Play& play, Playing& playing) noexcept;
		// Audio thread: measures the room bus and every source for the meters.
		void measure(const audio::DeviceBlock& device, const ControlRoomRouting& routing, const Block& block) noexcept;
		// Makes next the state in a command: keeps it in the user setting unless the command's save is false, applies
		// and announces it. Returns the state.
		Json change(Engine& engine, CommandContext& context, const Json& next);
		// Sets what parameters give of the channel of that type (cue: a cue channel, by slot), as
		// controlRoom.setChannel does.
		void setChannel(Json& next, const std::string& kind, size_t number, const Json& parameters) const;
		// The user's own control room presets, each with its channels and the state of Exclusive Device Ports for
		// Monitor Channels (controlRoom.presets), and what applying one makes of this state (controlRoom.applyPreset).
		Json presets() const;
		Json appliedPreset(const std::string& name);
		void apply(Json next);
		Json state() const; // m_state with talk

		const settings::Store& m_settings;
		Json m_state;                 // audio.controlRoom with every member, ahead of the setting during a drag
		Json m_saved;                 // the setting as it was seen last
		Json m_routed;                // the channels, formats, ports and listen mode a routing is built from
		uint64_t m_number = 0;        // counts the changes of m_routed
		uint64_t m_synced = 0;        // m_number at the last sync()
		bool m_talking = false;       // for this session only
		ControlRoomSolo m_solo;       // for this session only, as talk
		bool m_phonesPreview = false; // audio.controlRoomPhonesPreview, as the routing plays it
		rt::TripleBuffer<Levels> m_levels;
		// The gains of the inputs that tracks record from, by number: the external inputs, and the talkback in
		// m_talkbackGain. They reach the audio thread without the graph, as the levels do.
		std::array<std::atomic<float>, g_maxExternalInputs> m_externalGains{};
		std::atomic<float> m_talkbackGain{1.0f};
		std::atomic<bool> m_enabled{false};  // any thread: meters()
		std::atomic<bool> m_preFader{false}; // any thread: the graph build reads it
		LevelMeter m_roomMeter;              // audio thread: the control room channel's signal meter
		std::array<std::atomic<float>, ControlRoomRouting::g_sources> m_sourcePeak{}; // published every 100 ms
		std::array<float, ControlRoomRouting::g_sources> m_sourceWindow{};            // audio thread
		uint64_t m_sourceFrames = 0;                                                  // audio thread
		std::atomic<uint32_t> m_sourceResets{0};                                      // meter.reset "controlRoom"

		Levels m_current; // audio thread, as all below: the newest levels whose routing plays
		Playing m_channel;
		Playing m_phones;
		std::array<Playing, g_maxCueMixes> m_cues;
		std::array<float, ControlRoomRouting::g_monitors> m_monitors{};
		std::array<DownmixLevels, ControlRoomRouting::g_monitors> m_monitorDownmix{};
		std::array<MonitorFilters, ControlRoomRouting::g_monitors> m_monitorFilters{}; // audio thread
		std::array<float, g_maxFormatSpeakers * g_maxFormatSpeakers> m_soloMatrix{};
		size_t m_soloChannels = 0;
		ChannelFormat m_soloFormat = ChannelFormat::None;
	};

	// The JSON schema of the user setting audio.controlRoom.
	Json controlRoomSchema();
}
