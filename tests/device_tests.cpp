// SPDX-License-Identifier: GPL-3.0-or-later
#include "platform/audio/defaultdevice.h"
#include "platform/audio/dummydevice.h"
#include "platform/audio/inputfifo.h"
#include "platform/audio/sampleformat.h"
#ifdef _WIN32
#include "platform/audio/wasapi.h"
#endif
#ifdef __APPLE__
#include "platform/audio/coreaudio.h"
#include "platform/rt/workerpool.h"

#include <CoreAudio/CoreAudio.h>
#endif
#ifdef __linux__
#include "platform/audio/jack.h"
#include "platform/audio/pipewire.h"
#include "platform/jacklibrary.h"
#include "platform/process.h"

#include <catch2/catch_test_case_info.hpp>
#include <catch2/reporters/catch_reporter_event_listener.hpp>
#include <catch2/reporters/catch_reporter_registrars.hpp>
#include <dlfcn.h>
#include <fcntl.h>
#include <jack/jack.h>
#include <sys/file.h>
#include <unistd.h>
#endif
#include "devicecontract.h"
#include "engine/audiofile/audiofile.h"
#include "engine/document/document.h"
#include "engine/engine.h"
#include "platform/hosttime.h"
#include "platform/rt/realtime.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <initializer_list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <variant>
#include <vector>

using namespace gnubase::audio;

namespace
{
	// Checks every block against the device contract and counts the blocks. Records into memory reserved up front, as
	// the RT checker requires.
	class ContractCallback : public AudioCallback
	{
	public:
		explicit ContractCallback(const DeviceFormat& format) : m_format(format) {}

		void process(const DeviceBlock& block) noexcept override
		{
			bool ok = gnubase::rt::isRealtimeContext() && block.frames >= 1 && block.frames <= m_format.blockSize &&
				block.midiOut.empty();
			if (m_blocks > 0)
				ok = ok && block.position == m_next && block.time >= m_lastTime;
			const gnubase::HostTime now = gnubase::hostTime();
			ok = ok && block.time > now - g_second && block.time < now + g_second; // on the host clock
			for (int c = 0; c < m_format.inputChannels; ++c)
				ok = ok && block.inputs[c] != nullptr;
			for (int c = 0; c < m_format.outputChannels; ++c)
				for (uint32_t i = 0; i < block.frames; ++i)
					ok = ok && block.outputs[c][i] == 0.0f;
			if (!ok)
				m_violations.fetch_add(1, std::memory_order_relaxed);
			m_next = block.position + block.frames;
			m_lastTime = block.time;
			m_blocks.fetch_add(1, std::memory_order_release);
		}

		// Waits until count more blocks have arrived; false after test::g_waitTimeout.
		bool waitFor(size_t count) const
		{
			const size_t target = blocks() + count;
			const auto deadline = std::chrono::steady_clock::now() + gnubase::test::g_waitTimeout;
			while (blocks() < target)
			{
				if (std::chrono::steady_clock::now() > deadline)
					return false;
				std::this_thread::sleep_for(std::chrono::milliseconds(2));
			}
			return true;
		}

		size_t blocks() const { return m_blocks.load(std::memory_order_acquire); }
		size_t violations() const { return m_violations.load(std::memory_order_relaxed); }

	private:
		DeviceFormat m_format;
		static constexpr gnubase::HostTime g_second = 1000000000;

		uint64_t m_next = 0;
		gnubase::HostTime m_lastTime = 0;
		std::atomic<size_t> m_blocks{0};
		std::atomic<size_t> m_violations{0};
	};

	DeviceConfig config(
		const std::string& device, double sampleRate = 0.0, uint32_t blockSize = 0, const std::string& clockSource = {})
	{
		DeviceConfig result;
		result.device = device;
		result.sampleRate = sampleRate;
		result.blockSize = blockSize;
		result.clockSource = clockSource;
		return result;
	}

	bool contains(const std::vector<double>& values, double value)
	{
		return std::find(values.begin(), values.end(), value) != values.end();
	}

	bool contains(const std::vector<uint32_t>& values, uint32_t value)
	{
		return std::find(values.begin(), values.end(), value) != values.end();
	}

	// Opens and starts a device once, whether it can or not: some backends learn only that way that a device is
	// unavailable. Returns why it can't, or nothing.
	std::string tryDevice(Backend& backend, const std::string& id)
	{
		try
		{
			std::unique_ptr<Device> device = backend.open(config(id));
			ContractCallback callback(device->format());
			device->start(callback);
			device->stop(); // while the callback is still there
			return {};
		}
		catch (const DeviceError& error)
		{
			return error.what();
		}
	}
}

void checkDeviceContract(Backend& backend, bool openFirst)
{
	INFO("backend " << backend.name());
	std::map<std::string, std::string> failures; // per device id, why it didn't open or start
	if (openFirst)
		for (const DeviceInfo& listed : backend.devices())
			failures[listed.id] = tryDevice(backend, listed.id);
	const std::vector<DeviceInfo> devices = backend.devices();
	std::set<std::string> ids;
	for (const DeviceInfo& listed : devices)
	{
		CHECK(!listed.id.empty());
		CHECK(!listed.name.empty());
		CHECK(ids.insert(listed.id).second);
	}
	CHECK_THROWS_AS(backend.open(config("no such device")), DeviceError);
	CHECK_THROWS_AS(backend.open(config("", 1.0)), DeviceError); // no device runs at 1 Hz

	for (const DeviceInfo& listed : devices)
	{
		INFO("device " << listed.id);
		if (!listed.unavailableReason.empty())
		{
			WARN("skipped device " << listed.id << ", which is unavailable: " << listed.unavailableReason);
			continue;
		}
		if (const std::string& failure = failures[listed.id]; !failure.empty())
		{
			FAIL_CHECK("listed as available, but doesn't open or start: " << failure);
			continue; // on to the next device
		}

		// With its defaults the device describes itself completely.
		std::unique_ptr<Device> device = backend.open(config(listed.id));
		const DeviceFormat format = device->format();
		const DeviceInfo info = device->info();
		CHECK(info.id == listed.id);
		CHECK(format.sampleRate > 0.0);
		CHECK(format.blockSize > 0);
		CHECK(info.inputs.size() == static_cast<size_t>(format.inputChannels));
		CHECK(info.outputs.size() == static_cast<size_t>(format.outputChannels));
		CHECK(device->inputId().empty() == info.inputs.empty());
		CHECK(contains(info.sampleRates, format.sampleRate));
		CHECK(contains(info.blockSizes, format.blockSize));
		CHECK(info.clockSource >= (info.clockSources.empty() ? -1 : 0));
		CHECK(info.clockSource < static_cast<int>(info.clockSources.size()));
		const DeviceLatency latency = device->latency();
		CHECK(latency.input < format.sampleRate); // less than a second
		CHECK(latency.output < format.sampleRate);
		CHECK(!device->running());

		// It runs until stopped, and runs again after a restart, its positions counting on.
		ContractCallback callback(format);
		device->start(callback);
		CHECK(device->running());
		CHECK(callback.waitFor(8));
		device->stop();
		CHECK(!device->running());
		const size_t stoppedAt = callback.blocks();
		std::this_thread::sleep_for(std::chrono::milliseconds(20));
		CHECK(callback.blocks() == stoppedAt);
		CHECK(device->position() > 0);
		device->start(callback);
		CHECK(callback.waitFor(4));
		CHECK(callback.violations() == 0);
		device.reset(); // stops it

		// Every listed sample rate, block size and clock source opens as asked. Block sizes and clock sources at the
		// rate they were listed for: some drivers allow other sizes at other rates, and opening at a rate may change
		// the device's current one.
		for (const double rate : info.sampleRates)
			CHECK(backend.open(config(listed.id, rate))->format().sampleRate == rate);
		for (const uint32_t size : info.blockSizes)
			CHECK(backend.open(config(listed.id, format.sampleRate, size))->format().blockSize == size);
		for (size_t i = 0; i < info.clockSources.size(); ++i)
			CHECK(backend.open(config(listed.id, format.sampleRate, 0, info.clockSources[i]))->info().clockSource ==
				static_cast<int>(i));
		if (info.clockSource >= 0) // as it was: the device keeps the one selected last
			backend.open(
				config(listed.id, format.sampleRate, 0, info.clockSources[static_cast<size_t>(info.clockSource)]));
		CHECK_THROWS_AS(backend.open(config(listed.id, 0.0, 0, "no such clock")), DeviceError);
	}
}

namespace
{
	using gnubase::engine::Client;
	using gnubase::engine::Json;

	Json run(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const gnubase::engine::Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}

	gnubase::engine::ObjectId idOf(const Json& result, const char* kind)
	{
		return result.at(kind).at("id").get<gnubase::engine::ObjectId>();
	}

	// Waits for the event name, such as recording.added, which the engine announces once a recording is in the
	// project; null after 10 s. A recording.failed event gives its reason in failure.
	Json waitFor(Client& client, const std::string& name, std::string& failure)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
		while (std::chrono::steady_clock::now() < deadline)
		{
			const std::optional<gnubase::engine::Message> message = client.wait(std::chrono::milliseconds(50));
			const auto* event = message ? std::get_if<gnubase::engine::Event>(&*message) : nullptr;
			if (event == nullptr)
				continue;
			if (event->name == "recording.failed")
			{
				failure = event->data.at("reason").get<std::string>();
				return nullptr;
			}
			if (event->name == name)
				return event->data;
		}
		return nullptr;
	}
}

