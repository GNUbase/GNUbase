// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audio/linksync.h"
#include "engine/audio/meters.h"
#include "engine/audio/transport.h"
#include "engine/audiofile/diskstream.h"
#include "engine/document/surroundpan.h"
#include "engine/engine.h"
#include "engine/graph/graph.h"
#include "engine/metronome/metronome.h"
#include "engine/plugins/hostmanager.h"
#include "engine/plugins/pluginslot.h"
#include "engine/processors/builtin.h"
#include "engine/processors/builtinplugin.h"
#include "engine/processors/drummachine.h"
#include "engine/processors/midieffects.h"
#include "engine/processors/sampler.h"
#include "ipc/connection.h"
#include "platform/audio/device.h"
#include "platform/hosttime.h"
#include "platform/log.h"
#include "platform/midi/dummyport.h"
#include "platform/rt/allocationcheck.h"
#include "platform/rt/realtime.h"
#include "platform/rt/snapshotpublisher.h"
#include "platform/rt/workerpool.h"
#include "plugin/extensions.h"
#include "plugin/plugin.h"
#include "plugin/remote/proxy.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#ifdef GNUBASE_RTCHECK_MALLOC
#include <cstring>
#include <malloc.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <initializer_list>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#ifndef GNUBASE_PLUGINHOST
#define GNUBASE_PLUGINHOST "gnubase-pluginhost"
#endif

// gnubase-tests links the RT checker (gnubase-rtcheck), which reports allocations made in real-time code.
using namespace gnubase::rt;

namespace
{
	std::atomic<int> g_violations{0};

	// Optimizers may remove allocations whose memory is never used; publishing the pointer keeps them.
	void* volatile g_keepAlive = nullptr;

	void countViolation(const char* /*what*/) noexcept
	{
		++g_violations;
	}

	// Counts violations instead of aborting, for the lifetime of the object.
	class RecordViolations
	{
	public:
		RecordViolations() : m_previous(setViolationHandler(&countViolation)) { g_violations = 0; }
		~RecordViolations() { setViolationHandler(m_previous); }
		RecordViolations(const RecordViolations&) = delete;
		RecordViolations& operator=(const RecordViolations&) = delete;

	private:
		ViolationHandler m_previous;
	};
}

TEST_CASE("the RT checker reports an allocation in real-time code", "[unit]")
{
	const RecordViolations record;
	std::vector<int> values;
	{
		const ScopedRealtimeContext realtime;
		values.reserve(16);
		g_keepAlive = values.data();
	}
	CHECK(g_violations == 1);
}

TEST_CASE("the RT checker reports a deallocation in real-time code", "[unit]")
{
	const RecordViolations record;
	auto value = std::make_unique<int>(42);
	g_keepAlive = value.get();
	{
		const ScopedRealtimeContext realtime;
		value.reset();
	}
	CHECK(g_violations == 1);
}

#if (defined(_MSC_VER) && defined(_DEBUG)) || defined(GNUBASE_RTCHECK_MALLOC)
// The RT checker sees the C heap too, for malloc in third-party code such as Rubber Band Library: MSVC debug builds,
// and Linux (not with sanitizers).
// Called through volatile pointers: compilers know the C heap functions touch no memory of the program, so they may
// move direct calls out of a real-time scope.
namespace
{
	void* (*volatile g_malloc)(std::size_t) = std::malloc;
	void* (*volatile g_realloc)(void*, std::size_t) = std::realloc;
	void* (*volatile g_calloc)(std::size_t, std::size_t) = std::calloc;
	void (*volatile g_free)(void*) = std::free;
}

TEST_CASE("the RT checker reports malloc and free in real-time code", "[unit]")
{
	const RecordViolations record;
	void* memory = nullptr;
	{
		const ScopedRealtimeContext realtime;
		memory = g_malloc(64);
		g_keepAlive = memory;
	}
	CHECK(g_violations == 1);
	void* grown = nullptr;
	{
		const ScopedRealtimeContext realtime;
		grown = g_realloc(memory, 128);
		g_keepAlive = grown;
	}
	CHECK(g_violations == 2);
	REQUIRE(grown != nullptr);
	memory = grown;
	{
		const ScopedRealtimeContext realtime;
		g_free(memory);
		g_free(nullptr); // frees nothing
	}
	CHECK(g_violations == 3);
	{
		const ScopedRealtimeContext realtime;
		memory = g_calloc(4, 16);
		g_keepAlive = memory;
	}
	CHECK(g_violations == 4);
	g_free(memory);
	// operator new reports once, not again for the malloc inside it.
	{
		const ScopedRealtimeContext realtime;
		const auto value = std::make_unique<int>(42);
		g_keepAlive = value.get();
	}
	CHECK(g_violations == 6);
	// Outside real-time code, all of them are fine.
	memory = g_malloc(64);
	g_keepAlive = memory;
	g_free(memory);
	CHECK(g_violations == 6);
}
#endif

#ifdef GNUBASE_RTCHECK_MALLOC
TEST_CASE("the RT checker reports aligned C allocations in real-time code", "[unit]")
{
	const RecordViolations record;
	void* memory = nullptr;
	int result = -1;
	{
		const ScopedRealtimeContext realtime;
		result = posix_memalign(&memory, 64, 256); // Rubber Band Library allocates this way on Linux
		g_keepAlive = memory;
	}
	REQUIRE(result == 0);
	CHECK(g_violations == 1);
	CHECK(reinterpret_cast<std::uintptr_t>(memory) % 64 == 0);
	{
		const ScopedRealtimeContext realtime;
		std::free(memory);
	}
	CHECK(g_violations == 2);
}

namespace
{
	char* (*volatile g_strdup)(const char*) = strdup;
	void* (*volatile g_memalign)(std::size_t, std::size_t) = memalign;
	void* (*volatile g_valloc)(std::size_t) = valloc;
	void* (*volatile g_pvalloc)(std::size_t) = pvalloc;
	void* (*volatile g_reallocarray)(void*, std::size_t, std::size_t) = reallocarray;
}

TEST_CASE("the RT checker reports allocations from inside the C library in real-time code", "[unit]")
{
	const RecordViolations record;
	char* copy = nullptr;
	{
		const ScopedRealtimeContext realtime;
		copy = g_strdup("allocated by the C library"); // its malloc call binds to the checker's
		g_keepAlive = copy;
	}
	REQUIRE(copy != nullptr);
	CHECK(g_violations == 1);
	std::free(copy);
	CHECK(g_violations == 1);
}

TEST_CASE("the RT checker reports the older C allocation functions in real-time code", "[unit]")
{
	const RecordViolations record;
	std::array<void*, 4> blocks{};
	{
		const ScopedRealtimeContext realtime;
		blocks[0] = g_memalign(64, 256);
		blocks[1] = g_valloc(256);
		blocks[2] = g_pvalloc(256);
		blocks[3] = g_reallocarray(nullptr, 4, 64);
		g_keepAlive = blocks[3];
	}
	CHECK(g_violations == 4);
	CHECK(reinterpret_cast<std::uintptr_t>(blocks[0]) % 64 == 0);
	for (void* block : blocks)
	{
		CHECK(block != nullptr);
		std::free(block);
	}
	CHECK(g_violations == 4);
	// reallocarray refuses a size that overflows, without allocating.
	{
		const ScopedRealtimeContext realtime;
		g_keepAlive = g_reallocarray(nullptr, SIZE_MAX, 2);
	}
	CHECK(g_keepAlive == nullptr);
}
#endif

TEST_CASE("allocations outside real-time code are fine", "[unit]")
{
	const RecordViolations record;
	const auto value = std::make_unique<int>(42);
	CHECK(*value == 42);
	CHECK(g_violations == 0);
}

TEST_CASE("assertNotRealtime reports only inside real-time code", "[unit]")
{
	const RecordViolations record;
	assertNotRealtime("blocking call");
	CHECK(g_violations == 0);
	{
		const ScopedRealtimeContext realtime;
		assertNotRealtime("blocking call");
	}
	CHECK(g_violations == 1);
}

TEST_CASE("real-time contexts nest", "[unit]")
{
	const RecordViolations record;
	std::vector<int> values;
	{
		const ScopedRealtimeContext outer;
		{
			const ScopedRealtimeContext inner;
		}
		CHECK(isRealtimeContext());
		values.reserve(16);
		g_keepAlive = values.data();
	}
	CHECK_FALSE(isRealtimeContext());
	CHECK(g_violations == 1);
}

TEST_CASE("logging from real-time code passes the RT checker", "[unit]")
{
	const gnubase::test::TempDir dir;
	const gnubase::logging::Session session(dir.path() / "test.log");
	{
		const RecordViolations violations;
		{
			const ScopedRealtimeContext realtime;
			gnubase::logging::info("block {} took {} ms in {} ({})", 42, 0.75, "Delay", "true");
		}
		CHECK(g_violations == 0);
	}
	gnubase::logging::flush();
	CHECK_THAT(gnubase::test::readText(dir.path() / "test.log"),
		Catch::Matchers::ContainsSubstring("block 42 took 0.75 ms in Delay (true)"));
}

TEST_CASE("SnapshotPublisher readers never allocate or free", "[unit]")
{
	SnapshotPublisher<std::vector<int>> publisher(std::make_unique<std::vector<int>>(64, 1));
	const RecordViolations record;
	publisher.publish(std::make_unique<std::vector<int>>(64, 2));
	int seen = 0;
	{
		const ScopedRealtimeContext realtime;
		seen = publisher.acquire().back();
		publisher.release();
	}
	publisher.publish(std::make_unique<std::vector<int>>(64, 3)); // frees the others outside real-time code
	CHECK(seen == 2);
	CHECK(g_violations == 0);
}

