// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginhost/ara/aradocument.h"

#include "engine/audiofile/audiofile.h"
#include "platform/log.h"

#include <algorithm>
#include <cstring>
#include <exception>
#include <string_view>
#include <utility>

namespace gnubase::pluginhost::ara
{
	namespace
	{
		constexpr ARA::ARAAPIGeneration g_oldestGeneration = ARA::kARAAPIGeneration_2_0_Final;
		constexpr ARA::ARAAPIGeneration g_newestGeneration = ARA::kARAAPIGeneration_2_3_Final;
		constexpr ARA::ARAPlugInInstanceRoleFlags g_roles =
			ARA::kARAPlaybackRendererRole | ARA::kARAEditorRendererRole | ARA::kARAEditorViewRole;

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

	// What the plugin calls: the audio file, the archives and its change notifications. It offers no musical content
	// (tempo, chords) and no transport control, which ARA leaves to the host.
	class Document::Host final : public ARA::Host::AudioAccessControllerInterface,
								 public ARA::Host::ArchivingControllerInterface,
								 public ARA::Host::ModelUpdateControllerInterface
	{
	public:
		Host(plugin::AudioSource source, std::function<void()> edited)
			: m_source(std::move(source)), m_onEdited(std::move(edited)), m_instance(this, this, nullptr, this)
		{
		}

		const ARA::ARADocumentControllerHostInstance* instance() const { return &m_instance; }

		// Whether the plugin reported a change since the last call.
		bool takeEdited() { return std::exchange(m_edited, false); }
		void announceEdited() const { m_onEdited(); }

		// AudioAccessControllerInterface, any thread
		ARA::ARAAudioReaderHostRef createAudioReaderForSource(
			ARA::ARAAudioSourceHostRef /*source*/, bool use64BitSamples) noexcept override
		{
			try
			{
				auto reader = std::make_unique<AudioReader>();
				reader->file = engine::AudioFileReader::open(m_source.path);
				reader->channels = static_cast<size_t>(reader->file->info().channels);
				reader->doubles = use64BitSamples;
				if (reader->channels != m_source.channelCount)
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

	private:
		const plugin::AudioSource m_source;
		const std::function<void()> m_onEdited;
		ARA::Host::DocumentControllerHostInstance m_instance;
		size_t m_archiveStart = 0;
		bool m_edited = false;
	};

	Document::Document(const ARA::ARAFactory& factory, std::unique_ptr<Host> host)
		: m_factory(factory), m_host(std::move(host))
	{
	}

	std::unique_ptr<Document> Document::open(const ARA::ARAFactory& factory, const plugin::AudioSource& source,
		const Bind& bind, std::function<void()> edited)
	{
		if (factory.lowestSupportedApiGeneration > g_newestGeneration ||
			factory.highestSupportedApiGeneration < g_oldestGeneration)
		{
			logging::error("ARA: the plugin supports no version of ARA 2 that GNUbase does");
			return nullptr;
		}
		std::unique_ptr<Document> document(new Document(factory, std::make_unique<Host>(source, std::move(edited))));
		if (!document->create(source, bind))
			return nullptr;
		return document;
	}

	bool Document::create(const plugin::AudioSource& source, const Bind& bind)
	{
		try
		{
			const engine::AudioFileInfo info = engine::AudioFileReader::open(source.path)->info();
			if (info.channels != static_cast<int>(source.channelCount) || info.sampleRate != source.sampleRate ||
				info.frames != static_cast<int64_t>(source.frames))
			{
				logging::error("ARA: the audio file has another format than the engine says");
				return false;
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
			source.name.c_str()};
		const ARA::ARADocumentControllerInstance* controller =
			m_factory.createDocumentControllerWithDocument(m_host->instance(), &documentProperties);
		if (controller == nullptr)
		{
			logging::error("ARA: the plugin made no document");
			return false;
		}
		m_controller = std::make_unique<ARA::Host::DocumentController>(controller);
		m_instance = bind(m_controller->getRef(), g_roles, g_roles);
		if (m_instance == nullptr || m_instance->playbackRendererInterface == nullptr)
		{
			logging::error("ARA: the plugin takes no document");
			return false;
		}

		m_controller->beginEditing();
		const ARA::Host::Properties<ARA_STRUCT_MEMBER(ARAMusicalContextProperties, color)> contextProperties = {
			source.name.c_str(), 0, nullptr};
		m_context = m_controller->createMusicalContext(refTo<ARA::ARAMusicalContextHostRef>(this), &contextProperties);
		const ARA::Host::Properties<ARA_STRUCT_MEMBER(ARARegionSequenceProperties, color)> sequenceProperties = {
			source.name.c_str(), 0, m_context, nullptr};
		m_sequence =
			m_controller->createRegionSequence(refTo<ARA::ARARegionSequenceHostRef>(this), &sequenceProperties);
		const ARA::Host::Properties<ARA_STRUCT_MEMBER(ARAAudioSourceProperties, channelArrangement)> sourceProperties =
			{source.name.c_str(), source.id.c_str(), static_cast<ARA::ARASampleCount>(source.frames), source.sampleRate,
				static_cast<ARA::ARAChannelCount>(source.channelCount), ARA::kARAFalse,
				ARA::kARAChannelArrangementUndefined, nullptr};
		m_source = m_controller->createAudioSource(refTo<ARA::ARAAudioSourceHostRef>(this), &sourceProperties);
		const std::string modificationId = source.id + "/edit";
		const ARA::Host::Properties<ARA_STRUCT_MEMBER(ARAAudioModificationProperties, persistentID)>
			modificationProperties = {source.name.c_str(), modificationId.c_str()};
		m_modification = m_controller->createAudioModification(
			m_source, refTo<ARA::ARAAudioModificationHostRef>(this), &modificationProperties);
		const double seconds = static_cast<double>(source.frames) / source.sampleRate;
		const ARA::Host::Properties<ARA_STRUCT_MEMBER(ARAPlaybackRegionProperties, color)> regionProperties = {
			ARA::kARAPlaybackTransformationNoChanges, 0.0, seconds, 0.0, seconds, m_context, m_sequence,
			source.name.c_str(), nullptr};
		m_region = m_controller->createPlaybackRegion(
			m_modification, refTo<ARA::ARAPlaybackRegionHostRef>(this), &regionProperties);
		m_controller->endEditing();
		m_controller->enableAudioSourceSamplesAccess(m_source, true);

		ARA::Host::PlaybackRenderer(m_instance).addPlaybackRegion(m_region);
		if (ARA::Host::EditorRenderer renderer(m_instance); renderer.isProvided())
			renderer.addPlaybackRegion(m_region);
		if (ARA::Host::EditorView view(m_instance); view.isProvided())
		{
			const ARA::SizedStruct<ARA_STRUCT_MEMBER(ARAViewSelection, timeRange)> selection = {
				1U, &m_region, 0U, nullptr, nullptr};
			view.notifySelection(&selection); // the editor shows the audio
		}
		return true;
	}

	Document::~Document()
	{
		if (m_controller)
		{
			if (m_region != nullptr)
			{
				ARA::Host::PlaybackRenderer(m_instance).removePlaybackRegion(m_region);
				if (ARA::Host::EditorRenderer renderer(m_instance); renderer.isProvided())
					renderer.removePlaybackRegion(m_region);
				m_controller->enableAudioSourceSamplesAccess(m_source, false);
				m_controller->beginEditing();
				m_controller->destroyPlaybackRegion(m_region);
				m_controller->destroyAudioModification(m_modification);
				m_controller->destroyAudioSource(m_source);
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
		const std::string_view id = m_factory.documentArchiveID;
		data.assign(id.begin(), id.end());
		data.push_back(0);
		m_host->setArchiveStart(data.size());
		return m_controller->storeObjectsToArchive(refTo<ARA::ARAArchiveWriterHostRef>(&data), nullptr);
	}

	bool Document::load(const uint8_t* data, size_t size)
	{
		const uint8_t* end = std::find(data, data + size, uint8_t{0});
		if (end == data + size)
			return false;
		ArchiveReader archive;
		archive.id.assign(data, end);
		archive.data = end + 1;
		archive.size = size - archive.id.size() - 1;
		bool known = archive.id == m_factory.documentArchiveID;
		for (ARA::ARASize i = 0; !known && i < m_factory.compatibleDocumentArchiveIDsCount; ++i)
			known = archive.id == m_factory.compatibleDocumentArchiveIDs[i];
		if (!known)
			return false;
		m_controller->beginEditing();
		const bool restored =
			m_controller->restoreObjectsFromArchive(refTo<ARA::ARAArchiveReaderHostRef>(&archive), nullptr);
		m_controller->endEditing();
		// What the plugin reports about the restored edits is no edit.
		m_controller->notifyModelUpdates();
		static_cast<void>(m_host->takeEdited());
		return restored;
	}

	void Document::update()
	{
		m_controller->notifyModelUpdates();
		if (m_host->takeEdited())
			m_host->announceEdited();
	}
}