int64_t checkRoundTrip(std::vector<std::unique_ptr<Backend>> backends, const Loopback& loopback)
{
	constexpr int64_t burst = 4800;  // frames of noise
	constexpr int64_t window = 8192; // how far off the recording is looked for, each way
	constexpr int64_t start = 24000; // where the burst plays: playback has settled by then
	const std::string backend = loopback.device.value("backend", std::string("dummy"));
	INFO("backend " << backend << ", device \"" << loopback.device.value("device", std::string()) << "\", output "
					<< loopback.output << " into input " << loopback.input);

	const gnubase::test::TempDir dir;
	gnubase::engine::Engine engine(std::move(backends));
	Client client(engine);
	const Json device = run(client, "audio.setDevice", loopback.device).at("device");
	REQUIRE(loopback.output < device.at("outputChannels").get<int>());
	REQUIRE(loopback.input < device.at("inputChannels").get<int>());

	// The project records into its own folder, in 32-bit float files, which hold the input exactly.
	run(client, "project.set", {{"recordBitDepth", "float32"}});
	run(client, "project.save", {{"path", (dir.path() / "roundtrip.dawproject").u8string()}});

	// A mono track plays the burst on a bus of the output alone.
	gnubase::test::Audio noise;
	noise.sampleRate = static_cast<int>(run(client, "project.get").at("sampleRate").get<double>());
	uint32_t state = 367; // the same noise on every platform: a linear congruential generator, from -0.5 to 0.5
	for (int64_t i = 0; i < burst; ++i)
	{
		state = (state * 1664525U) + 1013904223U;
		noise.samples.push_back((static_cast<float>(state >> 8U) / 16777216.0f) - 0.5f);
	}
	const std::filesystem::path noisePath = dir.path() / "noise.wav";
	gnubase::test::writeWav(noisePath, noise);
	const Json ports = run(client, "audio.ports");
	const Json port = ports.at("outputs").at(static_cast<size_t>(loopback.output)).at("name");
	const gnubase::engine::ObjectId bus = idOf(
		run(client, "bus.add", {{"direction", "output"}, {"format", "mono"}, {"ports", Json::array({port})}}), "bus");
	const Json track = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"channels", 1}});
	run(client, "channel.set", {{"channel", track.at("channel").at("id")}, {"input", 0}, {"output", bus}});
	const gnubase::engine::ObjectId media = idOf(run(client, "media.add", {{"path", noisePath.u8string()}}), "media");
	run(client, "audioEvent.add",
		{{"track", idOf(track, "track")}, {"clip", idOf(run(client, "clip.add", {{"media", media}}), "clip")},
			{"position", start}, {"offset", 0}, {"length", burst}});

	// A mono track on a bus of the loopback's input records the input. It plays into a bus on no device port, so
	// that the monitoring of a record-enabled track can't feed the loopback back into its output.
	const Json inputPort = ports.at("inputs").at(static_cast<size_t>(loopback.input)).at("name");
	const gnubase::engine::ObjectId inputBus =
		idOf(run(client, "bus.add", {{"direction", "input"}, {"format", "mono"}, {"ports", Json::array({inputPort})}}),
			"bus");
	const gnubase::engine::ObjectId silent = idOf(
		run(client, "bus.add", {{"direction", "output"}, {"format", "mono"}, {"ports", Json::array({std::string()})}}),
		"bus");
	const Json recorder = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"channels", 1}});
	const gnubase::engine::ObjectId recordedTrack = idOf(recorder, "track");
	run(client, "channel.set",
		{{"channel", idOf(recorder, "channel")}, {"input", inputBus}, {"output", silent}, {"recordEnable", true}});

	// Recorded in real time, once the device runs and knows its latency.
	run(client, "audio.start");
	std::this_thread::sleep_for(std::chrono::milliseconds(500));
	run(client, "transport.record");
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
	for (;;)
	{
		const Json status = run(client, "audio.get").at("device");
		const int64_t end = start + burst + window + status.at("recordOffset").get<int64_t>() +
			(2 * status.at("blockSize").get<int64_t>());
		if (run(client, "transport.get").at("position").get<int64_t>() > end)
			break;
		REQUIRE(std::chrono::steady_clock::now() < deadline);
		std::this_thread::sleep_for(std::chrono::milliseconds(20));
	}
	run(client, "transport.stop");
	std::string failure;
	const Json added = waitFor(client, "recording.added", failure);
	INFO("recording failed: " << failure);
	REQUIRE(failure.empty());
	REQUIRE(added.is_object());
	const Json stopped = run(client, "audio.stop").at("device");

	// The take lands on the track as one event: its file holds what the input brought, and the event plays it where
	// the playhead was.
	const Json project = run(client, "project.get");
	std::vector<Json> events;
	for (const Json& each : project.at("audioEvents"))
		if (each.at("track") == recordedTrack)
			events.push_back(each);
	REQUIRE(events.size() == 1);
	const Json& event = events[0];
	CHECK(added.at("events") == Json::array({event.at("id")}));
	std::string path;
	for (const Json& clip : project.at("clips"))
		if (clip.at("id") == event.at("clip"))
			for (const Json& each : project.at("media"))
				if (each.at("id") == clip.at("media"))
					path = each.at("path").get<std::string>();
	REQUIRE(!path.empty());
	const auto reader = gnubase::engine::AudioFileReader::open(path);
	REQUIRE(reader->info().channels >= 1);
	std::vector<float> samples(static_cast<size_t>(reader->info().frames * reader->info().channels));
	samples.resize(reader->read(samples.data(), static_cast<size_t>(reader->info().frames)) *
		static_cast<size_t>(reader->info().channels));
	std::vector<float> recordedSamples;
	for (size_t i = 0; i < samples.size(); i += static_cast<size_t>(reader->info().channels))
		recordedSamples.push_back(samples[i]);
	const int64_t eventStart = event.at("position").get<int64_t>() - event.at("offset").get<int64_t>();
	std::vector<float> recorded(static_cast<size_t>(burst + (2 * window)), 0.0f);
	for (int64_t i = 0; i < burst + (2 * window); ++i)
	{
		const int64_t frame = start - window + i - eventStart;
		if (frame >= 0 && frame < static_cast<int64_t>(recordedSamples.size()))
			recorded[static_cast<size_t>(i)] = recordedSamples[static_cast<size_t>(frame)];
	}

	// The burst is where the recording correlates best with it.
	int64_t offset = 0;
	double best = -1.0;
	for (int64_t lag = -window; lag <= window; ++lag)
	{
		double sum = 0.0;
		for (int64_t i = 0; i < burst; ++i)
			sum += static_cast<double>(recorded[static_cast<size_t>(window + lag + i)]) *
				noise.samples[static_cast<size_t>(i)];
		if (sum > best)
		{
			best = sum;
			offset = lag;
		}
	}
	double energy = 0.0;
	double recordedEnergy = 0.0;
	for (int64_t i = 0; i < burst; ++i)
	{
		energy += static_cast<double>(noise.samples[static_cast<size_t>(i)]) * noise.samples[static_cast<size_t>(i)];
		const double sample = recorded[static_cast<size_t>(window + offset + i)];
		recordedEnergy += sample * sample;
	}
	const double gain = best / energy;
	const double similarity = recordedEnergy > 0.0 ? best / std::sqrt(energy * recordedEnergy) : 0.0;
	const int64_t recordOffset = stopped.at("recordOffset").get<int64_t>();
	const int64_t expected = loopback.inGraph ? stopped.at("blockSize").get<int64_t>() - recordOffset : 0;
	const double rate = stopped.at("sampleRate").get<double>();
	INFO("recorded " << offset << " frames (" << static_cast<double>(offset) * 1000.0 / rate
					 << " ms) later than it played, expected " << expected << " +- " << loopback.tolerance
					 << "; record offset " << recordOffset << ", gain " << gain << ", similarity " << similarity);
	REQUIRE(similarity > 0.9); // the burst came back, and not just noise
	CHECK(gain > 0.5);
	CHECK(gain < 2.0);
	CHECK(std::abs(offset - expected) <= loopback.tolerance);
	WARN(backend << " round trip: recorded " << offset << " frames later than it played, record offset "
				 << recordOffset);
	return offset;
}

TEST_CASE("the dummy backend keeps the device contract", "[unit]")
{
	DummyBackend backend;
	REQUIRE(backend.devices().size() == 1);
	CHECK(backend.defaultDevice() == "dummy");
	checkDeviceContract(backend);
}

namespace
{
	// A sound card with a cable from each output to the input of the same number and latencies that say so: the dummy
	// device's loopback, behind a backend of its own, so that the engine takes it for hardware.
	class CableBackend : public Backend
	{
	public:
		std::string name() const override { return "cable"; }
		std::vector<DeviceInfo> devices() override { return {open(DeviceConfig{})->info()}; }
		std::unique_ptr<Device> open(const DeviceConfig& /*config*/) override
		{
			auto device = std::make_unique<DummyDevice>(DeviceFormat{48000.0, 64, 4, 4}, 0);
			device->setLatency({100, 157}, true);
			return device;
		}
	};

	std::vector<std::unique_ptr<Backend>> cable()
	{
		std::vector<std::unique_ptr<Backend>> backends;
		backends.push_back(std::make_unique<CableBackend>());
		return backends;
	}
}

TEST_CASE("a project plays and records over a loopback cable, and the round trip says how far off", "[integration]")
{
	Loopback loopback;
	loopback.device = {{"backend", "cable"}};
	loopback.output = 2;
	loopback.input = 2;
	CHECK(checkRoundTrip(cable(), loopback) == 0);
	loopback.device["recordShift"] = 10; // as for a driver that reports its latency 10 frames short
	loopback.tolerance = 10;
	CHECK(checkRoundTrip(cable(), loopback) == 10);
}

// Hidden: plays a project through a hardware loopback and records it back (checkRoundTrip), for a machine with a cable
// from an output to an input, or a virtual loopback device. GNUBASE_LOOPBACK names them as
// <backend>,<device id>,<output>,<input>, with channels from 0 and an empty id for the default device, e.g.
// "asio,<driver>,0,0" or "wasapi-exclusive,,2,0" (the id may hold commas); GNUBASE_LOOPBACK_TOLERANCE allows the
// recording that many frames off (default 64). Run it with each backend: ASIO, WASAPI shared and exclusive, CoreAudio.
TEST_CASE("a project plays and records over a hardware loopback", "[.hardware]")
{
	const char* variable = std::getenv("GNUBASE_LOOPBACK");
	if (variable == nullptr)
		SKIP("GNUBASE_LOOPBACK names no loopback");
	const std::string value = variable;
	const size_t afterBackend = value.find(',');
	const size_t beforeInput = value.rfind(',');
	const size_t beforeOutput =
		beforeInput == std::string::npos || beforeInput == 0 ? std::string::npos : value.rfind(',', beforeInput - 1);
	if (afterBackend == std::string::npos || beforeOutput == std::string::npos || beforeOutput <= afterBackend)
		FAIL("GNUBASE_LOOPBACK must be <backend>,<device id>,<output>,<input>, not " << value);
	Loopback loopback;
	loopback.device = {{"backend", value.substr(0, afterBackend)}};
	if (beforeOutput > afterBackend + 1)
		loopback.device["device"] = value.substr(afterBackend + 1, beforeOutput - afterBackend - 1);
	loopback.output = std::stoi(value.substr(beforeOutput + 1, beforeInput - beforeOutput - 1));
	loopback.input = std::stoi(value.substr(beforeInput + 1));
	const char* tolerance = std::getenv("GNUBASE_LOOPBACK_TOLERANCE");
	loopback.tolerance = tolerance != nullptr ? std::stoll(tolerance) : 64;
	checkRoundTrip(makeBackends(), loopback);
}

// Hidden: opens real devices and plays silence through them. Run it on a machine with audio hardware:
// gnubase-tests "[hardware]". Devices listed as unavailable, such as those of drivers for unplugged hardware, are
// skipped.
TEST_CASE("every hardware backend keeps the device contract", "[.hardware]")
{
	// A section per backend, so one runs on its own: gnubase-tests "[hardware]" -c "<backend name>".
	for (const std::unique_ptr<Backend>& backend : makeBackends())
		if (backend->name() != "dummy")
			DYNAMIC_SECTION(backend->name())
			{
				checkDeviceContract(*backend, true);
			}
}

namespace
{
	std::atomic<int> g_defaultViolations{0};

	void countDefaultViolation(const char* /*what*/) noexcept
	{
		g_defaultViolations.fetch_add(1);
	}

	// The HAL's default devices, changed by the test. Listeners are called as the HAL calls them on its own thread,
	// in the real-time context, so that the RT checker sees a lock or an allocation in them.
	class FakeDefaultHal : public DefaultDeviceHal
	{
	public:
		FakeDefaultHal(uint32_t output, uint32_t input) : m_defaults{output, input} {}

		uint32_t defaultDevice(DefaultDirection direction) override { return m_defaults.at(index(direction)); }

		bool listen(DefaultDirection direction, Listener listener, void* context) override
		{
			m_listeners.push_back({direction, listener, context});
			return true;
		}

		void change(DefaultDirection direction, uint32_t device)
		{
			m_defaults.at(index(direction)) = device;
			const gnubase::rt::ViolationHandler previous = gnubase::rt::setViolationHandler(&countDefaultViolation);
			for (const Registered& registered : m_listeners)
				if (registered.direction == direction)
				{
					const gnubase::rt::ScopedRealtimeContext realtime;
					registered.listener(registered.context);
				}
			gnubase::rt::setViolationHandler(previous);
		}

		size_t listeners(DefaultDirection direction) const
		{
			return static_cast<size_t>(std::count_if(m_listeners.begin(), m_listeners.end(),
				[direction](const Registered& registered) { return registered.direction == direction; }));
		}

	private:
		struct Registered
		{
			DefaultDirection direction;
			Listener listener;
			void* context;
		};

		static size_t index(DefaultDirection direction) { return direction == DefaultDirection::Output ? 0 : 1; }

		std::array<uint32_t, 2> m_defaults;
		std::vector<Registered> m_listeners;
	};

	// DefaultDevices over a fake HAL, with what its listener posts counted and delivered by the test, as the
	// CoreAudio backend's dispatch queue delivers it.
	struct FollowedDefaults
	{
		FollowedDefaults(uint32_t output, uint32_t input) : hal(output, input) {}

		// Delivers what was posted; false if nothing was.
		bool deliverPosted()
		{
			if (posts.exchange(0) == 0)
				return false;
			devices.deliver();
			return true;
		}

		static void post(void* posts) noexcept { static_cast<std::atomic<int>*>(posts)->fetch_add(1); }

		FakeDefaultHal hal;
		std::atomic<int> posts{0};
		DefaultDevices devices{hal, &FollowedDefaults::post, &posts};
	};
}

TEST_CASE("a device that follows the default output asks for a reset once the default output changes", "[unit]")
{
	FollowedDefaults defaults(1, 7);
	CHECK(defaults.hal.listeners(DefaultDirection::Output) == 1);
	CHECK(defaults.hal.listeners(DefaultDirection::Input) == 1);
	REQUIRE(defaults.devices.current() == 1);
	int resets = 0;
	const int device = 0; // a key
	defaults.devices.subscribe(&device, defaults.devices.current(), [&resets] { ++resets; });
	CHECK(defaults.deliverPosted()); // subscribing checks once
	CHECK(resets == 0);

	g_defaultViolations = 0;
	defaults.hal.change(DefaultDirection::Output, 2);
	CHECK(g_defaultViolations == 0); // the listener only posts
	REQUIRE(defaults.deliverPosted());
	CHECK(resets == 1);

	// One request is enough: the engine opens the new default, which subscribes on its own.
	defaults.hal.change(DefaultDirection::Output, 3);
	REQUIRE(defaults.deliverPosted());
	CHECK(resets == 1);

	defaults.devices.unsubscribe(&device);
	int later = 0;
	const int reopened = 0;
	defaults.devices.subscribe(&reopened, defaults.devices.current(), [&later] { ++later; });
	defaults.hal.change(DefaultDirection::Output, 4);
	REQUIRE(defaults.deliverPosted());
	CHECK(resets == 1); // unsubscribed
	CHECK(later == 1);
}

