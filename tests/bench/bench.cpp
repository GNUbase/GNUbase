// SPDX-License-Identifier: GPL-3.0-or-later
// Engine benchmarks (#212, #24). Each case renders a project offline through the engine API and reports how many
// times faster than real time it ran: workers (scaling with threads), tracks (scaling with track count),
// blockSizes (32 to 2048 frames) and transposedEvents (audio events that follow the project root key, each through a
// real-time stretcher of its own on the disk threads, #1555). Build a Release configuration for meaningful numbers.
// CI runs it with --quick and keeps the JSON as an artifact.
//
//   gnubase-bench [--quick] [--case <name>] [--json <file>]
#include "engine/audiofile/audiofile.h"
#include "engine/document/document.h"
#include "engine/engine.h"
#include "engine/graph/graph.h"
#include "engine/plugins/hostmanager.h"
#include "engine/plugins/pluginslot.h"
#include "platform/process.h"
#include "platform/rt/workerpool.h"
#ifndef GNUBASE_NO_TEST_PLUGINS
#include "pluginhost/testformat.h"
#endif

#ifndef GNUBASE_PLUGINHOST
#define GNUBASE_PLUGINHOST "gnubase-testpluginhost"
#endif

#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
// windows.h first
#include <psapi.h>
#elif defined(__APPLE__)
#include <mach/mach.h>
#else
#include <unistd.h>
#endif

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

using gnubase::engine::Client;
using gnubase::engine::Engine;
using gnubase::engine::Json;
using gnubase::engine::ObjectId;

namespace
{
	constexpr int64_t g_ticksPerQuarter = 1720320;

	// A render in a Debug build can take longer than the 10 s a call waits by default.
	Json call(Client& client, const std::string& command, const Json& parameters = Json::object(),
		std::chrono::milliseconds timeout = std::chrono::minutes(10))
	{
		gnubase::engine::Result result = client.call(command, parameters, timeout);
		if (!result.ok())
			throw std::runtime_error(command + ": " + result.error);
		return std::move(result.value);
	}

	struct Options
	{
		bool quick = false;
		std::string only; // a case name, or all
		std::string json; // where to write the results, or nowhere
	};

	// A project of instrument tracks, each playing chords of the test synth for the whole render.
	struct Song
	{
		int tracks = 32;
		int voices = 8; // notes per chord
		int blockSize = 256;
		double seconds = 4.0;
		int threads = 1;
	};

	struct Rendered
	{
		double speed = 0.0;    // how many times faster than real time
		int activeThreads = 1; // the threads that processed: fewer than asked without real-time priority
		Json limitedBy;        // why they were fewer, as audio.setProcessing says
	};

	Rendered render(const Song& song)
	{
		Engine engine;
		Client client(engine);
		const auto frames = static_cast<int64_t>(song.seconds * 48000.0);
		call(client, "audio.setDevice", {{"blockSize", song.blockSize}, {"inputChannels", 0}, {"captureSeconds", 1}});
		const Json processing = call(client, "audio.setProcessing", {{"threads", song.threads}}).at("processing");
		Rendered rendered;
		rendered.activeThreads = processing.at("activeThreads").get<int>();
		rendered.limitedBy = processing.at("limitedBy");
		const int64_t quarters = (frames / 24000) + 1;
		for (int t = 0; t < song.tracks; ++t)
		{
			const auto track = call(client, "track.add", {{"type", "instrument"}}).at("track").at("id").get<ObjectId>();
			ObjectId channel = 0;
			const Json project = call(client, "project.get");
			for (const Json& item : project.at("tracks"))
				if (item.at("id").get<ObjectId>() == track)
					channel = item.at("channel").get<ObjectId>();
			call(client, "channel.set", {{"channel", channel}, {"instrument", "testSynth"}});
			const Json part = call(
				client, "midiPart.add", {{"track", track}, {"position", 0}, {"length", quarters * g_ticksPerQuarter}});
			Json notes = Json::array();
			for (int v = 0; v < song.voices; ++v)
				notes.push_back({{"position", 0}, {"length", quarters * g_ticksPerQuarter},
					{"pitch", 36 + (((t * 5) + (v * 7)) % 60)}, {"velocity", 0.2}});
			call(client, "note.add", {{"part", part.at("part").at("id")}, {"notes", notes}});
		}
		call(client, "transport.play");
		const auto start = std::chrono::steady_clock::now();
		call(client, "audio.render", {{"frames", frames}});
		const std::chrono::duration<double> took = std::chrono::steady_clock::now() - start;
		rendered.speed = song.seconds / took.count();
		return rendered;
	}

