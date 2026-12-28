// SPDX-License-Identifier: GPL-3.0-or-later
// Auditioning and scrubbing the audio tracks of a section (#470, docs/features/audition.md) or one media file (#730),
// and the commands audition.start, audition.scrub, audition.update and audition.stop.
#include "engine/audio/audition.h"

#include "engine/audio/audioengine.h"
#include "engine/audiofile/rexfile.h"
#include "engine/document/channelformat.h"
#include "engine/document/rendersnapshot.h"
#include "engine/engine.h"
#include "engine/media/audiocd.h"
#include "platform/cd/drive.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <utility>

namespace gnubase::engine
{
	namespace
	{
		constexpr auto g_startWait = std::chrono::seconds(2); // for the streams before auditioning starts
		// For the audio thread to finish the block it plays the state before a stop in.
		constexpr auto g_releaseWait = std::chrono::milliseconds(200);
		constexpr double g_minScrubSeconds = 0.01;
		constexpr double g_maxScrubSeconds = 0.1;
		constexpr double g_maxScrubMaterial = 4.0; // seconds of the track one scrub plays at most
		constexpr double g_shortestLoopSeconds = 0.01;
		constexpr double g_loopCueSeconds = 0.1;                    // the passes cued before a loop starts
		constexpr uint32_t g_loopsPerBlock = 4;                     // a loop is longer than a block divided by this
		constexpr size_t g_maxPasses = size_t{g_loopsPerBlock} + 1; // of a loop in one block, the cut ones too

		// How Playback cues what loops: as a cycle, whose start gets a voice ahead of each pass.
		TransportSettings loopSettings(time::Samples start, time::Samples end, bool loop)
		{
			TransportSettings settings;
			settings.left = start;
			settings.right = end;
			settings.cycle = loop;
			return settings;
		}

		void require(bool condition, const std::string& message)
		{
			if (!condition)
				throw CommandError(message);
		}
	}

	Audition::Audition() : m_states(std::make_unique<const State>())
	{
	}

	time::Samples Audition::shortestLoop(double sampleRate, uint32_t maxFrames)
	{
		return std::max(static_cast<time::Samples>(std::ceil(g_shortestLoopSeconds * sampleRate)),
			static_cast<time::Samples>((maxFrames / g_loopsPerBlock) + 1));
	}

	void Audition::publish(std::unique_ptr<State> state)
	{
		state->serial = ++m_serial;
		{
			const std::scoped_lock lock(m_mutex);
			m_cuePlaying = !state->players.empty();
			m_cueSerial = state->serial;
			m_cueStart = state->start;
			m_cueSettings = loopSettings(state->start, state->end, state->loop);
		}
		m_states.publish(std::move(state));
	}

	void Audition::play(const Subject& subject, const Playback::Track& source,
		std::map<ObjectId, std::string> mediaPaths, double sampleRate, time::Samples position, time::Samples end,
		int channels, uint32_t maxFrames, float level,
		std::optional<std::vector<std::pair<time::Samples, time::Samples>>> sections,
		const std::vector<Playback::Track>& together, bool loop, const std::map<ObjectId, Playback::Warp>& warps)
	{
		// Where the audition before plays on from until this one is out, if one plays.
		time::Samples playsOn = -1;
		{
			// The cue thread leaves the streams alone until this state is out: a cue it made for the last one would
			// move what this one cues (cue holds the lock while it cues).
			const std::scoped_lock lock(m_mutex);
			if (m_cuePlaying)
			{
				const auto [played, at] = m_played.load();
				playsOn = played == m_cueSerial ? at : m_cueStart;
			}
			m_cuePlaying = false;
		}
		m_subject = subject;
		m_scrubbing = false;
		m_looping = loop;
		m_readers.clear();
		auto state = std::make_unique<State>();
		state->channels = channels;
		state->start = position;
		state->end = end;
		state->loop = loop;
		state->maxFrames = maxFrames;
		state->level = level;
		state->sections = std::move(sections);
		state->buffer.assign(static_cast<size_t>(channels) * maxFrames, 0.0f);
		for (int c = 0; c < channels; ++c)
			state->audio.push_back(state->buffer.data() + (static_cast<size_t>(c) * maxFrames));
		std::vector<Playback::Track> tracks{source};
		tracks.insert(tracks.end(), together.begin(), together.end());
		for (const Playback::Track& track : tracks)
		{
			state->players.push_back(std::make_shared<TrackPlayer>(track.playlist, track.channel, m_playback));
			state->players.back()->prepareFor(sampleRate, maxFrames);
		}
		m_playback.setTracks(std::move(tracks), std::move(mediaPaths), sampleRate, warps);
		// Exactly at the position before the audio thread starts reading, as a transport start does. A loop's next
		// passes get their voices here too: a short one needs them before the cue thread may have opened any.
		Playback::Cue cue;
		cue.position = position;
		cue.window = maxFrames;
		if (loop)
			cue.window = std::max<time::Samples>(cue.window, std::llround(sampleRate * g_loopCueSeconds));
		cue.settings = loopSettings(position, end, loop);
		cue.playsOn = playsOn;
		m_playback.cue(cue);
		startCued();
		m_playback.waitUntilBuffered(g_startWait);
		publish(std::move(state));
	}