TEST_CASE("a device opened as the default input follows the default input, one opened as the default output doesn't",
	"[unit]")
{
	SECTION("the default output device")
	{
		FollowedDefaults defaults(1, 7);
		int resets = 0;
		const int device = 0;
		defaults.devices.subscribe(&device, defaults.devices.current(), [&resets] { ++resets; });
		defaults.hal.change(DefaultDirection::Input, 8);
		REQUIRE(defaults.deliverPosted());
		CHECK(resets == 0);
		defaults.hal.change(DefaultDirection::Output, 7); // the old default input, now the default output too
		REQUIRE(defaults.deliverPosted());
		CHECK(resets == 1);
	}
	SECTION("the default input device, where there is no default output")
	{
		FollowedDefaults defaults(0, 7);
		REQUIRE(defaults.devices.current() == 7);
		int resets = 0;
		const int device = 0;
		defaults.devices.subscribe(&device, defaults.devices.current(), [&resets] { ++resets; });
		g_defaultViolations = 0;
		defaults.hal.change(DefaultDirection::Input, 8);
		CHECK(g_defaultViolations == 0);
		REQUIRE(defaults.deliverPosted());
		CHECK(resets == 1);
	}
	SECTION("the default input device, when a default output turns up")
	{
		FollowedDefaults defaults(0, 7);
		int resets = 0;
		const int device = 0;
		defaults.devices.subscribe(&device, defaults.devices.current(), [&resets] { ++resets; });
		defaults.hal.change(DefaultDirection::Output, 2); // what an empty id opens now
		REQUIRE(defaults.deliverPosted());
		CHECK(resets == 1);
	}
}

TEST_CASE("a default device that changed while a device was being opened is noticed", "[unit]")
{
	FollowedDefaults defaults(2, 0);
	int resets = 0;
	const int device = 0;
	defaults.devices.subscribe(&device, 1, [&resets] { ++resets; }); // opened 1 before the default became 2
	REQUIRE(defaults.deliverPosted());
	CHECK(resets == 1);
}

TEST_CASE("a device that follows the default may be destroyed by the reset it asks for", "[unit]")
{
	FollowedDefaults defaults(1, 0);
	std::vector<int> calls;
	const std::array<int, 3> keys{};
	for (size_t i = 0; i < keys.size(); ++i)
		defaults.devices.subscribe(&keys.at(i), 1,
			[&defaults, &calls, &keys, i]
			{
				calls.push_back(static_cast<int>(i));
				defaults.devices.unsubscribe(&keys.at(i)); // as a device destroyed on the spot
			});
	defaults.hal.change(DefaultDirection::Output, 2);
	REQUIRE(defaults.deliverPosted());
	std::sort(calls.begin(), calls.end());
	CHECK(calls == std::vector<int>{0, 1, 2});
	defaults.hal.change(DefaultDirection::Output, 3);
	REQUIRE(defaults.deliverPosted());
	CHECK(calls.size() == 3);
}

#ifdef _WIN32
// Only lists devices; the contract suite above opens them ("[hardware]").
TEST_CASE("the WASAPI backends list their devices and refuse unknown ones", "[unit]")
{
	for (const bool exclusive : {false, true})
	{
		const std::unique_ptr<Backend> backend = makeWasapiBackend(exclusive);
		INFO("backend " << backend->name());
		CHECK(backend->defaultDevice() == "default");
		for (const DeviceInfo& device : backend->devices())
		{
			CHECK(!device.outputs.empty());
			CHECK(!device.sampleRates.empty());
			CHECK(device.controlPanel);
		}
		CHECK_THROWS_AS(backend->open(config("no such device")), DeviceError);
	}
}

// CI has no endpoints, so open stands in for the streams: its input fails to initialize.
TEST_CASE("the default WASAPI device opens with its output alone while its input can't be opened (#2935)", "[unit]")
{
	bool inputFails = true;
	bool outputFails = false;
	std::vector<std::string> missing; // the reasons given to the opens that succeeded
	const auto open = [&](bool input, const std::string& reason) -> std::unique_ptr<Device>
	{
		if (outputFails)
			throw DeviceError("no output");
		if (input && inputFails)
			throw DeviceError("Mic: another application uses it");
		missing.push_back(reason);
		DeviceFormat format;
		format.inputChannels = input ? 2 : 0;
		return std::make_unique<DummyDevice>(format, 0);
	};
	CHECK(openWithInput(true, open)->format().inputChannels == 0);
	CHECK(missing == std::vector<std::string>{"Mic: another application uses it"});
	// A pair of endpoints that the user chose needs both.
	CHECK_THROWS_WITH(openWithInput(false, open), "Mic: another application uses it");
	inputFails = false; // the next open, such as a reset's, has the input again
	CHECK(openWithInput(true, open)->format().inputChannels == 2);
	CHECK(missing.back().empty());
	outputFails = true;
	CHECK_THROWS_WITH(openWithInput(true, open), "no output");
}

// The thread can't be driven without an endpoint that fails, so this checks its decision (#431).
TEST_CASE("a WASAPI endpoint that hangs counts as a dropout, a stream that fails doesn't", "[unit]")
{
	CHECK(wasapiDropout(WasapiGaveUp::Hung));
	CHECK(!wasapiDropout(WasapiGaveUp::CallFailed)); // e.g. invalidated, as its format changed in the sound settings
}
#endif

#ifdef __APPLE__
// Only lists devices; the contract suite above opens them ("[hardware]").
TEST_CASE("the CoreAudio backend lists its devices and refuses unknown ones", "[unit]")
{
	const std::unique_ptr<Backend> backend = makeCoreAudioBackend();
	CHECK(backend->name() == "coreaudio");
	for (const DeviceInfo& device : backend->devices())
	{
		INFO("device " << device.id);
		CHECK(device.inputs.size() + device.outputs.size() > 0);
		CHECK(!device.sampleRates.empty());
		CHECK(std::is_sorted(device.sampleRates.begin(), device.sampleRates.end()));
		CHECK(!device.blockSizes.empty());
		CHECK(device.clockSource < static_cast<int>(device.clockSources.size()));
	}
	CHECK_THROWS_AS(backend->open(config("no such device")), DeviceError);
}

// Hidden: opens the default output device ("[hardware]").
TEST_CASE("worker threads join the audio workgroup of a CoreAudio device", "[.hardware]")
{
	const std::unique_ptr<Device> device = makeCoreAudioBackend()->open(config(""));
	REQUIRE(device->workgroup() != nullptr);
	const gnubase::rt::WorkerPool pool(
		2, device->format().blockSize / device->format().sampleRate, device->workgroup());
	CHECK(pool.workgroupWorkers() == 2);
	const gnubase::rt::WorkerPool alone(2);
	CHECK(alone.workgroupWorkers() == 0);
}

namespace
{
	AudioObjectID defaultOutput()
	{
		const AudioObjectPropertyAddress where{
			kAudioHardwarePropertyDefaultOutputDevice, kAudioObjectPropertyScopeGlobal, 0};
		AudioObjectID object = kAudioObjectUnknown;
		UInt32 size = sizeof(object);
		AudioObjectGetPropertyData(kAudioObjectSystemObject, &where, 0, nullptr, &size, &object);
		return object;
	}

	bool setDefaultOutput(AudioObjectID object)
	{
		const AudioObjectPropertyAddress where{
			kAudioHardwarePropertyDefaultOutputDevice, kAudioObjectPropertyScopeGlobal, 0};
		return AudioObjectSetPropertyData(kAudioObjectSystemObject, &where, 0, nullptr, sizeof(object), &object) ==
			noErr;
	}

	// Whether the system lets the device be the default output device (some aggregate devices can't be).
	bool canBeDefaultOutput(AudioObjectID object)
	{
		const AudioObjectPropertyAddress where{
			kAudioDevicePropertyDeviceCanBeDefaultDevice, kAudioObjectPropertyScopeOutput, 0};
		UInt32 can = 0;
		UInt32 size = sizeof(can);
		return AudioObjectGetPropertyData(object, &where, 0, nullptr, &size, &can) == noErr && can != 0;
	}

	AudioObjectID objectOf(const std::string& uid)
	{
		const AudioObjectPropertyAddress where{
			kAudioHardwarePropertyTranslateUIDToDevice, kAudioObjectPropertyScopeGlobal, 0};
		CFStringRef string = CFStringCreateWithCString(nullptr, uid.c_str(), kCFStringEncodingUTF8);
		AudioObjectID object = kAudioObjectUnknown;
		UInt32 size = sizeof(object);
		AudioObjectGetPropertyData(kAudioObjectSystemObject, &where, sizeof(string), &string, &size, &object);
		CFRelease(string);
		return object;
	}

	// Sets the default output device back to what it was, also when the test fails.
	class DefaultOutputKept
	{
	public:
		DefaultOutputKept() : m_object(defaultOutput()) {}
		~DefaultOutputKept() { setDefaultOutput(m_object); }
		DefaultOutputKept(const DefaultOutputKept&) = delete;
		DefaultOutputKept& operator=(const DefaultOutputKept&) = delete;

		AudioObjectID object() const { return m_object; }

	private:
		AudioObjectID m_object;
	};

	// Waits up to test::g_waitTimeout for done().
	bool waitUntil(const std::function<bool()>& done)
	{
		const auto deadline = std::chrono::steady_clock::now() + gnubase::test::g_waitTimeout;
		while (!done() && std::chrono::steady_clock::now() < deadline)
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		return done();
	}
}

// Hidden: changes the system's default output device and sets it back ("[hardware]"). Needs a second output device
// that can be the default.
TEST_CASE("a CoreAudio device opened with an empty id asks for a reset when the default output changes", "[.hardware]")
{
	const std::unique_ptr<Backend> backend = makeCoreAudioBackend();
	const DefaultOutputKept kept;
	const AudioObjectID before = kept.object();
	REQUIRE(before != kAudioObjectUnknown);
	AudioObjectID other = kAudioObjectUnknown;
	for (const DeviceInfo& listed : backend->devices())
		if (const AudioObjectID object = objectOf(listed.id);
			!listed.outputs.empty() && object != before && object != kAudioObjectUnknown && canBeDefaultOutput(object))
			other = object;
	if (other == kAudioObjectUnknown)
		SKIP("there is no other output device that can be the default");

	std::atomic<int> resets{0};
	const std::unique_ptr<Device> followed = backend->open(config(""));
	followed->onReset([&resets] { resets.fetch_add(1); });
	std::atomic<int> fixedResets{0};
	const std::unique_ptr<Device> fixed = backend->open(config(followed->info().id));
	fixed->onReset([&fixedResets] { fixedResets.fetch_add(1); });

	REQUIRE(setDefaultOutput(other));
	CHECK(waitUntil([&resets] { return resets.load() > 0; }));
	REQUIRE(setDefaultOutput(before));
	CHECK(waitUntil([before] { return defaultOutput() == before; }));
	CHECK(resets.load() == 1);      // asked once, even though the default changed back
	CHECK(fixedResets.load() == 0); // a device opened by its id stays
}

// Hidden: opens every device at every listed rate ("[hardware]"). GNUbase's own rate change must not make the device
// ask for a reset, and its channels are those it has at the rate it opened at, as the listing then shows them.
TEST_CASE("a CoreAudio device opened at another rate keeps still and has that rate's channels", "[.hardware]")
{
	const std::unique_ptr<Backend> backend = makeCoreAudioBackend();
	for (const DeviceInfo& listed : backend->devices())
		for (const double rate : listed.sampleRates)
		{
			INFO("device " << listed.id << " at " << rate << " Hz");
			std::atomic<int> resets{0};
			const std::unique_ptr<Device> device = backend->open(config(listed.id, rate));
			device->onReset([&resets] { resets.fetch_add(1); });
			std::this_thread::sleep_for(std::chrono::milliseconds(300));
			CHECK(resets.load() == 0);
			const std::vector<DeviceInfo> now = backend->devices();
			const auto found = std::find_if(
				now.begin(), now.end(), [&listed](const DeviceInfo& info) { return info.id == listed.id; });
			REQUIRE(found != now.end());
			CHECK(device->format().inputChannels == static_cast<int>(found->inputs.size()));
			CHECK(device->format().outputChannels == static_cast<int>(found->outputs.size()));
			CHECK(device->info().inputs == found->inputs);
			CHECK(device->info().outputs == found->outputs);
		}
}
#endif

#ifdef __linux__
namespace
{
	bool required(const char* variable)
	{
		const char* value = std::getenv(variable);
		return value != nullptr && std::string(value) == "1";
	}

	// The PipeWire backend, or nothing if no PipeWire daemon runs here. GNUBASE_REQUIRE_PIPEWIRE=1 says one must, with
	// a sink: CI starts one with a null sink and a null source (tools/start-pipewire.sh).
	std::unique_ptr<Backend> pipeWireOrSkip()
	{
		std::unique_ptr<Backend> backend = makePipeWireBackend();
		try
		{
			if (backend->devices().empty() && required("GNUBASE_REQUIRE_PIPEWIRE"))
				FAIL("the PipeWire daemon has no sink");
		}
		catch (const DeviceError& error)
		{
			if (required("GNUBASE_REQUIRE_PIPEWIRE"))
				FAIL(error.what());
			return nullptr;
		}
		return backend;
	}

