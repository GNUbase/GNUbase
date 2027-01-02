// SPDX-License-Identifier: GPL-3.0-or-later
// ARA: an ARA 2 plugin whose edit of an audio source is a gain, for tests of plugins with random access to audio
// (docs/features/extensions.md). Its Gain parameter sets the gain on the main thread, and each time its editor is
// shown it halves it, as a user's edit would. Its Playback parameter asks the host to control the transport (0 none,
// 1 start, 2 stop, 3 set the position to 1.5 s, 4 set the cycle range to 1 s + 2 s, 5 enable the cycle, 6 disable it);
// with chords in the musical context, its editor does the same as it opens and closes. It reads the project's musical
// context (tempo, bars, key signatures, chords and tuning) and records what it read in its archive. It plays the
// edited audio at the project position; without ARA it is silent. An instance that only edits, with the editor of one
// or several files, plays previews instead, which tell what it got: while the transport is stopped, the gain that it
// set last, from its first edit on, and while it plays, an eighth for the first file where its region is, two eighths
// for the second and so on. Of several files it edits the first two when its editor is shown. The ARA library checks
// each call of the host and reports a wrong one to it. It reads the audio with a margin on both sides, as plugins do
// for their analysis, and stays silent if the host calls that an error or the margin isn't silent.
#include "testplugin.h"