	void Audition::scrub(const Subject& subject, const Playback::Track& source,
		const std::map<ObjectId, std::string>& mediaPaths, double sampleRate, time::Samples position,
		std::optional<double> seconds, int channels)
	{
		const auto now = std::chrono::steady_clock::now();
		if (m_subject != subject || !m_scrubbing)
		{
			stop();
			m_subject = subject;
			m_scrubbing = true;
			m_looping = false;
			m_scrubFrom = position;
			m_scrubTo = position;
			m_scrubFrames = 0;
			m_lastScrub = now;
			return;
		}
		const double elapsed = std::chrono::duration<double>(now - m_lastScrub).count();
		const double duration = seconds.value_or(std::clamp(elapsed, g_minScrubSeconds, g_maxScrubSeconds));
		m_lastScrub = now;
		// On from where the audio thread got to in the last scrub, or where that one starts if it hasn't played it:
		// scrubs that come faster than they play, or late, leave nothing out. (It may play a few more frames of the
		// last one meanwhile, which this one then plays again.)
		time::Samples reached = m_scrubTo;
		if (m_scrubFrames > 0)
		{
			const auto [serial, played] = m_played.load();
			const double done = serial == m_scrubSerial
				? std::min(static_cast<double>(played), static_cast<double>(m_scrubFrames)) /
					static_cast<double>(m_scrubFrames)
				: 0.0;
			reached = m_scrubFrom + std::llround(static_cast<double>(m_scrubTo - m_scrubFrom) * done);
		}
		const auto most = static_cast<time::Samples>(g_maxScrubMaterial * sampleRate);
		const time::Samples from = std::clamp(reached, position - most, position + most);
		const auto frames = static_cast<size_t>(std::llround(duration * sampleRate));
		if (from == position || frames == 0 || channels <= 0)
			return; // standing still: what it played runs out
		// The track between both positions, then read through at the speed it takes from one to the other.
		const time::Samples low = std::min(from, position);
		const time::Samples length = std::max(from, position) - low + 1;
		if (mediaPaths != m_readerPaths)
		{
			m_readers.clear(); // a media file changed, as a freeze file does on undo
			m_readerPaths = mediaPaths;
		}
		const std::vector<float> material = read(*source.playlist, mediaPaths, sampleRate, low, length, channels);
		const auto width = static_cast<size_t>(channels);
		auto audio = std::make_shared<std::vector<float>>(frames * width);
		for (size_t k = 0; k < frames; ++k)
		{
			const double at = static_cast<double>(from - low) +
				(static_cast<double>(position - from) * static_cast<double>(k) / static_cast<double>(frames));
			const auto before = static_cast<size_t>(at);
			const size_t after = std::min(before + 1, static_cast<size_t>(length) - 1);
			const auto fraction = static_cast<float>(at - static_cast<double>(before));
			for (size_t c = 0; c < width; ++c)
			{
				const float a = material[(before * width) + c];
				const float b = material[(after * width) + c];
				(*audio)[(k * width) + c] = a + ((b - a) * fraction);
			}
		}
		auto state = std::make_unique<State>();
		state->channels = channels;
		state->scrub = std::move(audio);
		publish(std::move(state));
		m_scrubFrom = from;
		m_scrubTo = position;
		m_scrubFrames = frames;
		m_scrubSerial = m_serial;
	}

	void Audition::setLevel(float level)
	{
		// The state that plays, with the new level and the serial it has: the audio thread then goes on where it is
		// instead of starting over. Its buffer is its own: the one the audio thread writes is still being played from.
		const State& playing = m_states.latest();
		auto state = std::make_unique<State>();
		state->serial = playing.serial;
		state->channels = playing.channels;
		state->players = playing.players;
		state->start = playing.start;
		state->end = playing.end;
		state->loop = playing.loop;
		state->maxFrames = playing.maxFrames;
		state->level = level;
		state->sections = playing.sections;
		state->scrub = playing.scrub;
		state->buffer.assign(static_cast<size_t>(state->channels) * state->maxFrames, 0.0f);
		for (int c = 0; c < state->channels; ++c)
			state->audio.push_back(state->buffer.data() + (static_cast<size_t>(c) * state->maxFrames));
		m_states.publish(std::move(state));
	}

	bool Audition::ended() const
	{
		const uint64_t ended = m_ended.load(std::memory_order_relaxed);
		return ended != 0 && ended == m_serial && !m_scrubbing && m_subject != Subject();
	}

	void Audition::stop()
	{
		m_subject = Subject();
		m_scrubbing = false;
		m_looping = false;
		m_readers.clear();
		publish(std::make_unique<State>());
		// The audio thread may be in the middle of a block with the state before, which publishing then can't free,
		// and no state may come after this one for a long time: it lets go of it at the block's end, so the state
		// and its player are freed here, not kept until the next audition. Past the wait (an audio thread that
		// stalls), the next publish frees it.
		const auto deadline = std::chrono::steady_clock::now() + g_releaseWait;
		while (m_states.retired() > 0 && std::chrono::steady_clock::now() < deadline)
		{
			std::this_thread::sleep_for(std::chrono::microseconds(200));
			m_states.collect();
		}
		m_playback.setTracks({}, {}, 0.0); // closes the streams' files and frees their buffers
	}