	// Runs one of PipeWire's command line tools (pw-cli, pw-metadata). True if it succeeds.
	bool pw(const std::string& tool, const std::vector<std::string>& arguments)
	{
		gnubase::platform::ChildProcess process =
			gnubase::platform::ChildProcess::start("/usr/bin/" + tool, arguments, "/dev/null");
		return process.wait(std::chrono::seconds(10)) == 0;
	}

	// True once done() holds, false if it doesn't within test::g_waitTimeout.
	bool eventually(const std::function<bool()>& done)
	{
		const auto deadline = std::chrono::steady_clock::now() + gnubase::test::g_waitTimeout;
		while (!done() && std::chrono::steady_clock::now() < deadline)
			std::this_thread::sleep_for(std::chrono::milliseconds(50));
		return done();
	}

	// Removes a node when it goes out of scope, also when a check fails.
	struct NodeRemover
	{
		~NodeRemover() { pw("pw-cli", {"destroy", name}); } // fails if it was removed already

		std::string name;
	};

	// One of the graph's settings (clock.force-rate, clock.force-quantum), empty if it has none of that name.
	std::string graphSetting(const std::string& key)
	{
		// NOLINTNEXTLINE(bugprone-command-processor): the tests' own keys, and ChildProcess can't capture output
		FILE* pipe = popen(("pw-metadata -n settings 0 " + key + " 2>/dev/null").c_str(), "r");
		if (pipe == nullptr)
			return {};
		std::string output;
		std::array<char, 256> chunk{};
		while (fgets(chunk.data(), static_cast<int>(chunk.size()), pipe) != nullptr)
			output += chunk.data();
		pclose(pipe);
		// update: id:0 key:'clock.force-quantum' value:'256' type:''
		const std::string prefix = "key:'" + key + "' value:'";
		const size_t at = output.find(prefix);
		if (at == std::string::npos)
			return {};
		const size_t start = at + prefix.size();
		return output.substr(start, output.find('\'', start) - start);
	}

	// The graph's forced quantum (clock.force-quantum), 0 if none is forced.
	uint32_t forcedQuantum()
	{
		return static_cast<uint32_t>(std::strtoul(graphSetting("clock.force-quantum").c_str(), nullptr, 10));
	}

	// Forces a setting of the graph (clock.force-rate, clock.force-quantum) as another client would, and gives it the
	// value it had back when it goes out of scope, also when a check fails, or removes it if it had none.
	class ForcedSetting
	{
	public:
		ForcedSetting(std::string key, const std::string& value)
			: m_key(std::move(key)), m_previous(graphSetting(m_key))
		{
			REQUIRE(pw("pw-metadata", {"-n", "settings", "0", m_key, value}));
		}
		ForcedSetting(std::string key, uint32_t value) : ForcedSetting(std::move(key), std::to_string(value)) {}
		~ForcedSetting()
		{
			if (m_previous.empty())
				pw("pw-metadata", {"-n", "settings", "-d", "0", m_key});
			else
				pw("pw-metadata", {"-n", "settings", "0", m_key, m_previous});
		}
		ForcedSetting(const ForcedSetting&) = delete;
		ForcedSetting& operator=(const ForcedSetting&) = delete;

	private:
		std::string m_key;
		std::string m_previous;
	};

	// Forcing the graph's settings changes how everything in it plays, a desktop session's daemon too, and a test that
	// is killed leaves them forced. So the tests that do run only against the private daemon that
	// tools/start-pipewire.sh starts, which GNUBASE_REQUIRE_PIPEWIRE=1 says runs, and skip otherwise (#423). There they
	// first clear what a killed test may have left forced or widened, which ForcedSetting would otherwise give back
	// (#540): the rates allowed go back to that daemon's, PipeWire's default of its default rate.
	void skipUnlessPrivateDaemon()
	{
		if (!required("GNUBASE_REQUIRE_PIPEWIRE"))
			SKIP("forces the graph's settings, which only the private daemon of tools/start-pipewire.sh may have "
				 "changed (GNUBASE_REQUIRE_PIPEWIRE=1)");
		for (const char* key : {"clock.force-rate", "clock.force-quantum"})
			pw("pw-metadata", {"-n", "settings", "0", key, "0"});
		pw("pw-metadata", {"-n", "settings", "0", "clock.allowed-rates", "[ " + graphSetting("clock.rate") + " ]"});
	}

	// ctest keeps the [pipewire] tests apart with a RESOURCE_LOCK and runs the [jack] ones alone, but only within one
	// run: several runs at once, as tools/ci-local.sh starts them, still meet on one daemon. So each such test case
	// holds an flock on a file for its daemon: PipeWire's in its runtime directory, jackd's in /tmp (#540).
	class DaemonLock final : public Catch::EventListenerBase
	{
	public:
		using Catch::EventListenerBase::EventListenerBase;

		void testCaseStarting(const Catch::TestCaseInfo& info) override
		{
			const char* runtime = std::getenv("XDG_RUNTIME_DIR");
			for (const Catch::Tag& tag : info.tags)
			{
				std::string path;
				if (tag.original == Catch::StringRef("pipewire"))
					path = std::string(runtime != nullptr ? runtime : "/tmp") + "/gnubase-pipewire-tests.lock";
				else if (tag.original == Catch::StringRef("jack"))
					path = "/tmp/gnubase-jack-tests.lock";
				if (path.empty())
					continue;
				m_lock = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0666);
				if (m_lock >= 0)
					flock(m_lock, LOCK_EX); // released when the file closes, also when the run is killed
				return;
			}
		}

		void testCaseEnded(const Catch::TestCaseStats& /*stats*/) override
		{
			if (m_lock >= 0)
				::close(m_lock);
			m_lock = -1;
		}

	private:
		int m_lock = -1;
	};

	// The tests that change the graph need PipeWire's command line tools, which come with the daemon.
	bool havePipeWireTools()
	{
		if (std::filesystem::exists("/usr/bin/pw-cli") && std::filesystem::exists("/usr/bin/pw-metadata"))
			return true;
		WARN("no pw-cli and pw-metadata to change the graph with");
		return false;
	}

	// A device whose reset handler has the test thread open it again with the same config, as the engine does
	// (audio.reset): poll() does that. It counts the resets.
	class Reopening
	{
	public:
		Reopening(std::unique_ptr<Backend> backend, DeviceConfig config)
			: m_backend(std::move(backend)), m_config(std::move(config))
		{
			open();
		}
		~Reopening() { m_device->stop(); } // before the callback goes

		Reopening(const Reopening&) = delete;
		Reopening& operator=(const Reopening&) = delete;

		void poll()
		{
			if (!m_pending.exchange(false))
				return;
			m_device.reset();
			open();
		}

		int resets() const { return m_resets; }
		const Device& device() const { return *m_device; }
		size_t blocks() const { return m_callback->blocks(); }

	private:
		void open()
		{
			m_device = m_backend->open(m_config);
			m_device->onReset(
				[this]
				{
					++m_resets;
					m_pending = true;
				});
			m_callback = std::make_unique<ContractCallback>(m_device->format());
			m_device->start(*m_callback);
		}

		std::unique_ptr<Backend> m_backend;
		DeviceConfig m_config;
		std::unique_ptr<ContractCallback> m_callback; // before the device, which goes first
		std::unique_ptr<Device> m_device;
		std::atomic<int> m_resets{0};
		std::atomic<bool> m_pending{false};
	};

	// Polls the devices for the given time, as their engines would.
	void reopenFor(std::initializer_list<Reopening*> devices, std::chrono::milliseconds time)
	{
		const auto end = std::chrono::steady_clock::now() + time;
		while (std::chrono::steady_clock::now() < end)
		{
			for (Reopening* device : devices)
				device->poll();
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
	}

	// In the contract's test case, so that the contract never meets the sink that comes and goes when ctest runs
	// tests in parallel. A device asks for a reset when the sink gets other ports, e.g. for another channel count,
	// and opens again with those; then when the sink goes away.
	void checkUnplug(const std::unique_ptr<Backend>& backend)
	{
		if (!havePipeWireTools())
			return;
		const std::string sink = "gnubase-test-unplug";
		REQUIRE(pw("pw-cli",
			{"create-node", "adapter",
				"{ factory.name=support.null-audio-sink node.name=" + sink +
					" media.class=Audio/Sink audio.position=[ FL FR ] object.linger=true }"}));
		const NodeRemover remover{sink};
		const auto listed = [&backend, &sink]
		{
			const std::vector<DeviceInfo> devices = backend->devices();
			return std::any_of(
				devices.begin(), devices.end(), [&sink](const DeviceInfo& device) { return device.id == sink; });
		};
		REQUIRE(eventually(listed)); // with ports, which the session manager adds
		std::unique_ptr<Device> device = backend->open(config(sink));
		CHECK(device->format().outputChannels == 2);
		std::atomic<int> resets{0};
		device->onReset([&resets] { ++resets; });
		REQUIRE(pw("pw-cli",
			{"set-param", sink, "PortConfig",
				"{ direction: Input, mode: dsp, format: { mediaType: audio, mediaSubtype: raw, format: F32P, rate: "
				"48000, "
				"channels: 1, position: [ MONO ] } }"}));
		CHECK(eventually([&resets] { return resets > 0; }));
		device.reset();

		device = backend->open(config(sink));
		CHECK(device->info().outputs == std::vector<std::string>{"MONO"});
		resets = 0;
		device->onReset([&resets] { ++resets; });
		REQUIRE(pw("pw-cli", {"destroy", sink}));
		CHECK(eventually([&resets] { return resets > 0; }));
		device.reset();
		CHECK(!listed());
	}
}

CATCH_REGISTER_LISTENER(DaemonLock)

// The forcing tests rely on ForcedSetting giving back what it found, which it reads from pw-metadata's output (#540).
TEST_CASE("a forced setting of the PipeWire graph gets its previous value back", "[integration][pipewire]")
{
	skipUnlessPrivateDaemon();
	if (!havePipeWireTools())
		return;
	{
		const ForcedSetting outer("clock.force-quantum", 256);
		CHECK(forcedQuantum() == 256);
		{
			const ForcedSetting inner("clock.force-quantum", 512);
			CHECK(forcedQuantum() == 512);
		}
		CHECK(forcedQuantum() == 256);
	}
	CHECK(forcedQuantum() == 0);
}

TEST_CASE("the PipeWire backend keeps the device contract and asks for a reset when a sink's ports change or it goes "
		  "away",
	"[integration][pipewire]")
{
	const std::unique_ptr<Backend> backend = pipeWireOrSkip();
	if (!backend)
		SKIP("no PipeWire daemon runs here");
	checkDeviceContract(*backend);
	checkUnplug(backend);
}

// While another client forces the graph to another rate, a device would only play silence: it asks for a reset. Until
// the force is lifted the listing has the forced rate only, and opening at another one says why it can't; a device
// opened without a rate opens at the forced one. When the force is lifted, the device asks for a reset again.
TEST_CASE("a PipeWire device asks for a reset when another client forces the graph to another rate",
	"[integration][pipewire]")
{
	skipUnlessPrivateDaemon();
	std::unique_ptr<Backend> backend = pipeWireOrSkip();
	if (!backend)
		SKIP("no PipeWire daemon runs here");
	if (!havePipeWireTools())
		return;
	SECTION("the device")
	{
		std::unique_ptr<Device> device = backend->open(config("default"));
		const double rate = device->format().sampleRate;
		const uint32_t other = rate != 44100.0 ? 44100 : 48000;
		std::atomic<int> resets{0};
		device->onReset([&resets] { ++resets; });
		ContractCallback callback(device->format());
		device->start(callback);
		REQUIRE(callback.waitFor(8));
		{
			const ForcedSetting forced("clock.force-rate", other);
			CHECK(eventually([&resets] { return resets > 0; }));
			device.reset();
			CHECK(backend->devices().front().sampleRates == std::vector<double>{static_cast<double>(other)});
			CHECK_THROWS_WITH(backend->open(config("default", rate)), Catch::Matchers::ContainsSubstring("forces"));
			CHECK(backend->open(config("default"))->format().sampleRate == other);
		}
		CHECK(eventually(
			[&backend, rate]
			{
				try
				{
					return backend->open(config("default", rate))->format().sampleRate == rate;
				}
				catch (const DeviceError&)
				{
					return false;
				}
			}));
		CHECK(callback.violations() == 0);
	}
	SECTION("a force of the device's own rate, and lifting it, change nothing for it (#430)")
	{
		const std::unique_ptr<Device> device = backend->open(config("default"));
		std::atomic<int> resets{0};
		device->onReset([&resets] { ++resets; });
		ContractCallback callback(device->format());
		device->start(callback);
		REQUIRE(callback.waitFor(8));
		{
			const ForcedSetting forced("clock.force-rate", static_cast<uint32_t>(device->format().sampleRate));
			std::this_thread::sleep_for(std::chrono::milliseconds(300)); // the device has seen the force
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(300));
		CHECK(resets == 0);
		CHECK(callback.waitFor(8));
		CHECK(callback.violations() == 0);
		device->stop();
	}
	SECTION("the engine, with the device set as the studio setup sets it")
	{
		std::vector<std::unique_ptr<Backend>> backends;
		backends.push_back(std::move(backend));
		gnubase::engine::Engine engine(std::move(backends));
		Client client(engine);
		// Backend and device only, without a sample rate: the device opens at the graph's rate, the project's.
		run(client, "audio.setDevice", {{"backend", "pipewire"}, {"device", "default"}});
		run(client, "audio.start");
		const auto status = [&client] { return run(client, "audio.get"); };
		const Json before = status().at("device");
		REQUIRE(before.at("sampleRateMismatch") == false);
		const double rate = before.at("sampleRate").get<double>();
		const double other = rate != 44100.0 ? 44100.0 : 48000.0;
		const auto runsAt = [&status](double expected, bool mismatch)
		{
			const Json current = status();
			return current.at("running") == true && current.at("lost").is_null() &&
				current.at("device").at("sampleRate").get<double>() == expected &&
				current.at("device").at("sampleRateMismatch") == mismatch;
		};
		{
			// Like any device that doesn't run at the project's rate, it runs at the forced one meanwhile.
			const ForcedSetting forced("clock.force-rate", static_cast<uint32_t>(other));
			CHECK(eventually([&runsAt, other] { return runsAt(other, true); }));
		}
		CHECK(eventually([&runsAt, rate] { return runsAt(rate, false); }));
	}
}