TEST_CASE("processing a processing graph and swapping in a new one never allocate or free", "[unit]")
{
	using namespace gnubase::engine::graph;
	// Every node kind, audio and event connections, and a processor that writes events.
	class Echo : public Processor
	{
	public:
		void process(const ProcessContext& context) noexcept override
		{
			for (const ProcessEvent& event : context.eventsIn)
				context.eventsOut.add(event);
		}
	};
	GraphDesc desc;
	desc.nodes = {{NodeKind::InputBus, 1, gnubase::engine::ChannelFormat::Stereo, nullptr},
		{NodeKind::Channel, 2, gnubase::engine::ChannelFormat::None, nullptr},
		{NodeKind::PluginSlot, 0, gnubase::engine::ChannelFormat::Stereo, std::make_shared<Echo>()},
		{NodeKind::Builtin, 0, gnubase::engine::ChannelFormat::Mono, std::make_shared<Echo>()},
		{NodeKind::OutputBus, 3, gnubase::engine::ChannelFormat::Stereo, nullptr}};
	desc.audio = {{0, 2}, {2, 3}, {2, 4}, {3, 4}};
	desc.events = {{1, 2}, {2, 3}};
	SnapshotPublisher<CompiledGraph> graphs(std::make_unique<CompiledGraph>(desc, 48000.0, 256));

	const RecordViolations record;
	const auto cycle = [&graphs]
	{
		const ScopedRealtimeContext realtime;
		const CompiledGraph& graph = graphs.acquire();
		ProcessEvent event;
		for (uint32_t offset = 0; offset < 256; offset += 16)
		{
			event.offset = offset;
			graph.events(1).add(event);
		}
		graph.process(256);
		graphs.release();
	};
	cycle();
	graphs.publish(std::make_unique<CompiledGraph>(desc, 48000.0, 256)); // built outside real-time code
	cycle();
	cycle();
	CHECK(g_violations == 0);
}

TEST_CASE("processing a graph on a worker pool never allocates or frees, on any thread", "[unit]")
{
	using namespace gnubase::engine::graph;
	using namespace gnubase::engine::processors;
	GraphDesc desc;
	for (int i = 0; i < 16; ++i)
		desc.nodes.push_back({NodeKind::Builtin, 0, gnubase::engine::ChannelFormat::Stereo,
			createBuiltin(i % 2 == 0 ? "testSynth" : "noise")});
	desc.nodes.push_back({NodeKind::Channel, 0, gnubase::engine::ChannelFormat::Stereo, nullptr});
	desc.nodes.push_back({NodeKind::OutputBus, 0, gnubase::engine::ChannelFormat::Stereo, nullptr});
	for (int i = 0; i < 16; ++i)
		desc.audio.push_back({i, i < 8 ? 16 : 17});
	desc.audio.push_back({16, 17});
	WorkerPool pool(3);
	const CompiledGraph graph(desc, 48000.0, 256);

	const RecordViolations record;
	for (int block = 0; block < 50; ++block)
	{
		ProcessEvent note;
		note.type = ProcessEvent::Type::NoteOn;
		note.key = static_cast<uint8_t>(40 + block);
		note.velocity = 0x8000;
		graph.events(0).add(note);
		const ScopedRealtimeContext realtime;
		graph.process(256, TransportBlock{}, &pool);
	}
	CHECK(g_violations == 0);
}

TEST_CASE("the transport applies requests and computes cycle segments without allocating", "[unit]")
{
	using namespace gnubase::engine;
	Transport transport(256);
	TransportSettings settings;
	settings.left = 100;
	settings.right = 101; // a jump every sample: the most segments a block can have
	settings.cycle = true;
	settings.returnToStart = true;
	REQUIRE(transport.set(settings));
	REQUIRE(transport.locate(100));
	REQUIRE(transport.play());

	const RecordViolations record;
	size_t segments = 0;
	for (int block = 0; block < 4; ++block)
	{
		const ScopedRealtimeContext realtime;
		segments = transport.advance(256).segmentCount;
	}
	CHECK(segments == 256);
	REQUIRE(transport.stop());
	{
		const ScopedRealtimeContext realtime;
		transport.advance(256);
	}
	CHECK(g_violations == 0);
}

TEST_CASE("the meters measure at every RMS resolution and sample rate without allocating", "[unit]")
{
	using namespace gnubase::engine;
	LevelMeter level;
	LoudnessMeter loudness;
	std::vector<float> signal(4096);
	for (size_t i = 0; i < signal.size(); ++i)
		signal[i] = (i % 7 == 0) ? 0.9f : -0.3f;
	std::array<const float*, g_maxMeterChannels> audio{};
	audio.fill(signal.data());
	const RecordViolations record;
	for (const double rate : {44100.0, 96000.0})
	{
		loudness.prepare(rate, true);
		for (const int resolution : {1, 7, 300, 1000})
		{
			level.setRms(resolution, resolution == 7);
			for (const int channels : {2, 1, g_maxMeterChannels})
			{
				const uint32_t frames = channels == 1 ? 1 : 4096;
				for (int block = 0; block < 16; ++block)
				{
					const ScopedRealtimeContext realtime;
					level.process(audio.data(), channels, frames, rate);
					loudness.process(audio.data(), channels, frames, block % 2 == 0);
				}
				level.reset();
				loudness.reset();
				CHECK(level.readFrame().channels == channels);
				CHECK(loudness.readFrame().channels == channels);
			}
		}
	}
	CHECK(g_violations == 0);
}

TEST_CASE("the surround panner and the Ambisonics rotation work out their gains without allocating", "[unit]")
{
	using namespace gnubase::engine;
	for (const std::string& name : formatNames()) // the table of formats is made off the audio thread
		channelCount(formatFromName(name).value_or(ChannelFormat::None));
	const RecordViolations record;
	float sum = 0.0f;
	{
		const ScopedRealtimeContext realtime;
		SurroundPan settings;
		settings.centerDistribution = settings.frontDivergence = settings.lfe = settings.sourceSize = 50.0;
		for (const ChannelFormat format :
			{ChannelFormat::Surround714, ChannelFormat::Ambisonics3, ChannelFormat::Ambisonics4})
		{
			SurroundGains gains{};
			surroundGains(format, 2, 0.3, settings, gains);
			sum += gains[0][0];
		}
		sum += ambisonicsRotation(10.0, 20.0, 30.0)[1][1];
		RotationGains fuma{};
		ambisonicsFuMaGains(3, true, fuma);
		sum += fuma[0][0];
	}
	CHECK(sum > 0.0f);
	CHECK(g_violations == 0);
}

TEST_CASE("every built-in processor processes notes and parameter changes without allocating", "[unit]")
{
	using namespace gnubase::engine::graph;
	using namespace gnubase::engine::processors;
	constexpr uint32_t frames = 256;
	std::vector<float> samples(size_t{2} * frames);
	float* const channels[] = {samples.data(), samples.data() + frames};
	EventBuffer eventsIn(64);
	EventBuffer eventsOut(64);

	const RecordViolations record;
	for (const BuiltinInfo& info : builtins())
	{
		const std::shared_ptr<Processor> processor = createBuiltin(info.id);
		processor->prepareFor(48000.0, frames);
		for (int block = 0; block < 4; ++block)
		{
			eventsIn.clear();
			for (const ParameterInfo& parameter : info.parameters)
			{
				ProcessEvent event;
				event.type = ProcessEvent::Type::Parameter;
				event.offset = 10;
				event.parameter = parameter.id;
				event.parameterValue = parameter.maximum;
				eventsIn.add(event);
			}
			ProcessEvent note;
			note.type = block < 2 ? ProcessEvent::Type::NoteOn : ProcessEvent::Type::NoteOff;
			note.offset = 20;
			note.key = 60;
			note.velocity = 0x8000;
			eventsIn.add(note);
			const ScopedRealtimeContext realtime;
			processor->process({channels, 2, frames, eventsIn, eventsOut, TransportBlock{}});
		}
	}
	CHECK(g_violations == 0);
}

TEST_CASE("the sampler plays notes, loops, slices, glides, fades and its filter without allocating", "[unit]")
{
	using namespace gnubase::engine::graph;
	using namespace gnubase::engine::processors;
	constexpr uint32_t frames = 256;
	std::vector<float> samples(size_t{2} * frames);
	float* const channels[] = {samples.data(), samples.data() + frames};
	EventBuffer eventsIn(64);
	EventBuffer eventsOut(64);
	auto sample = std::make_unique<Sample>();
	sample->left.assign(4800, 0.5f);
	sample->right.assign(4800, -0.5f);
	Sampler sampler;
	sampler.setSample(std::move(sample));
	sampler.prepareFor(48000.0, frames);

	const RecordViolations record;
	for (int block = 0; block < 12; ++block)
	{
		eventsIn.clear();
		const auto set = [&eventsIn](uint32_t id, double value)
		{
			ProcessEvent event;
			event.type = ProcessEvent::Type::Parameter;
			event.parameter = id;
			event.parameterValue = value;
			eventsIn.add(event);
		};
		set(Sampler::LoopMode, static_cast<double>(block % 6));
		set(Sampler::FilterOn, 1.0);
		set(Sampler::FilterType, static_cast<double>(block % 3));
		set(Sampler::Drive, 6.0);
		set(Sampler::PlaybackMode, block >= 6 ? 1.0 : 0.0);
		set(Sampler::Monophonic, block % 4 == 3 ? 1.0 : 0.0);
		set(Sampler::Reverse, static_cast<double>(block % 2));
		set(Sampler::Glide, block % 3 == 0 ? 0.0 : 20.0);
		set(Sampler::Fingered, static_cast<double>(block % 2));
		set(Sampler::FadeIn, 0.1);
		set(Sampler::FadeOut, 0.1);
		set(Sampler::LoopCrossfade, 0.05);
		// Every quality (p. 718), the turntable's speeds and the slices' fades (p. 720).
		set(Sampler::Quality, static_cast<double>(block % 5));
		set(Sampler::Turntable, static_cast<double>(block % 3));
		set(Sampler::SliceFadeIn, 10.0);
		set(Sampler::SliceFadeOut, 10.0);
		// The envelopes and LFOs, at their extremes: the scalar parameters here, the nodes with the channel's values.
		set(Sampler::PitchEnvAmount, 24.0);
		set(Sampler::PitchEnvMode, 3.0);
		set(Sampler::PitchEnvVelocity, 100.0);
		set(Sampler::FilterEnvAmount, -24.0);
		set(Sampler::FilterEnvMode, 1.0);
		set(Sampler::AmpEnvMode, 2.0);
		set(Sampler::AmpEnvVelocity, 100.0);
		set(Sampler::PitchLfo, 2.0);
		set(Sampler::PitchLfoDepth, 24.0);
		set(Sampler::FilterLfo, 1.0);
		set(Sampler::FilterLfoDepth, -24.0);
		set(Sampler::VolumeLfo, 1.0);
		set(Sampler::VolumeLfoDepth, 24.0);
		set(Sampler::PanLfo, 2.0);
		set(Sampler::PanLfoDepth, 1.0);
		for (int lfo = 0; lfo < 2; ++lfo)
			for (int field = 0; field < 9; ++field)
				set(Sampler::lfoParameter(lfo, static_cast<Sampler::LfoParameter>(field)), 1.0);
		set(Sampler::lfoParameter(0, Sampler::LfoWaveform), 7.0);
		set(Sampler::lfoParameter(1, Sampler::LfoWaveform), 6.0);
		set(Sampler::lfoParameter(0, Sampler::LfoFrequency), 100.0);
		set(Sampler::lfoParameter(1, Sampler::LfoFrequency), 100.0);
		std::map<uint32_t, double> nodes;
		for (int envelope = 0; envelope < 3; ++envelope)
		{
			nodes[envelopeNodeCount(envelope)] = 8.0;
			nodes[envelopeSustainNode(envelope)] = 1.0;
			for (int node = 0; node < 8; ++node)
			{
				nodes[envelopeNodeTime(envelope, node)] = 0.1 * node;
				nodes[envelopeNodeLevel(envelope, node)] = (node % 2 != 0) ? 1.0 : 0.0;
			}
		}
		sampler.setModulationValues(nodes);
		for (uint8_t key = 60; key < 64; ++key)
		{
			ProcessEvent note;
			note.type = block % 2 == 0 ? ProcessEvent::Type::NoteOn : ProcessEvent::Type::NoteOff;
			note.offset = 20 + key;
			note.key = key;
			note.velocity = 0x8000;
			eventsIn.add(note);
		}
		const ScopedRealtimeContext realtime;
		sampler.process({channels, 2, frames, eventsIn, eventsOut, TransportBlock{}});
	}
	CHECK(g_violations == 0);
}

