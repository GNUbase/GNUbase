// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/document.h"

#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

// DAWproject (https://github.com/bitwig/dawproject), GNUbase's project format: a ZIP file with project.xml and
// metadata.xml, which other applications read too, the media files, and gnubase.json, GNUbase's extension entry.
namespace gnubase::engine
{
	class DawProjectError : public std::runtime_error
	{
	public:
		using std::runtime_error::runtime_error;
	};

	// A project's preview (reference manual pp. 132-133): a short stereo mixdown of the main mix, interleaved, which
	// the hub plays without opening the project. It goes into the file's gnubase-preview entry.
	struct DawProjectPreview
	{
		double sampleRate = 0.0;
		int channels = 0;
		std::vector<float> samples;
	};

	struct DawProjectSaveOptions
	{
		// Copy the media files into the file; otherwise refer to them where they are: relative to the file if they are
		// in its folder, so that the folder can move, or else by their absolute path.
		bool embedMedia = true;
		// A project template's description and category (reference manual p. 127): the description goes into
		// metadata.xml as its Comment, which other applications read too, the category into gnubase.json.
		std::string comment;
		std::string templateCategory;
		// The project's preview, if it has one.
		std::optional<DawProjectPreview> preview;
	};

	// What readDawProjectInfo reads of a file without loading the project: metadata.xml's Comment and gnubase.json's
	// template category, each empty when the file has none.
	struct DawProjectInfo
	{
		std::string comment;
		std::string templateCategory;
	};

	// Throws DawProjectError.
	DawProjectInfo readDawProjectInfo(const std::string& path);

	// The project's preview (reference manual pp. 132-133), as project.createPreview saved it; none if the file has
	// none or the entry is unreadable. Throws DawProjectError for a file that isn't a project.
	std::optional<DawProjectPreview> readDawProjectPreview(const std::string& path);

	// Whether the file has a preview, without reading it. Throws DawProjectError for a file that isn't a project.
	bool dawProjectHasPreview(const std::string& path);

	// Whether the file has copies of its media, freeze files or track pictures, as saveDawProject with embedMedia
	// writes them. Throws DawProjectError for a file that isn't a project.
	bool dawProjectEmbedsMedia(const std::string& path);

	// project.xml gets everything DAWproject can describe. gnubase.json gets the whole project and a checksum of
	// project.xml, so GNUbase gets back exactly what it saved: ids, input busses, time bases, MIDI tracks, exact
	// sample positions. Returns the paths of the media files and then the freeze files that are missing, which the file
	// refers to where they were instead of embedding them (#1614, #1736). Throws DawProjectError or AudioFileError.
	std::vector<std::string> saveDawProject(
		const Project& project, const std::string& path, const DawProjectSaveOptions& options);

	// Embedded media files are extracted to mediaFolder. If gnubase.json is there and project.xml is unchanged since
	// GNUbase wrote it, the project is restored from gnubase.json; otherwise, as when another application wrote the
	// file or changed it, it is built from project.xml. With extractMedia false nothing is extracted, and embedded
	// media files keep their names inside the file as paths: for reading what a file holds without its media.
	// An out-of-range native sample rate is clamped to the nearest bound, keeping the native data, and direct routing
	// slots that repeat an earlier slot's destination are dropped. If warnings is given, each repair is appended there
	// after the native entry has been restored successfully. If gnubase.json is there but the project is built from
	// project.xml all the same, the reason is logged and replaces those warnings, and unread, if given, is set to true.
	// Ramp steps in notes' expression that a project built from project.xml leaves out (g_maxRampPoints) are a warning.
	// Throws DawProjectError.
	Project loadDawProject(const std::string& path, const std::string& mediaFolder, bool extractMedia = true,
		std::vector<std::string>* warnings = nullptr, bool* unread = nullptr);

	// A tempo track file (#160, reference manual p. 1462): the tempo track's events and the time signature events, in
	// an XML file of their own. It describes them as project.xml does, a Transport and an Arrangement with the tempo
	// and time signature automation, under a TempoTrack element.
	struct TempoTrackFile
	{
		time::TempoMap tempo{120.0};
		time::SignatureMap signatures;
	};

	// Throws DawProjectError.
	void saveTempoTrack(const TempoTrackFile& file, const std::string& path);
	TempoTrackFile loadTempoTrack(const std::string& path);
}