// Two clients that hold the graph at their own rates, as two GNUbase instances at different rates do with
// node.force-rate, take the graph from each other whenever one opens again. Each device asks for a reset once at most;
// then one of them plays silence and says why, instead of both resetting every second, and plays again once the other
// one closes (#422).
TEST_CASE("PipeWire devices at different rates don't keep resetting each other", "[integration][pipewire]")
{
	skipUnlessPrivateDaemon(); // the graph changes rates
	const std::unique_ptr<Backend> probe = pipeWireOrSkip();
	if (!probe)
		SKIP("no PipeWire daemon runs here");
	if (!havePipeWireTools())
		return;
	const ForcedSetting allowed("clock.allowed-rates", "[ 44100 48000 ]");
	const double rate = probe->open(config("default"))->format().sampleRate;
	const double other = rate != 44100.0 ? 44100.0 : 48000.0;
	std::optional<Reopening> first(std::in_place, makePipeWireBackend(), config("default", rate));
	REQUIRE(eventually([&first] { return first->blocks() >= 8; }));
	std::optional<Reopening> second(std::in_place, makePipeWireBackend(), config("default", other));
	reopenFor({&*first, &*second}, std::chrono::seconds(5));
	INFO("resets: " << first->resets() << " and " << second->resets());
	CHECK(first->resets() <= 1);
	CHECK(second->resets() <= 1);
	CHECK(first->resets() + second->resets() >= 1);
	const bool firstPlays = first->device().silenceReason().empty();
	REQUIRE(firstPlays != second->device().silenceReason().empty());

	// Once the playing one closes, the graph runs at the silent one's rate again, and it plays.
	(firstPlays ? first : second).reset();
	const Reopening& silent = firstPlays ? *second : *first;
	const size_t blocks = silent.blocks();
	CHECK(eventually(
		[&silent, blocks] { return silent.device().silenceReason().empty() && silent.blocks() >= blocks + 8; }));
}

// The latency counts in quanta: when another client changes the graph's quantum while a device runs, the device
// reports a latency change, and the engine moves the record offset with it once, without restarting the device over
// and over (#386).
TEST_CASE(
	"a running PipeWire device reports a latency change when the graph's quantum changes", "[integration][pipewire]")
{
	skipUnlessPrivateDaemon();
	std::unique_ptr<Backend> backend = pipeWireOrSkip();
	if (!backend)
		SKIP("no PipeWire daemon runs here");
	if (!havePipeWireTools())
		return;
	SECTION("the device")
	{
		const std::unique_ptr<Device> device = backend->open(config("default"));
		std::atomic<int> changes{0};
		device->onLatencyChange([&changes] { ++changes; });
		ContractCallback callback(device->format());
		device->start(callback);
		REQUIRE(callback.waitFor(8));
		const DeviceLatency before = device->latency();
		const uint32_t quantum = device->format().blockSize != 256 ? 256 : 512;
		const ForcedSetting forced("clock.force-quantum", quantum);
		CHECK(eventually([&changes] { return changes > 0; }));
		CHECK(callback.waitFor(8));
		const DeviceLatency after = device->latency();
		INFO("latency at block size " << device->format().blockSize << ": " << before.input << " in, " << before.output
									  << " out; at quantum " << quantum << ": " << after.input << " in, "
									  << after.output << " out");
		CHECK(after.output != before.output);
		if (device->format().inputChannels > 0)
			CHECK(after.input != before.input);
		CHECK(callback.violations() == 0);
	}
	SECTION("the engine")
	{
		std::vector<std::unique_ptr<Backend>> backends;
		backends.push_back(std::move(backend));
		gnubase::engine::Engine engine(std::move(backends));
		Client client(engine);
		run(client, "audio.setDevice", {{"backend", "pipewire"}, {"device", "default"}, {"recordShift", 10}});
		run(client, "audio.start");
		const auto status = [&client] { return run(client, "audio.get").at("device"); };
		const auto settled = [&status]
		{
			const Json device = status();
			return device.at("recordOffset").get<int64_t>() ==
				device.at("inputLatency").get<int64_t>() + device.at("outputLatency").get<int64_t>() - 10;
		};
		REQUIRE(eventually(settled));
		const int64_t before = status().at("recordOffset").get<int64_t>();
		const uint32_t quantum = status().at("blockSize").get<uint32_t>() != 256 ? 256 : 512;
		const ForcedSetting forced("clock.force-quantum", quantum);
		CHECK(eventually(
			[&settled, &status, before] { return settled() && status().at("recordOffset").get<int64_t>() != before; }));

		// Settled: no more restarts, each of which would send audio.changed.
		while (client.poll())
		{
		}
		std::this_thread::sleep_for(std::chrono::seconds(1));
		int changes = 0;
		while (const std::optional<gnubase::engine::Message> message = client.poll())
		{
			const auto* event = std::get_if<gnubase::engine::Event>(&*message);
			changes += event != nullptr && event->name == "audio.changed" ? 1 : 0;
		}
		CHECK(changes == 0);
		CHECK(run(client, "audio.get").at("running") == true);
	}
}

// tools/start-pipewire.sh adds the loopback: a null sink of media class Audio/Duplex, a device of its own
// (<node>|<node>) whose capture ports are the monitor ports of its playback ports.
TEST_CASE("a project plays and records over a loopback in the PipeWire graph", "[integration][pipewire]")
{
	std::unique_ptr<Backend> backend = pipeWireOrSkip();
	if (!backend)
		SKIP("no PipeWire daemon runs here");
	const std::string id = "gnubase-test-loopback|gnubase-test-loopback";
	const std::vector<DeviceInfo> devices = backend->devices();
	if (std::none_of(devices.begin(), devices.end(), [&id](const DeviceInfo& device) { return device.id == id; }))
	{
		if (required("GNUBASE_REQUIRE_PIPEWIRE"))
			FAIL("the PipeWire daemon has no loopback node gnubase-test-loopback (tools/start-pipewire.sh)");
		SKIP("the PipeWire daemon has no loopback node gnubase-test-loopback (tools/start-pipewire.sh)");
	}
	Loopback loopback;
	loopback.device = {{"backend", "pipewire"}, {"device", id}};
	loopback.output = 1;
	loopback.input = 1;
	loopback.inGraph = true;
	std::vector<std::unique_ptr<Backend>> backends;
	backends.push_back(std::move(backend));
	checkRoundTrip(std::move(backends), loopback);
}

TEST_CASE("a PipeWire device counts each xrun its driver's clock adds up as a dropout", "[unit]")
{
	gnubase::audio::XrunCounter xruns;
	CHECK(!xruns.cycle(7, 500)); // the baseline: xruns from before the device ran
	CHECK(!xruns.cycle(7, 500));
	CHECK(xruns.cycle(7, 756));
	CHECK(!xruns.cycle(7, 756));
	CHECK(!xruns.cycle(9, 2000)); // another driver's clock
	CHECK(xruns.cycle(9, 2001));
	xruns.restart(); // stopped and started again
	CHECK(!xruns.cycle(9, 3000));
	CHECK(xruns.cycle(9, 3100));
}

TEST_CASE("the PipeWire backend lists sinks with sources and names their channels", "[integration][pipewire]")
{
	const std::unique_ptr<Backend> backend = pipeWireOrSkip();
	if (!backend)
		SKIP("no PipeWire daemon runs here");
	CHECK(backend->defaultDevice() == "default");
	const std::vector<DeviceInfo> devices = backend->devices();
	for (const DeviceInfo& device : devices)
	{
		INFO("device " << device.id);
		CHECK(!device.outputs.empty());
		CHECK(std::none_of(
			device.outputs.begin(), device.outputs.end(), [](const std::string& name) { return name.empty(); }));
		CHECK(!device.sampleRates.empty());
		CHECK(device.clockSources.empty());
		if (device.id.find('|') != std::string::npos)
			CHECK(!device.inputs.empty()); // the source's capture channels
		else if (device.id != "default")
			CHECK(device.inputs.empty()); // a sink alone
	}
	CHECK(std::any_of(devices.begin(), devices.end(), [](const DeviceInfo& device) { return device.id == "default"; }));
	CHECK_THROWS_AS(backend->open(config("no such sink|no such source")), DeviceError);
	CHECK_THROWS_AS(backend->open(config("", 0.0, 0, "no such clock")), DeviceError);
}
#endif

#ifdef __linux__
namespace
{
	// A JACK backend on this libjack, or nothing if no JACK server runs for it. With requireVariable set to 1, one
	// must: CI starts jackd with its dummy driver (tools/start-jack.sh) and PipeWire (tools/start-pipewire.sh).
	std::unique_ptr<Backend> jackOrSkip(const std::string& library, const char* requireVariable)
	{
		std::unique_ptr<Backend> backend = makeJackBackend(library);
		size_t count = 0;
		try
		{
			count = backend->devices().size(); // not inside REQUIRE, which would catch the error itself
		}
		catch (const DeviceError& error)
		{
			if (required(requireVariable))
				FAIL(error.what());
			return nullptr;
		}
		REQUIRE(count == 1);
		return backend;
	}

	// PipeWire's libjack, where Debian and Ubuntu (pipewire-jack) or Fedora install it; empty if it isn't there.
	std::string pipeWireJack()
	{
#ifdef __x86_64__
		const std::string debian = "/usr/lib/x86_64-linux-gnu/pipewire-0.3/jack/libjack.so.0";
#elif defined(__aarch64__)
		const std::string debian = "/usr/lib/aarch64-linux-gnu/pipewire-0.3/jack/libjack.so.0";
#else
		const std::string debian;
#endif
		for (const std::string& path : {debian, std::string("/usr/lib64/pipewire-0.3/jack/libjack.so.0")})
			if (!path.empty() && std::filesystem::exists(path))
				return path;
		return {};
	}

	// A JACK client with two capture and two playback ports. Physical, they are a sound card's, as its driver has them:
	// PipeWire marks only hardware ports physical, and in CI it has null sinks only. With a cable, each playback port
	// plays into the capture port of the same number, as a loopback cable would.
	class TestClient
	{
	public:
		// With a latency, its ports report that many frames each way, through a latency callback (setLatency).
		TestClient(
			const std::string& library, const char* name, bool physical, bool cable = false, uint32_t latency = 0)
			: m_latency(latency)
		{
			m_library = dlopen(library.c_str(), RTLD_NOW | RTLD_LOCAL);
			REQUIRE(m_library != nullptr);
			const auto open = function<decltype(&jack_client_open)>("jack_client_open");
			const auto add = function<decltype(&jack_port_register)>("jack_port_register");
			m_close = function<decltype(&jack_client_close)>("jack_client_close");
			m_bufferSize = function<decltype(&jack_get_buffer_size)>("jack_get_buffer_size");
			m_setBufferSize = function<decltype(&jack_set_buffer_size)>("jack_set_buffer_size");
			m_buffer = function<decltype(&jack_port_get_buffer)>("jack_port_get_buffer");
			m_cycleTimes = function<decltype(&jack_get_cycle_times)>("jack_get_cycle_times");
			m_time = function<decltype(&jack_get_time)>("jack_get_time");
			m_client = open(name, JackNoStartServer, nullptr);
			REQUIRE(m_client != nullptr);
			size_t i = 0;
			for (const char* port : {"capture_1", "capture_2", "playback_1", "playback_2"})
			{
				const unsigned long direction = port[0] == 'c' ? JackPortIsOutput : JackPortIsInput;
				m_ports.at(i) = add(m_client, port, JACK_DEFAULT_AUDIO_TYPE,
					direction | (physical ? JackPortIsPhysical : 0) | JackPortIsTerminal, 0);
				REQUIRE(m_ports.at(i) != nullptr);
				++i;
			}
			if (cable)
				REQUIRE(function<decltype(&jack_set_process_callback)>("jack_set_process_callback")(
							m_client, &TestClient::loop, this) == 0);
			if (latency != 0)
			{
				m_setLatencyRange = function<decltype(&jack_port_set_latency_range)>("jack_port_set_latency_range");
				m_recomputeLatencies =
					function<decltype(&jack_recompute_total_latencies)>("jack_recompute_total_latencies");
				REQUIRE(function<decltype(&jack_set_latency_callback)>("jack_set_latency_callback")(
							m_client, &TestClient::reportLatency, this) == 0);
			}
			REQUIRE(function<decltype(&jack_activate)>("jack_activate")(m_client) == 0);
		}