TEST_CASE("the drum machine plays samples, every synth, groups and its effects without allocating", "[unit]")
{
	using namespace gnubase::engine::graph;
	using namespace gnubase::engine::processors;
	constexpr uint32_t frames = 256;
	std::vector<float> samples(size_t{2} * frames);
	float* const channels[] = {samples.data(), samples.data() + frames};
	EventBuffer eventsIn(256);
	EventBuffer eventsOut(64);
	auto sample = std::make_shared<Sample>();
	sample->left.assign(4800, 0.5f);
	sample->right.assign(4800, -0.5f);
	DrumMachine drums;
	drums.setSample(40, std::move(sample));
	// The pad parameters the events below set are automated: the others' events don't count.
	std::set<uint32_t> automated = {DrumMachine::padParameter(40, DrumMachine::Reverse)};
	for (uint32_t id = DrumMachine::padParameter(41, DrumMachine::Instrument);
		id < DrumMachine::padParameter(49, DrumMachine::Instrument); ++id)
		automated.insert(id);
	drums.setPadValues({{DrumMachine::padParameter(40, DrumMachine::Instrument), 1.0}}, automated);
	drums.prepareFor(48000.0, frames);

	const RecordViolations record;
	for (int block = 0; block < 12; ++block)
	{
		eventsIn.clear();
		const auto set = [&eventsIn](uint32_t id, double value)
		{
			ProcessEvent event;
			event.type = ProcessEvent::Type::Parameter;
			event.parameter = id;
			event.parameterValue = value;
			eventsIn.add(event);
		};
		for (int pad = 41; pad < 49; ++pad)
		{
			set(DrumMachine::padParameter(pad, DrumMachine::Instrument), static_cast<double>(pad - 39));
			set(DrumMachine::padParameter(pad, DrumMachine::ExclusiveGroup), static_cast<double>(pad % 2));
			set(DrumMachine::padParameter(pad, DrumMachine::Gate), static_cast<double>(block % 2));
			set(DrumMachine::padParameter(pad, DrumMachine::DelaySend), 50.0);
			set(DrumMachine::padParameter(pad, DrumMachine::ReverbSend), 50.0);
		}
		set(DrumMachine::padParameter(40, DrumMachine::Reverse), static_cast<double>(block % 2));
		set(DrumMachine::DelaySync, static_cast<double>(block % 2));
		for (uint8_t key = 40; key < 49; ++key)
		{
			ProcessEvent note;
			note.type = block % 3 == 2 ? ProcessEvent::Type::NoteOff : ProcessEvent::Type::NoteOn;
			note.offset = 20 + key;
			note.key = key;
			note.velocity = 0x8000;
			eventsIn.add(note);
		}
		const ScopedRealtimeContext realtime;
		drums.process({channels, 2, frames, eventsIn, eventsOut, TransportBlock{}});
	}
	CHECK(g_violations == 0);
}

TEST_CASE("event-owned click patterns and count-ins pass the RT checker", "[unit]")
{
	using namespace gnubase::engine;
	metronome::Metronome click;
	metronome::SoundLibrary sounds;
	metronome::MetronomeSettings settings;
	settings.midi = true;
	const gnubase::time::SignatureMap signatures(
		std::vector<gnubase::time::SignatureChange>{{0, {4, 4}, {1, 0, 4, 0}}, {1, {4, 4}, {4, 0}}});
	click.setConfig(metronome::compile(settings, gnubase::time::TempoMap{120.0}, signatures, 48000.0, 48000.0, sounds));
	std::array<float, 256> samples{};
	float* const channels[] = {samples.data()};
	const graph::EventBuffer in(64);
	graph::EventBuffer out(64);
	const graph::TransportSegment segment{0, 256, 96000};
	const RecordViolations record;
	for (const int mode : {0, 1, 2})
	{
		click.reset();
		out.clear();
		graph::TransportBlock transport;
		transport.click = true;
		transport.playing = mode == 0;
		transport.segments = &segment;
		transport.segmentCount = mode == 0 ? 1 : 0;
		transport.countInFrames = mode == 0 ? 0 : 256;
		transport.countIn.projectTime = mode == 2;
		transport.countIn.origin = 96000;
		transport.countIn.eventPattern = mode == 1;
		transport.countIn.patternTick = signatures.barStart(1);
		{
			const ScopedRealtimeContext realtime;
			click.process({channels, 1, 256, in, out, transport});
		}
		CHECK(!out.empty());
	}
	CHECK(g_violations == 0);
}

TEST_CASE("click audition and restoring the normal click pass the RT checker", "[unit]")
{
	using namespace gnubase::engine;
	metronome::Metronome click;
	metronome::SoundLibrary sounds;
	metronome::MetronomeSettings settings;
	settings.midi = true;
	std::array<float, 256> samples{};
	float* const channels[] = {samples.data()};
	const graph::EventBuffer in(64);
	graph::EventBuffer out(64);
	const RecordViolations record;
	for (const uint64_t session : {1, 1, 0, 2, 0})
	{
		click.setConfig(metronome::compile(settings, gnubase::time::TempoMap{120.0}, gnubase::time::SignatureMap{},
			48000.0, 48000.0, sounds, session));
		out.clear();
		const ScopedRealtimeContext realtime;
		click.process({channels, 1, 256, in, out, graph::TransportBlock{}});
	}
	CHECK(g_violations == 0);
}

TEST_CASE("every built-in processor processes signals, parameter sweeps and resets without allocating", "[unit]")
{
	using namespace gnubase::engine::graph;
	using namespace gnubase::engine::processors;
	constexpr uint32_t frames = 256;
	EventBuffer eventsIn(256);
	EventBuffer eventsOut(64);
	TransportBlock transport;
	transport.tempo = 97.0;

	const RecordViolations record;
	for (const int channels : {1, 2, 6})
	{
		std::vector<float> samples(static_cast<size_t>(channels) * frames);
		std::vector<float*> pointers;
		pointers.reserve(static_cast<size_t>(channels));
		for (int c = 0; c < channels; ++c)
			pointers.push_back(samples.data() + (static_cast<size_t>(c) * frames));
		for (const BuiltinInfo& info : builtins())
		{
			const std::shared_ptr<Processor> processor = createBuiltin(info.id);
			processor->prepareFor(48000.0, frames);
			for (int block = 0; block < 6; ++block)
			{
				// A loud signal, every parameter at its minimum, maximum and default in turn, and a reset.
				for (size_t i = 0; i < samples.size(); ++i)
					samples[i] = (i % 7 == 0 ? 3.0f : -0.5f) * static_cast<float>(block % 3);
				eventsIn.clear();
				for (const ParameterInfo& parameter : info.parameters)
				{
					ProcessEvent event;
					event.type = ProcessEvent::Type::Parameter;
					event.offset = static_cast<uint32_t>(block * 40);
					event.parameter = parameter.id;
					event.parameterValue = parameter.defaultValue;
					if (block % 3 == 0)
						event.parameterValue = parameter.minimum;
					else if (block % 3 == 1)
						event.parameterValue = parameter.maximum;
					eventsIn.add(event);
				}
				const ScopedRealtimeContext realtime;
				processor->process({pointers.data(), channels, frames, eventsIn, eventsOut, transport});
				if (block == 3)
					(*processor).reset();
			}
		}
	}
	CHECK(g_violations == 0);
}

TEST_CASE("the built-in plugins process, flush parameters and reset without allocating", "[unit]")
{
	using namespace gnubase;
	using namespace gnubase::plugin;
	class NullHost final : public Host
	{
	public:
		void requestRestart() override {}
		void requestProcess() override {}
		void requestCallback() override {}
		void* extension(std::string_view /*id*/) override { return nullptr; }
	};
	constexpr uint32_t frames = 128;
	std::vector<float> in(size_t{2} * frames, 0.25f);
	std::vector<float> out(size_t{2} * frames, 0.0f);
	float* const inputs[] = {in.data(), in.data() + frames};
	float* const outputs[] = {out.data(), out.data() + frames};
	EventList eventsIn(64);
	EventList eventsOut(64);
	TransportSegment segment;
	segment.transport.flags = Transport::Playing | Transport::TempoValid;

	NullHost host;
	engine::processors::BuiltinFactory factory;
	const RecordViolations record;
	for (size_t i = 0; i < factory.count(); ++i)
	{
		const std::unique_ptr<Plugin> instance = factory.create(factory.descriptor(i).id, host);
		REQUIRE(instance->init());
		REQUIRE(instance->activate(48000.0, 1, frames));
		auto* params = extension<Params>(*instance);
		const uint32_t inputCount = extension<AudioPorts>(*instance)->audioPortCount(true);
		const std::vector<AudioBuffer> inputBuffers(inputCount, AudioBuffer{inputs, 2, 0});
		REQUIRE(instance->startProcessing());
		for (int block = 0; block < 4; ++block)
		{
			eventsIn.clear();
			ParamInfo info;
			for (uint32_t p = 0; p < params->paramCount(); ++p)
				if (params->paramInfo(p, info))
				{
					Event event;
					event.offset = static_cast<uint32_t>(block * 8);
					event.type = EventType::ParamValue;
					event.param = info.id;
					event.value = block % 2 == 0 ? info.maximum : info.defaultValue;
					eventsIn.push(event);
				}
			AudioBuffer output{outputs, 2, 0};
			// The event lists are references, so they come first; the rest is set by name.
			Process process{0, -1, ProcessMode::Realtime, nullptr, 0, nullptr, 0, eventsIn, eventsOut, nullptr, 0};
			process.frames = frames;
			process.steadyTime = int64_t{block} * frames;
			process.audioInputs = inputBuffers.data();
			process.audioInputCount = inputCount;
			process.audioOutputs = &output;
			process.audioOutputCount = 1;
			process.transport = &segment;
			process.transportCount = 1;
			const ScopedRealtimeContext realtime;
			CHECK(instance->process(process) == ProcessStatus::Continue);
			eventsOut.clear();
			params->flushParams(eventsIn, eventsOut);
			(*instance).reset();
		}
		instance->stopProcessing();
		instance->deactivate();
	}
	CHECK(g_violations == 0);
}

