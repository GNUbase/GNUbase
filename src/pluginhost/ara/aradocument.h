// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "plugin/extensions.h"

#include <ARA_Library/Dispatch/ARAHostDispatch.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace gnubase::pluginhost::ara
{
	// The host's side of ARA 2 for one plugin instance (docs/features/extensions.md), for the CLAP and VST3 adapters:
	// a document with one audio source, an audio file, and one modification of it, which one region plays at 0 s on
	// the plugin's timeline. Musical content's startSeconds is where that sits in the project: the plugin sees the
	// tempo entries at times from there and its position and cycle requests come back in project time. The instance is
	// the document's playback renderer, editor renderer and editor view.
	//
	// Every method runs on the main thread. The plugin reads the file from any thread.
	class Document
	{
	public:
		// Binds the instance to the plugin's document controller through the format's own call.
		using Bind = std::function<const ARA::ARAPlugInExtensionInstance*(ARA::ARADocumentControllerRef controller,
			ARA::ARAPlugInInstanceRoleFlags known, ARA::ARAPlugInInstanceRoleFlags assigned)>;

		// Opens the file as the instance's document. `edited` is called on the main thread, from update(), when the
		// plugin changed what it plays or what it saves. `playback` receives the editor's transport requests on the
		// main thread. Null if the plugin or the file can't be used; the log says why.
		static std::unique_ptr<Document> open(const ARA::ARAFactory& factory, const plugin::AudioSource& source,
			const Bind& bind, std::function<void()> edited,
			std::function<void(const plugin::PlaybackRequest&)> playback = {});
		// Before the instance is destroyed, once it is inactive and without an editor.
		~Document();
		Document(const Document&) = delete;
		Document& operator=(const Document&) = delete;
		Document(Document&&) = delete;
		Document& operator=(Document&&) = delete;

		// The plugin's edits, with the id of their archive format, which the plugin needs to read them again.
		bool save(std::vector<uint8_t>& data);
		// Replaces the edits by saved ones, which isn't an edit: `edited` isn't called for it.
		bool load(const uint8_t* data, size_t size);
		// Gives the plugin the project's musical context (tempo, bars, key signatures, chords, tuning) and tells it
		// that the content changed. False for content that can't be a valid ARA timeline.
		bool setMusicalContent(const plugin::MusicalContent& content);
		// Lets the plugin report its changes; the host calls it regularly.
		void update();

	private:
		class Host;

		Document(const ARA::ARAFactory& factory, std::unique_ptr<Host> host);
		bool create(const plugin::AudioSource& source, const Bind& bind);

		const ARA::ARAFactory& m_factory;
		std::unique_ptr<Host> m_host; // outlives the controller, which calls it
		std::unique_ptr<ARA::Host::DocumentController> m_controller;
		const ARA::ARAPlugInExtensionInstance* m_instance = nullptr;
		ARA::ARAMusicalContextRef m_context = nullptr;
		ARA::ARARegionSequenceRef m_sequence = nullptr;
		ARA::ARAAudioSourceRef m_source = nullptr;
		ARA::ARAAudioModificationRef m_modification = nullptr;
		ARA::ARAPlaybackRegionRef m_region = nullptr;
		std::map<const ARA::ARAFactory*, int>* m_factoryUses = nullptr;
	};
}