		~TestClient() { m_close(m_client); } // removes its ports; the library stays loaded, as the backend's

		TestClient(const TestClient&) = delete;
		TestClient& operator=(const TestClient&) = delete;

		// The server's buffer size, as this client sees it.
		uint32_t bufferSize() const { return m_bufferSize(m_client); }

		// Asks the server for a buffer size, as another application would. 0 if it takes it.
		int setBufferSize(uint32_t frames) const { return m_setBufferSize(m_client, frames); }

		// Changes the latency its ports report, as a sound card's driver does when its buffers change: the server
		// asks every client for its latencies again. Only for a client made with a latency.
		void setLatency(uint32_t frames)
		{
			m_latency = frames;
			REQUIRE(m_recomputeLatencies(m_client) == 0);
		}

		// The start of the server's current cycle on the host clock, or 0 if the server doesn't tell. A cycle is every
		// client's, so this works on another client's process thread too (jackd).
		gnubase::HostTime cycleStart() const
		{
			jack_nframes_t frames = 0;
			jack_time_t current = 0;
			jack_time_t next = 0;
			float period = 0.0f;
			if (m_cycleTimes(m_client, &frames, &current, &next, &period) != 0)
				return 0;
			const gnubase::HostTime now = gnubase::hostTime();
			return now - (static_cast<gnubase::HostTime>(m_time() - current) * 1000);
		}

	private:
		template <typename Function> Function function(const char* name)
		{
			const auto result = reinterpret_cast<Function>(dlsym(m_library, name));
			REQUIRE(result != nullptr);
			return result;
		}

		// The cable, on the server's process thread.
		static int loop(jack_nframes_t frames, void* data)
		{
			const auto& self = *static_cast<TestClient*>(data);
			for (size_t c = 0; c < 2; ++c)
				std::memcpy(self.m_buffer(self.m_ports[c], frames), self.m_buffer(self.m_ports[c + 2], frames),
					frames * sizeof(float));
			return 0;
		}

		static void reportLatency(jack_latency_callback_mode_t mode, void* data)
		{
			auto& self = *static_cast<TestClient*>(data);
			jack_latency_range_t range{self.m_latency, self.m_latency};
			for (size_t c = 0; c < 2; ++c) // the capture ports in capture mode, the playback ports in playback mode
				self.m_setLatencyRange(self.m_ports.at(mode == JackCaptureLatency ? c : c + 2), mode, &range);
		}

		void* m_library = nullptr;
		jack_client_t* m_client = nullptr;
		std::atomic<uint32_t> m_latency{0};
		std::array<jack_port_t*, 4> m_ports{}; // capture, then playback
		decltype(&jack_client_close) m_close = nullptr;
		decltype(&jack_get_buffer_size) m_bufferSize = nullptr;
		decltype(&jack_set_buffer_size) m_setBufferSize = nullptr;
		decltype(&jack_port_get_buffer) m_buffer = nullptr;
		decltype(&jack_get_cycle_times) m_cycleTimes = nullptr;
		decltype(&jack_get_time) m_time = nullptr;
		decltype(&jack_port_set_latency_range) m_setLatencyRange = nullptr;
		decltype(&jack_recompute_total_latencies) m_recomputeLatencies = nullptr;
	};

	// Counts the blocks, a cycle long, that start within 20 µs of the start of the server's cycle: the two clocks are
	// read at slightly different times, and a thread may be preempted between the two reads now and then.
	class CycleCallback : public AudioCallback
	{
	public:
		explicit CycleCallback(const TestClient& clock) : m_clock(clock) {}

		void process(const DeviceBlock& block) noexcept override
		{
			const gnubase::HostTime start = m_clock.cycleStart();
			if (start == 0)
				return;
			if (std::llabs(block.time - start) < 20000)
				m_close.fetch_add(1);
			m_blocks.fetch_add(1);
		}

		int blocks() const { return m_blocks.load(); }
		int close() const { return m_close.load(); }

	private:
		const TestClient& m_clock;
		std::atomic<int> m_blocks{0};
		std::atomic<int> m_close{0};
	};

	// Takes longer than a cycle once, a few blocks in, so that the server reports an xrun.
	class LateCallback : public AudioCallback
	{
	public:
		explicit LateCallback(double seconds) : m_late(static_cast<gnubase::HostTime>(seconds * 1e9)) {}

		void process(const DeviceBlock& /*block*/) noexcept override
		{
			if (m_blocks.fetch_add(1) != 4)
				return;
			m_lateStarted = true;
			const gnubase::HostTime until = gnubase::hostTime() + m_late;
			while (gnubase::hostTime() < until)
			{
			}
			m_lateFinished = true;
		}

		int blocks() const { return m_blocks.load(); }
		bool lateStarted() const { return m_lateStarted; }
		bool lateFinished() const { return m_lateFinished; }

	private:
		gnubase::HostTime m_late;
		std::atomic<int> m_blocks{0};
		std::atomic<bool> m_lateStarted{false};
		std::atomic<bool> m_lateFinished{false};
	};

	// Waits up to test::g_waitTimeout for done().
	bool waitUntil(const std::function<bool()>& done)
	{
		const auto deadline = std::chrono::steady_clock::now() + gnubase::test::g_waitTimeout;
		while (!done() && std::chrono::steady_clock::now() < deadline)
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		return done();
	}

	// A running device leaves itself alone, but asks for a reset when another client changes the server's buffer size,
	// and keeps its blocks within its block size meanwhile. PipeWire's JACK layer takes buffer size requests as a hint
	// (clock.force-quantum) that it may not follow, so there only the first part is checked.
	void checkJackResets(Backend& backend, bool bufferSizeChanges)
	{
		const std::unique_ptr<Device> device = backend.open(config("default"));
		std::atomic<int> resets{0};
		device->onReset([&resets] { ++resets; });
		ContractCallback callback(device->format());
		device->start(callback);
		REQUIRE(callback.waitFor(8));
		std::this_thread::sleep_for(std::chrono::milliseconds(300));
		CHECK(resets == 0);
		if (bufferSizeChanges)
		{
			const std::vector<uint32_t> sizes = device->info().blockSizes;
			const uint32_t other = sizes.back() != device->format().blockSize ? sizes.back() : sizes.front();
			{
				const std::unique_ptr<Device> changer = backend.open(config("default", 0.0, other));
				CHECK(changer->format().blockSize == other);
				CHECK(waitUntil([&resets] { return resets > 0; }));
				CHECK(callback.waitFor(4));
			}
			CHECK(callback.violations() == 0);
		}
		device->stop(); // before the callback goes
	}

	// A device opened at a block size other than the server's asks the server for it and doesn't reset itself once the
	// server follows, which PipeWire's JACK layer does a few cycles late, not even when the graph changes afterwards:
	// the latency, which may follow the buffer size, is the device's new baseline then. Under PipeWire, where the
	// request forces the graph's quantum, closing leaves none forced (#389).
	void checkJackOwnBufferSize(Backend& backend, const std::string& library, bool pipeWire)
	{
		auto other = std::make_unique<TestClient>(library, "gnubase-test-client", false);
		const uint32_t own = other->bufferSize() != 512 ? 512 : 1024;
		{
			const std::unique_ptr<Device> device = backend.open(config("default", 0.0, own));
			std::atomic<int> resets{0};
			device->onReset([&resets] { ++resets; });
			ContractCallback callback(device->format());
			device->start(callback);
			REQUIRE(callback.waitFor(8));
			REQUIRE(waitUntil([&other, own] { return other->bufferSize() == own; }));
			if (pipeWire)
				CHECK(forcedQuantum() == own);
			std::this_thread::sleep_for(std::chrono::milliseconds(100)); // the device's watcher sees the new size
			other.reset(); // removes the client's ports: the graph changes
			std::this_thread::sleep_for(std::chrono::milliseconds(300));
			CHECK(resets == 0);
			CHECK(callback.violations() == 0);
			device->stop();
		}
		if (pipeWire)
			CHECK(waitUntil([] { return forcedQuantum() == 0; }));
	}

	// Under jackd on a loaded machine, the physical ports' latency may follow the device's own buffer size request
	// late: such a change is the device's new baseline, not a reset, which would give jackd its old size back and ask
	// again. A change after that resets it (#1991). The sound card's latency is the largest, so the device's.
	void checkJackLateLatency(Backend& backend, const std::string& library)
	{
		constexpr uint32_t latency = 20000;
		TestClient card(library, "gnubase-test-hardware", true, false, latency);
		{
			// jackd asks the card for its latency once a client activates.
			const std::unique_ptr<Device> device = backend.open(config("default"));
			ContractCallback callback(device->format());
			device->start(callback);
			REQUIRE(waitUntil([&device] { return device->latency().output == latency; }));
			device->stop();
		}
		const uint32_t found = card.bufferSize();
		const uint32_t own = found != 512 ? 512 : 1024;
		{
			const std::unique_ptr<Device> device = backend.open(config("default", 0.0, own));
			std::atomic<int> resets{0};
			device->onReset([&resets] { ++resets; });
			ContractCallback callback(device->format());
			device->start(callback);
			REQUIRE(callback.waitFor(8));
			REQUIRE(waitUntil([&card, own] { return card.bufferSize() == own; }));
			std::this_thread::sleep_for(std::chrono::milliseconds(200)); // the device's watcher sees its size
			REQUIRE(device->latency().output == latency);                // the card's, which hasn't followed yet
			card.setLatency(latency + own);
			std::this_thread::sleep_for(std::chrono::milliseconds(300));
			CHECK(resets == 0);
			CHECK(device->latency().output == latency + own);
			card.setLatency(latency + (2 * own)); // not the device's doing
			CHECK(waitUntil([&resets] { return resets > 0; }));
			device->stop();
		}
		CHECK(waitUntil([&card, found] { return card.bufferSize() == found; }));
	}