TEST_CASE("a plugin slot takes parameter values and bypass while it processes, without allocating or locking", "[unit]")
{
	using namespace gnubase;
	class NullHost final : public plugin::Host
	{
	public:
		void requestRestart() override {}
		void requestProcess() override {}
		void requestCallback() override {}
		void* extension(std::string_view /*id*/) override { return nullptr; }
	};
	NullHost host;
	std::unique_ptr<plugin::Plugin> limiter = engine::processors::BuiltinFactory().create("builtin:limiter", host);
	REQUIRE(limiter->init());
	engine::plugins::PluginSlot slot(std::move(limiter));
	REQUIRE(slot.activate(48000.0, 128));
	CHECK(slot.activeFor(48000.0, 128));
	CHECK(slot.latency() == 48); // 1 ms look-ahead

	std::vector<float> left(128);
	std::vector<float> right(128);
	const std::array<float*, 2> audio{left.data(), right.data()};
	const engine::graph::EventBuffer eventsIn(4);
	engine::graph::EventBuffer eventsOut(4);
	const engine::graph::TransportBlock transport;
	const RecordViolations record;
	for (int i = 0; i < 100; ++i)
	{
		// The command thread's calls, between blocks.
		slot.setParameters({{1, i % 2 == 0 ? -12.0 : -0.3}}); // the ceiling
		slot.setBypass(i % 3 == 0 || i == 98);
		std::fill(left.begin(), left.end(), 0.5f);
		std::fill(right.begin(), right.end(), -0.5f);
		const ScopedRealtimeContext realtime;
		slot.process({audio.data(), 2, 128, eventsIn, eventsOut, transport});
		eventsOut.clear();
	}
	CHECK(g_violations == 0);
	CHECK(!slot.failed());
	CHECK(left[0] == 0.5f); // the last blocks, 98 and 99, were bypassed: no crossfade in 99
	CHECK(right[127] == -0.5f);
	CHECK(slot.latency() == 48); // bypassed too: its input is delayed by as much
	slot.deactivate();
	CHECK(!slot.activeFor(48000.0, 128));
	CHECK(slot.latency() == 0);
}

TEST_CASE("rendering a project through the dummy device passes the RT checker", "[unit]")
{
	using gnubase::engine::Json;
	gnubase::engine::Engine engine;
	gnubase::engine::Client client(engine);
	const auto run = [&client](const std::string& command, const Json& parameters)
	{
		const gnubase::engine::Result result = client.call(command, parameters);
		INFO(command << ": " << result.error);
		REQUIRE(result.ok());
	};
	run("track.add", {{"type", "group"}});
	run("track.add", {{"type", "audio"}});
	run("track.add", {{"type", "audio"}, {"format", "mono"}}); // formats converted where they reach the output
	run("track.add", {{"type", "audio"}, {"format", "5.1"}});
	run("audio.setDevice", {{"blockSize", 64}, {"captureSeconds", 1}, {"input", {{"processor", "noise"}}}});

	const RecordViolations record;
	run("audio.render", {{"frames", 4800}});
	run("track.add", {{"type", "audio"}}); // a new graph, swapped in between blocks
	run("audio.render", {{"frames", 4800}});
	CHECK(g_violations == 0);
}