	std::vector<float> Audition::read(const Playlist& playlist, const std::map<ObjectId, std::string>& mediaPaths,
		double sampleRate, time::Samples start, time::Samples frames, int channels)
	{
		const auto width = static_cast<size_t>(channels);
		std::vector<float> result(static_cast<size_t>(frames) * width, 0.0f);
		if (playlist.layers.empty())
			return result;
		// ponytail: the front layer only, each clip frame to the nearest; what plays behind during crossfades and
		// resampling as playback does it when scrubbing needs to sound better.
		for (const PlaylistEntry& entry : playlist.layers.front())
		{
			const time::Samples from = std::max(start, entry.start);
			const time::Samples to = std::min(start + frames, entry.end);
			if (from >= to)
				continue;
			auto found = m_readers.find(entry.media);
			if (found == m_readers.end())
			{
				std::unique_ptr<AudioFileReader> reader;
				if (const auto path = mediaPaths.find(entry.media); path != mediaPaths.end())
				{
					try
					{
						reader = AudioFileReader::open(path->second);
					}
					catch (const AudioFileError&)
					{
						reader = nullptr; // silent, like a clip that playback can't read
					}
				}
				found = m_readers.emplace(entry.media, std::move(reader)).first;
			}
			AudioFileReader* reader = found->second.get();
			if (reader == nullptr)
				continue;
			const AudioFileInfo& info = reader->info();
			const double ratio = info.sampleRate / sampleRate;
			const auto clipFrame = [&entry, ratio](time::Samples position)
			{
				return static_cast<time::Samples>(
					std::floor(static_cast<double>(entry.frame + (position - entry.start)) * ratio));
			};
			const time::Samples first = clipFrame(from);
			const time::Samples count = clipFrame(to - 1) - first + 1;
			const auto clipChannels = static_cast<size_t>(info.channels);
			if (first < 0 || first >= info.frames || clipChannels == 0)
				continue;
			std::vector<float> clip(static_cast<size_t>(count) * clipChannels, 0.0f);
			try
			{
				reader->seek(first);
				reader->read(clip.data(), static_cast<size_t>(count));
			}
			catch (const AudioFileError&)
			{
				continue;
			}
			// A mono clip on every channel, the others one to one, as playback has them.
			for (time::Samples position = from; position < to; ++position)
			{
				const auto frame = static_cast<size_t>(clipFrame(position) - first);
				const float gain = entry.gainAt(position);
				for (size_t c = 0; c < width; ++c)
				{
					const size_t source = clipChannels == 1 ? 0 : c;
					if (source < clipChannels)
						result[(static_cast<size_t>(position - start) * width) + c] =
							clip[(frame * clipChannels) + source] * gain;
				}
			}
		}
		return result;
	}

	void Audition::cue(time::Samples window, bool reading)
	{
		// Under the lock, so that play can hold off a cue made for the state before.
		const std::scoped_lock lock(m_mutex);
		if (!m_cuePlaying)
			return;
		const auto [played, position] = m_played.load();
		playedRead();
		Playback::Cue cue;
		// While the audio thread reads, as for a playing transport even before it has played a block of this state:
		// it may be in the middle of the first one, or have just played it, after what was read here, and an exact
		// cue at the start would then move the stream it reads back there. play() cued the start exactly; until a
		// block of it has played, a start that has no voice still gets one there (starting), not ahead.
		cue.playing = reading;
		cue.starting = reading && played != m_cueSerial;
		cue.position = played == m_cueSerial ? position : m_cueStart;
		cue.window = window;
		cue.settings = m_cueSettings;
		m_playback.cue(cue);
	}

	void Audition::process(
		float* const* outputs, int outputChannels, const std::vector<int>& ports, uint32_t frames) noexcept
	{
		const State& state = m_states.acquire();
		if (state.serial != m_playing)
		{
			m_playing = state.serial;
			m_position = state.start;
			m_scrubbed = 0;
			m_gain = state.level;
		}
		const float fromGain = m_gain;
		const bool ramp = fromGain != state.level;
		const size_t channels = std::min(ports.size(), static_cast<size_t>(state.channels));
		const auto add = [&](size_t channel, const float* audio, size_t stride, size_t count)
		{
			const int port = ports[channel];
			if (port < 0 || port >= outputChannels)
				return;
			for (size_t i = 0; i < count; ++i)
				outputs[port][i] += audio[i * stride];
		};
		if (!state.players.empty() && m_position < state.end)
		{
			const uint32_t count = std::min(frames, state.maxFrames);
			// Up to the end, where the position stays, so that the streams aren't read any further, or from there
			// back to the start: a segment for each pass over the loop in this block.
			std::array<graph::TransportSegment, g_maxPasses> segments;
			size_t segmentCount = 0;
			uint32_t audible = 0;
			do
			{
				const auto length =
					static_cast<uint32_t>(std::min<time::Samples>(count - audible, state.end - m_position));
				segments[segmentCount] = {audible, length, m_position};
				++segmentCount;
				audible += length;
				m_position += length;
				if (state.loop && m_position >= state.end)
					m_position = state.start;
			} while (state.loop && audible < count && segmentCount < segments.size());
			graph::TransportBlock transport;
			transport.playing = true;
			transport.position = segments[0].position;
			transport.segments = segments.data();
			transport.segmentCount = segmentCount;
			m_playback.beginBlock();
			for (const std::shared_ptr<TrackPlayer>& player : state.players)
			{
				for (size_t c = 0; c < channels; ++c)
					std::fill_n(state.audio[c], count, 0.0f);
				player->process(
					{state.audio.data(), static_cast<int>(channels), count, m_eventsIn, m_eventsOut, transport});
				// Detect Silence's preview preserves time in muted gaps. The immutable mask and buffers were
				// allocated on the command thread; one search per block skips sections already played.
				for (size_t s = 0; s < segmentCount && (state.sections || state.level != 1.0f || ramp); ++s)
				{
					const graph::TransportSegment& segment = segments[s];
					size_t section = 0;
					if (state.sections)
						section = static_cast<size_t>(
							std::lower_bound(state.sections->begin(), state.sections->end(), segment.position,
								[](const auto& each, time::Samples at) { return each.second <= at; }) -
							state.sections->begin());
					for (size_t i = segment.offset; i < size_t{segment.offset} + segment.frames; ++i)
					{
						const auto at = segment.position + static_cast<time::Samples>(i - segment.offset);
						if (state.sections)
							while (section < state.sections->size() && (*state.sections)[section].second <= at)
								++section;
						const bool keep = !state.sections ||
							(section < state.sections->size() && (*state.sections)[section].first <= at);
						const float gain = ramp ? fromGain +
								((state.level - fromGain) * static_cast<float>(i + 1) / static_cast<float>(count))
												: state.level;
						for (size_t c = 0; c < channels; ++c)
							state.audio[c][i] = keep ? state.audio[c][i] * gain : 0.0f;
					}
				}
				for (size_t c = 0; c < channels; ++c)
					add(c, state.audio[c], 1, audible);
			}
			m_playback.endBlock();
			m_gain = state.level;
			if (m_position >= state.end)
				m_ended.store(state.serial, std::memory_order_relaxed); // the cue thread has the command thread end it
		}
		else if (state.scrub)
		{
			const auto width = static_cast<size_t>(state.channels);
			const size_t total = state.scrub->size() / width;
			const size_t count = std::min<size_t>(frames, total - std::min(m_scrubbed, total));
			for (size_t c = 0; c < channels && count > 0; ++c)
				add(c, state.scrub->data() + (m_scrubbed * width) + c, width, count);
			m_scrubbed += count;
		}
		m_played.store(m_playing, state.scrub ? static_cast<time::Samples>(m_scrubbed) : m_position);
		m_states.release();
	}

