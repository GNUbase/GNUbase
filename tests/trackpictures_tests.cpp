// SPDX-License-Identifier: GPL-3.0-or-later
// Track pictures (reference manual pp. 194-196, 467, docs/features/mixer-window.md): the factory and user picture
// libraries, importing and removing pictures, and a track picture's rotation, zoom, pan and color intensity.
#include "engine/engine.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace gnubase::engine;
using Catch::Matchers::ContainsSubstring;
namespace test = gnubase::test;

namespace
{
	Json run(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}

	std::string reject(Client& client, const std::string& command, Json parameters)
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " succeeded: " << result.value.dump());
		REQUIRE(!result.ok());
		return result.error;
	}

	std::string writePicture(const std::filesystem::path& file, const std::vector<uint8_t>& bytes)
	{
		std::ofstream out(file, std::ios::binary | std::ios::trunc);
		out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
		out.close();
		return file.u8string();
	}

	std::vector<uint8_t> pngPicture()
	{
		return {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D, 0x49, 0x48, 0x44, 0x52, 0x00,
			0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x06, 0x00, 0x00, 0x00, 0x1F, 0x15, 0xC4, 0x89, 0x00, 0x00,
			0x00, 0x0A, 0x49, 0x44, 0x41, 0x54, 0x78, 0x9C, 0x63, 0x00, 0x01, 0x00, 0x00, 0x05, 0x00, 0x01, 0x0D, 0x0A,
			0x2D, 0xB4, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82};
	}

	std::vector<uint8_t> bmpPicture(int width, int height)
	{
		const size_t row = ((static_cast<size_t>(width) * 3) + 3) / 4 * 4;
		const size_t size = 54 + (row * static_cast<size_t>(height));
		std::vector<uint8_t> bytes(size, 0);
		const auto put = [&bytes](size_t at, size_t value, size_t count)
		{
			for (size_t i = 0; i < count; ++i)
				bytes[at + i] = static_cast<uint8_t>((value >> (8 * i)) & 0xFF);
		};
		bytes[0] = 'B';
		bytes[1] = 'M';
		put(2, size, 4);
		put(10, 54, 4);
		put(14, 40, 4);
		put(18, static_cast<size_t>(width), 4);
		put(22, static_cast<size_t>(height), 4);
		put(26, 1, 2);
		put(28, 24, 2);
		put(34, row * static_cast<size_t>(height), 4);
		return bytes;
	}

	std::vector<uint8_t> jpegPicture()
	{
		return {0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10, 'J', 'F', 'I', 'F', 0x00, 0x01, 0x01, 0x00, 0x00, 0x01, 0x00, 0x01,
			0x00, 0x00, 0xFF, 0xD9};
	}

	std::vector<uint8_t> svgPicture()
	{
		static const std::string svg =
			R"(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8"><rect width="8" height="8"/></svg>)";
		return {svg.begin(), svg.end()};
	}

	struct Library
	{
		explicit Library(const std::filesystem::path& settingsFolder)
			: engine(gnubase::audio::makeBackends(), settingsFolder), client(engine)
		{
		}

		Engine engine;
		Client client;
	};
}