TEST_CASE("MIDI clock and timecode to MIDI output ports, with cycle jumps and stops, and following the timecode pass "
		  "the RT checker",
	"[unit]")
{
	// #197: SyncFollower follows the timecode the test sends to one loopback, stamped in the past so that it comes in
	// at the next block's first frame; then SyncOutput makes clock and timecode and queues them for another. Not at
	// once: the engine's own messages come back up to 1.3 ms ahead and hold up the input queue behind them.
	using gnubase::engine::Json;
	auto dummy = std::make_unique<gnubase::midi::DummyBackend>();
	gnubase::midi::DummyBackend& backend = *dummy;
	dummy->addLoopback("Clock");
	dummy->addLoopback("Tape");
	std::vector<std::unique_ptr<gnubase::midi::Backend>> midi;
	midi.push_back(std::move(dummy));
	gnubase::engine::Engine engine(gnubase::audio::makeBackends(), {}, std::move(midi));
	gnubase::engine::Client client(engine);
	const auto run = [&client](const std::string& command, const Json& parameters = Json::object())
	{
		const gnubase::engine::Result result = client.call(command, parameters);
		INFO(command << ": " << result.error);
		REQUIRE(result.ok());
		return result.value;
	};
	run("audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 1}});
	run("sync.set",
		{{"sources",
			{{"externalSync", true}, {"timecode", "mtc"}, {"mtcInput", "dummy/in/Tape"}, {"dropOutFrames", 100}}}});
	run("audio.render", {{"frames", 64}}); // the new graph

	const std::unique_ptr<gnubase::midi::Output> tape = backend.openOutput("Tape");
	// A full timecode at 25 fps, 00:00:<seconds>:00, and the next quarter frame.
	const auto sendTimecode = [&tape](int seconds)
	{
		const gnubase::HostTime past = gnubase::hostTime() - 1000000000;
		for (const int data : {0x00, 0x10, 0x20 | (seconds & 0xF), 0x30 | (seconds >> 4), 0x40, 0x50, 0x60, 0x72, 0x02})
		{
			gnubase::audio::MidiMessage message;
			message.size = 2;
			message.bytes = {0xF1, static_cast<uint8_t>(data), 0};
			tape->send(message, past);
		}
	};

	const RecordViolations record;
	sendTimecode(10);
	// The follower publishes a target half a second (375 blocks of 64) ahead, the render loop cues it and answers,
	// and the timecode reaches it 375 blocks on, where playback starts.
	run("audio.render", {{"frames", 376 * 64}});
	CHECK(run("transport.get").at("playing") == true);
	run("audio.render", {{"frames", 4800}});
	sendTimecode(20);
	run("audio.render", {{"frames", 48000}}); // the timecode jumps: the same, at the master's new position
	const Json transport = run("transport.get");
	CHECK(transport.at("playing") == true);
	CHECK(transport.at("position") == 963840 + 24000 + (376 * 64)); // 20.08 s, half a second on, played on from there
	run("audio.render", {{"frames", 200000}}); // the timecode drops out: after 100 frames the follower stops playback
	CHECK(run("transport.get").at("playing") == false);

	run("sync.set",
		{{"midiClock", {{"ports", {"dummy/out/Clock"}}, {"sendInStop", true}}},
			{"mtc", {{"ports", {"dummy/out/Clock"}}}}});
	run("transport.set", {{"left", 0}, {"right", 24000}, {"cycle", true}});
	run("transport.locate", {{"position", 0}});
	run("audio.render", {{"frames", 2400}}); // stopped
	run("transport.play");
	run("audio.render", {{"frames", 60000}}); // two cycle jumps
	run("transport.stop");
	run("audio.render", {{"frames", 2400}});
	CHECK(g_violations == 0);
}

TEST_CASE("reading an Ableton Link session and following it passes the RT checker", "[unit]")
{
	using namespace gnubase::engine;
	// A real session, switched off so that it stays off the network: the phase is read the same way as while it is on.
	const std::unique_ptr<LinkSession> session = makeLinkSession(120.0, [] {});
	Transport transport;
	LinkFollower follower;
	const gnubase::time::TempoMap tempo(120.0);
	const gnubase::time::SignatureMap signatures;
	REQUIRE(transport.locate(12345));
	REQUIRE(transport.play());
	bool moved = false;
	double phases = 0.0;

	const RecordViolations record;
	for (int block = 0; block < 400; ++block)
	{
		{
			const ScopedRealtimeContext realtime;
			transport.update();
			const int64_t position = transport.positionNow();
			// The session half a bar on, at the block's own time.
			const BarPhase bar = barPhase(tempo.toTicks(position, 48000.0), signatures);
			const gnubase::HostTime at = position * 1000000000 / 48000;
			const double read = session->phaseAt(at, bar.quantum);
			phases += read;
			const int64_t to = follower.follow(position, position, transport.moveRange(false), 480,
				std::fmod((static_cast<double>(at) * 2e-9) + 2.0, bar.quantum), tempo, signatures, 48000.0);
			if (to != CuedChase::g_keep)
			{
				moved = true;
				transport.moveAlong(to, nullptr);
			}
			transport.advance(480);
		}
		if (const auto [target, sequence] = follower.chase().target(); sequence != 0)
			follower.chase().acknowledge(sequence, target);
	}
	CHECK(moved);
	CHECK(phases > 0.0);
	CHECK(g_violations == 0);
}

TEST_CASE("recording audio, with cycle laps and a punch out, passes the RT checker", "[integration]")
{
	using gnubase::engine::Json;
	const gnubase::test::TempDir dir;
	gnubase::engine::Engine engine;
	gnubase::engine::Client client(engine);
	const auto run = [&client](const std::string& command, const Json& parameters)
	{
		const gnubase::engine::Result result = client.call(command, parameters);
		INFO(command << ": " << result.error);
		REQUIRE(result.ok());
		return result.value;
	};
	run("audio.setDevice", {{"blockSize", 64}, {"captureSeconds", 1}, {"input", {{"processor", "noise"}}}});
	run("project.save", {{"path", (dir.path() / "rt.dawproject").u8string()}});
	run("settings.set", {{"key", "audio.preRecordSeconds"}, {"value", 0.01}});
	const Json channel = run("track.add", {{"type", "audio"}}).at("channel").at("id");
	run("channel.set", {{"channel", channel}, {"recordEnable", true}});
	run("transport.set", {{"left", 0}, {"right", 2000}, {"cycle", true}});

	const RecordViolations record;
	run("audio.render", {{"frames", 640}});
	run("transport.record", Json::object());
	run("audio.render", {{"frames", 4800}});
	run("transport.record", {{"record", false}});
	run("audio.render", {{"frames", 640}});
	run("channel.set", {{"channel", channel}, {"recordEnable", false}});
	run("audio.render", {{"frames", 640}});
	CHECK(g_violations == 0);
}

TEST_CASE("MIDI injected into tracks and captured from instruments passes the RT checker", "[unit]")
{
	using gnubase::engine::Json;
	std::vector<std::unique_ptr<gnubase::midi::Backend>> midiBackends;
	midiBackends.push_back(std::make_unique<gnubase::midi::DummyBackend>());
	gnubase::engine::Engine engine(gnubase::audio::makeBackends(), {}, std::move(midiBackends));
	gnubase::engine::Client client(engine);
	const auto run = [&client](const std::string& command, const Json& parameters)
	{
		const gnubase::engine::Result result = client.call(command, parameters);
		INFO(command << ": " << result.error);
		REQUIRE(result.ok());
		return result.value;
	};
	run("audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 1}});
	const Json instrumentTrack = run("track.add", {{"type", "instrument"}});
	const Json instrument = instrumentTrack.at("channel").at("id");
	const Json midiTrack = run("track.add", {{"type", "midi"}});
	const Json midi = midiTrack.at("channel").at("id");
	run("channel.set", {{"channel", instrument}, {"instrument", "testSynth"}});
	run("channel.set", {{"channel", midi}, {"output", instrument}});
	// Equal played pitches on different ports, live transposition, graph changes and mute's routed note-offs.
	run("drumMap.add",
		{{"track", midiTrack.at("track").at("id")},
			{"sounds",
				{{{"pitch", 92}, {"output", "dummy/out/One"}},
					{{"pitch", 93}, {"oNote", 92}, {"output", "dummy/out/Two"}}}}});
	run("channel.set", {{"channel", midi}, {"modifiers", {{"transpose", 12}}}});
	// The instrument track's articulation map: some of the notes are remote triggers of its sound slots (#175), two
	// of them add-on slots of one group, of which one ends the other (#1667).
	const Json addOnOutputs = {{{"status", "controller"}, {"data1", 68}, {"data2", 127}},
		{{"status", "controller"}, {"data1", 68}, {"data2", 0}, {"off", true}}};
	const Json map = run("articulationMap.add",
		{{"latch", false},
			{"articulations",
				{{{"name", "Legato"}, {"type", "attribute"}, {"group", 0}},
					{{"name", "Mute"}, {"type", "attribute"}, {"group", 0}}}},
			{"slots",
				{{{"name", "One"}, {"trigger", 50},
					 {"outputs",
						 {{{"status", "note"}, {"data1", 24}}, {{"status", "controller"}, {"data1", 32}, {"data2", 1}},
							 {{"status", "program"}, {"data1", 3}, {"off", true}}}}},
					{{"name", "Two"}, {"trigger", 60}, {"channel", 2}, {"transpose", 12}, {"velocity", 150},
						{"outputs", {{{"status", "note"}, {"data1", 25}}}}},
					{{"name", "Legato"}, {"articulations", {"Legato"}}, {"addOn", true}, {"trigger", 55},
						{"outputs", addOnOutputs}},
					{{"name", "Mute"}, {"articulations", {"Mute"}}, {"addOn", true}, {"trigger", 56},
						{"outputs", addOnOutputs}}}}})
						 .at("map")
						 .at("id");
	run("track.set", {{"track", instrumentTrack.at("track").at("id")}, {"articulationMap", map}});
	Json messages = Json::array();
	for (int i = 0; i < 64; ++i)
	{
		messages.push_back({{"position", i * 50}, {"bytes", {0x90, 48 + i, 100}}});
		messages.push_back({{"position", (i * 50) + 300}, {"bytes", {0x80, 48 + i, 0}}});
		messages.push_back({{"position", i * 50}, {"bytes", {0xB0, 1, i}}});
	}
	run("midi.inject", {{"channel", instrument}, {"messages", messages}});
	run("midi.inject", {{"channel", midi}, {"messages", messages}});

	const RecordViolations record;
	run("audio.render", {{"frames", 2400}});
	run("channel.set", {{"channel", midi}, {"mute", true}}); // a new graph, ending notes on both ports
	run("audio.render", {{"frames", 2400}});
	run("midi.capture", Json::object());
	CHECK(g_violations == 0);
}

TEST_CASE("the chord pads' remote keys, players, pattern, sections and snap pass the RT checker", "[integration]")
{
	// #1089: what the audio thread does for the chord pads: midi::PadVoices for each player, Filter Notes, the
	// chord modifiers' and controls' keys, the sections player mode, the pattern player and Snap Playback.
	using gnubase::engine::Json;
	auto dummy = std::make_unique<gnubase::midi::DummyBackend>();
	gnubase::midi::DummyBackend& backend = *dummy;
	backend.addLoopback("Keys");
	std::vector<std::unique_ptr<gnubase::midi::Backend>> midi;
	midi.push_back(std::move(dummy));
	gnubase::engine::Engine engine(gnubase::audio::makeBackends(), {}, std::move(midi));
	gnubase::engine::Client client(engine);
	const auto run = [&client](const std::string& command, const Json& parameters = Json::object())
	{
		const gnubase::engine::Result result = client.call(command, parameters);
		INFO(command << ": " << result.error);
		REQUIRE(result.ok());
		return result.value;
	};
	run("audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 1}});
	const Json added = run("track.add", {{"type", "instrument"}});
	run("channel.set", {{"channel", added.at("channel").at("id")}, {"instrument", "testSynth"}, {"monitor", true}});
	const Json second = run("track.add", {{"type", "instrument"}});
	run("channel.set", {{"channel", second.at("channel").at("id")}, {"instrument", "testSynth"}, {"monitor", true}});
	run("chordPads.addPlayer", {{"library", "piano"}, {"track", second.at("track").at("id")}});
	run("chordPads.set",
		{{"player", 0}, {"remote", true}, {"filterNotes", true}, {"modifiers", true}, {"controlSources", {"pitchBend"}},
			{"snapPlayback", true}, {"overlaps", "legato"}});
	run("midi.ports");
	const auto keys = backend.openOutput("Keys");
	const auto send = [&keys](uint8_t status, uint8_t data1, uint8_t data2)
	{
		gnubase::audio::MidiMessage message;
		message.size = 3;
		message.bytes = {status, data1, data2};
		keys->send(message, gnubase::hostTime());
	};
	run("transport.play");
	run("audio.render", {{"frames", 640}});

	const RecordViolations record;
	for (int round = 0; round < 3; ++round)
	{
		for (const uint8_t key : std::array<uint8_t, 6>{36, 38, 40, 47, 49, 60})
			send(0x90, key, 100);
		send(0xE0, 0, 100);
		run("chordPads.trigger", {{"pad", 2}});
		run("audio.render", {{"frames", 6400}});
		for (const uint8_t key : std::array<uint8_t, 6>{36, 38, 40, 47, 49, 60})
			send(0x80, key, 0);
		run("chordPads.trigger", {{"pad", 2}, {"on", false}});
		run("audio.render", {{"frames", 6400}});
		// The pattern player, then the sections player mode, in the rounds after.
		if (round == 0)
			run("chordPads.setPattern", {{"preset", "arpeggioUp"}});
		else
			run("chordPads.set", {{"mode", "sections"}});
		run("audio.render", {{"frames", 64}});
	}
	for (const uint8_t key : std::array<uint8_t, 4>{36, 55, 56, 57})
		send(0x90, key, 90);
	run("audio.render", {{"frames", 6400}});
	for (const uint8_t key : std::array<uint8_t, 4>{57, 56, 55, 36})
		send(0x80, key, 0);
	run("audio.render", {{"frames", 6400}});
	run("transport.stop");
	run("audio.render", {{"frames", 640}});
	CHECK(g_violations == 0);
}

TEST_CASE("every built-in MIDI effect processes notes, parameter changes and resets without allocating", "[unit]")
{
	using namespace gnubase::engine::graph;
	using namespace gnubase::engine::processors;
	constexpr uint32_t frames = 256;
	EventBuffer eventsIn(256);
	EventBuffer eventsOut(1024);
	TransportBlock transport;
	transport.tempo = 400.0; // a step every 3600 frames at 1/4, every 450 at 1/32

	const RecordViolations record;
	for (const BuiltinInfo& info : midiEffects())
	{
		const std::shared_ptr<MidiEffect> effect = createMidiEffect(info.id);
		effect->prepareFor(48000.0, frames);
		for (int block = 0; block < 40; ++block)
		{
			eventsIn.clear();
			eventsOut.clear();
			for (const ParameterInfo& parameter : info.parameters)
			{
				ProcessEvent event;
				event.type = ProcessEvent::Type::Parameter;
				event.offset = 5;
				event.parameter = parameter.id;
				event.parameterValue = block % 2 == 0 ? parameter.maximum : parameter.minimum;
				eventsIn.add(event);
			}
			for (uint8_t key = 0; key < 24; ++key)
			{
				ProcessEvent note;
				note.type = block % 4 < 2 ? ProcessEvent::Type::NoteOn : ProcessEvent::Type::NoteOff;
				note.offset = 10U + key;
				note.key = static_cast<uint8_t>(100 + key);
				note.velocity = 0x8000;
				eventsIn.add(note);
			}
			const ScopedRealtimeContext realtime;
			effect->process({nullptr, 0, frames, eventsIn, eventsOut, transport});
			if (block == 30)
				(*effect).reset();
		}
	}
	CHECK(g_violations == 0);
}

TEST_CASE("MIDI inserts, sends and input transformers on tracks, and changing them while they play, pass the RT "
		  "checker",
	"[unit]")
{
	using gnubase::engine::Json;
	gnubase::engine::Engine engine;
	gnubase::engine::Client client(engine);
	const auto run = [&client](const std::string& command, const Json& parameters)
	{
		const gnubase::engine::Result result = client.call(command, parameters);
		INFO(command << ": " << result.error);
		REQUIRE(result.ok());
		return result.value;
	};
	run("audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 1}});
	const Json instrument = run("track.add", {{"type", "instrument"}}).at("channel").at("id");
	const Json midi = run("track.add", {{"type", "midi"}}).at("channel").at("id");
	run("channel.set", {{"channel", instrument}, {"instrument", "testSynth"}});
	run("channel.set", {{"channel", midi}, {"output", instrument}});
	const Json effects = {{"slots",
		{{{"effect", "chordGenerator"}}, {{"effect", "arpeggiator"}, {"parameters", {{"rate", "1/32"}}}},
			{{"effect", "transformer"}, {"parameters", {{"value", 5}}}}}}};
	for (const Json& channel : {instrument, midi})
	{
		run("channel.set", {{"channel", channel}, {"midiInserts", effects}});
		run("channel.set", {{"channel", channel}, {"midiSends", effects}});
	}
	// Inserts above the divider, sends before the modifiers and a send to another instrument track.
	const Json other = run("track.add", {{"type", "instrument"}}).at("channel").at("id");
	run("channel.set", {{"channel", other}, {"instrument", "testSynth"}});
	run("channel.set", {{"channel", instrument}, {"midiInserts", {{"divider", 2}}}});
	run("channel.set", {{"channel", midi}, {"midiSends", {{"pre", true}, {"slots", {{{"output", other}}}}}}});
	run("channel.set",
		{{"channel", midi}, {"midiSends", {{"slots", {Json::object(), {{"output", "dummy/out/Send"}}}}}}});
	run("channel.set", {{"channel", midi}, {"modifiers", {{"transpose", 3}}}});
	// Input transformers, the track's and the project's, run before the effects.
	const Json rules = {
		{"filters", Json::array({{{"target", "type"}, {"condition", "equal"}, {"parameter1", "note"}}})},
		{"function", "insert"},
		{"actions", Json::array({{{"target", "subtype"}, {"operation", "add"}, {"parameter1", 7}}})}};
	const Json modules = {{{"on", true}, {"rules", rules}}, {{"on", true}, {"rules", rules}}};
	run("midi.setInputTransformer", {{"modules", modules}});
	run("channel.set", {{"channel", instrument}, {"inputTransformer", {{"mode", "track"}, {"modules", modules}}}});
	run("channel.set", {{"channel", midi}, {"inputTransformer", {{"mode", "project"}}}});
	Json messages = Json::array();
	for (int i = 0; i < 32; ++i)
	{
		messages.push_back({{"position", i * 70}, {"bytes", {0x90, 48 + i, 100}}});
		messages.push_back({{"position", (i * 70) + 1500}, {"bytes", {0x80, 48 + i, 0}}});
	}
	run("midi.inject", {{"channel", instrument}, {"messages", messages}});
	run("midi.inject", {{"channel", midi}, {"messages", messages}});

	const RecordViolations record;
	run("audio.render", {{"frames", 1200}});
	run("midi.reset", Json::object());
	run("audio.render", {{"frames", 64}});
	run("settings.set", {{"key", "midi.resetOnStop"}, {"value", true}});
	run("transport.play", Json::object());
	run("audio.render", {{"frames", 64}});
	run("transport.stop", Json::object());
	run("audio.render", {{"frames", 64}});
	// Other parameters, then other effects, swapped in between blocks.
	run("channel.set", {{"channel", midi}, {"midiInserts", {{"slots", {{{"parameters", {{"chord", 3}}}}}}}}});
	run("audio.render", {{"frames", 600}});
	run("channel.set", {{"channel", instrument}, {"midiInserts", {{"slots", {{{"effect", ""}}}}}}});
	run("channel.set", {{"channel", midi}, {"midiSends", {{"slots", {{{"output", 0}}, {{"output", other}}}}}}});
	run("channel.set", {{"channel", instrument}, {"inputTransformer", {{"modules", Json::array({{{"on", false}}})}}}});
	run("audio.render", {{"frames", 2400}});
	run("channel.set",
		{{"channel", midi}, {"midiSends", {{"slots", {Json::object(), {{"output", "dummy/out/Other"}}}}}}});
	run("audio.render", {{"frames", 64}});
	run("midi.capture", Json::object());
	CHECK(g_violations == 0);
}

TEST_CASE("playing audio events, with overlaps and cycle jumps, passes the RT checker", "[integration]")
{
	using gnubase::engine::Json;
	const gnubase::test::TempDir dir;
	const std::string path = (dir.path() / "clip.wav").u8string();
	gnubase::test::Audio audio;
	audio.channels = 2;
	audio.samples.assign(size_t{2} * 20000, 0.25f);
	gnubase::test::writeWav(path, audio);

	gnubase::engine::Engine engine;
	gnubase::engine::Client client(engine);
	const auto run = [&client](const std::string& command, const Json& parameters)
	{
		const gnubase::engine::Result result = client.call(command, parameters);
		INFO(command << ": " << result.error);
		REQUIRE(result.ok());
		return result.value;
	};
	const Json track = run("track.add", {{"type", "audio"}, {"timeBase", "linear"}});
	const Json media = run("media.add", {{"path", path}});
	const Json clip = run("clip.add", {{"media", media.at("media").at("id")}});
	for (const int position : {0, 700, 1500})
		run("audioEvent.add",
			{{"track", track.at("track").at("id")}, {"clip", clip.at("clip").at("id")}, {"position", position},
				{"length", 1000}});
	run("audio.setDevice", {{"blockSize", 64}, {"captureSeconds", 1}});
	run("transport.set", {{"left", 500}, {"right", 2000}, {"cycle", true}});
	run("transport.play", Json::object());

	const RecordViolations record;
	run("audio.render", {{"frames", 9600}});
	CHECK(g_violations == 0);
}

TEST_CASE("playing fades, crossfades and auto fades passes the RT checker", "[integration]")
{
	using gnubase::engine::Json;
	const gnubase::test::TempDir dir;
	const std::string path = (dir.path() / "clip.wav").u8string();
	gnubase::test::Audio audio;
	audio.channels = 2;
	audio.samples.assign(size_t{2} * 20000, 0.25f);
	gnubase::test::writeWav(path, audio);

	gnubase::engine::Engine engine;
	gnubase::engine::Client client(engine);
	const auto run = [&client](const std::string& command, const Json& parameters)
	{
		const gnubase::engine::Result result = client.call(command, parameters);
		INFO(command << ": " << result.error);
		REQUIRE(result.ok());
		return result.value;
	};
	const Json track = run("track.add", {{"type", "audio"}, {"timeBase", "linear"}});
	const Json media = run("media.add", {{"path", path}});
	const Json clip = run("clip.add", {{"media", media.at("media").at("id")}});
	std::vector<Json> events;
	for (const int position : {0, 700, 1500, 3000})
		events.push_back(run("audioEvent.add",
			{{"track", track.at("track").at("id")}, {"clip", clip.at("clip").at("id")}, {"position", position},
				{"length", 1000}}));
	const auto id = [&events](size_t i) { return events[i].at("event").at("id"); };
	run("audioEvent.setFades", {{"event", id(0)}, {"fadeIn", {{"length", 300}, {"shape", "sCurve"}}}});
	run("crossfade.set", {{"from", id(0)}, {"to", id(1)}, {"mode", "equalPower"}});
	// Every event plays the clip's first frames, inside its fade in drawn with points.
	const Json points = {{{"position", 0.25}, {"gain", 0.4}}, {{"position", 0.5}, {"gain", 0.7}}};
	run("clip.setFades",
		{{"clip", clip.at("clip").at("id")},
			{"fadeIn", {{"length", 5000}, {"points", points}, {"interpolation", "dampedSpline"}}},
			{"fadeOut", {{"length", 5000}}}});
	run("autoFades.set", {{"fadeIn", true}, {"fadeOut", true}, {"crossfades", true}});
	run("audio.setDevice", {{"blockSize", 64}, {"captureSeconds", 1}});
	run("transport.set", {{"left", 500}, {"right", 3500}, {"cycle", true}});
	run("transport.play", Json::object());

	const RecordViolations record;
	run("audio.render", {{"frames", 9600}});
	CHECK(g_violations == 0);
}

TEST_CASE("the audio thread reads disk streams without allocating or locking", "[integration]")
{
	using namespace gnubase::engine;
	const gnubase::test::TempDir dir;
	const std::string path = (dir.path() / "stream.wav").u8string();
	{
		WriteOptions options;
		options.sampleRate = 44100.0; // played at 48 kHz, so the disk thread resamples too
		const auto writer = AudioFileWriter::create(path, options);
		const std::vector<float> silence(size_t{2} * 44100);
		writer->write(silence.data(), 44100);
		writer->close();
	}
	DiskStreamer streamer;
	const auto stream = streamer.open(AudioFileReader::open(path), 48000.0);
	for (int i = 0; i < 10000 && !stream->ready(); ++i)
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	REQUIRE(stream->ready());

	std::vector<float> buffer(size_t{2} * 64);
	const RecordViolations record;
	{
		const ScopedRealtimeContext realtime;
		for (int i = 0; i < 1000; ++i)
			stream->read(buffer.data(), 64);
	}
	CHECK(g_violations == 0);
}

TEST_CASE("playing MIDI parts through an instrument, with edits, stops and cycle jumps, passes the RT checker",
	"[integration]")
{
	using gnubase::engine::Json;
	gnubase::engine::Engine engine;
	gnubase::engine::Client client(engine);
	const auto run = [&client](const std::string& command, const Json& parameters)
	{
		const gnubase::engine::Result result = client.call(command, parameters);
		INFO(command << ": " << result.error);
		REQUIRE(result.ok());
		return result.value;
	};
	const auto channelOf = [&](const Json& track)
	{
		const Json project = run("project.get", Json::object());
		for (const Json& t : project.at("tracks"))
			if (t.at("id") == track.at("track").at("id"))
				return t.at("channel");
		return Json();
	};
	constexpr int64_t quarter = 1720320; // ticks per 24000 samples at 120 BPM and 48 kHz
	const Json instrument = run("track.add", {{"type", "instrument"}});
	const Json midi = run("track.add", {{"type", "midi"}});
	run("channel.set", {{"channel", channelOf(instrument)}, {"instrument", "testSynth"}});
	run("channel.set", {{"channel", channelOf(midi)}, {"output", channelOf(instrument)}});
	std::vector<Json> parts;
	for (const Json& track : {instrument, midi})
		parts.push_back(
			run("midiPart.add", {{"track", track.at("track").at("id")}, {"position", 0}, {"length", quarter}})
				.at("part")
				.at("id"));
	for (const Json& part : parts)
	{
		Json notes = Json::array();
		for (int i = 0; i < 16; ++i)
			notes.push_back(
				{{"position", i * quarter / 32}, {"length", quarter / 8}, {"pitch", 48 + i}, {"velocity", 0.5}});
		run("note.add", {{"part", part}, {"notes", notes}});
		run("controller.add",
			{{"part", part},
				{"controllers",
					{{{"position", 100}, {"number", 7}, {"value", 0.5}},
						{{"position", 200}, {"type", "pitchBend"}, {"value", 0.75}},
						{{"position", 300}, {"type", "channelPressure"}, {"value", 0.25}},
						{{"position", 400}, {"type", "polyPressure"}, {"number", 50}, {"value", 1.0}},
						{{"position", 500}, {"type", "program"}, {"number", 3}},
						{{"position", 600}, {"type", "sysEx"}, {"data", {0xF0, 0x7E, 0x7F, 0x09, 0x01, 0xF7}}}}}});
	}
	run("audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 1}});
	run("transport.set", {{"left", 1000}, {"right", 9000}, {"cycle", true}});
	run("transport.play", Json::object());

	const RecordViolations record;
	run("audio.render", {{"frames", 9600}});
	run("note.add", // a new sequence, swapped in between blocks
		{{"part", parts[1]},
			{"notes", {{{"position", 0}, {"length", quarter / 2}, {"pitch", 72}, {"velocity", 1.0}}}}});
	run("audio.render", {{"frames", 4800}});
	run("transport.locate", {{"position", 3000}}); // a locate ends the sounding notes and chases the held ones
	run("audio.render", {{"frames", 4800}});
	run("transport.stop", Json::object());
	run("audio.render", {{"frames", 960}});
	run("settings.set", {{"key", "midi.chaseBeyondParts"}, {"value", false}});
	run("transport.locate", {{"position", 2000}}); // chases the controllers while stopped
	run("audio.render", {{"frames", 960}});
	run("transport.play", Json::object());
	run("audio.render", {{"frames", 960}});
	CHECK(g_violations == 0);
}

TEST_CASE("playing automation of volume, pan, instrument, plugin and strip parameters and controllers passes the RT "
		  "checker",
	"[integration]")
{
	using gnubase::engine::Json;
	gnubase::engine::Engine engine;
	gnubase::engine::Client client(engine);
	const auto run = [&client](const std::string& command, const Json& parameters)
	{
		const gnubase::engine::Result result = client.call(command, parameters);
		INFO(command << ": " << result.error);
		REQUIRE(result.ok());
		return result.value;
	};
	const auto points = [](std::initializer_list<std::pair<int64_t, double>> list, const char* shape)
	{
		Json result = Json::array();
		for (const auto& [position, value] : list) // samples, in ticks at 120 BPM and 48 kHz
			result.push_back({{"position", position * 1792 / 25}, {"value", value}, {"shape", shape}});
		return result;
	};
	const auto lane = [&run](const Json& track, const Json& target)
	{
		return run("automationLane.add", {{"track", track.at("track").at("id")}, {"target", target}})
			.at("lane")
			.at("id");
	};
	run("audio.setDevice",
		{{"blockSize", 64}, {"captureSeconds", 1},
			{"input", {{"processor", "sine"}, {"parameters", {{"Frequency", 441.0}, {"Level", 0.5}}}}}});
	const Json audio = run("track.add", {{"type", "audio"}});
	const Json instrument = run("track.add", {{"type", "instrument"}});
	run("channel.set", {{"channel", instrument.at("channel").at("id")}, {"instrument", "testSynth"}});
	run("automationPoint.add",
		{{"lane", lane(audio, {{"type", "volume"}})},
			{"points", points({{0, -30.0}, {2000, 0.0}, {5000, -6.0}, {9000, -60.0}}, "linear")}});
	run("automationPoint.add",
		{{"lane", lane(audio, {{"type", "pan"}})}, {"points", points({{0, -1.0}, {4000, 1.0}, {8000, 0.0}}, "curve")}});
	// The strip's sections: the pre gain, a switch, the EQ band 3 and its frequency, and the limiter going on and off.
	const auto strip = [](uint32_t parameter) { return Json{{"type", "strip"}, {"parameter", parameter}}; };
	run("automationPoint.add",
		{{"lane", lane(audio, strip(0))}, {"points", points({{0, -12.0}, {3000, 6.0}, {6000, 0.0}}, "linear")}});
	run("automationPoint.add",
		{{"lane", lane(audio, strip(1))}, {"points", points({{0, 0.0}, {2500, 1.0}, {5000, 0.0}}, "step")}});
	run("automationPoint.add",
		{{"lane", lane(audio, strip(31))}, {"points", points({{0, 0.0}, {1500, 1.0}, {8000, 0.0}}, "step")}});
	run("automationPoint.add",
		{{"lane", lane(audio, strip(33))}, {"points", points({{0, 200.0}, {4000, 8000.0}, {9000, 500.0}}, "curve")}});
	run("automationPoint.add",
		{{"lane", lane(audio, strip(70))}, {"points", points({{0, 1.0}, {3500, 0.0}, {7000, 1.0}}, "step")}});
	const Json slot = run("plugin.insert", {{"channel", audio.at("channel").at("id")}, {"plugin", "builtin:gainPan"}})
						  .at("slot")
						  .at("id");
	gnubase::test::waitForPlugin(client, slot);
	run("automationPoint.add",
		{{"lane", lane(audio, {{"type", "plugin"}, {"slot", slot}, {"parameter", 0}})},
			{"points", points({{0, -12.0}, {3000, 0.0}, {6000, -6.0}}, "linear")}});
	run("automationPoint.add",
		{{"lane", lane(instrument, {{"type", "instrument"}, {"parameter", 0}})},
			{"points", points({{0, 0.0}, {3000, 1.0}, {6000, 0.5}}, "linear")}});
	const Json controller = lane(instrument, {{"type", "controller"}, {"number", 7}, {"channel", 0}});
	run("automationPoint.add",
		{{"lane", controller}, {"points", points({{0, 0.0}, {1000, 1.0}, {7000, 0.25}}, "curve")}});
	const Json project = run("project.get", Json::object());
	for (const Json& bus : project.at("busses"))
		run("bus.set",
			{{"bus", bus.at("id")}, {"pre", {{"gain", -3.0}, {"phase", true}}},
				{"eq", {{"bands", {{{"band", 2}, {"on", true}, {"gain", 6.0}}}}}},
				{"strip",
					{{"gate", {{"on", true}}}, {"compressor", {{"on", true}}},
						{"tools", {{"on", true}, {"type", "envelopeShaper"}}},
						{"saturation", {{"on", true}, {"type", "tube"}, {"highFilter", 9000.0}}},
						{"limiter", {{"on", true}, {"type", "maximizer"}}}, {"maximizer", {{"softClip", true}}}}}});
	// The tools' and the saturation's switches and types and the compressor's type change while they play, with
	// side-chain sources, detection filters and automatic releases (#3370).
	run("channel.set",
		{{"channel", audio.at("channel").at("id")},
			{"strip",
				{{"gate", {{"on", true}, {"sideChain", true}, {"filter", true}, {"autoRelease", true}}},
					{"compressor", {{"on", true}, {"type", "vintage"}, {"sideChain", true}, {"autoRelease", true}}},
					{"tubeCompressor", {{"filter", true}, {"listen", true}, {"character", 50.0}}},
					{"tools", {{"on", true}, {"sideChain", true}}},
					{"limiter", {{"on", true}, {"autoRelease", true}}}}}});
	Json sources = Json::array();
	for (const int input : {0, 1, 2})
		sources.push_back({{"input", input}, {"channel", instrument.at("channel").at("id")}});
	run("channel.setSideChain", {{"channel", audio.at("channel").at("id")}, {"sideChain", sources}});
	for (const uint32_t parameter : {66U, 121U, 140U, 141U, 73U})
		run("automationPoint.add",
			{{"lane", lane(audio, strip(parameter))},
				{"points", points({{0, 1.0}, {2500, 0.0}, {4500, 1.0}, {6500, 0.0}}, "step")}});
	run("transport.set", {{"left", 1000}, {"right", 9000}, {"cycle", true}});
	run("transport.play", Json::object());

	const RecordViolations record;
	run("audio.render", {{"frames", 9600}});
	run("automationPoint.add", // new curves, swapped in between blocks
		{{"lane", controller}, {"points", points({{1500, 0.5}, {2500, 0.0}}, "step")}});
	run("audio.render", {{"frames", 4800}});
	run("transport.locate", {{"position", 3000}}); // mid-ramp
	run("audio.render", {{"frames", 4800}});
	run("transport.stop", Json::object());
	run("audio.render", {{"frames", 960}});
	run("transport.locate", {{"position", 5000}}); // while stopped
	run("audio.render", {{"frames", 960}});
	CHECK(g_violations == 0);
}

TEST_CASE("sending blocks to a plugin host and waiting for its answers passes the RT checker", "[unit]")
{
	using namespace gnubase::ipc;
	Config config;
	config.maxChannels = 2;
	config.maxFrames = 64;
	config.eventRingSize = 1024;
	config.controlRingSize = 1024;
	Connection engine = Connection::create(config);
	Connection host = Connection::open(engine.name());
	static constexpr int blocks = 200;

	const RecordViolations record;
	// The host's audio thread answers every block, as a plugin host process would.
	std::thread hostThread(
		[&host]
		{
			const ScopedRealtimeContext realtime;
			std::array<std::byte, 64> event{};
			MessageHeader header;
			for (int i = 0; i < blocks; ++i)
			{
				AudioBlock input;
				AudioBlock output;
				if (host.waitForBlock(std::chrono::seconds(10)) != WaitResult::Ready ||
					host.receiveBlock(input) != ReadStatus::Ok ||
					host.receiveEvent(header, event.data(), event.size()) != ReadStatus::Ok || !host.beginBlock(output))
					return;
				output.sequence = input.sequence;
				output.frames = input.frames;
				output.channels = 1;
				output.channel(0)[0] = input.channel(0)[0];
				host.releaseBlock();
				host.sendBlock(output);
			}
		});
	int answered = 0;
	{
		const ScopedRealtimeContext realtime;
		for (int i = 0; i < blocks; ++i)
		{
			// No Catch2 assertions in here: they may allocate.
			AudioBlock block;
			if (!engine.beginBlock(block))
				break;
			block.sequence = static_cast<uint64_t>(i);
			block.frames = 64;
			block.channels = 2;
			block.channel(0)[0] = static_cast<float>(i);
			block.eventCount = 1;
			if (!engine.sendEvent(1, 1, &i, sizeof(i)))
				break;
			engine.sendBlock(block);
			AudioBlock answer;
			if (engine.waitForAnswer(static_cast<uint64_t>(i), std::chrono::seconds(10)) != WaitResult::Ready ||
				engine.receiveBlock(answer) != ReadStatus::Ok)
				break;
			if (answer.channel(0)[0] == static_cast<float>(i))
				++answered;
			engine.releaseBlock();
		}
	}
	hostThread.join();
	CHECK(answered == blocks);
	CHECK(g_violations == 0);
}

#ifndef GNUBASE_NO_TEST_PLUGINS
TEST_CASE("a plugin in a plugin host process processes blocks without allocating or locking", "[integration]")
{
	using namespace gnubase;
	engine::plugins::HostManager::Options options;
	options.executable = GNUBASE_PLUGINHOST;
	engine::plugins::HostManager manager(options);
	std::unique_ptr<plugin::remote::RemotePlugin> remote = manager.create({"test:gain", "", "GNUbase"});
	REQUIRE(remote->init());
	engine::plugins::PluginSlot slot(std::move(remote));
	slot.setProcessMode(plugin::ProcessMode::Offline);
	slot.prepareFor(48000.0, 128);

	std::vector<float> left(128, 0.5f);
	std::vector<float> right(128, -0.5f);
	const std::array<float*, 2> audio{left.data(), right.data()};
	engine::graph::EventBuffer eventsIn(4);
	engine::graph::EventBuffer eventsOut(4);
	const engine::graph::TransportBlock transport;
	engine::graph::ProcessEvent change;
	change.type = engine::graph::ProcessEvent::Type::Parameter;
	change.offset = 10;
	change.parameter = 1; // test:gain's Gain
	change.parameterValue = -6.0;
	eventsIn.add(change);

	const RecordViolations record;
	{
		const ScopedRealtimeContext realtime;
		for (int i = 0; i < 100; ++i)
		{
			slot.process({audio.data(), 2, 128, eventsIn, eventsOut, transport});
			eventsOut.clear();
		}
	}
	CHECK(g_violations == 0);
	CHECK(!slot.failed());
	CHECK(left[0] != 0.0f);
}

TEST_CASE("late blocks to a plugin host, and blocks it can't take yet, neither allocate nor lock", "[integration]")
{
	using namespace gnubase;
	engine::plugins::HostManager::Options options;
	options.executable = GNUBASE_PLUGINHOST;
	options.deadlines.realtimeMinimum = std::chrono::milliseconds(5);
	options.deadlines.realtimeMaximum = std::chrono::milliseconds(5);
	options.deadlines.hang = std::chrono::seconds(10);
	engine::plugins::HostManager manager(options);
	std::unique_ptr<plugin::remote::RemotePlugin> remote = manager.create({"test:stall", "", "GNUbase"});
	REQUIRE(remote->init());
	const plugin::remote::RemotePlugin& plugin = *remote;
	engine::plugins::PluginSlot slot(std::move(remote));
	slot.setProcessMode(plugin::ProcessMode::Realtime);
	slot.prepareFor(48000.0, 128);

	std::vector<float> left(128, 0.5f);
	std::vector<float> right(128, -0.5f);
	const std::array<float*, 2> audio{left.data(), right.data()};
	engine::graph::EventBuffer eventsIn(4);
	engine::graph::EventBuffer eventsOut(4);
	const engine::graph::TransportBlock transport;
	engine::graph::ProcessEvent stall;
	stall.type = engine::graph::ProcessEvent::Type::Parameter;
	stall.parameter = 1; // test:stall's Stall, in ms
	stall.parameterValue = 100.0;

	// The block that sets Stall is late, the next one too, and the ones after don't fit until it catches up.
	int failed = 0;
	const auto start = std::chrono::steady_clock::now();
	const RecordViolations record;
	{
		const ScopedRealtimeContext realtime;
		eventsIn.add(stall);
		while (std::chrono::steady_clock::now() - start < std::chrono::milliseconds(400))
		{
			std::fill(left.begin(), left.end(), 0.5f);
			std::fill(right.begin(), right.end(), -0.5f);
			slot.process({audio.data(), 2, 128, eventsIn, eventsOut, transport});
			failed += slot.failed() ? 1 : 0;
			eventsIn.clear();
			eventsOut.clear();
		}
	}
	CHECK(g_violations == 0);
	CHECK(failed >= 2);
	CHECK(!slot.failed());
	CHECK(left[0] == 0.5f);
	CHECK(plugin.failure() == plugin::remote::Failure::None);
}
#endif

TEST_CASE(
	"layers added, filtered, moved and removed while a layered instrument plays pass the RT checker", "[integration]")
{
	using gnubase::engine::Json;
	gnubase::engine::Engine engine;
	gnubase::engine::Client client(engine);
	const auto run = [&client](const std::string& command, const Json& parameters)
	{
		const gnubase::engine::Result result = client.call(command, parameters);
		INFO(command << ": " << result.error);
		REQUIRE(result.ok());
		return result.value;
	};
	constexpr int64_t quarter = 1720320; // ticks per 24000 samples at 120 BPM and 48 kHz
	const auto folder = run("layered.create", {{"name", "Stack"}}).at("folder").at("id");
	const auto source = run("layered.list", Json::object()).at("layered").at(0).at("source");
	const auto addLayer = [&]
	{ return run("layered.addLayer", {{"folder", folder}, {"instrument", "testSynth"}}).at("track").at("id"); };
	const std::vector<Json> layers = {addLayer(), addLayer()};
	const auto part =
		run("midiPart.add", {{"track", source}, {"position", 0}, {"length", quarter}}).at("part").at("id");
	Json notes = Json::array();
	for (int i = 0; i < 16; ++i)
		notes.push_back(
			{{"position", i * quarter / 32}, {"length", quarter / 8}, {"pitch", 48 + i}, {"velocity", 0.5}});
	run("note.add", {{"part", part}, {"notes", notes}});
	run("audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 1}});
	run("transport.set", {{"left", 1000}, {"right", 9000}, {"cycle", true}});
	run("transport.play", Json::object());

	Json sourceChannel;
	const Json tracks = run("project.get", Json::object()).at("tracks");
	for (const Json& track : tracks)
		if (track.at("id") == source)
			sourceChannel = track.at("channel");
	const auto inject = [&](int key, int velocity)
	{
		run("midi.inject",
			{{"channel", sourceChannel},
				{"messages",
					{{{"position", 0}, {"bytes", {0x90, key, velocity}}},
						{{"position", 0}, {"bytes", {0xB0, 64, velocity}}}}}});
	};

	const RecordViolations record;
	inject(50, 100);
	inject(60, 100);
	run("audio.render", {{"frames", 4800}});
	run("layered.setLayer", {{"folder", folder}, {"track", layers[0]}, {"keyHigh", 52}, {"transpose", 7}});
	inject(50, 0);
	run("audio.render", {{"frames", 4800}});
	const auto added = run("layered.addLayer", {{"folder", folder}, {"instrument", "testSynth"}, {"index", 0}});
	run("audio.render", {{"frames", 4800}});
	run("layered.moveLayer", {{"folder", folder}, {"track", layers[1]}, {"index", 0}});
	run("layered.removeLayer", {{"folder", folder}, {"track", added.at("track").at("id")}});
	run("audio.render", {{"frames", 4800}});
	run("history.undo", Json::object());
	run("audio.render", {{"frames", 960}});
	// The mute button ends what its parts and its input hold on the layers.
	inject(50, 100);
	for (const bool mute : {true, false})
	{
		run("channel.set", {{"channel", sourceChannel}, {"mute", mute}});
		run("audio.render", {{"frames", 960}});
	}
	// An insert and a mute lane on the source, whose parts then reach the layers through sequencers of their own.
	run("channel.set",
		{{"channel", sourceChannel},
			{"midiInserts", {{"slots", {{{"effect", "chordGenerator"}, {"parameters", {{"chord", "Octave"}}}}}}}}});
	inject(50, 100);
	run("audio.render", {{"frames", 4800}});
	const auto lane =
		run("automationLane.add", {{"track", source}, {"target", {{"type", "mute"}}}}).at("lane").at("id");
	run("automationPoint.add",
		{{"lane", lane},
			{"points",
				{{{"position", 0}, {"value", 0.0}}, {{"position", quarter / 8}, {"value", 1.0}},
					{{"position", quarter / 4}, {"value", 0.0}}}}});
	run("audio.render", {{"frames", 9600}});
	run("layered.setLayer", {{"folder", folder}, {"track", layers[0]}, {"keyHigh", 70}, {"transpose", -5}});
	inject(50, 0);
	run("audio.render", {{"frames", 4800}});
	run("history.undo", Json::object());
	run("channel.set", {{"channel", sourceChannel}, {"midiInserts", {{"bypass", true}}}});
	run("audio.render", {{"frames", 4800}});
	CHECK(g_violations == 0);
}

TEST_CASE("modulators added, connected, changed and removed while they play pass the RT checker", "[integration]")
{
	using gnubase::engine::Json;
	gnubase::engine::Engine engine;
	gnubase::engine::Client client(engine);
	const auto run = [&client](const std::string& command, const Json& parameters)
	{
		const gnubase::engine::Result result = client.call(command, parameters);
		INFO(command << ": " << result.error);
		REQUIRE(result.ok());
		return result.value;
	};
	const Json track = run("track.add", {{"type", "audio"}}).at("track");
	const Json slot =
		run("plugin.insert", {{"channel", track.at("channel")}, {"plugin", "builtin:gainPan"}}).at("slot").at("id");
	run("audio.setDevice", {{"blockSize", 512}, {"inputChannels", 0}, {"captureSeconds", 1}});
	run("transport.play", Json::object());

	const RecordViolations record;
	run("audio.render", {{"frames", 4800}});
	Json modulator;
	const Json types = run("modulator.types", Json::object()).at("types");
	// A side-chain source for the types that take one, so their audio path runs too.
	const Json source = run("track.add", {{"type", "audio"}}).at("track");
	const uint64_t sourceChannel = source.at("channel").get<uint64_t>();
	for (size_t i = 0; i < types.size(); ++i)
	{
		const std::string id = types.at(i).at("id").get<std::string>();
		if (i >= 8) // a track has at most 8 modulators
			run("modulator.remove", {{"modulator", modulator}});
		modulator = run("modulator.add", {{"track", track.at("id")}, {"type", id}}).at("modulator").at("id");
		if (id == "envelopeFollower" || id == "sampleHold")
			run("modulator.set", {{"modulator", modulator}, {"sideChain", {{{"channel", sourceChannel}}}}});
		run("modulator.connect", {{"modulator", modulator}, {"target", {{"type", "volume"}}}, {"depth", 0.1}});
		run("modulator.connect",
			{{"modulator", modulator}, {"target", {{"type", "plugin"}, {"slot", slot}, {"parameter", 0}}},
				{"depth", 0.1}, {"bipolar", true}});
		run("audio.render", {{"frames", 2048}});
	}
	run("plugin.remove", {{"slot", slot}});
	run("audio.render", {{"frames", 4800}});
	run("modulator.remove", {{"track", track.at("id")}});
	run("audio.render", {{"frames", 4800}});
	run("history.undo", Json::object());
	run("audio.render", {{"frames", 960}});
	CHECK(g_violations == 0);
}