	// Closing gives the server its buffer size back only while it still runs at the size the device asked for: a size
	// another client set meanwhile stays (#371).
	void checkJackOtherClientsBufferSize(Backend& backend, const std::string& library)
	{
		const TestClient other(library, "gnubase-test-client", false);
		const uint32_t found = other.bufferSize();
		const uint32_t own = found != 512 ? 512 : 1024;
		const uint32_t theirs = found != 128 ? 128 : 64;
		{
			const std::unique_ptr<Device> device = backend.open(config("default", 0.0, own));
			REQUIRE(waitUntil([&other, own] { return other.bufferSize() == own; }));
			REQUIRE(other.setBufferSize(theirs) == 0);
			REQUIRE(waitUntil([&other, theirs] { return other.bufferSize() == theirs; }));
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
		CHECK(other.bufferSize() == theirs);
		CHECK(other.setBufferSize(found) == 0);
	}

	// Two clients that ask for different buffer sizes, as two GNUbase instances can, no longer reset each other through
	// the reopen: the device that another client's size reset opens again without asking for its own (#433).
	void checkJackTwoBlockSizes(const std::string& library)
	{
		const TestClient other(library, "gnubase-test-client", false);
		const uint32_t found = other.bufferSize();
		const uint32_t firstSize = found != 512 ? 512 : 1024;
		const uint32_t secondSize = found != 128 ? 128 : 64;
		{
			Reopening first(makeJackBackend(library), config("default", 0.0, firstSize));
			REQUIRE(waitUntil(
				[&first, &other, firstSize]
				{
					first.poll();
					return other.bufferSize() == firstSize;
				}));
			// jackd's latencies may follow a device's own request late, which doesn't reset it (#1991).
			Reopening second(makeJackBackend(library), config("default", 0.0, secondSize));
			reopenFor({&first, &second}, std::chrono::seconds(1));
			INFO("resets: " << first.resets() << " and " << second.resets());
			CHECK(first.resets() <= 1);
			CHECK(second.resets() <= 1);
			CHECK(other.bufferSize() == secondSize);
			CHECK(first.device().format().blockSize == firstSize); // in blocks of at most that size
		}
		CHECK(other.setBufferSize(found) == 0);
	}

	// A reset the device finds before it has a handler, as between the engine opening it and reading its info and
	// latency, comes once the handler is set (#371).
	void checkJackResetBeforeHandler(Backend& backend, std::unique_ptr<TestClient> hardware)
	{
		const std::unique_ptr<Device> device = backend.open(config("default"));
		ContractCallback callback(device->format());
		device->start(callback);
		REQUIRE(callback.waitFor(4));
		hardware.reset();
		std::this_thread::sleep_for(std::chrono::milliseconds(300)); // the device's watcher finds the ports gone
		std::atomic<int> resets{0};
		device->onReset([&resets] { ++resets; });
		CHECK(waitUntil([&resets] { return resets > 0; }));
		device->stop();
	}

	// The device asks for a reset when the server's sample rate changes, and plays silence rather than calling the
	// engine at the wrong rate (#389). jackd can't change its rate while it runs; PipeWire can (clock.force-rate).
	void checkJackRateChange(Backend& backend)
	{
		const double rate = backend.devices().front().sampleRates.front();
		{
			const std::unique_ptr<Device> device = backend.open(config("default"));
			std::atomic<int> resets{0};
			device->onReset([&resets] { ++resets; });
			ContractCallback callback(device->format());
			device->start(callback);
			REQUIRE(callback.waitFor(4));
			const ForcedSetting forced("clock.force-rate", rate != 44100.0 ? 44100 : 48000);
			CHECK(waitUntil([&resets] { return resets > 0; }));
			// The reset may come for the buffer size before the server runs at the new rate; the engine is called
			// at the right rate until then, so the baseline is taken once the server has the new rate.
			CHECK(waitUntil([&backend, rate] { return backend.devices().front().sampleRates.front() != rate; }));
			std::this_thread::sleep_for(std::chrono::milliseconds(50)); // a cycle at the old rate may be under way
			const size_t blocks = callback.blocks();
			std::this_thread::sleep_for(std::chrono::milliseconds(200));
			CHECK(callback.blocks() <= blocks + 1); // one may have been under way
			device->stop();
		}
		CHECK(waitUntil([&backend, rate] { return backend.devices().front().sampleRates.front() == rate; }));
	}

	// Blocks are stamped with the start of the server's cycle as its filtered clock has it, not with the time the
	// process callback happens to run at (#402).
	void checkJackCycleTimes(Backend& backend, const std::string& library)
	{
		const TestClient clock(library, "gnubase-test-clock", false);
		const std::unique_ptr<Device> device = backend.open(config("default")); // a block per cycle
		CycleCallback callback(clock);
		device->start(callback);
		CHECK(waitUntil([&callback] { return callback.blocks() >= 50; }));
		device->stop();
		CHECK(callback.close() >= callback.blocks() * 9 / 10); // the callback runs tens of µs late
	}

	// The server reports a cycle the device took too long for as an xrun, which the device counts as an overload.
	void checkJackXruns(Backend& backend)
	{
		const std::unique_ptr<Device> device = backend.open(config("default"));
		const double cycle = device->format().blockSize / device->format().sampleRate;
		LateCallback callback(cycle * 2); // much longer, and jackd drops the client
		device->start(callback);
		CHECK(waitUntil([&device] { return device->overloads() > 0; }));
		device->stop(); // before the callback goes out of scope
	}

	// Stopping while the callback is late returns after that block: jackd2 cancels the process thread on deactivation,
	// which must not unwind through the callback.
	void checkJackStopWhileLate(Backend& backend)
	{
		const std::unique_ptr<Device> device = backend.open(config("default"));
		const double cycle = device->format().blockSize / device->format().sampleRate;
		LateCallback callback(cycle * 2);
		device->start(callback);
		for (int i = 0; i < 2000 && !callback.lateStarted(); ++i)
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		REQUIRE(callback.lateStarted());
		device->stop();
		CHECK(callback.lateFinished());
		const int blocks = callback.blocks();
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
		CHECK(callback.blocks() == blocks);
	}

	// A device that uses the fake hardware's ports asks for a reset when it is unplugged.
	void checkJackUnplug(Backend& backend, std::unique_ptr<TestClient> hardware)
	{
		const std::unique_ptr<Device> device = backend.open(config("default"));
		const std::vector<std::string> outputs = device->info().outputs;
		CHECK(std::find(outputs.begin(), outputs.end(), "gnubase-test-hardware:playback_2") != outputs.end());
		std::atomic<int> resets{0};
		device->onReset([&resets] { ++resets; });
		ContractCallback callback(device->format());
		device->start(callback);
		REQUIRE(callback.waitFor(4));
		hardware.reset();
		CHECK(waitUntil([&resets] { return resets > 0; }));
		device->stop();
	}

	// Plays a project over a sound card whose outputs are cabled to its inputs: a client with physical ports, which the
	// device connects to as to any sound card. The cable is inside the server's graph.
	void checkJackRoundTrip(std::unique_ptr<Backend> backend, const std::string& library)
	{
		const TestClient card(library, "gnubase-test-cable", true, true);
		const DeviceInfo device = backend->devices().front();
		const auto index = [](const std::vector<std::string>& names, const char* name)
		{
			const auto found = std::find(names.begin(), names.end(), name);
			REQUIRE(found != names.end());
			return static_cast<int>(found - names.begin());
		};
		Loopback loopback;
		loopback.device = {{"backend", "jack"}, {"device", "default"}};
		loopback.output = index(device.outputs, "gnubase-test-cable:playback_2");
		loopback.input = index(device.inputs, "gnubase-test-cable:capture_2");
		loopback.inGraph = true;
		std::vector<std::unique_ptr<Backend>> backends;
		backends.push_back(std::move(backend));
		checkRoundTrip(std::move(backends), loopback);
	}
}

// The tests that add and remove physical ports run in the contract's test case, so that the contract never meets
// ports that come and go when ctest runs tests in parallel.
TEST_CASE(
	"the JACK backend keeps the device contract and plays a project over a loopback with jackd", "[integration][jack]")
{
	std::unique_ptr<Backend> backend = jackOrSkip("libjack.so.0", "GNUBASE_REQUIRE_JACK");
	if (!backend)
		SKIP("no JACK server runs here");
	checkDeviceContract(*backend);
	checkJackResets(*backend, true);
	checkJackOwnBufferSize(*backend, "libjack.so.0", false);
	checkJackLateLatency(*backend, "libjack.so.0");
	checkJackOtherClientsBufferSize(*backend, "libjack.so.0");
	checkJackTwoBlockSizes("libjack.so.0");
	checkJackXruns(*backend);
	checkJackStopWhileLate(*backend);
	checkJackCycleTimes(*backend, "libjack.so.0");
	checkJackUnplug(*backend, std::make_unique<TestClient>("libjack.so.0", "gnubase-test-hardware", true));
	checkJackResetBeforeHandler(*backend, std::make_unique<TestClient>("libjack.so.0", "gnubase-test-hardware", true));
	checkJackRoundTrip(std::move(backend), "libjack.so.0");
}

TEST_CASE("the JACK backend keeps the device contract and plays a project over a loopback with PipeWire's JACK layer",
	"[integration][pipewire]")
{
	// GNUbase's clients ask for buffer sizes the way jack_bufsize does, through the graph's clock.force-quantum, which
	// outlasts the client (#389); by default each client forces its own node's quantum, which goes with it. That, and
	// the rate the test forces, are for the private daemon only.
	skipUnlessPrivateDaemon();
	struct GlobalBufferSize
	{
		GlobalBufferSize() { setenv("PIPEWIRE_PROPS", "{ jack.global-buffer-size = true }", 1); }
		~GlobalBufferSize() { unsetenv("PIPEWIRE_PROPS"); }
		GlobalBufferSize(const GlobalBufferSize&) = delete;
		GlobalBufferSize& operator=(const GlobalBufferSize&) = delete;
	} const globalBufferSize;
	const std::string library = pipeWireJack();
	if (library.empty())
		FAIL("PipeWire's libjack isn't installed (pipewire-jack)");
	std::unique_ptr<Backend> backend = jackOrSkip(library, "GNUBASE_REQUIRE_PIPEWIRE");
	if (!backend)
		SKIP("no PipeWire daemon with its JACK layer runs here");
	auto hardware = std::make_unique<TestClient>(library, "gnubase-test-hardware", true);
	REQUIRE(waitUntil([&hardware] { return hardware->bufferSize() != 0; })); // 0 until its first cycle
	const uint32_t found = hardware->bufferSize();
	checkDeviceContract(*backend);
	// The contract opens the device at every block size. The graph may still run at the last one for a cycle or two
	// after the device cleared its request, which would reset the next device as another client's size would.
	REQUIRE(waitUntil([&hardware, found] { return hardware->bufferSize() == found; }));
	checkJackResets(*backend, false);
	checkJackOwnBufferSize(*backend, library, true);
	checkJackRateChange(*backend);
	checkJackUnplug(*backend, std::move(hardware));
	checkJackResetBeforeHandler(*backend, std::make_unique<TestClient>(library, "gnubase-test-hardware", true));
	checkJackRoundTrip(std::move(backend), library);
}

TEST_CASE(
	"the JACK backend lists the server's physical ports and refuses what the server doesn't do", "[integration][jack]")
{
	const std::unique_ptr<Backend> backend = jackOrSkip("libjack.so.0", "GNUBASE_REQUIRE_JACK");
	if (!backend)
		SKIP("no JACK server runs here");
	const DeviceInfo device = backend->devices().front();
	CHECK(device.id == "default");
	CHECK(!device.outputs.empty()); // e.g. system:playback_1
	CHECK(device.sampleRates.size() == 1);
	CHECK(device.clockSources.empty());
	const double rate = device.sampleRates.front();
	CHECK_THROWS_AS(backend->open(config("default", rate * 2)), DeviceError);
	CHECK_THROWS_AS(backend->open(config("default", rate, 16384)), DeviceError);
}

namespace
{
	// A client that notes the clients that come ("+name") and go ("-name") on the server, as a patchbay sees them.
	class ClientWatcher
	{
	public:
		explicit ClientWatcher(const std::string& library)
		{
			void* const handle = dlopen(library.c_str(), RTLD_NOW | RTLD_LOCAL); // stays loaded, as the backend's
			REQUIRE(handle != nullptr);
			const auto function = [handle](const char* name)
			{
				void* const found = dlsym(handle, name);
				REQUIRE(found != nullptr);
				return found;
			};
			m_close = reinterpret_cast<decltype(&jack_client_close)>(function("jack_client_close"));
			m_client = reinterpret_cast<decltype(&jack_client_open)>(function("jack_client_open"))(
				"gnubase-test-watcher", JackNoStartServer, nullptr);
			REQUIRE(m_client != nullptr);
			REQUIRE(reinterpret_cast<decltype(&jack_set_client_registration_callback)>(
						function("jack_set_client_registration_callback"))(m_client, &ClientWatcher::note, this) == 0);
			REQUIRE(reinterpret_cast<decltype(&jack_activate)>(function("jack_activate"))(m_client) == 0);
		}

		~ClientWatcher() { m_close(m_client); }

		ClientWatcher(const ClientWatcher&) = delete;
		ClientWatcher& operator=(const ClientWatcher&) = delete;

		std::vector<std::string> seen() const
		{
			const std::scoped_lock lock(m_mutex);
			return m_seen;
		}

	private:
		static void note(const char* name, int registered, void* data)
		{
			auto& self = *static_cast<ClientWatcher*>(data);
			const std::scoped_lock lock(self.m_mutex);
			self.m_seen.push_back((registered != 0 ? "+" : "-") + std::string(name));
		}

