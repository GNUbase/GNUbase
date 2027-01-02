// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/graph/events.h"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

namespace gnubase::time
{
	class TempoMap;
}

namespace gnubase::engine
{
	struct MeterPublication;
}

namespace gnubase::engine::graph
{
	struct RoutedMidiNotes;

	// Frames of a block that play consecutive project positions.
	struct TransportSegment
	{
		uint32_t offset = 0;  // the segment's first frame in the block
		uint32_t frames = 0;  // at least 1
		int64_t position = 0; // the project position, in samples, of the segment's first frame
		bool recording = false;
		bool lap = false;       // cycle playback jumped here from the right locator: a cycle lap starts (#2067)
		uint64_t cycleLaps = 0; // Transport::laps() at the segment's first frame, which counts on across device opens
		// What a write needs to be judged where it happened (#70, #2502): the transport's counters at the segment's
		// first frame, and where a cycle lap or arranger turn left playback.
		uint64_t arrangerJumps = 0;
		uint64_t locates = 0;
		int64_t lapFrom = -1;
		int64_t arrangerJumpFrom = -1;
		// Not recording between a cycle's automatic punch out and the punch in that follows: the recording stays open.
		bool punchedOut = false;
	};

	// A count-in before playback starts, during which the metronome clicks on a timeline of its own (#101): the
	// project's tempo and signatures from origin on, or one tempo and signature with bars from 0.
	struct CountIn
	{
		int64_t length = 0; // samples
		bool projectTime = false;
		int64_t origin = 0; // projectTime: the project position the count-in starts at
		double bpm = 120.0;
		int numerator = 4;
		int denominator = 4;
		bool eventPattern = false; // record-start mode: repeat the signature event's click pattern
		int64_t patternTick = 0;   // project tick where recording starts, independently of pre-roll
	};

	// Where a block plays in the project. While playing, the segments cover the block in order, after the frames that
	// count in; a new segment starts where cycle playback jumps from the right to the left locator, and where recording
	// punches in or out. While stopped there are none.
	struct TransportBlock
	{
		bool playing = false;
		int64_t position = 0; // the project position of the block's first frame: the cursor while stopped
		const TransportSegment* segments = nullptr;
		size_t segmentCount = 0;
		double tempo = 120.0;   // quarter notes per minute at the block's first frame, from the project's tempo map
		bool recording = false; // whether any segment records
		bool click = false;     // the metronome click is on: transport.set metronome
		// While counting in: the block's first countInFrames frames count in, from countInPosition samples into
		// countIn. If the count-in ends in the block, playback starts after them, with the first segment.
		uint32_t countInFrames = 0;
		int64_t countInPosition = 0;
		CountIn countIn{};
		// The project's tempo map, for the tempo anywhere in the segments, or none: then tempo holds for the block.
		const gnubase::time::TempoMap* tempoMap = nullptr;
		bool cycle = false;    // playback cycles between the locators: cycle mode is on, outside arranger mode
		uint64_t discards = 0; // how many recordings Re-Record has thrown away so far (Transport::stop)
		// The generation of the graph that runs: processors play the newest of what was made for it or an earlier one
		// (rt::GenerationPublisher::acquire). Outside an engine's graphs, the newest.
		uint64_t generation = std::numeric_limits<uint64_t>::max();
		// The project position that is 0 for the plugin of a slot: not the project's start for an extension's editor.
		int64_t origin = 0;
	};

	// An extra audio bus a node receives besides its main audio, a plugin's side-chain input: its channels, each
	// frames long, and how many there are.
	struct AudioBus
	{
		float* const* audio = nullptr;
		int channels = 0;
	};

	// What a processor gets for one block.
	struct ProcessContext
	{
		// The node's audio, processed in place: on entry the sum of the node's audio inputs (silence if it has none),
		// on return the node's output.
		float* const* audio = nullptr;
		int channels = 0;
		uint32_t frames = 0;
		const EventBuffer& eventsIn;
		EventBuffer& eventsOut; // empty on entry; events for the nodes this one has event connections to
		const TransportBlock& transport;
		// Extra audio buses by side-chain input index, for a plugin's side-chain inputs. They are not part of the
		// node's audio. None for a node without side-chain connections.
		const AudioBus* sideChain = nullptr;
		int sideChainCount = 0;
		// The instrument's direct MIDI routes, whose holds it clears at a stop or reset.
		const std::vector<RoutedMidiNotes*>* routedMidiNotes = nullptr;
		// Anticipative processing (#3209): a prefetch thread processes this block ahead of the device, and its
		// meters keep what they measured here for the live side to publish when the block's frames play. Null: the
		// block plays now, and the meters publish at once.
		MeterPublication* meters = nullptr;
	};

	// Processes a node's audio and events on the audio thread: GNUbase's built-in processors (#20) and, until plugin
	// hosting (M05), placeholders for plugin slots. A processor is shared by the compiled graphs it is part of, so it
	// keeps its state when the graph is rebuilt. Only one of them processes at a time.
	class Processor
	{
	public:
		Processor() = default;
		virtual ~Processor() = default;
		Processor(const Processor&) = delete;
		Processor& operator=(const Processor&) = delete;

		// Audio thread. Real-time rules apply: no allocations, locks, blocking calls, I/O or exceptions.
		virtual void process(const ProcessContext& context) noexcept = 0;

		// The samples of delay this processor adds to its output. Read when a graph is compiled, after prepareFor;
		// latency compensation (#71) uses it.
		virtual uint32_t latency() const { return 0; }

		// How many frames this processor keeps sounding after its input went quiet, after prepareFor: the echoes of a
		// delay, a reverb's decay. UINT32_MAX for endless. Read off the audio thread, like latency.
		virtual uint32_t tail() const { return 0; }

		// Audio thread. Another number than before once its parameters may have got other values than those of the
		// events it played, e.g. as a plugin loaded a state or its user turned a knob: a modulator sends its values
		// again then (ModulationPlayer). 0 while a plugin loads them, when a modulator sends it none.
		virtual uint64_t settingsSerial() const noexcept { return 1; }

		// A prefetch thread, before it processes the block at transport ahead of the device, maybe while another one is
		// in process: whether everything the block plays is there, such as what is read from disk. Otherwise the block
		// waits, until the device needs it at the latest.
		virtual bool readyAhead(const TransportBlock& /*transport*/) const noexcept { return true; }

		// Audio thread. Forgets the past without reallocating: clears delay lines, filter states and voices. The
		// parameters keep their values. For hosts that must not let earlier audio ring on, e.g. after a locate.
		virtual void reset() noexcept {}

		// Audio thread, when a chain restarts in the device's block and is claimed, after a MIDI reset or a stop
		// with Reset on Stop: resets the MIDI state in this block, which a prefetch thread may have taken on a block
		// that was thrown away (#3209).
		virtual void resetMidi() noexcept {}

		// Compiling a graph calls this off the audio thread. It prepares the processor the first time and when the
		// sample rate or the maximum block size changes, which may only happen while no graph is processing.
		void prepareFor(double sampleRate, uint32_t maxFrames)
		{
			if (sampleRate == m_sampleRate && maxFrames == m_maxFrames)
				return;
			prepare(sampleRate, maxFrames);
			m_sampleRate = sampleRate;
			m_maxFrames = maxFrames;
		}

	protected:
		// Off the audio thread: allocate what process needs for blocks of up to maxFrames.
		virtual void prepare(double /*sampleRate*/, uint32_t /*maxFrames*/) {}

	private:
		double m_sampleRate = 0.0;
		uint32_t m_maxFrames = 0;
	};
}