	// Speed with 1, 2, 4 ... threads up to the hardware's: independent tracks should scale close to linearly. Where
	// workers get no real-time priority (Linux without the privilege) only the audio thread processes, and the
	// speedup stays flat: activeThreads and limitedBy say so.
	Json workers(const Options& options)
	{
		Json results = Json::array();
		const auto hardware = static_cast<int>(gnubase::rt::hardwareThreads());
		std::vector<int> counts;
		for (int threads = 1; threads < hardware; threads *= 2)
			counts.push_back(threads);
		counts.push_back(hardware);
		double single = 0.0;
		for (const int threads : counts)
		{
			Song song;
			song.tracks = 64;
			song.seconds = options.quick ? 1.0 : 4.0;
			song.threads = threads;
			const Rendered rendered = render(song);
			if (threads == 1)
				single = rendered.speed;
			const double speedup = rendered.speed / single;
			std::printf("workers  threads %3d  active %3d  %8.2fx real time  speedup %5.2f  efficiency %3.0f%%\n",
				threads, rendered.activeThreads, rendered.speed, speedup, 100.0 * speedup / rendered.activeThreads);
			results.push_back({{"threads", threads}, {"activeThreads", rendered.activeThreads},
				{"limitedBy", rendered.limitedBy}, {"realTimeFactor", rendered.speed}, {"speedup", speedup}});
		}
		return results;
	}

	// Speed with more and more tracks, on every hardware thread: the cost of a track should stay the same.
	Json tracks(const Options& options)
	{
		Json results = Json::array();
		for (const int count : {8, 16, 32, 64, 128})
		{
			Song song;
			song.tracks = count;
			song.seconds = options.quick ? 1.0 : 4.0;
			song.threads = static_cast<int>(gnubase::rt::hardwareThreads());
			const double speed = render(song).speed;
			const double perTrack = 1000.0 * song.blockSize / 48000.0 / speed / count; // ms of a block per track
			std::printf(
				"tracks   tracks %4d  %8.2fx real time  %7.4f ms per track and block\n", count, speed, perTrack);
			results.push_back({{"tracks", count}, {"realTimeFactor", speed}, {"msPerTrackBlock", perTrack}});
		}
		return results;
	}

	// Speed at device blocks from 32 to 2048 frames, on every hardware thread: small blocks cost more per sample.
	Json blockSizes(const Options& options)
	{
		Json results = Json::array();
		for (int blockSize = 32; blockSize <= 2048; blockSize *= 2)
		{
			Song song;
			song.tracks = 64;
			song.blockSize = blockSize;
			song.seconds = options.quick ? 1.0 : 4.0;
			song.threads = static_cast<int>(gnubase::rt::hardwareThreads());
			const double speed = render(song).speed;
			std::printf("blocks   frames %4d  %8.2fx real time\n", blockSize, speed);
			results.push_back({{"blockSize", blockSize}, {"realTimeFactor", speed}});
		}
		return results;
	}

	// The memory the process holds now, in bytes: its working set or resident set; 0 where it can't tell.
	size_t residentBytes()
	{
#ifdef _WIN32
		PROCESS_MEMORY_COUNTERS counters{};
		return GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters)) != 0 ? counters.WorkingSetSize
																						   : 0;
