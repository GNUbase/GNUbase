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
	// a document with an audio source for each audio file, one modification of it and one region that plays it. The
	// first region is at 0 s on the plugin's timeline. Musical content's startSeconds is where that sits in the
	// project: the plugin sees the tempo entries, and with several files the other regions, at times from there, and
	// its position and cycle requests come back in project time. The instance is the document's playback renderer,
	// editor renderer and editor view, or for editing only the last two, so that it plays nothing but its previews.
	//
	// Every method runs on the main thread. The plugin reads the file from any thread.
	class Document
	{
	public:
		// Binds the instance to the plugin's document controller through the format's own call.
		using Bind = std::function<const ARA::ARAPlugInExtensionInstance*(ARA::ARADocumentControllerRef controller,
			ARA::ARAPlugInInstanceRoleFlags known, ARA::ARAPlugInInstanceRoleFlags assigned)>;

		// Opens the files as the instance's document. `edited` is called on the main thread, from update(), when the
		// plugin changed what it plays or what it saves. `playback` receives the editor's transport requests on the
		// main thread. Null if the plugin or a file can't be used; the log says why.
		static std::unique_ptr<Document> open(const ARA::ARAFactory& factory,
			const std::vector<plugin::AudioSource>& sources, bool editing, const Bind& bind,
			std::function<void()> edited, std::function<void(const plugin::PlaybackRequest&)> playback = {});
		// Before the instance is destroyed, once it is inactive and without an editor.
		~Document();
		Document(const Document&) = delete;
		Document& operator=(const Document&) = delete;
		Document(Document&&) = delete;
		Document& operator=(Document&&) = delete;

		// The plugin's edits, with the id of their archive format, which the plugin needs to read them again; of
		// several files as plugin::packEdits puts them together, each as if it were a document's only one.
		bool save(std::vector<uint8_t>& data);
		// Replaces the edits by saved ones, which isn't an edit: `edited` isn't called for it. A file's edits may come
		// from a document that had it under another id. Of several files, those without saved edits keep theirs, and
		// the plugin's state for the document as a whole is that of the first file with edits if the document had none
		// before, else it changes only if all files get edits.
		bool load(const uint8_t* data, size_t size);
		// Gives the plugin the project's musical context (tempo, bars, key signatures, chords, tuning) and tells it
		// that the content changed. False for content that can't be a valid ARA timeline.
		bool setMusicalContent(const plugin::MusicalContent& content);
		// Lets the plugin report its changes; the host calls it regularly.
		void update();

	private:
		class Host;
		struct Source;

		Document(const ARA::ARAFactory& factory, std::unique_ptr<Host> host);
		bool create(const std::vector<plugin::AudioSource>& sources, bool editing, const Bind& bind);
		bool store(Source& source, std::vector<uint8_t>& data);
		// Within an editing session.
		bool restore(Source& source, const std::vector<uint8_t>& data, bool document);
		bool readable(const std::vector<uint8_t>& data) const;
		// Places the source's region at that time of the plugin's timeline, making it first if there is none.
		void place(Source& source, double seconds) const;

		const ARA::ARAFactory& m_factory;
		std::unique_ptr<Host> m_host; // outlives the controller, which calls it
		std::unique_ptr<ARA::Host::DocumentController> m_controller;
		const ARA::ARAPlugInExtensionInstance* m_instance = nullptr;
		ARA::ARAMusicalContextRef m_context = nullptr;
		ARA::ARARegionSequenceRef m_sequence = nullptr;
		std::vector<std::unique_ptr<Source>> m_sources; // the plugin's references to them are their addresses
		bool m_plays = false;                           // the instance is a playback renderer
		bool m_fresh = true;                            // no edits yet, neither loaded nor made
		std::map<const ARA::ARAFactory*, int>* m_factoryUses = nullptr;
	};
}