	void AudioEngine::postAuditionEnd()
	{
		const uint64_t ended = m_audition.endedSerial();
		if (ended != m_auditionEndPosted.exchange(ended) && m_engine != nullptr)
			m_engine->post("audition.update");
	}

	void AudioEngine::registerAuditionCommands(Engine& engine)
	{
		Json status = Json::parse(R"({"type": "object", "additionalProperties": false,
			"required": ["track", "media", "clip", "mode"], "properties": {"track": {"type": "integer"},
			"media": {"type": "integer"}, "clip": {"type": "integer"},
			"mode": {"type": "string", "enum": ["off", "play", "scrub"]}, "loop": {"type": "boolean"},
			"file": {"type": "string"}}})");
		const Json parameters = Json::parse(R"({"type": "object", "additionalProperties": false,
			"required": ["position"], "properties": {"track": {"type": "integer"}, "media": {"type": "integer"},
			"clip": {"type": "integer"}, "position": {"type": "integer"}}})");
		Json startParameters = parameters;
		startParameters["properties"]["tracks"] = Json::parse(R"({"type":"array","minItems":1,"maxItems":1024,
			"items":{"type":"integer","minimum":1}})");
		startParameters["properties"]["end"] = {{"type", "integer"}};
		startParameters["properties"]["loop"] = {{"type", "boolean"}};
		startParameters["properties"]["file"] = {{"type", "string"}, {"minLength", 1}};
		startParameters["properties"]["level"] = {{"type", "number"}, {"minimum", 0}, {"maximum", 1}};
		startParameters["properties"]["speed"] = {{"type", "number"}, {"minimum", 0.25}, {"maximum", 4}};
		startParameters["properties"]["keepPitch"] = {{"type", "boolean"}};
		startParameters["properties"]["transpose"] = {{"type", "number"}, {"minimum", -24}, {"maximum", 24}};
		startParameters["properties"]["linkTempo"] = {{"type", "boolean"}};
		startParameters["properties"]["fileTempo"] = {{"type", "number"}, {"exclusiveMinimum", 0}, {"maximum", 1000}};
		startParameters["properties"]["events"] = Json::parse(R"({"type":"array","minItems":1,"maxItems":4096,
			"items":{"type":"integer","minimum":1}})");
		startParameters["properties"]["sections"] = Json::parse(R"({"type":"array", "maxItems":65536,
			"items":{"type":"object", "additionalProperties":false, "required":["start","end"],
			"properties":{"start":{"type":"integer","minimum":0},"end":{"type":"integer","minimum":0}}}})");
		const Json cdSchema = Json::parse(R"({"type":"object","additionalProperties":false,
			"required":["drive","track"],"properties":{"drive":{"type":"string"},"track":{"type":"integer"}}})");
		startParameters["properties"]["cd"] = cdSchema;
		status["properties"]["cd"] = cdSchema;
		Json scrubParameters = parameters;
		scrubParameters["properties"]["seconds"] = {{"type", "number"}, {"exclusiveMinimum", 0}, {"maximum", 1}};
		const auto current = [this]
		{
			const Audition::Subject& subject = m_audition.subject();
			std::string mode = "off";
			if (subject != Audition::Subject())
				mode = m_audition.scrubbing() ? "scrub" : "play";
			Json result{{"track", subject.track}, {"media", subject.media}, {"clip", subject.clip}, {"mode", mode}};
			if (!subject.file.empty())
				result["file"] = subject.file;
			if (m_audition.looping())
				result["loop"] = true;
			if (!subject.cdDrive.empty())
				result["cd"] = {{"drive", subject.cdDrive}, {"track", subject.cdTrack}};
			return result;
		};
		const auto report = [current](CommandContext& context)
		{
			const Json result = current();
			context.emit("audition.changed", result);
			return result;
		};
		// The audio track, media file, clip or file outside the project, its playlist and the main mix's channels for a
		// command's parameters, with position and end in the playlist's samples. A media file or a file plays on its
		// own from the project's sample 0, so that its frames, at its own sample rate, are converted to the project's;
		// a clip's plays with the clip's fades at its start and end.
		struct Source
		{
			Audition::Subject subject;
			Playback::Track playback;
			std::vector<Playback::Track> together; // further audio tracks that play with it
			time::Samples position = 0;
			std::optional<time::Samples> end;
			int channels = 0;
			std::optional<std::vector<std::pair<time::Samples, time::Samples>>> sections;
			std::map<ObjectId, std::string> mediaPaths;
			std::map<ObjectId, Playback::Warp> warps; // the previewer's speed, transpose and Link to Project Tempo
		};
		const auto source = [this](const Json& given)
		{
			require(m_device != nullptr, "there is no audio device; set one with audio.setDevice");
			require(given.count("track") + given.count("tracks") + given.count("media") + given.count("clip") +
						given.count("file") + given.count("cd") ==
					1,
				"give either track, tracks, media, clip, file or cd");
			Source result;
			result.mediaPaths = m_mediaPaths;
			const RenderSnapshot& snapshot = m_snapshots.latest();
			const auto position = given.at("position").get<time::Samples>();
			const auto end = given.find("end");
			if (end != given.end())
				require(end->get<time::Samples>() > position, "end must be after position");
			if (given.contains("tracks"))
			{
				require(!given.contains("sections") && !given.contains("events"),
					"sections require a media file or clip, and events a single track");
				require(position >= 0 && position <= g_maxPosition,
					"position must be 0 to " + std::to_string(g_maxPosition) + " samples");
				std::set<ObjectId> seen;
				for (const Json& id : given.at("tracks"))
				{
					const auto track = id.get<ObjectId>();
					const auto found = m_auditionTracks.find(track);
					require(found != m_auditionTracks.end(), "no audio track " + std::to_string(track));
					require(seen.insert(track).second, "audio track " + std::to_string(track) + " is given twice");
					if (result.subject.track == 0)
					{
						result.subject.track = track; // the result names the first
						result.playback = found->second;
					}
					else
					{
						result.together.push_back(found->second);
					}
				}
				result.position = position;
				if (end != given.end())
					result.end = end->get<time::Samples>();
			}
			else if (given.contains("track"))
			{
				require(!given.contains("sections"), "sections require a media file or clip");
				result.subject.track = given.at("track").get<ObjectId>();
				require(position >= 0 && position <= g_maxPosition,
					"position must be 0 to " + std::to_string(g_maxPosition) + " samples");
				const auto found = m_auditionTracks.find(result.subject.track);
				require(found != m_auditionTracks.end(), "no audio track " + std::to_string(result.subject.track));
				result.playback = found->second;
				// Optional events (ids of the track's audio events) play only those, with their fades and crossfade
				// curves, as the crossfade editor's Play buttons audition one side of a crossfade.
				if (const auto events = given.find("events"); events != given.end())
				{
					require(!events->empty(), "events must not be empty");
					const auto channel = std::find_if(snapshot.channels.begin(), snapshot.channels.end(),
						[&result](const RenderChannel& each)
						{ return each.type == TrackType::Audio && each.track == result.subject.track; });
					require(
						channel != snapshot.channels.end(), "no audio track " + std::to_string(result.subject.track));
					std::set<ObjectId> only;
					for (const Json& id : *events)
					{
						const ObjectId event = id.get<ObjectId>();
						require(std::any_of(channel->audioEvents.begin(), channel->audioEvents.end(),
									[&event](const RenderAudioEvent& each) { return each.id == event; }),
							"no audio event " + std::to_string(event) + " on track " +
								std::to_string(result.subject.track));
						only.insert(event);
					}
					result.playback.playlist =
						std::make_shared<const Playlist>(onlyEvents(*found->second.playlist, only));
				}
				result.position = position;
				if (end != given.end())
					result.end = end->get<time::Samples>();
			}
			else if (given.contains("cd"))
			{
				require(!given.contains("events") && !given.contains("sections"),
					"events require a track, and sections a media file or clip");
				const CdTrack track = findCdTrack(m_engine->cdDrives(), given.at("cd").at("drive").get<std::string>(),
					given.at("cd").at("track").get<int>());
				result.subject.cdDrive = track.drive->id();
				result.subject.cdTrack = track.track.number;
				const time::Samples length = track.track.sectors * cd::g_framesPerSector;
				require(position >= 0 && position < length,
					"position must be 0 to " + std::to_string(length - 1) + " sample frames of the CD track");
				const auto samples = [&snapshot](time::Samples frames)
				{ return std::llround(static_cast<double>(frames) * snapshot.sampleRate / cd::g_sampleRate); };
				PlaylistEntry entry;
				entry.end = samples(length);
				entry.media = 1; // any: the track's source plays it
				entry.channels = 2;
				Playlist playlist;
				playlist.layers.push_back({entry});
				result.playback = {
					1, std::make_shared<const Playlist>(std::move(playlist)), [track] { return openCdTrack(track); }};
				result.position = samples(position);
				if (end != given.end())
					result.end = std::max<time::Samples>(
						result.position + 1, samples(std::min(end->get<time::Samples>(), length)));
			}
			else
			{
				require(!given.contains("events"), "events require a track");
				const RenderClip* clip = nullptr;
				RenderMedia outside; // an audio file that isn't the project's, under an id no object has
				std::shared_ptr<const RexLoop> loop; // a REX loop plays its slices, not a file of their own
				if (given.contains("file"))
				{
					result.subject.file = given.at("file").get<std::string>();
					if (isRexFile(result.subject.file))
					{
						// A REX loop previews as its slices at the loop's own tempo, where the import places them
						// (reference manual p. 364): each slice at its place in the bar, on a timeline as long as the
						// loop, silence in the gaps between the slices.
						try
						{
							loop = std::make_shared<const RexLoop>(readRexFile(result.subject.file));
						}
						catch (const AudioFileError& error)
						{
							throw CommandError(error.what());
						}
						require(loop->tempo > 0.0, "the loop " + result.subject.file + " has no tempo of its own");
						const double secondsPerTick = 60.0 / (loop->tempo * time::g_ticksPerQuarter);
						outside.id = std::numeric_limits<ObjectId>::max();
						outside.sampleRate = loop->sampleRate;
						outside.channels = loop->channels;
						// The timeline's frames, at the loop's sample rate: position and end count them.
						outside.length =
							std::llround(static_cast<double>(loop->length) * secondsPerTick * loop->sampleRate);
					}
					else
					{
						try
						{
							const AudioFileInfo info = AudioFileReader::open(result.subject.file)->info();
							outside.id = std::numeric_limits<ObjectId>::max();
							outside.sampleRate = info.sampleRate;
							outside.length = info.frames;
							outside.channels = info.channels;
						}
						catch (const AudioFileError& error)
						{
							throw CommandError(error.what());
						}
						result.mediaPaths[outside.id] = result.subject.file;
					}
				}
				else if (given.contains("clip"))
				{
					result.subject.clip = given.at("clip").get<ObjectId>();
					const auto found = std::find_if(snapshot.clips.begin(), snapshot.clips.end(),
						[&result](const RenderClip& each) { return each.id == result.subject.clip; });
					require(found != snapshot.clips.end(), "no clip " + std::to_string(result.subject.clip));
					clip = &*found;
					result.subject.media = clip->media;
				}
				else
				{
					result.subject.media = given.at("media").get<ObjectId>();
				}
				// The project's media files: not a warped event's, nor a frozen channel's freeze file, which has the
				// channel's id.
				const RenderMedia* found = outside.id != 0 ? &outside : nullptr;
				for (const RenderMedia& media : snapshot.media)
					if (found == nullptr && media.id == result.subject.media && media.warp.empty() &&
						std::none_of(snapshot.channels.begin(), snapshot.channels.end(),
							[&media](const RenderChannel& channel) { return channel.id == media.id; }))
						found = &media;
				require(found != nullptr, "no media file " + std::to_string(result.subject.media));
				require(found->sampleRate > 0.0 && found->length >= 0, // a hand-edited project's, say
					"media file " + std::to_string(found->id) + " has no sample rate or length");
				require(position >= 0 && position <= found->length,
					"position must be 0 to " + std::to_string(found->length) + " sample frames of the media file");
				const double ratio = snapshot.sampleRate / found->sampleRate;
				// The previewer's speed, transpose and Link to Project Tempo (reference manual pp. 784-785) play the
				// file through a stretcher: speed stretches it tape-style, with the pitch that comes with it, or
				// keeping the pitch with keepPitch, and linkTempo stretches it from its own tempo to the project's
				// at the cursor, keeping the pitch. Position, end and sections stay in the file's frames and are
				// scaled with the stretch.
				double slope = 1.0;
				double semitones = 0.0;
				if (given.contains("speed") || given.contains("transpose") || given.contains("linkTempo") ||
					given.contains("keepPitch"))
				{
					require(given.contains("file"), "speed, transpose, keepPitch and linkTempo need a file");
					require(loop == nullptr,
						"a loop plays at its own tempo: speed, transpose, keepPitch and linkTempo don't apply");
					const double speed = given.value("speed", 1.0);
					require(speed >= 0.25 && speed <= 4.0, "speed must be from 0.25 to 4");
					const double transpose = given.value("transpose", 0.0);
					require(transpose >= -24.0 && transpose <= 24.0, "transpose must be from -24 to 24 semitones");
					slope = 1.0 / speed;
					semitones = (given.value("keepPitch", false) ? 0.0 : 12.0 * std::log2(speed)) + transpose;
					if (given.value("linkTempo", false))
					{
						const time::Samples cursor = m_transport.position();
						const double projectTempo =
							snapshot.tempo.bpmAt(snapshot.tempo.toTicks(cursor, snapshot.sampleRate));
						const double fileTempo =
							given.contains("fileTempo") ? given.at("fileTempo").get<double>() : projectTempo;
						require(fileTempo > 0.0 && projectTempo > 0.0, "linkTempo needs a file and project tempo");
						slope *= fileTempo / projectTempo;
					}
					require(slope >= 0.25 && slope <= 4.0, "the stretch is beyond the real-time range, 0.25 to 4");
					if (slope != 1.0 || semitones != 0.0)
					{
						Playback::Warp warp;
						const auto frames = static_cast<double>(found->length);
						warp.map = {{0.0, 0.0}, {frames, frames * slope}};
						if (semitones != 0.0)
							warp.pitch.push_back({0.0, semitones});
						result.warps[found->id] = std::move(warp);
					}
				}
				if (!result.warps.empty())
					slope =
						result.warps.begin()->second.map.back().target / result.warps.begin()->second.map.back().source;
				const auto samples = [ratio, slope](time::Samples frames)
				{ return static_cast<time::Samples>(std::llround(static_cast<double>(frames) * ratio * slope)); };
				if (given.contains("sections"))
				{
					result.sections.emplace();
					time::Samples previous = 0;
					for (const Json& section : given.at("sections"))
					{
						const auto from = section.at("start").get<time::Samples>();
						const auto to = section.at("end").get<time::Samples>();
						require(from >= previous && from < to && to <= found->length,
							"sections must be ordered, nonoverlapping ranges within the file");
						result.sections->emplace_back(samples(from), samples(to));
						previous = to;
					}
				}
				if (loop != nullptr)
				{
					// Each slice plays at its place in the bar on the loop's own timeline: the memory reader of its
					// decoded slices stands in for the file the import writes, and the gaps between slices are
					// silence, as the import places them.
					const double secondsPerTick = 60.0 / (loop->tempo * time::g_ticksPerQuarter);
					PlaylistLayer layer;
					for (size_t i = 0; i < loop->slices.size(); ++i)
					{
						const RexSlice& slice = loop->slices[i];
						if (slice.muted)
							continue;
						PlaylistEntry entry;
						entry.start =
							std::llround(static_cast<double>(slice.position) * secondsPerTick * snapshot.sampleRate);
						entry.end = entry.start +
							std::llround(static_cast<double>(slice.frames) * snapshot.sampleRate / loop->sampleRate);
						entry.frame =
							std::llround(static_cast<double>(slice.offset) * snapshot.sampleRate / loop->sampleRate);
						// Slices can overlap; as the imported events play, the later one is in front and the earlier
						// one stops where it starts, as a layer's entries never overlap.
						for (size_t j = i + 1; j < loop->slices.size(); ++j)
							if (!loop->slices[j].muted)
							{
								const auto next = static_cast<time::Samples>(
									std::llround(static_cast<double>(loop->slices[j].position) * secondsPerTick *
										snapshot.sampleRate));
								entry.end = std::min(entry.end, next);
								break;
							}
						if (entry.end <= entry.start)
							continue; // the slice in front covers it entirely
						entry.media = outside.id;
						entry.channels = loop->channels;
						layer.push_back(entry);
					}
					Playlist playlist;
					playlist.layers.push_back(std::move(layer));
					result.playback = {outside.id, std::make_shared<const Playlist>(std::move(playlist)),
						[loop] { return rexLoopReader(loop); }};
				}
				else
				{
					PlaylistEntry entry;
					entry.end = samples(found->length);
					entry.media = found->id;
					entry.channels = found->channels;
					if (clip != nullptr && clip->fadeIn.length > 0)
						entry.ramps.emplace_back(0, samples(clip->fadeIn.length), clip->fadeIn, false);
					if (clip != nullptr && clip->fadeOut.length > 0)
						entry.ramps.emplace_back(
							entry.end - samples(clip->fadeOut.length), entry.end, clip->fadeOut, true);
					Playlist playlist;
					playlist.layers.push_back({entry});
					result.playback = {found->id, std::make_shared<const Playlist>(std::move(playlist))};
				}
				result.position = samples(position);
				if (end != given.end())
					result.end = std::max( // past the file's end, nothing plays
						result.position + 1, samples(std::min(end->get<time::Samples>(), found->length)));
			}
			for (const RenderBus& bus : snapshot.busses)
				if (bus.mainMix)
					result.channels = channelCount(bus.format);
			return result;
		};

		engine.registerCommand(
			{"audition.start", 1,
				"Auditions an audio track, as the play tool does while the mouse is pressed: plays its events from "
				"position (samples) until audition.stop, straight to the main mix's outputs, without its channel's "
				"fader, pan, mute and effects, and without the transport. Or, instead of track, tracks (ids of audio "
				"tracks, "
				"at least one): all of them play together, and the result's track is the first. With end (samples, "
				"after position) it plays "
				"up to there and then nothing, as the sample editor plays a slice, and it ends there: audition.changed "
				"announces the mode off, as audition.stop does. A mono clip plays on every channel. Or, instead of "
				"track, a media "
				"file on its own: position and end are then its sample frames, from 0 to its length, without the "
				"events that play it. Or, instead of either, a clip: its media file so, with the clip's fades, as the "
				"sample editor plays its clip; the result's clip is then the clip, and media its media file. Or, "
				"instead of any of them, file: the path of an audio file that needn't be the project's, as the media "
				"rack's previewer plays it; its result has file. Or cd: the audio track with the number track of the "
				"CD "
				"in drive (an id from audioCd.drives), as the Import from Audio CD dialog plays it, with position and "
				"end in its sample frames at 44.1 kHz; its result has cd. Ends what was auditioned before. With loop, "
				"which needs an end, it goes back from there to position without a "
				"gap, on and on until audition.stop, and the result has loop true; from position to end must then be "
				"at least 0.01 seconds, and more than a quarter of the device's block. Optional level (0 to 1, default "
				"1) sets the preview gain. Optional events (ids of the track's audio events, at least one) plays only "
				"those events of the track, with their fades and "
				"crossfade curves, as the crossfade editor's Play Fade Out, Play Crossfade and Play Fade In buttons "
				"audition a crossfade's parts (reference manual p. 392). For a clip or media "
				"file, optional sections (ordered, nonoverlapping start/end ranges in source frames) mute everything "
				"outside them without skipping time; an empty array mutes all audio. A file that is a loop of slices "
				"(.rx2, .rex, .rcy) plays its slices at the loop's own tempo, where the import places them, and "
				"position and end count the frames of that timeline; for it, speed, transpose and linkTempo don't "
				"apply. For another file, optional speed (0.25 to 4, default 1) plays it at that speed, tape-style "
				"with the pitch that comes with it, or keeping the pitch with keepPitch (Half and Double Speed "
				"Playback, reference manual p. 785; the tape-style speed is Tapemachine Style), optional transpose "
				"(-24 to 24 semitones) shifts its pitch without changing its length, and optional linkTempo stretches "
				"it from its own tempo (fileTempo, or the project's at the cursor without one) to the project's tempo "
				"at the cursor, keeping the pitch (Link to Project Tempo, p. 785); position, end and sections then "
				"stay in the file's frames. Announces audition.changed.",
				startParameters, status, false},
			[this, source, report](CommandContext& context)
			{
				const Source given = source(context.parameters());
				const bool loop = context.parameters().value("loop", false);
				if (loop)
				{
					require(given.end.has_value(), "loop needs an end");
					const time::Samples shortest =
						Audition::shortestLoop(m_snapshots.latest().sampleRate, m_device->format().blockSize);
					require(given.end.value_or(given.position) - given.position >= shortest,
						"a loop must be at least " + std::to_string(shortest) + " samples of the project long");
				}
				// A CD's track has a source of its own, and no media file's streams may play for it.
				const std::map<ObjectId, std::string> none;
				m_audition.play(given.subject, given.playback, given.playback.source ? none : given.mediaPaths,
					m_snapshots.latest().sampleRate, given.position, given.end.value_or(g_maxPosition + 1),
					given.channels, m_device->format().blockSize, context.parameters().value("level", 1.0f),
					given.sections, given.together, loop, given.warps);
				return report(context);
			});
		engine.registerCommand(
			{"audition.scrub", 1,
				"Scrubs an audio track, as the scrub tool does while the mouse drags: plays its events from where the "
				"audio got to in the last scrub of the track (where that one starts if it hasn't played yet), to "
				"position (samples, 0 to 2^48), forwards or backwards, in seconds (default: the time since that scrub, "
				"0.01 to "
				"0.1 seconds), so speed and pitch follow how fast the positions come, and scrubs that come faster "
				"than they play carry on without gaps. The first scrub only sets where the next one starts, and is the "
				"only one of a drag in engine.commandLog. Like audition.start it goes straight to the main mix's "
				"outputs; it also moves the project cursor to position (transport.changed), while the transport plays "
				"cued exactly as transport.locate does, so that the other tracks play on without a dropout. Or, "
				"instead of track, a media file on its own, or a clip, its media file with the clip's fades, as the "
				"sample editor scrubs its clip: position is then one of the file's sample frames, and the cursor "
				"stays; the result's clip is then the clip, and media its media file. Ends with audition.stop. "
				"Announces audition.changed.",
				scrubParameters, status, false},
			[this, source, report](CommandContext& context)
			{
				const Source given = source(context.parameters());
				std::optional<double> seconds;
				if (const auto found = context.parameters().find("seconds"); found != context.parameters().end())
					seconds = found->get<double>();
				// One per mouse move would push everything else out of the log: only the first scrub of a drag goes in.
				if (m_audition.scrubbing() && m_audition.subject() == given.subject)
					context.leaveOutOfLog();
				// The cursor first, so that a busy transport fails the scrub before it changes the audition. While the
				// transport plays, cued exactly as transport.locate does it, so that the other tracks play on without
				// a dropout; while it stands, the cue thread follows, which keeps scrubs quick.
				if (given.subject.track != 0)
				{
					if (m_transport.playing())
						locate({{"position", given.position}});
					else
						sent(m_transport.locate(given.position));
				}
				m_audition.scrub(given.subject, given.playback, given.mediaPaths, m_snapshots.latest().sampleRate,
					given.position, seconds, given.channels);
				if (given.subject.track != 0)
					context.emit("transport.changed", transportStatus());
				return report(context);
			});
		engine.registerCommand(
			{"audition.update", 1,
				"Ends an audition that played up to its end (audition.start with end) and announces audition.changed "
				"with the mode off. The engine runs it itself when the audio thread reached the end; an audition that "
				"has not ended, or was replaced, stays as it is, and such runs stay out of engine.commandLog.",
				Json{{"type", "object"}, {"additionalProperties", false}}, status, false},
			[this, report, current](CommandContext& context)
			{
				if (!m_audition.ended())
				{
					context.leaveOutOfLog(); // the engine's own run that changed nothing
					return current();
				}
				m_audition.stop();
				return report(context);
			});
		engine.registerCommand(
			{"audition.stop", 1,
				"Ends auditioning and scrubbing. Does nothing if neither runs. Announces audition.changed.",
				Json{{"type", "object"}, {"additionalProperties", false}}, status, false},
			[this, report](CommandContext& context)
			{
				if (m_audition.subject() != Audition::Subject())
					m_audition.stop();
				return report(context);
			});
		engine.registerCommand(
			{"audition.setLevel", 1,
				"Changes the level of what audition.start plays (its level) without restarting it: the preview goes on "
				"where it is, at the new level, as the media rack's Preview Level fader does while a preview plays "
				"(reference manual p. 784). Does nothing if nothing plays. Announces audition.changed.",
				Json::parse(R"({"type": "object", "additionalProperties": false, "required": ["level"],)"
							R"("properties": {"level": {"type": "number", "minimum": 0, "maximum": 1}}})"),
				status, false},
			[this, report](CommandContext& context)
			{
				if (m_audition.subject() != Audition::Subject())
					m_audition.setLevel(context.parameters().at("level").get<float>());
				return report(context);
			});
	}
}