#elif defined(__APPLE__)
		mach_task_basic_info_data_t info{};
		mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
		// NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): task_info's C interface takes an int array.
		return task_info(mach_task_self(), MACH_TASK_BASIC_INFO, reinterpret_cast<task_info_t>(&info), &count) ==
				KERN_SUCCESS
			? static_cast<size_t>(info.resident_size)
			: 0;
#else
		std::ifstream statm("/proc/self/statm");
		size_t pages = 0;
		size_t resident = 0;
		return statm >> pages >> resident ? resident * static_cast<size_t>(sysconf(_SC_PAGESIZE)) : 0;
#endif
	}

	struct Transposed
	{
		double speed = 0.0;     // how many times faster than real time
		double megabytes = 0.0; // what the process holds more while it plays than before
	};

	// Audio tracks that each play an event of a mono file, in C, for the whole render: in a project without a root key
	// they play their file as it is; in one in D each follows the root key 2 semitones up, through a real-time
	// stretcher of its own on the disk threads (#1368), which offline rendering waits for before each block.
	Transposed renderTransposed(int tracks, double seconds, const std::string& file, bool follow)
	{
		Engine engine;
		Client client(engine);
		const auto frames = static_cast<int64_t>(seconds * 48000.0);
		call(client, "audio.setDevice", {{"blockSize", 256}, {"inputChannels", 0}, {"captureSeconds", 1}});
		call(client, "audio.setProcessing", {{"threads", static_cast<int>(gnubase::rt::hardwareThreads())}});
		const Json media = call(client, "media.add", {{"path", file}}).at("media");
		const Json clip = call(client, "clip.add", {{"media", media.at("id")}}).at("clip");
		if (follow)
			call(client, "project.set", {{"rootKey", "D"}});
		for (int t = 0; t < tracks; ++t)
		{
			const Json track = call(client, "track.add", {{"type", "audio"}, {"channels", 1}}).at("track");
			const Json event =
				call(client, "audioEvent.add", {{"track", track.at("id")}, {"clip", clip.at("id")}, {"position", 0}})
					.at("event");
			call(client, "audioEvent.set", {{"event", event.at("id")}, {"rootKey", "C"}});
		}
		const size_t before = residentBytes();
		call(client, "transport.play");
		const auto start = std::chrono::steady_clock::now();
		call(client, "audio.render", {{"frames", frames}});
		const std::chrono::duration<double> took = std::chrono::steady_clock::now() - start;
		const size_t after = residentBytes();
		return {seconds / took.count(), (static_cast<double>(after) - static_cast<double>(before)) / (1024.0 * 1024.0)};
	}

	// The folder of the transposedEvents run with this process id in the temp folder, with the audio file that its
	// renders play ("transposed.wav", and the peaks the engine makes of it) and a render's result ("result.json").
	// The id keeps runs at once apart, and the renders' arguments to numbers, which Windows would otherwise hand them
	// in the ANSI code page.
	std::filesystem::path transposedFolder(uint32_t run)
	{
		return std::filesystem::temp_directory_path() / ("gnubase-bench-" + std::to_string(run));
	}

	// renderTransposed in a process of its own, this program started with --render-transposed, so that no render
	// reuses memory that an earlier one freed without the process growing, which its megabytes would then miss.
	Transposed renderTransposedAlone(int tracks, double seconds, bool follow)
	{
		const uint32_t run = gnubase::platform::currentProcessId();
		gnubase::platform::ChildProcess render =
			gnubase::platform::ChildProcess::start(gnubase::platform::currentExecutablePath(),
				{"--render-transposed", std::to_string(tracks), std::to_string(seconds), follow ? "1" : "0",
					std::to_string(run)});
		if (render.wait(std::chrono::hours(1)) != 0)
			throw std::runtime_error("transposedEvents: the render in a process of its own failed");
		const std::filesystem::path out = transposedFolder(run) / "result.json";
		Json result;
		std::ifstream(out) >> result;
		std::error_code ignored;
		std::filesystem::remove(out, ignored);
		return {result.at("speed").get<double>(), result.at("megabytes").get<double>()};
	}

	// What audio events that follow the root key cost against the same events played as they are: the speed of the
	// render and the memory their stretchers take, per event, each render in a process of its own.
	Json transposedEvents(const Options& options)
	{
		const double seconds = options.quick ? 1.0 : 4.0;
		const std::filesystem::path folder = transposedFolder(gnubase::platform::currentProcessId());
		std::filesystem::create_directories(folder);
		// The folder goes on the way out, also when a render fails and throws, so failed runs don't pile up (#1748).
		struct RemoveFolder
		{
			const std::filesystem::path& folder;
			~RemoveFolder()
			{
				std::error_code ignored;
				std::filesystem::remove_all(folder, ignored);
			}
		} const removeFolder{folder};
		const std::filesystem::path file = folder / "transposed.wav";
		{
			gnubase::engine::WriteOptions format;
			format.sampleFormat = gnubase::engine::SampleFormat::Float32;
			format.channels = 1;
			auto writer = gnubase::engine::AudioFileWriter::create(file.u8string(), format);
			std::vector<float> samples(static_cast<size_t>((seconds + 1.0) * 48000.0));
			for (size_t i = 0; i < samples.size(); ++i)
				samples[i] = static_cast<float>(
					0.25 * std::sin(2.0 * 3.14159265358979 * 220.0 * static_cast<double>(i) / 48000.0));
			writer->write(samples.data(), samples.size());
			writer->close();
		}
		Json results = Json::array();
		for (const int count : {16, 64})
		{
			const Transposed plain = renderTransposedAlone(count, seconds, false);
			const Transposed shifted = renderTransposedAlone(count, seconds, true);
			const double perEvent = (shifted.megabytes - plain.megabytes) / count;
			std::printf("transposedEvents  events %3d  as they are %8.2fx real time  following the root key %8.2fx "
						"real time  %6.2f MB more per event\n",
				count, plain.speed, shifted.speed, perEvent);
			results.push_back({{"events", count}, {"realTimeFactor", plain.speed},
				{"transposedRealTimeFactor", shifted.speed}, {"megabytesPerTransposedEvent", perEvent}});
		}
		return results;
	}