TEST_CASE("the track picture library lists factory pictures and imports and removes user pictures", "[integration]")
{
	const test::TempDir settings;
	const test::TempDir dir;
	Library library(settings.path());
	const std::filesystem::path userFolder = settings.path() / "Track Pictures";

	const Json initial = run(library.client, "track.pictures");
	CHECK(initial.at("folder") == userFolder.generic_u8string());
	CHECK(initial.at("user").empty());
	REQUIRE(!initial.at("factory").empty());
	for (const Json& picture : initial.at("factory"))
	{
		CHECK(!picture.at("name").get<std::string>().empty());
		CHECK(std::filesystem::is_regular_file(std::filesystem::u8path(picture.at("file").get<std::string>())));
	}

	// A PNG goes into the user folder under its own name, and the list shows it.
	const std::string png = writePicture(dir.path() / "guitar.png", pngPicture());
	const Json imported = run(library.client, "track.importPicture", {{"paths", Json::array({png})}});
	REQUIRE(imported.at("pictures").size() == 1);
	CHECK(imported.at("pictures").at(0).at("name") == "guitar");
	const std::string guitar = imported.at("pictures").at(0).at("file").get<std::string>();
	CHECK(std::filesystem::u8path(guitar) == userFolder / "guitar.png");
	CHECK(std::filesystem::is_regular_file(std::filesystem::u8path(guitar)));
	const Json listed = run(library.client, "track.pictures");
	REQUIRE(listed.at("user").size() == 1);
	CHECK(listed.at("user").at(0).at("file") == guitar);

	// The same picture again is kept once; another picture of the same name gets a free name.
	std::filesystem::create_directories(dir.path() / "elsewhere");
	const std::string copy = writePicture(dir.path() / "elsewhere" / "guitar.png", pngPicture());
	const Json same = run(library.client, "track.importPicture", {{"paths", Json::array({copy})}});
	CHECK(same.at("pictures").at(0).at("file") == guitar);
	std::vector<uint8_t> different = pngPicture();
	different.back() ^= 1;
	const std::string other = writePicture(dir.path() / "guitar.png", different);
	const Json numbered = run(library.client, "track.importPicture", {{"paths", Json::array({other})}});
	CHECK(std::filesystem::u8path(numbered.at("pictures").at(0).at("file").get<std::string>()) ==
		userFolder / "guitar-2.png");

	// JPEG, BMP and SVG pictures are pictures too, each with its format's extension.
	const Json more = run(library.client, "track.importPicture",
		{{"paths",
			Json::array({writePicture(dir.path() / "photo.jpeg", jpegPicture()),
				writePicture(dir.path() / "keys.bmp", bmpPicture(2, 2)),
				writePicture(dir.path() / "logo.svg", svgPicture())})}});
	REQUIRE(more.at("pictures").size() == 3);
	CHECK(std::filesystem::u8path(more.at("pictures").at(0).at("file").get<std::string>()).extension() == ".jpg");
	CHECK(std::filesystem::u8path(more.at("pictures").at(1).at("file").get<std::string>()).extension() == ".bmp");
	CHECK(std::filesystem::u8path(more.at("pictures").at(2).at("file").get<std::string>()).extension() == ".svg");

	// What isn't a picture, is too large, or can't be read is refused, and nothing of an import reaches the folder.
	const std::string notes = writePicture(dir.path() / "notes.png", {'n', 'o', 't', 'e', 's'});
	CHECK_THAT(reject(library.client, "track.importPicture", {{"paths", Json::array({notes})}}),
		ContainsSubstring("isn't a PNG, JPEG, BMP or SVG picture"));
	const std::string huge = writePicture(dir.path() / "huge.png", std::vector<uint8_t>((8 * 1024 * 1024) + 1, 0));
	CHECK_THAT(reject(library.client, "track.importPicture", {{"paths", Json::array({huge})}}),
		ContainsSubstring("larger than a track picture may be"));
	CHECK_THAT(reject(library.client, "track.importPicture",
				   {{"paths", Json::array({png, (dir.path() / "missing.png").u8string()})}}),
		ContainsSubstring("can't read"));
	CHECK(std::filesystem::is_regular_file(std::filesystem::u8path(guitar)));
	CHECK(std::filesystem::file_size(std::filesystem::u8path(guitar)) == pngPicture().size());

	// Removing takes a user picture out of the library; factory pictures and files outside it are refused.
	run(library.client, "track.removePicture", {{"file", guitar}});
	CHECK(!std::filesystem::exists(std::filesystem::u8path(guitar)));
	const std::string factory = initial.at("factory").at(0).at("file").get<std::string>();
	CHECK_THAT(reject(library.client, "track.removePicture", {{"file", factory}}),
		ContainsSubstring("isn't in the track picture library"));
	CHECK_THAT(reject(library.client, "track.removePicture", {{"file", (userFolder / "missing.png").u8string()}}),
		ContainsSubstring("there is no track picture"));
	CHECK_THAT(reject(library.client, "track.removePicture", {{"file", png}}),
		ContainsSubstring("isn't in the track picture library"));
}