		jack_client_t* m_client = nullptr;
		decltype(&jack_client_close) m_close = nullptr;
		mutable std::mutex m_mutex;
		std::vector<std::string> m_seen;
	};
}

// jackd2's jack_client_close can wait forever when another client comes or goes while it closes, and the studio setup
// dialog lists the devices whenever it opens or applies: no listing opens and closes a client of its own, which froze
// the dialog and the command thread that way (Lister in jack.cpp).
TEST_CASE("the JACK backend lists jackd's devices through one client that stays open", "[integration][jack]")
{
	const std::unique_ptr<Backend> backend = jackOrSkip("libjack.so.0", "GNUBASE_REQUIRE_JACK");
	if (!backend)
		SKIP("no JACK server runs here");
	CHECK(backend->defaultDevice() == "default");
	ClientWatcher watcher("libjack.so.0");
	for (int i = 0; i < 10; ++i)
		CHECK(backend->devices().size() == 1);
	CHECK(makeJackBackend("libjack.so.0")->devices().size() == 1); // another backend's, as after an engine restart
	// The server tells the watcher about clients in the order they come and go: once it saw this one go, it saw them
	// all. Only a client that came and went in that time can be a listing's, not another program's that came or went.
	{
		const TestClient marker("libjack.so.0", "gnubase-test-marker", false);
	}
	REQUIRE(waitUntil(
		[&watcher]
		{
			const std::vector<std::string> seen = watcher.seen();
			return std::find(seen.begin(), seen.end(), "-gnubase-test-marker") != seen.end();
		}));
	const std::vector<std::string> seen = watcher.seen();
	std::vector<std::string> cameAndWent;
	for (const std::string& event : seen)
		if (event.front() == '-' && std::find(seen.begin(), seen.end(), "+" + event.substr(1)) != seen.end() &&
			event != "-gnubase-test-marker")
			cameAndWent.push_back(event.substr(1));
	CHECK(cameAndWent.empty());
}

// jackd2's jack_client_close can wait forever when another client comes or goes while it closes. The device keeps its
// client open across a reset and across a close and the next open, deactivated and without ports, and closes it only
// once its server is gone (DeviceClient in jack.cpp).
TEST_CASE("the JACK backend keeps the device client open across a reset and a close", "[integration][jack]")
{
	const std::unique_ptr<Backend> backend = jackOrSkip("libjack.so.0", "GNUBASE_REQUIRE_JACK");
	if (!backend)
		SKIP("no JACK server runs here");
	if (gnubase::JackLibrary::get("libjack.so.0").pipeWire)
		SKIP("PipeWire's libjack closes the device's clients");
	ClientWatcher watcher("libjack.so.0");
	// A close followed by an open.
	for (int i = 0; i < 2; ++i)
	{
		const std::unique_ptr<Device> device = backend->open(config("default"));
		ContractCallback callback(device->format());
		device->start(callback);
		REQUIRE(callback.waitFor(4));
		device->stop();
	}
	// A reset as the engine does it: the device asks for one, then it closes and opens again.
	const TestClient other("libjack.so.0", "gnubase-test-client", false);
	const uint32_t found = other.bufferSize();
	const uint32_t changed = found != 512 ? 512 : 1024;
	{
		std::unique_ptr<Device> device = backend->open(config("default"));
		std::atomic<bool> reset{false};
		device->onReset([&reset] { reset = true; });
		ContractCallback callback(device->format());
		device->start(callback);
		REQUIRE(callback.waitFor(4));
		REQUIRE(other.setBufferSize(changed) == 0);
		REQUIRE(waitUntil([&reset] { return reset.load(); }));
		device->stop();
		device = backend->open(config("default"));
		ContractCallback reopened(device->format());
		device->start(reopened);
		REQUIRE(reopened.waitFor(4));
		device->stop();
	}
	REQUIRE(other.setBufferSize(found) == 0);
	// The server tells the watcher about clients in the order they come and go: once it saw this one go, it saw them
	// all. Only a client that came and went in that time can be a device's, not another program's that came or went.
	{
		const TestClient marker("libjack.so.0", "gnubase-test-marker", false);
	}
	REQUIRE(waitUntil(
		[&watcher]
		{
			const std::vector<std::string> seen = watcher.seen();
			return std::find(seen.begin(), seen.end(), "-gnubase-test-marker") != seen.end();
		}));
	std::vector<std::string> wentAway;
	for (const std::string& event : watcher.seen())
	{
		if (event.empty() || event.front() != '-')
			continue;
		const std::string name = event.substr(1);
		const bool deviceClient = name == "gnubase" ||
			(name.rfind("gnubase-", 0) == 0 && name.size() > 8 && name[8] >= '0' && name[8] <= '9');
		if (deviceClient)
			wentAway.push_back(name);
	}
	CHECK(wentAway.empty());
}

TEST_CASE("the JACK backend reports a missing libjack as a device error", "[unit]")
{
	const std::unique_ptr<Backend> backend = makeJackBackend("libjack-that-isnt-there.so");
	CHECK(backend->name() == "jack");
	CHECK_THROWS_AS(backend->devices(), DeviceError);
	CHECK_THROWS_AS(backend->open(config("")), DeviceError);
}

// jackd2's cycle start is its filter's estimate, which after an early wake-up can lie a little ahead of the time a
// client reads it at: such a start stands, only one far off falls back to the time now (#434).
TEST_CASE("JACK cycle times convert to the host clock, also a start slightly ahead of now", "[unit]")
{
	using gnubase::JackLibrary;
	const gnubase::HostTime now = 5'000'000'000;
	const jack_time_t jackNow = 70'000'000;
	const float period = 1333.3f; // µs: 64 frames at 48 kHz
	const auto check = [](JackLibrary::Cycle cycle, gnubase::HostTime start, gnubase::HostTime length)
	{
		CHECK(cycle.start == start);
		CHECK(cycle.period == length);
	};
	check(JackLibrary::toHostClock(now, jackNow, jackNow - 500, period), now - 500'000, 1'333'300);
	check(JackLibrary::toHostClock(now, jackNow, jackNow, period), now, 1'333'300);
	check(JackLibrary::toHostClock(now, jackNow, jackNow + 100, period), now + 100'000, 1'333'300);
	check(JackLibrary::toHostClock(now, jackNow, jackNow + 1333, period), now + 1'333'000, 1'333'300);
	check(JackLibrary::toHostClock(now, jackNow, jackNow + 1400, period), now, 0);      // more than a period ahead
	check(JackLibrary::toHostClock(now, jackNow, jackNow - 1'000'001, period), now, 0); // more than a second ago
	check(JackLibrary::toHostClock(now, jackNow, jackNow - 500, 0.0f), now, 0);         // no period
}
#endif

TEST_CASE("the backends of this build come with the dummy backend last", "[unit]")
{
	const std::vector<std::unique_ptr<Backend>> backends = makeBackends();
	REQUIRE(!backends.empty());
	CHECK(backends.back()->name() == "dummy");
#ifdef __linux__
	CHECK(backends.front()->name() == "pipewire");
	CHECK(backends[1]->name() == "jack");
#endif
	std::set<std::string> names;
	for (const std::unique_ptr<Backend>& backend : backends)
		CHECK(names.insert(backend->name()).second);
}

TEST_CASE("the dummy device names its channels and keeps the format it was given", "[unit]")
{
	DeviceFormat format;
	format.sampleRate = 22050.0;
	format.blockSize = 100;
	format.inputChannels = 1;
	format.outputChannels = 3;
	const DummyDevice device(format, 0);
	const DeviceInfo info = device.info();
	CHECK(info.id == "dummy");
	CHECK(info.inputs == std::vector<std::string>{"Input 1"});
	CHECK(info.outputs == std::vector<std::string>{"Output 1", "Output 2", "Output 3"});
	CHECK(contains(info.sampleRates, 22050.0));
	CHECK(contains(info.blockSizes, 100U));
	CHECK(info.clockSources.empty());
	CHECK(!info.controlPanel);
	CHECK(device.workgroup() == nullptr); // only CoreAudio devices have one
}

TEST_CASE("a device passes its driver's reset requests on", "[unit]")
{
	DummyDevice device(DeviceFormat{}, 0);
	int resets = 0;
	device.onReset([&resets] { ++resets; });
	device.requestReset();
	CHECK(resets == 1);
	device.requestReset();
	CHECK(resets == 2);
}

// Drivers may ask before the engine has read the device it opened and set the handler, e.g. ASIO drivers right after
// they are initialized (#432): the request waits for the handler, which gets it once.
TEST_CASE("a device keeps a reset its driver asks for before there is a handler", "[unit]")
{
	DummyDevice device(DeviceFormat{}, 0);
	device.requestReset();
	device.requestReset(); // still one reset: the device opens again once
	int resets = 0;
	device.onReset([&resets] { ++resets; });
	CHECK(resets == 1);
	int later = 0;
	device.onReset([&later] { ++later; });
	CHECK(later == 0); // taken already
	device.requestReset();
	CHECK(later == 1);
	CHECK(resets == 1);
}

// Drivers ask for resets on threads of their own, e.g. WASAPI's endpoint notifications, also while the engine sets the
// handler (#316). Each handler owns memory that replacing it frees, so a race shows under the thread sanitizer.
TEST_CASE("a device takes a new reset handler while its driver asks for resets", "[unit]")
{
	DummyDevice device(DeviceFormat{}, 0);
	std::atomic<int> resets{0};
	std::atomic<bool> done{false};
	std::thread driver(
		[&device, &done]
		{
			while (!done.load())
				device.requestReset();
		});
	while (resets.load() < 1000)
	{
		auto counter = std::make_shared<std::atomic<int>*>(&resets);
		device.onReset([counter] { ++**counter; });
	}
	done = true;
	driver.join();
	CHECK(resets.load() >= 1000);
}

TEST_CASE("driver samples convert to float and back in every sample format", "[unit]")
{
	const std::array<float, 6> left{0.0f, 0.5f, -0.5f, 1.0f, -1.0f, 0.25f};
	const std::array<float, 6> right{-0.25f, 0.75f, 2.0f, -2.0f, 0.125f, 0.0f}; // out of range: clipped
	const std::array<const float*, 2> planar{left.data(), right.data()};
	constexpr uint32_t frames = 6;
	for (const SampleFormat format :
		{SampleFormat::Float32, SampleFormat::Int16, SampleFormat::Int24, SampleFormat::Int32})
	{
		INFO("format " << static_cast<int>(format));
		std::vector<uint8_t> interleaved(bytesPerSample(format) * 2 * left.size());
		fromFloat(planar.data(), 2, frames, format, interleaved.data());
		std::array<float, 6> backLeft{};
		std::array<float, 6> backRight{};
		const std::array<float*, 2> back{backLeft.data(), backRight.data()};
		toFloat(interleaved.data(), format, 2, frames, back.data());
		const bool integer = format != SampleFormat::Float32;
		for (size_t i = 0; i < left.size(); ++i)
		{
			// Integer formats end just below 1.0.
			const float expectedLeft = integer ? std::clamp(left[i], -1.0f, 0.99997f) : left[i];
			const float expectedRight = integer ? std::clamp(right[i], -1.0f, 0.99997f) : right[i];
			CHECK(std::abs(backLeft[i] - expectedLeft) < 0.0001f);
			CHECK(std::abs(backRight[i] - expectedRight) < 0.0001f);
		}
	}

	// Int24 is packed little-endian: 0.5 is 0x400000.
	const float half = 0.5f;
	const float* channel = &half;
	std::array<uint8_t, 3> packed{};
	fromFloat(&channel, 1, 1, SampleFormat::Int24, packed.data());
	CHECK(packed == std::array<uint8_t, 3>{0x00, 0x00, 0x40});
}

namespace
{
	// A mono input FIFO whose samples count the frames written, so drops and repeats show.
	struct FifoRun
	{
		FifoRun(uint32_t target, uint32_t slack) : fifo(1, 8192, target, slack) {}

		void write(uint32_t frames)
		{
			std::vector<float> samples(frames);
			for (float& sample : samples)
				sample = static_cast<float>(++written);
			const std::vector<const float*> channels{samples.data()};
			fifo.write(channels.data(), frames);
		}

		std::vector<float> read(uint32_t frames)
		{
			std::vector<float> samples(frames);
			const std::vector<float*> channels{samples.data()};
			fifo.read(channels.data(), frames);
			return samples;
		}

		InputFifo fifo;
		uint64_t written = 0;
	};
}

TEST_CASE("the input FIFO starts once its target is buffered and pads an underrun with silence", "[unit]")
{
	FifoRun run(256, 8192); // no drift correction
	run.write(200);
	CHECK(run.read(128) == std::vector<float>(128, 0.0f)); // not filled up yet
	run.write(100);
	const std::vector<float> first = run.read(128);
	CHECK(first.front() == 1.0f);
	CHECK(first.back() == 128.0f);
	CHECK(run.read(128).front() == 129.0f);
	const std::vector<float> last = run.read(128); // 44 frames left
	CHECK(last[43] == 300.0f);
	CHECK(last[44] == 0.0f);
	CHECK(run.fifo.underruns() == 1);
	CHECK(run.fifo.overruns() == 0);
	run.write(8193); // one more than fits
	CHECK(run.fifo.overruns() == 1);
}

TEST_CASE("the input FIFO follows a faster or slower input clock without running dry or over", "[unit]")
{
	for (const uint32_t extra : {481U, 479U}) // one block in ten: about 200 ppm of drift, more than real clocks have
	{
		INFO(extra << " frames in every tenth block");
		FifoRun run(960, 32);
		float previous = 0.0f;
		bool inOrder = true; // each frame follows the one before, or repeats it, or skips one
		for (int block = 0; block < 20000; ++block)
		{
			run.write(block % 10 == 0 ? extra : 480);
			for (const float sample : run.read(480))
			{
				const float step = sample - previous;
				inOrder = inOrder && (previous == 0.0f || step == 0.0f || step == 1.0f || step == 2.0f);
				previous = sample;
			}
		}
		CHECK(inOrder);
		CHECK(run.fifo.underruns() == 0);
		CHECK(run.fifo.overruns() == 0);
		run.write(480);
		CHECK(run.fifo.size() > 960 - 64); // before the next read: around the target
		CHECK(run.fifo.size() < 960 + 64);
		CHECK((extra > 480 ? run.fifo.drops() : run.fifo.repeats()) > 0);
	}
}