#ifndef GNUBASE_NO_TEST_PLUGINS
	// The budget for the IPC overhead per instance and block: 5 % of a block of 32 frames at 48 kHz, so that twenty
	// instances one after the other fit into one. The overhead hardly depends on the block size, so neither does this.
	constexpr double g_ipcBudgetMicroseconds = 0.05 * 32.0 / 48000.0 * 1e6;

	// The host of the plugins that run inside this process: they get no extensions and none of their requests.
	class InProcessHost : public gnubase::plugin::Host
	{
	public:
		void requestRestart() override {}
		void requestProcess() override {}
		void requestCallback() override {}
		void* extension(std::string_view /*id*/) override { return nullptr; }
	};

	// The test gain plugin through the test plugin host (#76): eight instances across four vendor labels, so the
	// hosting modes group them into one process (shared, perPlugin), four (perVendor) or eight (perInstance). Each
	// block is processed at 32, 64 and 128 frames, and the case reports microseconds per instance and block and how
	// many times faster than real time the whole graph renders, along with the deterministic IPC messages, block
	// transfers and bytes copied per instance and block. The IPC overhead is what the median block takes longer than
	// with the same plugins inside this process, which only tests and benchmarks can do. It is compared with the
	// budget, but going over it is only reported: the measurements live in docs/features/plugin-hosting.md.
	Json pluginHosts(const Options& options)
	{
		constexpr int instances = 8;
		constexpr int vendors = 4;
		constexpr uint32_t sampleRate = 48000;
		constexpr uint32_t maxFrames = 128;
		const size_t blocks = options.quick ? 200U : 1000U;
		struct Mode
		{
			std::optional<gnubase::engine::plugins::HostingMode> mode; // none: inside this process
			const char* name;
		};
		const Mode modes[] = {
			{std::nullopt, "inProcess"}, // first: the others are compared with it
			{gnubase::engine::plugins::HostingMode::Shared, "shared"},
			{gnubase::engine::plugins::HostingMode::PerVendor, "perVendor"},
			{gnubase::engine::plugins::HostingMode::PerPlugin, "perPlugin"},
			{gnubase::engine::plugins::HostingMode::PerInstance, "perInstance"},
		};
		Json results = Json::array();
		std::map<uint32_t, double> inProcess; // median microseconds per instance and block, by block size
		for (const Mode& mode : modes)
		{
			InProcessHost inProcessHost;
			gnubase::engine::plugins::HostManager::Options hostOptions;
			hostOptions.executable = GNUBASE_PLUGINHOST;
			gnubase::engine::plugins::HostManager hosts(hostOptions);
			if (mode.mode)
				hosts.restoreHosting(*mode.mode, {});
			std::vector<std::shared_ptr<gnubase::engine::plugins::PluginSlot>> slots;
			std::vector<const gnubase::plugin::remote::RemotePlugin*> proxies;
			slots.reserve(instances);
			proxies.reserve(instances);
			for (int i = 0; i < instances; ++i)
			{
				const std::string vendor = "Vendor " + std::to_string((i % vendors) + 1);
				std::unique_ptr<gnubase::plugin::Plugin> plugin;
				if (mode.mode)
				{
					std::unique_ptr<gnubase::plugin::remote::RemotePlugin> remote =
						hosts.create({"test:gain", "", vendor});
					if (remote)
						proxies.push_back(remote.get());
					plugin = std::move(remote);
				}
				else
				{
					plugin = gnubase::testformat::createTestPlugin("test:gain", inProcessHost);
				}
				if (!plugin || !plugin->init())
					throw std::runtime_error("pluginHosts: cannot create test:gain in mode " + std::string(mode.name));
				auto slot = std::make_shared<gnubase::engine::plugins::PluginSlot>(
					std::move(plugin), static_cast<uint64_t>(i + 1));
				slot->setProcessMode(gnubase::plugin::ProcessMode::Offline);
				slots.push_back(std::move(slot));
			}
			const auto totalStatistics = [&proxies]
			{
				gnubase::plugin::remote::IpcStatistics total;
				for (const gnubase::plugin::remote::RemotePlugin* proxy : proxies)
				{
					const gnubase::plugin::remote::IpcStatistics each = proxy->ipcStatistics();
					total.messagesSent += each.messagesSent;
					total.messagesReceived += each.messagesReceived;
					total.blocksSent += each.blocksSent;
					total.blocksReceived += each.blocksReceived;
					total.bytesSent += each.bytesSent;
					total.bytesReceived += each.bytesReceived;
				}
				return total;
			};
			const size_t hostProcesses = hosts.hosts().size();
			gnubase::engine::graph::GraphDesc desc;
			desc.nodes.push_back(
				{gnubase::engine::graph::NodeKind::InputBus, 0, gnubase::engine::ChannelFormat::Stereo, nullptr});
			for (int i = 0; i < instances; ++i)
				desc.nodes.push_back({gnubase::engine::graph::NodeKind::PluginSlot, static_cast<ObjectId>(i + 1),
					gnubase::engine::ChannelFormat::Stereo, slots[static_cast<size_t>(i)]});
			desc.nodes.push_back(
				{gnubase::engine::graph::NodeKind::OutputBus, 0, gnubase::engine::ChannelFormat::Stereo, nullptr});
			for (int i = 0; i < instances; ++i)
			{
				desc.audio.push_back({0, i + 1});
				desc.audio.push_back({i + 1, instances + 1});
			}
			const gnubase::engine::graph::CompiledGraph graph(desc, sampleRate, maxFrames);
			float* const* input = graph.audio(0);
			std::vector<float> inputLeft(maxFrames);
			for (uint32_t i = 0; i < maxFrames; ++i)
			{
				const auto sample = static_cast<float>(
					0.25 * std::sin(2.0 * 3.14159265358979323846 * 220.0 * static_cast<double>(i) / sampleRate));
				inputLeft[i] = sample;
				input[0][i] = sample;
				input[1][i] = -0.5f * sample;
			}
			for (int warmup = 0; warmup < 16; ++warmup)
				graph.process(maxFrames);
			// The gain plugin at its default 0 dB passes every channel through; each of the instances adds to the
			// output bus, so a host that failed or never started cannot pass as fast.
			float* const* output = graph.audio(instances + 1);
			for (uint32_t i = 0; i < maxFrames; ++i)
			{
				const float left = inputLeft[i] * static_cast<float>(instances);
				const float right = -0.5f * inputLeft[i] * static_cast<float>(instances);
				if (std::abs(output[0][i] - left) > 1e-3f || std::abs(output[1][i] - right) > 1e-3f)
					throw std::runtime_error(
						"pluginHosts: a test gain instance did not pass audio in mode " + std::string(mode.name));
			}
			for (uint32_t blockSize : {32U, 64U, 128U})
			{
				for (int warmup = 0; warmup < 4; ++warmup)
					graph.process(blockSize);
				const gnubase::plugin::remote::IpcStatistics before = totalStatistics();
				std::vector<double> times(blocks); // microseconds per instance, block by block
				const auto start = std::chrono::steady_clock::now();
				auto blockStart = start;
				for (double& time : times)
				{
					graph.process(blockSize);
					const auto blockEnd = std::chrono::steady_clock::now();
					time = std::chrono::duration<double, std::micro>(blockEnd - blockStart).count() / instances;
					blockStart = blockEnd;
				}
				const std::chrono::duration<double> took = blockStart - start;
				std::sort(times.begin(), times.end());
				const double median = times[times.size() / 2];
				const double p99 = times[times.size() * 99 / 100];
				const gnubase::plugin::remote::IpcStatistics after = totalStatistics();
				for (const auto& slot : slots)
					if (slot->failed())
						throw std::runtime_error(
							"pluginHosts: a test gain instance failed in mode " + std::string(mode.name));
				if (!mode.mode)
				{
					inProcess[blockSize] = median;
					std::printf("pluginHosts  mode %-11s  frames %3u  median %6.2f us per instance and block\n",
						mode.name, blockSize, median);
					continue;
				}
				const double overhead = median - inProcess.at(blockSize);
				const bool withinBudget = overhead <= g_ipcBudgetMicroseconds;
				const uint64_t instanceBlocks = static_cast<uint64_t>(blocks) * instances;
				const uint64_t messages =
					(after.messagesSent - before.messagesSent) + (after.messagesReceived - before.messagesReceived);
				const uint64_t transfers =
					(after.blocksSent - before.blocksSent) + (after.blocksReceived - before.blocksReceived);
				const uint64_t bytes =
					(after.bytesSent - before.bytesSent) + (after.bytesReceived - before.bytesReceived);
				if (messages % instanceBlocks != 0 || transfers % instanceBlocks != 0 || bytes % instanceBlocks != 0)
					throw std::runtime_error(
						"pluginHosts: the IPC counts are not whole per instance and block in mode " +
						std::string(mode.name));
				const uint64_t messagesPerBlock = messages / instanceBlocks;
				const uint64_t transfersPerBlock = transfers / instanceBlocks;
				const uint64_t bytesPerBlock = bytes / instanceBlocks;
				const double microseconds = took.count() * 1e6 / (static_cast<double>(blocks) * instances);
				const double realTime =
					(static_cast<double>(blocks) * static_cast<double>(blockSize) / sampleRate) / took.count();
				std::printf("pluginHosts  mode %-11s  frames %3u  processes %2zu  %8.2f us per instance and block  "
							"median %6.2f  p99 %6.2f  IPC overhead %6.2f of %.1f us%s  %8.2fx real time  "
							"%llu messages %llu block transfers %llu bytes per instance and block\n",
					mode.name, blockSize, hostProcesses, microseconds, median, p99, overhead, g_ipcBudgetMicroseconds,
					withinBudget ? "" : " OVER BUDGET", realTime, static_cast<unsigned long long>(messagesPerBlock),
					static_cast<unsigned long long>(transfersPerBlock), static_cast<unsigned long long>(bytesPerBlock));
				results.push_back({{"mode", mode.name}, {"blockSize", blockSize}, {"instances", instances},
					{"hostProcesses", hostProcesses}, {"microsecondsPerInstanceBlock", microseconds},
					{"medianMicrosecondsPerInstanceBlock", median}, {"p99MicrosecondsPerInstanceBlock", p99},
					{"inProcessMicrosecondsPerInstanceBlock", inProcess.at(blockSize)},
					{"ipcOverheadMicrosecondsPerInstanceBlock", overhead},
					{"budgetMicrosecondsPerInstanceBlock", g_ipcBudgetMicroseconds}, {"withinBudget", withinBudget},
					{"realTimeFactor", realTime}, {"ipcMessagesPerInstanceBlock", messagesPerBlock},
					{"ipcBlockTransfersPerInstanceBlock", transfersPerBlock},
					{"ipcBytesCopiedPerInstanceBlock", bytesPerBlock}});
			}
		}
		return results;
	}
