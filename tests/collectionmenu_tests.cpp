// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/collectionmenu.h"

#include <catch2/catch_test_macros.hpp>

using gnubase::engine::Json;
using gnubase::ui::activeCollection;

TEST_CASE("there is no active collection before the plugin list has arrived", "[unit]")
{
	CHECK(activeCollection(Json(), "effect") == nullptr);
	CHECK(activeCollection(Json::object(), "effect") == nullptr);
	CHECK(activeCollection(Json::object(), "instrument") == nullptr);
}

TEST_CASE("the active collection is the one of the kind with the active name", "[unit]")
{
	const Json plugins = {{"collections",
		{{"effect",
			 {{"activeCollection", "Mine"}, {"collections", Json::array({{{"name", "Default"}}, {{"name", "Mine"}}})}}},
			{"instrument", {{"activeCollection", "Gone"}, {"collections", Json::array({{{"name", "Default"}}})}}}}}};

	const Json* active = activeCollection(plugins, "effect");
	REQUIRE(active != nullptr);
	CHECK(active->at("name") == "Mine");
	CHECK(activeCollection(plugins, "instrument") == nullptr);
}
