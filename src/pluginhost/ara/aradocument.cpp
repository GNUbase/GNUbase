// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginhost/ara/aradocument.h"

#include "engine/audiofile/audiofile.h"
#include "platform/log.h"
#include "plugin/sourceedits.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <exception>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace gnubase::pluginhost::ara
{
	namespace
	{
		constexpr ARA::ARAAPIGeneration g_oldestGeneration = ARA::kARAAPIGeneration_2_0_Final;
		constexpr ARA::ARAAPIGeneration g_newestGeneration = ARA::kARAAPIGeneration_2_3_Final;
		constexpr ARA::ARAPlugInInstanceRoleFlags g_editingRoles =
			ARA::kARAEditorRendererRole | ARA::kARAEditorViewRole;
		constexpr ARA::ARAPlugInInstanceRoleFlags g_roles = ARA::kARAPlaybackRendererRole | g_editingRoles;

		// The id of the audio in edits that don't name it: they are saved with the archive's id and a zero byte before
		// them, or if the audio had another id, with a line feed and that between the two.
		constexpr std::string_view g_usualSource = "audio";

		std::string modificationOf(const std::string& source)
		{
			return source + "/edit";
		}

		// A plugin that checks its host's calls reports a wrong one here.
		void ARA_CALL failedAssertion(
			ARA::ARAAssertCategory category, const void* /*problematicArgument*/, const char* diagnosis)
		{
			logging::error("ARA: the plugin refuses a call of its host ({}): {}", static_cast<int>(category),
				diagnosis != nullptr ? diagnosis : "");
		}

		ARA::ARAAssertFunction g_assertion = failedAssertion;

		// How many documents use each factory, which is initialized once. Main thread only.
		std::map<const ARA::ARAFactory*, int>& uses()
		{
			static std::map<const ARA::ARAFactory*, int> counts;
			return counts;
		}

		struct AudioReader
		{
			std::unique_ptr<engine::AudioFileReader> file;
			size_t channels = 0;
			bool doubles = false;
			std::vector<float> frames;
		};

		struct ArchiveReader
		{
			std::string id;
			const uint8_t* data = nullptr;
			size_t size = 0;
		};

		// The ARA API's references to what the host made are opaque pointers.
		template <typename Ref, typename Object> Ref refTo(Object* object)
		{
			return reinterpret_cast<Ref>(object);
		}

		template <typename Object, typename Ref> Object& objectOf(Ref ref)
		{
			return *reinterpret_cast<Object*>(ref);
		}

		template <typename Sample>
		void deinterleave(const std::vector<float>& from, size_t channels, size_t count, void* const to[])
		{
			for (size_t c = 0; c < channels; ++c)
			{
				auto* out = static_cast<Sample*>(to[c]);
				for (size_t i = 0; i < count; ++i)
					out[i] = static_cast<Sample>(from[(i * channels) + c]);
			}
		}
	}

	namespace
	{
		bool validMusicalContent(const plugin::MusicalContent& content)
		{
			if (content.tempo.size() < 2 || !(content.concertPitch > 0.0f) || !std::isfinite(content.concertPitch) ||
				!std::isfinite(content.startSeconds))
				return false;
			for (size_t i = 0; i < content.tempo.size(); ++i)
			{
				const plugin::MusicalTempoEntry& entry = content.tempo[i];
				if (!std::isfinite(entry.seconds) || !std::isfinite(entry.quarters))
					return false;
				if (i > 0 &&
					(entry.seconds <= content.tempo[i - 1].seconds || entry.quarters <= content.tempo[i - 1].quarters))
					return false;
			}
			if (content.tempo.front().quarters != 0.0)
				return false;
			if (content.bars.empty() || content.bars.front().quarters != 0.0)
				return false;
			for (size_t i = 0; i < content.bars.size(); ++i)
			{
				const plugin::MusicalBarSignature& bar = content.bars[i];
				if (bar.numerator <= 0 || bar.denominator <= 0 || !std::isfinite(bar.quarters))
					return false;
				if (i > 0 && bar.quarters <= content.bars[i - 1].quarters)
					return false;
			}
			for (size_t i = 0; i < content.keys.size(); ++i)
				if (!std::isfinite(content.keys[i].quarters) ||
					(i > 0 && content.keys[i].quarters <= content.keys[i - 1].quarters))
					return false;
			for (size_t i = 0; i < content.chords.size(); ++i)
				if (!std::isfinite(content.chords[i].quarters) ||
					(i > 0 && content.chords[i].quarters <= content.chords[i - 1].quarters))
					return false;
			return true;
		}

		// The content reader of one ARA content type, built when the plugin asks for it.
		struct ContentReader
		{
			enum class Kind : uint8_t
			{
				None,
				Tempo,
				Bars,
				Tuning,
				Keys,
				Chords,
			};

			Kind kind = Kind::None;
			std::vector<ARA::ARAContentTempoEntry> tempo;
			std::vector<ARA::ARAContentBarSignature> bars;
			std::vector<ARA::ARAContentTuning> tuning;
			std::vector<ARA::ARAContentKeySignature> keys;
			std::vector<ARA::ARAContentChord> chords;
			std::vector<std::string> names; // the chord names that chords point to

			ARA::ARAInt32 count() const
			{
				switch (kind)
				{
				case Kind::Tempo:
					return static_cast<ARA::ARAInt32>(tempo.size());
				case Kind::Bars:
					return static_cast<ARA::ARAInt32>(bars.size());
				case Kind::Tuning:
					return static_cast<ARA::ARAInt32>(tuning.size());
				case Kind::Keys:
					return static_cast<ARA::ARAInt32>(keys.size());
				case Kind::Chords:
					return static_cast<ARA::ARAInt32>(chords.size());
				default:
					return 0;
				}
			}

			const void* data(ARA::ARAInt32 index) const
			{
				switch (kind)
				{
				case Kind::Tempo:
					return index >= 0 && static_cast<size_t>(index) < tempo.size() ? &tempo[static_cast<size_t>(index)]
																				   : nullptr;
				case Kind::Bars:
					return index >= 0 && static_cast<size_t>(index) < bars.size() ? &bars[static_cast<size_t>(index)]
																				  : nullptr;
				case Kind::Tuning:
					return !tuning.empty() && index == 0 ? &tuning.front() : nullptr;
				case Kind::Keys:
					return index >= 0 && static_cast<size_t>(index) < keys.size() ? &keys[static_cast<size_t>(index)]
																				  : nullptr;
				case Kind::Chords:
					return index >= 0 && static_cast<size_t>(index) < chords.size()
						? &chords[static_cast<size_t>(index)]
						: nullptr;
				default:
					return nullptr;
				}
			}
		};
	}

	struct Document::Source
	{
		explicit Source(plugin::AudioSource file) : audio(std::move(file)) {}

		const plugin::AudioSource audio;
		const std::string modificationId = modificationOf(audio.id);
		ARA::ARAAudioSourceRef source = nullptr;
		ARA::ARAAudioModificationRef modification = nullptr;
		ARA::ARAPlaybackRegionRef region = nullptr;
		// Edits whose archive says something else here, though nobody edited them, and what the plugin saves of them:
		// as long as it saves that, save gives back the edits. The audio may have had another id in the document they
		// come from, and of several files each one's archive has the document's state, which may be another file's.
		std::vector<uint8_t> loaded;
		std::vector<uint8_t> unchanged;
	};

	// What the plugin calls: the audio files, the archives, the project's musical content and its change
	// notifications; the plugin's playback requests go to the host's transport.
	class Document::Host final : public ARA::Host::AudioAccessControllerInterface,
								 public ARA::Host::ArchivingControllerInterface,
								 public ARA::Host::ContentAccessControllerInterface,
								 public ARA::Host::ModelUpdateControllerInterface,
								 public ARA::Host::PlaybackControllerInterface
	{
	public:
		Host(std::function<void()> edited, std::function<void(const plugin::PlaybackRequest&)> playback)
			: m_onEdited(std::move(edited)), m_onPlayback(std::move(playback)), m_instance(this, this, this, this, this)
		{
		}

		const ARA::ARADocumentControllerHostInstance* instance() const { return &m_instance; }

		// Whether the plugin reported a change since the last call.
		bool takeEdited() { return std::exchange(m_edited, false); }
		void announceEdited() const { m_onEdited(); }

		// AudioAccessControllerInterface, any thread
		ARA::ARAAudioReaderHostRef createAudioReaderForSource(
			ARA::ARAAudioSourceHostRef source, bool use64BitSamples) noexcept override
		{
			try
			{
				const plugin::AudioSource& audio = objectOf<Source>(source).audio;
				auto reader = std::make_unique<AudioReader>();
				reader->file = engine::AudioFileReader::open(audio.path);
				reader->channels = static_cast<size_t>(reader->file->info().channels);
				reader->doubles = use64BitSamples;
				if (reader->channels != audio.channelCount)
					return nullptr;
				return refTo<ARA::ARAAudioReaderHostRef>(reader.release());
			}
			catch (const std::exception& error)
			{
				logging::error("ARA: cannot read the audio file: {}", error.what());
				return nullptr;
			}
		}

		bool readAudioSamples(ARA::ARAAudioReaderHostRef ref, ARA::ARASamplePosition position,
			ARA::ARASampleCount count, void* const buffers[]) noexcept override
		{
			auto& reader = objectOf<AudioReader>(ref);
			count = std::max<ARA::ARASampleCount>(count, 0);
			const auto wanted = static_cast<size_t>(count);
			bool complete = true;
			try
			{
				reader.frames.assign(wanted * reader.channels, 0.0f);
				// Beyond the file's start and end the audio is silent, which is no error.
				const int64_t frames = reader.file->info().frames;
				const int64_t first = std::max<int64_t>(position, 0);
				const int64_t end = position < frames - count ? position + count : frames;
				if (first < end)
				{
					const auto inFile = static_cast<size_t>(end - first);
					reader.file->seek(first);
					complete = reader.file->read(
								   reader.frames.data() + (static_cast<size_t>(first - position) * reader.channels),
								   inFile) == inFile;
				}
			}
			catch (const std::exception&)
			{
				complete = false; // the plugin gets silence and learns that the read failed
			}
			if (reader.doubles)
				deinterleave<double>(reader.frames, reader.channels, wanted, buffers);
			else
				deinterleave<float>(reader.frames, reader.channels, wanted, buffers);
			return complete;
		}

		void destroyAudioReader(ARA::ARAAudioReaderHostRef ref) noexcept override
		{
			const std::unique_ptr<AudioReader> reader(&objectOf<AudioReader>(ref));
		}

		// ArchivingControllerInterface
		ARA::ARASize getArchiveSize(ARA::ARAArchiveReaderHostRef ref) noexcept override
		{
			return objectOf<ArchiveReader>(ref).size;
		}

		bool readBytesFromArchive(ARA::ARAArchiveReaderHostRef ref, ARA::ARASize position, ARA::ARASize length,
			ARA::ARAByte buffer[]) noexcept override
		{
			const auto& archive = objectOf<ArchiveReader>(ref);
			if (position > archive.size || length > archive.size - position)
			{
				std::memset(buffer, 0, length);
				return false;
			}
			if (length != 0)
				std::memcpy(buffer, archive.data + position, length);
			return true;
		}

		bool writeBytesToArchive(ARA::ARAArchiveWriterHostRef ref, ARA::ARASize position, ARA::ARASize length,
			const ARA::ARAByte buffer[]) noexcept override
		{
			auto& data = objectOf<std::vector<uint8_t>>(ref);
			const size_t start = m_archiveStart + position;
			try
			{
				if (data.size() < start + length)
					data.resize(start + length);
			}
			catch (const std::exception&)
			{
				return false;
			}
			if (length != 0)
				std::memcpy(data.data() + start, buffer, length);
			return true;
		}

		void notifyDocumentArchivingProgress(float /*value*/) noexcept override {}
		void notifyDocumentUnarchivingProgress(float /*value*/) noexcept override {}

		ARA::ARAPersistentID getDocumentArchiveID(ARA::ARAArchiveReaderHostRef ref) noexcept override
		{
			return objectOf<ArchiveReader>(ref).id.c_str();
		}

		// Where the plugin's own bytes start in the vector that writeBytesToArchive fills.
		void setArchiveStart(size_t start) { m_archiveStart = start; }

		// ModelUpdateControllerInterface: from within notifyModelUpdates.
		void notifyAudioSourceAnalysisProgress(ARA::ARAAudioSourceHostRef /*source*/,
			ARA::ARAAnalysisProgressState /*state*/, float /*value*/) noexcept override
		{
		}
		void notifyAudioSourceContentChanged(ARA::ARAAudioSourceHostRef /*source*/,
			const ARA::ARAContentTimeRange* /*range*/, ARA::ContentUpdateScopes /*scope*/) noexcept override
		{
			m_edited = true; // the analysis, which the plugin saves with its edits
		}
		void notifyAudioModificationContentChanged(ARA::ARAAudioModificationHostRef /*modification*/,
			const ARA::ARAContentTimeRange* /*range*/, ARA::ContentUpdateScopes /*scope*/) noexcept override
		{
			m_edited = true;
		}
		void notifyPlaybackRegionContentChanged(ARA::ARAPlaybackRegionHostRef /*region*/,
			const ARA::ARAContentTimeRange* /*range*/, ARA::ContentUpdateScopes /*scope*/) noexcept override
		{
			m_edited = true;
		}
		void notifyDocumentDataChanged() noexcept override { m_edited = true; }

		void setMusicalContent(const plugin::MusicalContent& content) { m_musical = content; }
		bool hasMusicalContent() const { return !m_musical.tempo.empty(); }

		// ContentAccessControllerInterface
		bool isMusicalContextContentAvailable(
			ARA::ARAMusicalContextHostRef /*context*/, ARA::ARAContentType type) noexcept override
		{
			switch (type)
			{
			case ARA::kARAContentTypeTempoEntries:
				return m_musical.tempo.size() >= 2;
			case ARA::kARAContentTypeBarSignatures:
				return !m_musical.bars.empty();
			case ARA::kARAContentTypeStaticTuning:
				return m_musical.concertPitch > 0.0f;
			case ARA::kARAContentTypeKeySignatures:
				return !m_musical.keys.empty();
			case ARA::kARAContentTypeSheetChords:
				return !m_musical.chords.empty();
			default:
				return false;
			}
		}
		ARA::ARAContentGrade getMusicalContextContentGrade(
			ARA::ARAMusicalContextHostRef context, ARA::ARAContentType type) noexcept override
		{
			return isMusicalContextContentAvailable(context, type) ? ARA::kARAContentGradeAdjusted
																   : ARA::kARAContentGradeInitial;
		}
		ARA::ARAContentReaderHostRef createMusicalContextContentReader(ARA::ARAMusicalContextHostRef /*context*/,
			ARA::ARAContentType type, const ARA::ARAContentTimeRange* /*range*/) noexcept override
		{
			try
			{
				auto reader = std::make_unique<ContentReader>();
				switch (type)
				{
				case ARA::kARAContentTypeTempoEntries:
					reader->kind = ContentReader::Kind::Tempo;
					// The region is at 0 s on the plugin's timeline, which is the clip's first frame at startSeconds.
					for (const plugin::MusicalTempoEntry& entry : m_musical.tempo)
						reader->tempo.push_back({entry.seconds - m_musical.startSeconds, entry.quarters});
					break;
				case ARA::kARAContentTypeBarSignatures:
					reader->kind = ContentReader::Kind::Bars;
					for (const plugin::MusicalBarSignature& bar : m_musical.bars)
						reader->bars.push_back({bar.numerator, bar.denominator, bar.quarters});
					break;
				case ARA::kARAContentTypeStaticTuning:
				{
					reader->kind = ContentReader::Kind::Tuning;
					ARA::ARAContentTuning tuning{};
					tuning.concertPitchFrequency = m_musical.concertPitch;
					tuning.root = 0;
					tuning.name = nullptr;
					reader->tuning.push_back(tuning);
					break;
				}
				case ARA::kARAContentTypeKeySignatures:
				{
					reader->kind = ContentReader::Kind::Keys;
					for (const plugin::MusicalKeySignature& key : m_musical.keys)
					{
						ARA::ARAContentKeySignature out{};
						out.root = key.root;
						std::copy(key.intervals.begin(), key.intervals.end(), out.intervals);
						out.name = nullptr;
						out.position = key.quarters;
						reader->keys.push_back(out);
					}
					break;
				}
				case ARA::kARAContentTypeSheetChords:
				{
					reader->kind = ContentReader::Kind::Chords;
					std::vector<std::string> names;
					names.reserve(m_musical.chords.size());
					for (const plugin::MusicalChord& chord : m_musical.chords)
					{
						names.push_back(chord.name);
						ARA::ARAContentChord out{};
						out.root = chord.root;
						out.bass = chord.bass;
						std::copy(chord.intervals.begin(), chord.intervals.end(), out.intervals);
						out.name = nullptr;
						out.position = chord.quarters;
						reader->chords.push_back(out);
					}
					// ARA requires the names to outlive the reader's data: keep their strings with the reader.
					reader->names = std::move(names);
					for (size_t i = 0; i < reader->names.size(); ++i)
						if (!reader->names[i].empty())
							reader->chords[i].name = reader->names[i].c_str();
					break;
				}
				default:
					return nullptr;
				}
				return refTo<ARA::ARAContentReaderHostRef>(reader.release());
			}
			catch (const std::exception&)
			{
				return nullptr;
			}
		}
		bool isAudioSourceContentAvailable(
			ARA::ARAAudioSourceHostRef /*source*/, ARA::ARAContentType /*type*/) noexcept override
		{
			return false;
		}
		ARA::ARAContentGrade getAudioSourceContentGrade(
			ARA::ARAAudioSourceHostRef /*source*/, ARA::ARAContentType /*type*/) noexcept override
		{
			return ARA::kARAContentGradeInitial;
		}
		ARA::ARAContentReaderHostRef createAudioSourceContentReader(ARA::ARAAudioSourceHostRef /*source*/,
			ARA::ARAContentType /*type*/, const ARA::ARAContentTimeRange* /*range*/) noexcept override
		{
			return nullptr;
		}
		ARA::ARAInt32 getContentReaderEventCount(ARA::ARAContentReaderHostRef ref) noexcept override
		{
			return ref != nullptr ? objectOf<ContentReader>(ref).count() : 0;
		}
		const void* getContentReaderDataForEvent(
			ARA::ARAContentReaderHostRef ref, ARA::ARAInt32 eventIndex) noexcept override
		{
			return ref != nullptr ? objectOf<ContentReader>(ref).data(eventIndex) : nullptr;
		}
		void destroyContentReader(ARA::ARAContentReaderHostRef ref) noexcept override
		{
			if (ref == nullptr)
				return;
			const std::unique_ptr<ContentReader> reader(&objectOf<ContentReader>(ref));
		}

		// PlaybackControllerInterface
		void requestStartPlayback() noexcept override
		{
			request(plugin::PlaybackRequest{plugin::PlaybackAction::Start});
		}
		void requestStopPlayback() noexcept override { request(plugin::PlaybackRequest{plugin::PlaybackAction::Stop}); }
		void requestSetPlaybackPosition(ARA::ARATimePosition timePosition) noexcept override
		{
			plugin::PlaybackRequest play;
			play.action = plugin::PlaybackAction::SetPosition;
			play.position = timePosition + m_musical.startSeconds;
			request(play);
		}
		void requestSetCycleRange(ARA::ARATimePosition startTime, ARA::ARATimeDuration duration) noexcept override
		{
			plugin::PlaybackRequest play;
			play.action = plugin::PlaybackAction::SetCycleRange;
			play.position = startTime + m_musical.startSeconds;
			play.duration = duration;
			request(play);
		}
		void requestEnableCycle(bool enable) noexcept override
		{
			plugin::PlaybackRequest play;
			play.action = plugin::PlaybackAction::EnableCycle;
			play.enable = enable;
			request(play);
		}

	private:
		void request(const plugin::PlaybackRequest& play) const noexcept
		{
			if (!m_onPlayback)
				return;
			try
			{
				m_onPlayback(play);
			}
			// NOLINTNEXTLINE(bugprone-empty-catch): the callback is noexcept; a failed request leaves the transport
			catch (...)
			{
			}
		}

		const std::function<void()> m_onEdited;
		const std::function<void(const plugin::PlaybackRequest&)> m_onPlayback;
		plugin::MusicalContent m_musical;
		ARA::Host::DocumentControllerHostInstance m_instance;
		size_t m_archiveStart = 0;
		bool m_edited = false;
	};

	Document::Document(const ARA::ARAFactory& factory, std::unique_ptr<Host> host)
		: m_factory(factory), m_host(std::move(host))
	{
	}

	std::unique_ptr<Document> Document::open(const ARA::ARAFactory& factory,
		const std::vector<plugin::AudioSource>& sources, bool editing, const Bind& bind, std::function<void()> edited,
		std::function<void(const plugin::PlaybackRequest&)> playback)
	{
		if (factory.lowestSupportedApiGeneration > g_newestGeneration ||
			factory.highestSupportedApiGeneration < g_oldestGeneration)
		{
			logging::error("ARA: the plugin supports no version of ARA 2 that GNUbase does");
			return nullptr;
		}
		std::unique_ptr<Document> document(
			new Document(factory, std::make_unique<Host>(std::move(edited), std::move(playback))));
		if (sources.empty() || !document->create(sources, editing, bind))
			return nullptr;
		return document;
	}

	bool Document::create(const std::vector<plugin::AudioSource>& sources, bool editing, const Bind& bind)
	{
		try
		{
			for (const plugin::AudioSource& source : sources)
			{
				const engine::AudioFileInfo info = engine::AudioFileReader::open(source.path)->info();
				if (info.channels != static_cast<int>(source.channelCount) || info.sampleRate != source.sampleRate ||
					info.frames != static_cast<int64_t>(source.frames))
				{
					logging::error("ARA: the audio file has another format than the engine says");
					return false;
				}
			}
		}
		catch (const std::exception& error)
		{
			logging::error("ARA: cannot read the audio file: {}", error.what());
			return false;
		}
		auto& factories = uses();
		if (factories[&m_factory]++ == 0)
		{
			const ARA::SizedStruct<ARA_STRUCT_MEMBER(ARAInterfaceConfiguration, assertFunctionAddress)> configuration =
				{std::min(g_newestGeneration, m_factory.highestSupportedApiGeneration), &g_assertion};
			m_factory.initializeARAWithConfiguration(&configuration);
		}
		m_factoryUses = &factories;

		const ARA::Host::Properties<ARA_STRUCT_MEMBER(ARADocumentProperties, name)> documentProperties = {
			sources.front().name.c_str()};
		const ARA::ARADocumentControllerInstance* controller =
			m_factory.createDocumentControllerWithDocument(m_host->instance(), &documentProperties);
		if (controller == nullptr)
		{
			logging::error("ARA: the plugin made no document");
			return false;
		}
		m_controller = std::make_unique<ARA::Host::DocumentController>(controller);
		m_plays = !editing;
		m_instance = bind(m_controller->getRef(), g_roles, editing ? g_editingRoles : g_roles);
		if (m_instance == nullptr || (m_plays && m_instance->playbackRendererInterface == nullptr))
		{
			logging::error("ARA: the plugin takes no document");
			return false;
		}

		const char* const name = sources.front().name.c_str();
		m_controller->beginEditing();
		const ARA::Host::Properties<ARA_STRUCT_MEMBER(ARAMusicalContextProperties, color)> contextProperties = {
			name, 0, nullptr};
		m_context = m_controller->createMusicalContext(refTo<ARA::ARAMusicalContextHostRef>(this), &contextProperties);
		const ARA::Host::Properties<ARA_STRUCT_MEMBER(ARARegionSequenceProperties, color)> sequenceProperties = {
			name, 0, m_context, nullptr};
		m_sequence =
			m_controller->createRegionSequence(refTo<ARA::ARARegionSequenceHostRef>(this), &sequenceProperties);
		for (const plugin::AudioSource& audio : sources)
		{
			Source& made = *m_sources.emplace_back(std::make_unique<Source>(audio));
			const ARA::Host::Properties<ARA_STRUCT_MEMBER(ARAAudioSourceProperties, channelArrangement)>
				sourceProperties = {audio.name.c_str(), made.audio.id.c_str(),
					static_cast<ARA::ARASampleCount>(audio.frames), audio.sampleRate,
					static_cast<ARA::ARAChannelCount>(audio.channelCount), ARA::kARAFalse,
					ARA::kARAChannelArrangementUndefined, nullptr};
			made.source = m_controller->createAudioSource(refTo<ARA::ARAAudioSourceHostRef>(&made), &sourceProperties);
			const ARA::Host::Properties<ARA_STRUCT_MEMBER(ARAAudioModificationProperties, persistentID)>
				modificationProperties = {audio.name.c_str(), made.modificationId.c_str()};
			made.modification = m_controller->createAudioModification(
				made.source, refTo<ARA::ARAAudioModificationHostRef>(&made), &modificationProperties);
			place(made, 0.0); // until the first musical content
		}
		m_controller->endEditing();
		std::vector<ARA::ARAPlaybackRegionRef> regions;
		for (const std::unique_ptr<Source>& each : m_sources)
		{
			m_controller->enableAudioSourceSamplesAccess(each->source, true);
			if (m_plays)
				ARA::Host::PlaybackRenderer(m_instance).addPlaybackRegion(each->region);
			if (ARA::Host::EditorRenderer renderer(m_instance); renderer.isProvided())
				renderer.addPlaybackRegion(each->region);
			regions.push_back(each->region);
		}
		if (ARA::Host::EditorView view(m_instance); view.isProvided())
		{
			const ARA::SizedStruct<ARA_STRUCT_MEMBER(ARAViewSelection, timeRange)> selection = {
				regions.size(), regions.data(), 0U, nullptr, nullptr};
			view.notifySelection(&selection); // the editor shows the audio
		}
		return true;
	}

	void Document::place(Source& source, double seconds) const
	{
		const double length = static_cast<double>(source.audio.frames) / source.audio.sampleRate;
		const ARA::Host::Properties<ARA_STRUCT_MEMBER(ARAPlaybackRegionProperties, color)> properties = {
			ARA::kARAPlaybackTransformationNoChanges, 0.0, length, seconds, length, m_context, m_sequence,
			source.audio.name.c_str(), nullptr};
		if (source.region == nullptr)
			source.region = m_controller->createPlaybackRegion(
				source.modification, refTo<ARA::ARAPlaybackRegionHostRef>(&source), &properties);
		else
			m_controller->updatePlaybackRegionProperties(source.region, &properties);
	}

	Document::~Document()
	{
		if (m_controller)
		{
			if (!m_sources.empty())
			{
				for (const std::unique_ptr<Source>& each : m_sources)
				{
					if (m_plays)
						ARA::Host::PlaybackRenderer(m_instance).removePlaybackRegion(each->region);
					if (ARA::Host::EditorRenderer renderer(m_instance); renderer.isProvided())
						renderer.removePlaybackRegion(each->region);
					m_controller->enableAudioSourceSamplesAccess(each->source, false);
				}
				m_controller->beginEditing();
				for (const std::unique_ptr<Source>& each : m_sources)
				{
					m_controller->destroyPlaybackRegion(each->region);
					m_controller->destroyAudioModification(each->modification);
					m_controller->destroyAudioSource(each->source);
				}
				m_controller->destroyRegionSequence(m_sequence);
				m_controller->destroyMusicalContext(m_context);
				m_controller->endEditing();
			}
			m_controller->destroyDocumentController();
		}
		if (m_factoryUses == nullptr)
			return;
		const auto factory = m_factoryUses->find(&m_factory);
		if (factory != m_factoryUses->end() && --factory->second == 0)
		{
			m_factory.uninitializeARA();
			m_factoryUses->erase(factory);
		}
	}

	bool Document::save(std::vector<uint8_t>& data)
	{
		std::vector<std::vector<uint8_t>> edits(m_sources.size());
		for (size_t i = 0; i < m_sources.size(); ++i)
		{
			Source& source = *m_sources[i];
			if (!store(source, edits[i]))
				return false;
			if (!source.loaded.empty() && edits[i] == source.unchanged)
				edits[i] = source.loaded;
		}
		data = edits.size() == 1 ? std::move(edits.front()) : plugin::packEdits(edits);
		return true;
	}

	bool Document::store(Source& source, std::vector<uint8_t>& data)
	{
		const std::string_view id = m_factory.documentArchiveID;
		data.assign(id.begin(), id.end());
		if (source.audio.id != g_usualSource)
		{
			data.push_back('\n');
			data.insert(data.end(), source.audio.id.begin(), source.audio.id.end());
		}
		data.push_back(0);
		m_host->setArchiveStart(data.size());
		// Also what the plugin keeps for the document as a whole, as the clip's edits are a document of their own when
		// they are played.
		const ARA::SizedStruct<ARA_STRUCT_MEMBER(ARAStoreObjectsFilter, audioModificationRefs)> filter = {
			ARA::kARATrue, 1U, &source.source, 1U, &source.modification};
		return m_controller->storeObjectsToArchive(
			refTo<ARA::ARAArchiveWriterHostRef>(&data), m_sources.size() == 1 ? nullptr : &filter);
	}

	bool Document::readable(const std::vector<uint8_t>& data) const
	{
		const auto end = std::find_if(data.begin(), data.end(), [](uint8_t each) { return each == 0 || each == '\n'; });
		if (std::find(end, data.end(), uint8_t{0}) == data.end())
			return false;
		const std::string id(data.begin(), end);
		bool known = id == m_factory.documentArchiveID;
		for (ARA::ARASize i = 0; !known && i < m_factory.compatibleDocumentArchiveIDsCount; ++i)
			known = id == m_factory.compatibleDocumentArchiveIDs[i];
		return known;
	}

	bool Document::restore(Source& source, const std::vector<uint8_t>& data, bool document)
	{
		const auto header = std::find(data.begin(), data.end(), uint8_t{0});
		const auto line = std::find(data.begin(), header, uint8_t{'\n'});
		const std::string from = line == header ? std::string(g_usualSource) : std::string(line + 1, header);
		ArchiveReader archive;
		archive.id.assign(data.begin(), line);
		const auto start = static_cast<size_t>(header - data.begin()) + 1;
		archive.data = data.data() + start;
		archive.size = data.size() - start;
		const bool renamed = from != source.audio.id;
		source.loaded = renamed || m_sources.size() > 1 ? data : std::vector<uint8_t>();
		source.unchanged.clear();
		const std::string fromModification = modificationOf(from);
		const ARA::ARAPersistentID archivedSource = from.c_str();
		const ARA::ARAPersistentID currentSource = source.audio.id.c_str();
		const ARA::ARAPersistentID archivedModification = fromModification.c_str();
		const ARA::ARAPersistentID currentModification = source.modificationId.c_str();
		const ARA::SizedStruct<ARA_STRUCT_MEMBER(ARARestoreObjectsFilter, audioModificationCurrentIDs)> filter = {
			document ? ARA::kARATrue : ARA::kARAFalse, 1U, &archivedSource, &currentSource, 1U, &archivedModification,
			&currentModification};
		return m_controller->restoreObjectsFromArchive(
			refTo<ARA::ARAArchiveReaderHostRef>(&archive), m_sources.size() == 1 && !renamed ? nullptr : &filter);
	}

	bool Document::load(const uint8_t* data, size_t size)
	{
		std::vector<std::vector<uint8_t>> edits;
		if (m_sources.size() == 1)
			edits.emplace_back(data, data + size);
		else if (std::optional<std::vector<std::vector<uint8_t>>> each =
					 plugin::unpackEdits(data, size, m_sources.size()))
			edits = std::move(*each);
		const auto missing = [this](const std::vector<uint8_t>& each) { return m_sources.size() > 1 && each.empty(); };
		if (edits.empty() ||
			!std::all_of(edits.begin(), edits.end(),
				[&](const std::vector<uint8_t>& each) { return missing(each) || readable(each); }))
			return false;
		// What the plugin keeps for the document as a whole is that of the first file with edits, and ARA wants it to
		// come last. In a document that had edits before, it stays as it is if only some files get others.
		const bool whole = std::exchange(m_fresh, false) || std::none_of(edits.begin(), edits.end(), missing);
		const auto first = static_cast<size_t>(std::find_if_not(edits.begin(), edits.end(), missing) - edits.begin());
		// The other files get that state too, which is no edit of theirs.
		bool restored = true;
		for (size_t i = 0; whole && i < m_sources.size(); ++i)
			if (Source& source = *m_sources[i]; missing(edits[i]))
			{
				source.unchanged.clear();
				restored = store(source, source.loaded) && restored;
			}
		m_controller->beginEditing();
		for (size_t i = m_sources.size(); i-- > 0;)
			if (!missing(edits[i]))
				restored = restore(*m_sources[i], edits[i], whole && i == first) && restored;
		// Restoring edits can replace the plugin's musical context with the one in the archive: give it the project's
		// again in the same editing session.
		if (m_host->hasMusicalContent())
			m_controller->updateMusicalContextContent(
				m_context, nullptr, ARA::ContentUpdateScopes::everythingIsAffected());
		m_controller->endEditing();
		// What the plugin reports about the restored edits and the content is no edit.
		m_controller->notifyModelUpdates();
		static_cast<void>(m_host->takeEdited());
		for (const std::unique_ptr<Source>& each : m_sources)
			if (!each->loaded.empty() && each->unchanged.empty() && !store(*each, each->unchanged))
				each->loaded.clear();
		return restored;
	}

	bool Document::setMusicalContent(const plugin::MusicalContent& content)
	{
		if (!m_controller || m_context == nullptr || !validMusicalContent(content) ||
			(!content.places.empty() && content.places.size() != m_sources.size()))
			return false;
		// First pass on what the plugin reported before: that was a real edit, not one of the content below.
		update();
		m_host->setMusicalContent(content);
		m_controller->beginEditing();
		m_controller->updateMusicalContextContent(m_context, nullptr, ARA::ContentUpdateScopes::everythingIsAffected());
		for (size_t i = 0; i < content.places.size(); ++i)
			place(*m_sources[i], content.places[i] - content.startSeconds);
		m_controller->endEditing();
		// What the plugin reports about new content is no edit.
		m_controller->notifyModelUpdates();
		static_cast<void>(m_host->takeEdited());
		return true;
	}

	void Document::update()
	{
		m_controller->notifyModelUpdates();
		if (!m_host->takeEdited())
			return;
		m_fresh = false;
		m_host->announceEdited();
	}
}
