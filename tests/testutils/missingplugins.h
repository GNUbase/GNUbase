// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/dawproject/dawproject.h"
#include "engine/document/document.h"
#include "engine/engine.h"
#include "engine/plugins/pluginmanager.h"

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace gnubase::test
{
	// The ids in the project saveWithMissingPlugins makes.
	struct MissingPlugins
	{
		std::string effect = "clap:org.gnubase.missing.reverb";
		std::string instrument = "clap:org.gnubase.missing.synth";
		engine::ObjectId effectTrack = 0;
		engine::ObjectId effectChannel = 0;
		engine::ObjectId slot = 0;
		engine::ObjectId instrumentTrack = 0;
		engine::ObjectId instrumentChannel = 0;
	};

	// Saves a project from a computer that has two plugins no other has: the effect "Lost Reverb" on the audio track
	// "Vocals", with a state and an automation lane, and the instrument "Lost Synth" of the instrument track "Keys",
	// with a state.
	inline MissingPlugins saveWithMissingPlugins(const std::filesystem::path& file)
	{
		using engine::Json;
		MissingPlugins missing;
		{
			engine::Engine engine;
			engine::Client client(engine);
			const auto run = [&client](const std::string& command, const Json& parameters)
			{
				const engine::Result result = client.call(command, parameters);
				INFO(command << " failed: " << result.error);
				REQUIRE(result.ok());
				return result.value;
			};
			const auto install = [&engine](const std::string& id, const std::string& name, const std::string& feature)
			{
				plugin::Descriptor descriptor;
				descriptor.id = id;
				descriptor.format = "clap";
				descriptor.formatId = id.substr(5);
				descriptor.name = name;
				descriptor.vendor = "GNUbase";
				descriptor.features = {feature};
				engine.pluginManager().noteLoaded({id, "", descriptor.vendor}, descriptor);
			};
			install(missing.effect, "Lost Reverb", "audio-effect");
			install(missing.instrument, "Lost Synth", "instrument");
			const Json audio = run("track.add", {{"type", "audio"}, {"name", "Vocals"}});
			missing.effectTrack = audio.at("track").at("id").get<engine::ObjectId>();
			missing.effectChannel = audio.at("channel").at("id").get<engine::ObjectId>();
			missing.slot = run("plugin.insert", {{"channel", missing.effectChannel}, {"plugin", missing.effect}})
							   .at("slot")
							   .at("id")
							   .get<engine::ObjectId>();
			const Json keys =
				run("track.add", {{"type", "instrument"}, {"name", "Keys"}, {"instrument", missing.instrument}});
			missing.instrumentTrack = keys.at("track").at("id").get<engine::ObjectId>();
			missing.instrumentChannel = keys.at("channel").at("id").get<engine::ObjectId>();
			run("project.save", {{"path", file.u8string()}});
		}
		// The states and the automation that the plugins would have given it.
		engine::Project project = engine::loadDawProject(file.u8string(), file.parent_path().u8string());
		project.slots.at(missing.slot).state =
			std::make_shared<const std::vector<uint8_t>>(std::vector<uint8_t>{1, 2, 3});
		project.channels.at(missing.instrumentChannel).instrumentState =
			std::make_shared<const std::vector<uint8_t>>(std::vector<uint8_t>{4, 5, 6});
		engine::AutomationLane lane;
		lane.id = project.newId();
		lane.track = missing.effectTrack;
		lane.target.type = engine::AutomationTargetType::Plugin;
		lane.target.slot = missing.slot;
		lane.target.parameter = 7;
		engine::AutomationPoint point;
		point.id = project.newId();
		point.value = 0.5;
		lane.points[point.id] = point;
		project.automation[lane.id] = lane;
		REQUIRE(engine::saveDawProject(project, file.u8string(), {}).empty());
		return missing;
	}
}