#endif

	struct Case
	{
		const char* name;
		Json (*run)(const Options&);
	};

	const Case g_cases[] = {
		{"workers", &workers},
		{"tracks", &tracks},
		{"blockSizes", &blockSizes},
		{"transposedEvents", &transposedEvents},
#ifndef GNUBASE_NO_TEST_PLUGINS
		{"pluginHosts", &pluginHosts},
#endif
	};

	int benchmark(int argc, char** argv)
	{
		Options options;
		// One render of transposedEvents (renderTransposedAlone): tracks, seconds, follow (0 or 1) and the run's
		// process id, which names its folder (transposedFolder).
		if (argc == 6 && std::string(argv[1]) == "--render-transposed")
		{
			const auto run = static_cast<uint32_t>(std::stoul(argv[5]));
			const Transposed rendered = renderTransposed(std::stoi(argv[2]), std::stod(argv[3]),
				(transposedFolder(run) / "transposed.wav").u8string(), std::string(argv[4]) == "1");
			std::ofstream(transposedFolder(run) / "result.json")
				<< Json{{"speed", rendered.speed}, {"megabytes", rendered.megabytes}}.dump();
			return 0;
		}
		for (int i = 1; i < argc; ++i)
		{
			const std::string argument = argv[i];
			if (argument == "--quick")
			{
				options.quick = true;
			}
			else if (argument == "--case" && i + 1 < argc)
			{
				options.only = argv[++i];
			}
			else if (argument == "--json" && i + 1 < argc)
			{
				options.json = argv[++i];
			}
			else
			{
				std::cerr << "usage: gnubase-bench [--quick] [--case <name>] [--json <file>]\n";
				return 2;
			}
		}
		Json results = Json::object();
		results["hardwareThreads"] = gnubase::rt::hardwareThreads();
		results["quick"] = options.quick;
		bool ran = false;
		for (const Case& c : g_cases)
		{
			if (!options.only.empty() && options.only != c.name)
				continue;
			ran = true;
			results["cases"][c.name] = c.run(options);
		}
		if (!ran)
		{
			std::cerr << "no benchmark " << options.only << "\n";
			return 2;
		}
		if (!options.json.empty())
			std::ofstream(options.json) << results.dump(2) << "\n";
		return 0;
	}
}

int main(int argc, char** argv)
{
	try
	{
		return benchmark(argc, argv);
	}
	catch (const std::exception& error)
	{
		std::fputs(error.what(), stderr);
		std::fputs("\n", stderr);
		return 1;
	}
	catch (...)
	{
		return 1;
	}
}
