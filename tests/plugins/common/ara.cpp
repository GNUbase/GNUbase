// SPDX-License-Identifier: GPL-3.0-or-later
// ARA: an ARA 2 plugin whose edit of an audio source is a gain, for tests of plugins with random access to audio
// (docs/features/extensions.md). Its parameter sets the gain on the main thread, and each time its editor is shown it
// halves it, as a user's edit would. It plays the edited audio at the project position; without ARA it is silent. The
// ARA library checks each call of the host and reports a wrong one to it. It reads the audio with a margin on both
// sides, as plugins do for their analysis, and stays silent if the host calls that an error or the margin isn't silent.
#include "testplugin.h"

#include <ARA_Library/PlugIn/ARAPlug.h>

#include <algorithm>
#include <atomic>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace gnubase::testplugins
{
	namespace
	{
		constexpr uint32_t g_gainId = 1;
		constexpr size_t g_margin = 100; // frames

		class Modification final : public ARA::PlugIn::AudioModification
		{
		public:
			using AudioModification::AudioModification;

			std::atomic<float> gain{1.0f};
		};

		// The archive: each modification's gain, the length of its id, and the id.
		class Controller : public ARA::PlugIn::DocumentController
		{
		public:
			using DocumentController::DocumentController;

		protected:
			// It follows neither the project's tempo nor changes of the audio.
			void doUpdateMusicalContextContent(ARA::PlugIn::MusicalContext* /*context*/,
				const ARA::ARAContentTimeRange* /*range*/, ARA::ContentUpdateScopes /*scopes*/) noexcept override
			{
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
				size_t position = 0;
				const auto write = [&](const void* data, size_t size)
				{
					const size_t at = position;
					position += size;
					return writer->writeBytesToArchive(at, size, static_cast<const uint8_t*>(data));
				};
				for (const auto* modification : filter->getAudioModificationsToStore<Modification>())
				{
					const float gain = modification->gain;
					const std::string id = modification->getPersistentID();
					const auto length = static_cast<uint32_t>(id.size());
					if (!write(&gain, sizeof(gain)) || !write(&length, sizeof(length)) || !write(id.data(), length))
						return false;
				}
				return true;
			}
			catch (...)
			{
				return false;
			}

			bool doRestoreObjectsFromArchive(ARA::PlugIn::HostArchiveReader* reader,
				const ARA::PlugIn::RestoreObjectsFilter* filter) noexcept override
			try
			{
				size_t position = 0;
				const auto read = [&](void* data, size_t size)
				{
					const size_t at = position;
					position += size;
					return reader->readBytesFromArchive(at, size, static_cast<uint8_t*>(data));
				};
				while (position < reader->getArchiveSize())
				{
					float gain = 1.0f;
					uint32_t length = 0;
					if (!read(&gain, sizeof(gain)) || !read(&length, sizeof(length)) || length > 4096)
						return false;
					std::string id(length, ' ');
					if (!read(id.data(), length))
						return false;
					if (auto* modification = filter->getAudioModificationToRestoreStateWithID<Modification>(id.c_str()))
					{
						modification->gain = gain;
						notifyAudioModificationContentChanged(
							modification, ARA::ContentUpdateScopes::samplesAreAffected());
					}
				}
				return true;
			}
			catch (...)
			{
				return false;
			}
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
			Ara() : TestPlugin({gainParam()}) {}

			const void* bindToAra(void* controller, int32_t knownRoles, int32_t assignedRoles) override
			{
				return m_extension.bindToARA(
					static_cast<ARA::ARADocumentControllerRef>(controller), knownRoles, assignedRoles);
			}

			void editorShown() override
			{
				if (Modification* modification = edited())
					edit(*modification, modification->gain * 0.5f);
			}

			void activate(double sampleRate, uint32_t maxFrames) override
			{
				TestPlugin::activate(sampleRate, maxFrames);
				m_audio.clear();
				const Modification* modification = edited();
				if (modification == nullptr)
					return;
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
				const Modification* modification = edited();
				const float gain = modification != nullptr ? modification->gain.load() : 0.0f;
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

			void paramChanged(uint32_t /*id*/, double value) override
			{
				if (std::this_thread::get_id() != m_mainThread)
					return;
				if (Modification* modification = edited())
					edit(*modification, static_cast<float>(value));
			}

		private:
			Modification* edited() const
			{
				const ARA::PlugIn::PlaybackRenderer* renderer = m_extension.getPlaybackRenderer();
				if (renderer == nullptr || renderer->getPlaybackRegions().empty())
					return nullptr;
				return renderer->getPlaybackRegions().front()->getAudioModification<Modification>();
			}

			void edit(Modification& modification, float gain)
			{
				modification.gain = gain;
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

			const std::thread::id m_mainThread = std::this_thread::get_id();
			ARA::PlugIn::PlugInExtension m_extension;
			std::vector<std::vector<float>> m_audio;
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