#include <ARA_Library/PlugIn/ARAPlug.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace gnubase::testplugins
{
	namespace
	{
		constexpr uint32_t g_gainId = 1;
		constexpr uint32_t g_playbackId = 2;
		constexpr size_t g_margin = 100;                // frames
		constexpr uint32_t g_archiveMagic = 0x41524132; // "ARA2"
		constexpr uint32_t g_archiveVersion = 1;

		struct Observed
		{
			uint32_t updates = 0;
			uint32_t tempoCount = 0;
			double tempoFirstSeconds = 0.0;
			double tempoFirstQuarters = 0.0;
			double tempoLastSeconds = 0.0;
			double tempoLastQuarters = 0.0;
			uint32_t barCount = 0;
			int32_t barFirstNumerator = 0;
			int32_t barFirstDenominator = 0;
			double barFirstQuarters = 0.0;
			int32_t barLastNumerator = 0;
			int32_t barLastDenominator = 0;
			double barLastQuarters = 0.0;
			uint32_t keyCount = 0;
			int32_t keyFirstRoot = 0;
			double keyFirstQuarters = 0.0;
			std::array<uint8_t, 12> keyFirstIntervals{};
			uint32_t chordCount = 0;
			int32_t chordFirstRoot = 0;
			int32_t chordFirstBass = 0;
			std::array<uint8_t, 12> chordFirstIntervals{};
			std::string chordFirstName;
			double chordFirstQuarters = 0.0;
			int32_t chordLastRoot = 0;
			int32_t chordLastBass = 0;
			std::array<uint8_t, 12> chordLastIntervals{};
			std::string chordLastName;
			double chordLastQuarters = 0.0;
			float concertPitch = 0.0f;
		};

		bool sameObserved(const Observed& a, const Observed& b)
		{
			return a.tempoCount == b.tempoCount && a.tempoFirstSeconds == b.tempoFirstSeconds &&
				a.tempoFirstQuarters == b.tempoFirstQuarters && a.tempoLastSeconds == b.tempoLastSeconds &&
				a.tempoLastQuarters == b.tempoLastQuarters && a.barCount == b.barCount &&
				a.barFirstNumerator == b.barFirstNumerator && a.barFirstDenominator == b.barFirstDenominator &&
				a.barFirstQuarters == b.barFirstQuarters && a.barLastNumerator == b.barLastNumerator &&
				a.barLastDenominator == b.barLastDenominator && a.barLastQuarters == b.barLastQuarters &&
				a.keyCount == b.keyCount && a.keyFirstRoot == b.keyFirstRoot &&
				a.keyFirstQuarters == b.keyFirstQuarters && a.keyFirstIntervals == b.keyFirstIntervals &&
				a.chordCount == b.chordCount && a.chordFirstRoot == b.chordFirstRoot &&
				a.chordFirstBass == b.chordFirstBass && a.chordFirstIntervals == b.chordFirstIntervals &&
				a.chordFirstName == b.chordFirstName && a.chordFirstQuarters == b.chordFirstQuarters &&
				a.chordLastRoot == b.chordLastRoot && a.chordLastBass == b.chordLastBass &&
				a.chordLastIntervals == b.chordLastIntervals && a.chordLastName == b.chordLastName &&
				a.chordLastQuarters == b.chordLastQuarters && a.concertPitch == b.concertPitch;
		}

		template <typename T> void append(std::vector<uint8_t>& bytes, const T& value)
		{
			const size_t at = bytes.size();
			bytes.resize(at + sizeof(T));
			std::memcpy(bytes.data() + at, &value, sizeof(T));
		}

		void appendString(std::vector<uint8_t>& bytes, const std::string& value)
		{
			append(bytes, static_cast<uint32_t>(value.size()));
			bytes.insert(bytes.end(), value.begin(), value.end());
		}

		bool readBytes(const std::vector<uint8_t>& bytes, size_t& at, void* data, size_t size)
		{
			if (size > bytes.size() - at)
				return false;
			if (size > 0)
				std::memcpy(data, bytes.data() + at, size);
			at += size;
			return true;
		}

		template <typename T> bool readValue(const std::vector<uint8_t>& bytes, size_t& at, T& value)
		{
			return readBytes(bytes, at, &value, sizeof(T));
		}

		bool readString(const std::vector<uint8_t>& bytes, size_t& at, std::string& value)
		{
			uint32_t size = 0;
			if (!readValue(bytes, at, size) || size > 4096 || size > bytes.size() - at)
				return false;
			value.assign(reinterpret_cast<const char*>(bytes.data() + at), size);
			at += size;
			return true;
		}

		void appendObserved(std::vector<uint8_t>& bytes, const Observed& observed)
		{
			append(bytes, observed.updates);
			append(bytes, observed.tempoCount);
			append(bytes, observed.tempoFirstSeconds);
			append(bytes, observed.tempoFirstQuarters);
			append(bytes, observed.tempoLastSeconds);
			append(bytes, observed.tempoLastQuarters);
			append(bytes, observed.barCount);
			append(bytes, observed.barFirstNumerator);
			append(bytes, observed.barFirstDenominator);
			append(bytes, observed.barFirstQuarters);
			append(bytes, observed.barLastNumerator);
			append(bytes, observed.barLastDenominator);
			append(bytes, observed.barLastQuarters);
			append(bytes, observed.keyCount);
			append(bytes, observed.keyFirstRoot);
			append(bytes, observed.keyFirstQuarters);
			append(bytes, observed.keyFirstIntervals);
			append(bytes, observed.chordCount);
			append(bytes, observed.chordFirstRoot);
			append(bytes, observed.chordFirstBass);
			append(bytes, observed.chordFirstIntervals);
			appendString(bytes, observed.chordFirstName);
			append(bytes, observed.chordFirstQuarters);
			append(bytes, observed.chordLastRoot);
			append(bytes, observed.chordLastBass);
			append(bytes, observed.chordLastIntervals);
			appendString(bytes, observed.chordLastName);
			append(bytes, observed.chordLastQuarters);
			append(bytes, observed.concertPitch);
		}

		bool readObserved(const std::vector<uint8_t>& bytes, size_t& at, Observed& observed)
		{
			return readValue(bytes, at, observed.updates) && readValue(bytes, at, observed.tempoCount) &&
				readValue(bytes, at, observed.tempoFirstSeconds) && readValue(bytes, at, observed.tempoFirstQuarters) &&
				readValue(bytes, at, observed.tempoLastSeconds) && readValue(bytes, at, observed.tempoLastQuarters) &&
				readValue(bytes, at, observed.barCount) && readValue(bytes, at, observed.barFirstNumerator) &&
				readValue(bytes, at, observed.barFirstDenominator) && readValue(bytes, at, observed.barFirstQuarters) &&
				readValue(bytes, at, observed.barLastNumerator) && readValue(bytes, at, observed.barLastDenominator) &&
				readValue(bytes, at, observed.barLastQuarters) && readValue(bytes, at, observed.keyCount) &&
				readValue(bytes, at, observed.keyFirstRoot) && readValue(bytes, at, observed.keyFirstQuarters) &&
				readValue(bytes, at, observed.keyFirstIntervals) && readValue(bytes, at, observed.chordCount) &&
				readValue(bytes, at, observed.chordFirstRoot) && readValue(bytes, at, observed.chordFirstBass) &&
				readValue(bytes, at, observed.chordFirstIntervals) && readString(bytes, at, observed.chordFirstName) &&
				readValue(bytes, at, observed.chordFirstQuarters) && readValue(bytes, at, observed.chordLastRoot) &&
				readValue(bytes, at, observed.chordLastBass) && readValue(bytes, at, observed.chordLastIntervals) &&
				readString(bytes, at, observed.chordLastName) && readValue(bytes, at, observed.chordLastQuarters) &&
				readValue(bytes, at, observed.concertPitch);
		}

		class Modification final : public ARA::PlugIn::AudioModification
		{
		public:
			using AudioModification::AudioModification;

			std::atomic<float> gain{1.0f};
		};

		// The archive: a header, the musical content the plugin read last, which is the document's own state (empty if
		// the host doesn't store that), modCount, then each modification's gain and id.
		class Controller : public ARA::PlugIn::DocumentController
		{
		public:
			using DocumentController::DocumentController;

			const Observed& observed() const { return m_observed; }
			void markPlaybackRequested() { m_playbackRequested = true; }

			// Audio thread: the preview at that time while the transport plays.
			float regionAt(double seconds) const
			{
				float level = 0.0f;
				for (size_t i = 0; i < m_regions.size(); ++i)
					if (seconds >= m_regions[i].start.load() && seconds < m_regions[i].end.load())
						level += 0.125f * static_cast<float>(i + 1);
				return level;
			}

		protected:
			void didEndEditing() noexcept override
			{
				size_t count = 0;
				for (const auto* sequence : getDocument()->getRegionSequences())
					for (const auto* region : sequence->getPlaybackRegions())
						if (count < m_regions.size())
						{
							m_regions[count].start = region->getStartInPlaybackTime();
							m_regions[count].end = region->getEndInPlaybackTime();
							++count;
						}
			}

			void doUpdateMusicalContextContent(ARA::PlugIn::MusicalContext* context,
				const ARA::ARAContentTimeRange* range, ARA::ContentUpdateScopes /*scopes*/) noexcept override
			{
				try
				{
					if (context == nullptr)
						return;
					Observed next;
					next.updates = m_observed.updates;
					{
						const ARA::PlugIn::HostContentReader<ARA::kARAContentTypeTempoEntries> reader(context, range);
						if (reader && reader.getEventCount() > 0)
						{
							next.tempoCount = static_cast<uint32_t>(reader.getEventCount());
							const ARA::ARAContentTempoEntry first = reader.getDataForEvent(0);
							const ARA::ARAContentTempoEntry last = reader.getDataForEvent(reader.getEventCount() - 1);
							next.tempoFirstSeconds = first.timePosition;
							next.tempoFirstQuarters = first.quarterPosition;
							next.tempoLastSeconds = last.timePosition;
							next.tempoLastQuarters = last.quarterPosition;
						}
					}
					{
						const ARA::PlugIn::HostContentReader<ARA::kARAContentTypeBarSignatures> reader(context, range);
						if (reader && reader.getEventCount() > 0)
						{
							next.barCount = static_cast<uint32_t>(reader.getEventCount());
							const ARA::ARAContentBarSignature first = reader.getDataForEvent(0);
							const ARA::ARAContentBarSignature last = reader.getDataForEvent(reader.getEventCount() - 1);
							next.barFirstNumerator = first.numerator;
							next.barFirstDenominator = first.denominator;
							next.barFirstQuarters = first.position;
							next.barLastNumerator = last.numerator;
							next.barLastDenominator = last.denominator;
							next.barLastQuarters = last.position;
						}
					}
					{
						const ARA::PlugIn::HostContentReader<ARA::kARAContentTypeKeySignatures> reader(context, range);
						if (reader && reader.getEventCount() > 0)
						{
							next.keyCount = static_cast<uint32_t>(reader.getEventCount());
							const ARA::ARAContentKeySignature first = reader.getDataForEvent(0);
							next.keyFirstRoot = first.root;
							next.keyFirstQuarters = first.position;
							std::copy(
								std::begin(first.intervals), std::end(first.intervals), next.keyFirstIntervals.begin());
						}
					}
					{
						const ARA::PlugIn::HostContentReader<ARA::kARAContentTypeSheetChords> reader(context, range);
						if (reader && reader.getEventCount() > 0)
						{
							next.chordCount = static_cast<uint32_t>(reader.getEventCount());
							const ARA::ARAContentChord first = reader.getDataForEvent(0);
							const ARA::ARAContentChord last = reader.getDataForEvent(reader.getEventCount() - 1);
							next.chordFirstRoot = first.root;
							next.chordFirstBass = first.bass;
							std::copy(std::begin(first.intervals), std::end(first.intervals),
								next.chordFirstIntervals.begin());
							next.chordFirstName = first.name != nullptr ? first.name : "";
							next.chordFirstQuarters = first.position;
							next.chordLastRoot = last.root;
							next.chordLastBass = last.bass;
							std::copy(
								std::begin(last.intervals), std::end(last.intervals), next.chordLastIntervals.begin());
							next.chordLastName = last.name != nullptr ? last.name : "";
							next.chordLastQuarters = last.position;
						}
					}
					{
						const ARA::PlugIn::HostContentReader<ARA::kARAContentTypeStaticTuning> reader(context, range);
						if (reader && reader.getEventCount() > 0)
							next.concertPitch = reader.getDataForEvent(0).concertPitchFrequency;
					}
					const bool firstUpdate = m_observed.updates == 0;
					const bool changed = !sameObserved(next, m_observed);
					if (changed || firstUpdate)
						next.updates = m_observed.updates + 1;
					m_observed = std::move(next);
					if (!firstUpdate && changed)
					{
						notifyDocumentDataChanged();
						if (m_playbackRequested)
						{
							if (auto* host = getHostPlaybackController(); host != nullptr)
							{
								host->requestEnableCycle(false);
								host->requestStopPlayback();
							}
							m_playbackRequested = false;
						}
					}
				}
				// NOLINTNEXTLINE(bugprone-empty-catch): the callback is noexcept; the observed content stays as it was
				catch (...)
				{
				}
			}
			void doUpdateAudioSourceContent(ARA::PlugIn::AudioSource* /*source*/,
				const ARA::ARAContentTimeRange* /*range*/, ARA::ContentUpdateScopes /*scopes*/) noexcept override
			{
			}
			void willEnableAudioSourceSamplesAccess(
				ARA::PlugIn::AudioSource* /*source*/, bool /*enable*/) noexcept override
			{
			}
			void didEnableAudioSourceSamplesAccess(
				ARA::PlugIn::AudioSource* /*source*/, bool /*enable*/) noexcept override
			{
			}

			ARA::PlugIn::AudioModification* doCreateAudioModification(ARA::PlugIn::AudioSource* source,
				ARA::ARAAudioModificationHostRef hostRef, const ARA::PlugIn::AudioModification* clone) noexcept override
			{
				return std::make_unique<Modification>(source, hostRef, clone).release(); // the library deletes it
			}

			bool doStoreObjectsToArchive(
				ARA::PlugIn::HostArchiveWriter* writer, const ARA::PlugIn::StoreObjectsFilter* filter) noexcept override
			try
			{
				std::vector<uint8_t> bytes;
				append(bytes, g_archiveMagic);
				append(bytes, g_archiveVersion);
				appendObserved(bytes, filter->shouldStoreDocumentData() ? m_observed : Observed());
				const auto& modifications = filter->getAudioModificationsToStore<Modification>();
				append(bytes, static_cast<uint32_t>(modifications.size()));
				for (const Modification* modification : modifications)
				{
					append(bytes, modification->gain.load());
					appendString(bytes, modification->getPersistentID());
				}
				return bytes.empty() ||
					writer->writeBytesToArchive(0, bytes.size(), static_cast<const uint8_t*>(bytes.data()));
			}
			catch (...)
			{
				return false;
			}

			bool doRestoreObjectsFromArchive(ARA::PlugIn::HostArchiveReader* reader,
				const ARA::PlugIn::RestoreObjectsFilter* filter) noexcept override
			try
			{
				const auto size = static_cast<size_t>(reader->getArchiveSize());
				std::vector<uint8_t> bytes(size);
				if (size > 0 && !reader->readBytesFromArchive(0, size, bytes.data()))
					return false;
				size_t at = 0;
				uint32_t magic = 0;
				uint32_t version = 0;
				if (!readValue(bytes, at, magic) || magic != g_archiveMagic || !readValue(bytes, at, version) ||
					version != g_archiveVersion)
					return false;
				Observed observed;
				if (!readObserved(bytes, at, observed))
					return false;
				uint32_t count = 0;
				if (!readValue(bytes, at, count) || count > 1024)
					return false;
				std::vector<std::pair<float, std::string>> records;
				records.reserve(count);
				for (uint32_t i = 0; i < count; ++i)
				{
					float gain = 1.0f;
					std::string id;
					if (!readValue(bytes, at, gain) || !readString(bytes, at, id))
						return false;
					records.emplace_back(gain, std::move(id));
				}
				if (filter->shouldRestoreDocumentData())
					m_observed = std::move(observed);
				for (const auto& [gain, id] : records)
					if (auto* modification = filter->getAudioModificationToRestoreStateWithID<Modification>(id.c_str()))
					{
						modification->gain = gain;
						notifyAudioModificationContentChanged(
							modification, ARA::ContentUpdateScopes::samplesAreAffected());
					}
				return true;
			}
			catch (...)
			{
				return false;
			}

		private:
			struct Region
			{
				std::atomic<double> start{0.0};
				std::atomic<double> end{0.0};
			};
			std::array<Region, 4> m_regions;
			Observed m_observed;
			bool m_playbackRequested = false;
		};

		class Config : public ARA::PlugIn::FactoryConfig
		{
		public:
			ARA::ARAAPIGeneration getLowestSupportedApiGeneration() const noexcept override
			{
				return ARA::kARAAPIGeneration_2_0_Final;
			}
			const char* getFactoryID() const noexcept override { return "org.gnubase.test.ara.factory"; }
			const char* getPlugInName() const noexcept override { return pluginDescriptor().name; }
			const char* getManufacturerName() const noexcept override { return "GNUbase"; }
			const char* getInformationURL() const noexcept override { return "https://github.com/GNUbase/GNUbase"; }
			const char* getVersion() const noexcept override { return "0.1.0"; }
			const char* getDocumentArchiveID() const noexcept override { return "org.gnubase.test.ara.archive"; }
		};

		const void* araFactory()
		{
			return ARA::PlugIn::PlugInEntry::getPlugInEntry<Config, Controller>()->getFactory();
		}

		class Ara final : public TestPlugin
		{
		public:
			Ara() : TestPlugin({gainParam(), playbackParam()}) {}

			const void* bindToAra(void* controller, int32_t knownRoles, int32_t assignedRoles) override
			{
				return m_extension.bindToARA(
					static_cast<ARA::ARADocumentControllerRef>(controller), knownRoles, assignedRoles);
			}

			void editorShown() override
			{
				const std::vector<Modification*> files = edited();
				for (size_t i = 0; i < std::min<size_t>(files.size(), 2); ++i)
					edit(*files[i], files[i]->gain * 0.5f);
				auto* controller = m_extension.getDocumentController<Controller>();
				if (controller == nullptr || controller->observed().chordCount == 0)
					return;
				ARA::PlugIn::HostPlaybackController* host = controller->getHostPlaybackController();
				if (host == nullptr)
					return;
				if (m_chordShows == 0)
				{
					host->requestSetCycleRange(1.0, 2.0);
					host->requestEnableCycle(true);
					host->requestSetPlaybackPosition(1.5);
					host->requestStartPlayback();
					controller->markPlaybackRequested();
				}
				else if (m_chordShows == 1)
				{
					host->requestEnableCycle(false);
					host->requestStopPlayback();
				}
				++m_chordShows;
			}

			void activate(double sampleRate, uint32_t maxFrames) override
			{
				TestPlugin::activate(sampleRate, maxFrames);
				m_audio.clear();
				m_sampleRate = sampleRate;
				if (m_extension.getPlaybackRenderer() == nullptr || edited().empty())
					return;
				const Modification* modification = edited().front();
				const auto* source = modification->getAudioSource();
				const auto frames = static_cast<size_t>(source->getSampleCount());
				// Not 0, so that what the host leaves out shows.
				m_audio.assign(
					static_cast<size_t>(source->getChannelCount()), std::vector<float>(frames + (2 * g_margin), 1.0f));
				std::vector<void*> buffers;
				buffers.reserve(m_audio.size());
				for (std::vector<float>& channel : m_audio)
					buffers.push_back(channel.data());
				const ARA::PlugIn::HostAudioReader reader(source);
				constexpr auto margin = static_cast<ARA::ARASampleCount>(g_margin);
				bool right = reader.readAudioSamples(-margin, source->getSampleCount() + (2 * margin), buffers.data());
				for (std::vector<float>& channel : m_audio)
				{
					const auto silent = [](float sample) { return sample == 0.0f; };
					right = right && std::all_of(channel.begin(), channel.begin() + margin, silent) &&
						std::all_of(channel.end() - margin, channel.end(), silent);
					channel.erase(channel.end() - margin, channel.end());
					channel.erase(channel.begin(), channel.begin() + margin);
				}
				if (!right)
					m_audio.clear();
			}

		protected:
			void render(const ProcessBlock& block, uint32_t from, uint32_t to) override
			{
				if (m_extension.getEditorRenderer() != nullptr && m_extension.getPlaybackRenderer() == nullptr)
				{
					preview(block, from, to);
					return;
				}
				const float gain = edited().empty() ? 0.0f : edited().front()->gain.load();
				for (uint32_t c = 0; c < block.outputChannels; ++c)
					for (uint32_t i = from; i < to; ++i)
					{
						const int64_t frame = block.position + i;
						const bool heard =
							!m_audio.empty() && frame >= 0 && frame < static_cast<int64_t>(m_audio.front().size());
						const std::vector<float>* channel =
							heard ? &m_audio[std::min<size_t>(c, m_audio.size() - 1)] : nullptr;
						block.outputs[c][i] = channel != nullptr ? (*channel)[static_cast<size_t>(frame)] * gain : 0.0f;
					}
			}

			void paramChanged(uint32_t id, double value) override
			{
				if (std::this_thread::get_id() != m_mainThread)
					return;
				if (id == g_gainId)
				{
					if (const std::vector<Modification*> files = edited(); !files.empty())
						edit(*files.front(), static_cast<float>(value));
				}
				else if (id == g_playbackId)
				{
					requestPlayback(static_cast<int>(std::lround(value)));
				}
			}

		private:
			// An editor renderer adds to its input.
			void preview(const ProcessBlock& block, uint32_t from, uint32_t to)
			{
				const auto* controller = m_extension.getDocumentController<Controller>();
				for (uint32_t i = from; i < to; ++i)
				{
					const float level = block.playing
						? controller->regionAt(static_cast<double>(block.position + i) / m_sampleRate)
						: m_heard.load();
					for (uint32_t c = 0; c < block.outputChannels; ++c)
						block.outputs[c][i] = level + (c < block.inputChannels ? block.inputs[c][i] : 0.0f);
				}
			}

			void requestPlayback(int action)
			{
				auto* controller = m_extension.getDocumentController<Controller>();
				if (controller == nullptr)
					return;
				ARA::PlugIn::HostPlaybackController* host = controller->getHostPlaybackController();
				if (host == nullptr)
					return;
				switch (action)
				{
				case 1:
					host->requestStartPlayback();
					break;
				case 2:
					host->requestStopPlayback();
					break;
				case 3:
					host->requestSetPlaybackPosition(1.5);
					break;
				case 4:
					host->requestSetCycleRange(1.0, 2.0);
					break;
				case 5:
					host->requestEnableCycle(true);
					break;
				case 6:
					host->requestEnableCycle(false);
					break;
				default:
					break;
				}
			}

			// The files it has, in the order the host gave them.
			std::vector<Modification*> edited() const
			{
				std::vector<Modification*> files;
				if (const auto* playback = m_extension.getPlaybackRenderer())
					for (const auto* region : playback->getPlaybackRegions())
						files.push_back(region->getAudioModification<Modification>());
				else if (const auto* editor = m_extension.getEditorRenderer())
					for (const auto* region : editor->getPlaybackRegions())
						files.push_back(region->getAudioModification<Modification>());
				return files;
			}

			void edit(Modification& modification, float gain)
			{
				modification.gain = gain;
				m_heard = gain;
				m_extension.getDocumentController()->notifyAudioModificationContentChanged(
					&modification, ARA::ContentUpdateScopes::samplesAreAffected());
			}

			static ParamInfo gainParam()
			{
				ParamInfo info;
				info.id = g_gainId;
				info.name = "Gain";
				info.maxValue = 2.0;
				info.defaultValue = 1.0;
				return info;
			}

			static ParamInfo playbackParam()
			{
				ParamInfo info;
				info.id = g_playbackId;
				info.name = "Playback";
				info.maxValue = 6.0;
				info.defaultValue = 0.0;
				info.stepped = true;
				return info;
			}

			const std::thread::id m_mainThread = std::this_thread::get_id();
			ARA::PlugIn::PlugInExtension m_extension;
			std::vector<std::vector<float>> m_audio;
			double m_sampleRate = 48000.0;
			std::atomic<float> m_heard{0.0f}; // the gain it set last
			int m_chordShows = 0;
		};
	}

	const Descriptor& pluginDescriptor()
	{
		static const Descriptor descriptor{"org.gnubase.test.ara", "GNUbase Test ARA",
			"Edits an audio source through ARA: a gain", false, false, false, false, araFactory};
		return descriptor;
	}

	std::unique_ptr<TestPlugin> createPlugin(Host& /*host*/)
	{
		return std::make_unique<Ara>();
	}
}