TEST_CASE("a track picture's rotation, zoom, pan and intensity are saved with the project", "[integration]")
{
	const test::TempDir settings;
	const test::TempDir dir;
	Library library(settings.path());
	const uint64_t track = run(library.client, "track.add", {{"type", "audio"}}).at("track").at("id").get<uint64_t>();
	const Json defaults = Json{{"rotation", 0}, {"zoom", 1.0}, {"offsetX", 0.0}, {"offsetY", 0.0}, {"intensity", 0}};
	CHECK(run(library.client, "project.get").at("tracks").at(0).at("pictureSettings") == defaults);

	const std::string picture = (dir.path() / "guitar.png").u8string();
	const Json settingsValue =
		Json{{"rotation", 90}, {"zoom", 2.0}, {"offsetX", 0.5}, {"offsetY", -0.25}, {"intensity", 60}};
	const Json set =
		run(library.client, "track.set", {{"track", track}, {"picture", picture}, {"pictureSettings", settingsValue}});
	CHECK(set.at("track").at("picture") == std::filesystem::absolute(std::filesystem::u8path(picture)).u8string());
	CHECK(set.at("track").at("pictureSettings") == settingsValue);
	// What isn't given stays.
	const Json partial = run(
		library.client, "track.set", {{"track", track}, {"pictureSettings", {{"rotation", 180}, {"intensity", 25}}}});
	CHECK(partial.at("track").at("pictureSettings") ==
		Json{{"rotation", 180}, {"zoom", 2.0}, {"offsetX", 0.5}, {"offsetY", -0.25}, {"intensity", 25}});
	// Out of range is refused.
	CHECK_THAT(reject(library.client, "track.set", {{"track", track}, {"pictureSettings", {{"rotation", 360}}}}),
		ContainsSubstring("pictureSettings.rotation"));
	CHECK_THAT(reject(library.client, "track.set", {{"track", track}, {"pictureSettings", {{"zoom", 0.5}}}}),
		ContainsSubstring("pictureSettings.zoom"));
	CHECK_THAT(reject(library.client, "track.set", {{"track", track}, {"pictureSettings", {{"offsetX", 2.0}}}}),
		ContainsSubstring("pictureSettings.offsetX"));
	CHECK_THAT(reject(library.client, "track.set", {{"track", track}, {"pictureSettings", {{"intensity", 101}}}}),
		ContainsSubstring("pictureSettings.intensity"));

	// Saved with the project and loaded again.
	const std::string file = (dir.path() / "pictures.dawproject").u8string();
	run(library.client, "project.save", {{"path", file}});
	run(library.client, "project.new");
	run(library.client, "project.load", {{"path", file}});
	const Json loaded = run(library.client, "project.get").at("tracks").at(0);
	CHECK(loaded.at("pictureSettings") == partial.at("track").at("pictureSettings"));
	CHECK(loaded.at("picture") == set.at("track").at("picture"));

	// Duplicate copies the settings; undo takes them back; clearing the picture resets them.
	const uint64_t copy =
		run(library.client, "track.duplicate", {{"track", track}}).at("track").at("id").get<uint64_t>();
	CHECK(run(library.client, "project.get").at("tracks").at(1).at("pictureSettings") ==
		partial.at("track").at("pictureSettings"));
	run(library.client, "track.set", {{"track", copy}, {"pictureSettings", {{"rotation", 270}}}});
	run(library.client, "history.undo");
	CHECK(run(library.client, "project.get").at("tracks").at(1).at("pictureSettings") ==
		partial.at("track").at("pictureSettings"));
	const Json cleared = run(library.client, "track.set", {{"track", track}, {"picture", ""}});
	CHECK(cleared.at("track").at("picture").get<std::string>().empty());
	CHECK(cleared.at("track").at("pictureSettings") == defaults);
}
