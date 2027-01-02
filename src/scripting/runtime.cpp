// SPDX-License-Identifier: GPL-3.0-or-later
#include "scripting/runtime.h"

#include "platform/rt/realtime.h"

#include <lauxlib.h>
#include <lua.h>
#include <lualib.h>

#include <algorithm>
#include <chrono>
#include <fstream>
#include <iterator>
#include <ostream>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace gnubase::scripting
{
	using engine::Json;

	namespace
	{
		constexpr int g_maxDepth = 100;
		constexpr size_t g_maxQueuedEvents = 10000;
		constexpr std::chrono::minutes g_callTimeout{10}; // long enough for an offline render
		constexpr const char* g_handlersKey = "gnubase.handlers";
		constexpr const char* g_finishTestsKey = "gnubase.test.finish";
		constexpr int g_hookCount = 10000; // instructions between checks of the time limit

		// testing.lua, the test framework, as bytes: CMake generates them, because MSVC limits the length of string
		// literals.
		constexpr unsigned char g_testFramework[] = {
#include "testing.lua.inc"
		};

		// Lua is compiled as C++, so lua_error throws and the destructors of C++ frames run.
		void push(lua_State* state, const Json& value)
		{
			luaL_checkstack(state, 3, "the value is nested too deep");
			switch (value.type())
			{
			case Json::value_t::boolean:
				lua_pushboolean(state, value.get<bool>() ? 1 : 0);
				break;
			case Json::value_t::number_integer:
			case Json::value_t::number_unsigned:
				lua_pushinteger(state, value.get<lua_Integer>());
				break;
			case Json::value_t::number_float:
				lua_pushnumber(state, value.get<double>());
				break;
			case Json::value_t::string:
			{
				const auto& text = value.get_ref<const std::string&>();
				lua_pushlstring(state, text.data(), text.size());
				break;
			}
			case Json::value_t::array:
			{
				lua_createtable(state, static_cast<int>(value.size()), 0);
				lua_Integer index = 1;
				for (const Json& element : value)
				{
					push(state, element);
					lua_rawseti(state, -2, index++);
				}
				break;
			}
			case Json::value_t::object:
				lua_createtable(state, 0, static_cast<int>(value.size()));
				for (const auto& [key, element] : value.items())
				{
					push(state, element);
					lua_setfield(state, -2, key.c_str());
				}
				break;
			case Json::value_t::binary:
			{
				const auto& bytes = value.get_binary();
				lua_pushlstring(state, reinterpret_cast<const char*>(bytes.data()), bytes.size());
				break;
			}
			default: // null
				lua_pushnil(state);
				break;
			}
		}

		// An empty table becomes an object: where a command's parameters take a list instead, an empty list (#175).
		void fitToSchema(Json& value, const Json& schema)
		{
			if (!schema.is_object())
				return;
			if (value.is_object() && value.empty())
			{
				const Json type = schema.value("type", Json());
				const auto is = [&type](const char* name)
				{
					return type == name || (type.is_array() && std::find(type.begin(), type.end(), name) != type.end());
				};
				if (is("array") && !is("object"))
					value = Json::array();
				return;
			}
			if (value.is_array())
			{
				for (Json& item : value)
					fitToSchema(item, schema.value("items", Json()));
				return;
			}
			if (!value.is_object())
				return;
			const Json properties = schema.value("properties", Json::object());
			for (auto item = value.begin(); item != value.end(); ++item)
				fitToSchema(*item, properties.value(item.key(), Json()));
		}

		// A sequence 1..n and nothing else is an array; any other table is an object with string keys.
		Json toJson(lua_State* state, int index, int depth)
		{
			if (depth > g_maxDepth)
				throw std::runtime_error("the table is nested too deep, or contains itself");
			index = lua_absindex(state, index);
			switch (lua_type(state, index))
			{
			case LUA_TNIL:
				return nullptr;
			case LUA_TBOOLEAN:
				return lua_toboolean(state, index) != 0;
			case LUA_TNUMBER:
				return lua_isinteger(state, index) != 0 ? Json(lua_tointeger(state, index))
														: Json(lua_tonumber(state, index));
			case LUA_TSTRING:
			{
				size_t length = 0;
				const char* text = lua_tolstring(state, index, &length);
				return std::string(text, length);
			}
			case LUA_TTABLE:
			{
				luaL_checkstack(state, 3, "the table is nested too deep");
				const auto length = static_cast<lua_Integer>(lua_rawlen(state, index));
				lua_Integer keys = 0;
				lua_pushnil(state);
				while (lua_next(state, index) != 0)
				{
					++keys;
					lua_pop(state, 1);
				}
				if (length > 0 && keys == length)
				{
					Json array = Json::array();
					for (lua_Integer i = 1; i <= length; ++i)
					{
						lua_rawgeti(state, index, i);
						array.push_back(toJson(state, -1, depth + 1));
						lua_pop(state, 1);
					}
					return array;
				}
				Json object = Json::object();
				lua_pushnil(state);
				while (lua_next(state, index) != 0)
				{
					if (lua_type(state, -2) != LUA_TSTRING)
						throw std::runtime_error("table keys must be strings, except in lists");
					object[lua_tostring(state, -2)] = toJson(state, -1, depth + 1);
					lua_pop(state, 1);
				}
				return object;
			}
			case LUA_TLIGHTUSERDATA: // gnubase.null
				if (lua_touserdata(state, index) == nullptr)
					return nullptr;
				[[fallthrough]];
			default:
				throw std::runtime_error(std::string("a ") + luaL_typename(state, index) + " can't be sent to GNUbase");
			}
		}

		void pushEvent(lua_State* state, const engine::Event& event)
		{
			lua_createtable(state, 0, 3);
			lua_pushlstring(state, event.name.data(), event.name.size());
			lua_setfield(state, -2, "name");
			push(state, event.data);
			lua_setfield(state, -2, "data");
			lua_pushinteger(state, static_cast<lua_Integer>(event.request));
			lua_setfield(state, -2, "request");
		}

		// Calls the handlers registered with gnubase.on for the event's name and for "*". called is set before the
		// first one runs.
		void dispatch(lua_State* state, const engine::Event& event, bool& called)
		{
			lua_getfield(state, LUA_REGISTRYINDEX, g_handlersKey);
			for (const std::string& name : {event.name, std::string("*")})
			{
				if (lua_getfield(state, -1, name.c_str()) == LUA_TTABLE)
				{
					const auto count = static_cast<lua_Integer>(lua_rawlen(state, -1));
					for (lua_Integer i = 1; i <= count; ++i)
					{
						called = true;
						lua_rawgeti(state, -1, i);
						pushEvent(state, event);
						lua_call(state, 1, 0); // errors in handlers stop the script, like any other error
					}
				}
				lua_pop(state, 1);
			}
			lua_pop(state, 1);
		}

		// Pushes the table that gnubase.<area>.<name> goes in, made if it's new: the area's, or for a name without area
		// the gnubase table, which is at the top of the stack. Returns the name in that table.
		std::string pushArea(lua_State* state, const std::string& name)
		{
			const size_t dot = name.find('.');
			if (dot == std::string::npos)
			{
				lua_pushvalue(state, -1);
				return name;
			}
			const std::string area = name.substr(0, dot);
			if (lua_getfield(state, -1, area.c_str()) != LUA_TTABLE)
			{
				lua_pop(state, 1);
				lua_newtable(state);
				lua_pushvalue(state, -1);
				lua_setfield(state, -3, area.c_str());
			}
			return name.substr(dot + 1);
		}

		// The message handler for run: adds a traceback to the error.
		int traceback(lua_State* state)
		{
			const char* message = lua_tostring(state, 1);
			luaL_traceback(state, state, message != nullptr ? message : "(the error is not a string)", 1);
			return 1;
		}
	}

	void Runtime::CloseState::operator()(lua_State* state) const noexcept
	{
		lua_close(state);
	}

	Runtime::Runtime(engine::Engine& engine, Trust trust, std::ostream& output)
		: m_client(engine, "lua"), m_output(output), m_state(luaL_newstate())
	{
		rt::assertNotRealtime("scripting::Runtime");
		if (!m_state)
			throw std::runtime_error("Lua has no memory");
		*static_cast<Runtime**>(lua_getextraspace(m_state.get())) = this; // for hooks; coroutines get a copy
		openLibraries(trust);
		bindCommands(engine);
		loadTestFramework();
	}

	Runtime::~Runtime() = default;

	void Runtime::openLibraries(Trust trust)
	{
		lua_State* state = m_state.get();
		if (trust == Trust::Trusted)
		{
			luaL_openlibs(state);
			lua_getglobal(state, LUA_OSLIBNAME);
			lua_pushnil(state);
			lua_setfield(state, -2, "exit");
			lua_pop(state, 1);
		}
		else
		{
			const std::pair<const char*, lua_CFunction> libraries[] = {{LUA_GNAME, luaopen_base},
				{LUA_COLIBNAME, luaopen_coroutine}, {LUA_TABLIBNAME, luaopen_table}, {LUA_STRLIBNAME, luaopen_string},
				{LUA_MATHLIBNAME, luaopen_math}, {LUA_UTF8LIBNAME, luaopen_utf8}};
			for (const auto& [name, open] : libraries)
			{
				luaL_requiref(state, name, open, 1);
				lua_pop(state, 1);
			}
			// No files, and source code only: binary chunks can break out of the sandbox.
			const char* restrict = R"(
				dofile, loadfile = nil, nil
				local rawload = load
				load = function(chunk, name, _, ...) return rawload(chunk, name, "t", ...) end
			)";
			if (luaL_dostring(state, restrict) != LUA_OK)
				throw std::runtime_error(lua_tostring(state, -1));
		}

		lua_pushlightuserdata(state, this);
		lua_pushcclosure(state, &Runtime::print, 1);
		lua_setglobal(state, "print");
	}

	void Runtime::bindCommands(const engine::Engine& engine)
	{
		lua_State* state = m_state.get();
		lua_newtable(state);
		lua_setfield(state, LUA_REGISTRYINDEX, g_handlersKey);

		lua_newtable(state); // gnubase
		const std::pair<const char*, lua_CFunction> helpers[] = {{"on", &Runtime::on}, {"off", &Runtime::off},
			{"waitFor", &Runtime::waitFor}, {"events", &Runtime::events}, {"later", &Runtime::later}};
		for (const auto& [name, function] : helpers)
		{
			lua_pushlightuserdata(state, this);
			lua_pushcclosure(state, function, 1);
			lua_setfield(state, -2, name);
		}
		// A null in a list, where nil would leave a hole: gnubase.quickControl.setRemote{controls = {gnubase.null,
		// ...}}.
		lua_pushlightuserdata(state, nullptr);
		lua_setfield(state, -2, "null");
		for (const engine::CommandInfo& info : engine.commands())
		{
			m_parameters[info.name] = info.parameters;
			// "track.add" becomes gnubase.track.add; a name without area sits in gnubase itself.
			const std::string field = pushArea(state, info.name);
			lua_pushlightuserdata(state, this);
			lua_pushlstring(state, info.name.data(), info.name.size());
			lua_pushcclosure(state, &Runtime::callCommand, 2);
			lua_setfield(state, -2, field.c_str());
			lua_pop(state, 1);
		}
		lua_setglobal(state, "gnubase");
	}

	void Runtime::addFunction(const std::string& name, Function function)
	{
		lua_State* state = m_state.get();
		const int top = lua_gettop(state);
		lua_getglobal(state, "gnubase");
		const std::string field = pushArea(state, name);
		if (lua_getfield(state, -1, field.c_str()) != LUA_TNIL)
		{
			lua_settop(state, top);
			throw std::logic_error("gnubase." + name + " exists already");
		}
		lua_pop(state, 1);
		m_functions.push_back(std::make_unique<Function>(std::move(function)));
		lua_pushlightuserdata(state, this);
		lua_pushlightuserdata(state, m_functions.back().get());
		lua_pushcclosure(state, &Runtime::callFunction, 2);
		lua_setfield(state, -2, field.c_str());
		lua_settop(state, top);
	}

	void Runtime::loadTestFramework()
	{
		lua_State* state = m_state.get();
		lua_getglobal(state, "gnubase");
		if (lua_getfield(state, -1, "test") != LUA_TNIL)
			throw std::logic_error("a command area is called test, but gnubase.test is the test framework");
		lua_pop(state, 1);
		// The chunk gets the message handler for tracebacks and returns gnubase.test and the function that runs the
		// test cases when a script ends.
		const auto* source = reinterpret_cast<const char*>(g_testFramework);
		if (luaL_loadbufferx(state, source, sizeof(g_testFramework), "=gnubase.test", "t") != LUA_OK)
			throw std::runtime_error(lua_tostring(state, -1));
		lua_pushcfunction(state, traceback);
		if (lua_pcall(state, 1, 2, 0) != LUA_OK)
			throw std::runtime_error(lua_tostring(state, -1));
		lua_setfield(state, LUA_REGISTRYINDEX, g_finishTestsKey);
		lua_setfield(state, -2, "test");
		lua_pop(state, 1);
	}

	std::optional<std::string> Runtime::run(std::string_view code, const std::string& chunkName, int environment)
	{
		return execute(code, "=" + chunkName, environment); // shown as is in messages
	}

	int Runtime::newEnvironment()
	{
		lua_State* state = m_state.get();
		lua_newtable(state);
		lua_newtable(state); // its metatable
		lua_pushglobaltable(state);
		lua_setfield(state, -2, "__index");
		lua_setmetatable(state, -2);
		return luaL_ref(state, LUA_REGISTRYINDEX);
	}

	std::optional<std::string> Runtime::execute(std::string_view code, const std::string& luaChunkName, int environment)
	{
		rt::assertNotRealtime("scripting::Runtime::run");
		lua_State* state = m_state.get();
		const int top = lua_gettop(state);
		// A run inside a run, such as a user script that a script runs through the UI (#209), shares the outer run's
		// time limit and test cases.
		const bool outermost = m_depth == 0;
		++m_depth;
		if (outermost)
			m_limited = m_timeLimit.count() > 0;
		if (outermost && m_limited)
		{
			m_deadline = std::chrono::steady_clock::now() + m_timeLimit;
			lua_sethook(state, &Runtime::stopWhenLate, LUA_MASKCOUNT, g_hookCount);
		}
		const auto message = [state]() -> std::string
		{
			const char* text = lua_tostring(state, -1);
			return text != nullptr ? text : "(the error is not a string)";
		};
		lua_pushcfunction(state, traceback);
		int status = luaL_loadbufferx(state, code.data(), code.size(), luaChunkName.c_str(), "t");
		if (status == LUA_OK && environment != 0)
		{
			lua_rawgeti(state, LUA_REGISTRYINDEX, environment);
			if (lua_setupvalue(state, -2, 1) == nullptr) // a chunk's first upvalue is _ENV
				lua_pop(state, 1);
		}
		if (status == LUA_OK)
			status = lua_pcall(state, 0, 0, top + 1);
		std::optional<std::string> error;
		if (status != LUA_OK)
			error = message();
		lua_settop(state, top);
		if (!outermost)
		{
			--m_depth;
			return error;
		}
		if (m_stopped)
		{
			m_stopped = false;
			lua_sethook(state, &Runtime::stopWhenLate, LUA_MASKCOUNT, g_hookCount);
		}

		// The test cases the script registered run now, or are dropped if it failed. They print their report as they
		// run, so the error only sums it up, without a traceback.
		lua_getfield(state, LUA_REGISTRYINDEX, g_finishTestsKey);
		lua_pushboolean(state, error ? 0 : 1);
		if (lua_pcall(state, 1, 0, 0) != LUA_OK && !error)
			error = message();
		lua_settop(state, top);
		--m_depth; // only now: the test cases run code too
		m_limited = false;
		return error;
	}

	std::optional<std::string> Runtime::runFile(const std::filesystem::path& file, int environment)
	{
		std::string code;
		{
			std::ifstream in(file, std::ios::binary);
			if (!in)
				return "can't open " + file.u8string();
			code.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
		} // close the file before it runs, so that an edit can rewrite it while it waits
		if (!code.empty() && code.front() == '#')
			code.insert(0, "--");                                 // keeps the line numbers
		return execute(code, "@" + file.u8string(), environment); // a long path keeps its end in messages
	}

	void Runtime::stopWhenLate(lua_State* state, lua_Debug* /*debug*/)
	{
		// The hook stays, also in coroutines that outlive the run, so it checks that a limited run goes on.
		Runtime& runtime = **static_cast<Runtime**>(lua_getextraspace(state));
		if (!runtime.m_stopped && lua_gethookcount(state) == 1) // a coroutine that ran when a run was stopped
			lua_sethook(state, &Runtime::stopWhenLate, LUA_MASKCOUNT, g_hookCount);
		if (runtime.limited())
			runtime.checkTimeLimit(state);
	}

	void Runtime::checkTimeLimit(lua_State* state)
	{
		if (!m_stopped)
		{
			if (std::chrono::steady_clock::now() <= m_deadline)
				return;
			if (m_keepRunning && m_keepRunning())
			{
				m_deadline = std::chrono::steady_clock::now() + m_timeLimit;
				return;
			}
			// Stopped for good: the error comes again at every instruction, so code that catches it, e.g. with pcall,
			// gets it again right after, in its coroutine and in the main thread that the error goes on to.
			m_stopped = true;
			lua_sethook(m_state.get(), &Runtime::stopWhenLate, LUA_MASKCOUNT, 1);
		}
		// Every thread that checks a stopped run checks again at its next instruction, also one that wasn't late.
		lua_sethook(state, &Runtime::stopWhenLate, LUA_MASKCOUNT, 1);
		luaL_error(state, "the script ran longer than %d ms", static_cast<int>(m_timeLimit.count()));
	}

	Runtime& Runtime::self(lua_State* state)
	{
		return *static_cast<Runtime*>(lua_touserdata(state, lua_upvalueindex(1)));
	}

	bool Runtime::isGnubaseCall(lua_State* state, lua_Debug& frame)
	{
		if (lua_getinfo(state, "f", &frame) == 0)
			return false;
		const lua_CFunction function = lua_tocfunction(state, -1);
		lua_pop(state, 1);
		return function == &Runtime::callCommand || function == &Runtime::callFunction;
	}

	int Runtime::callCommand(lua_State* state)
	{
		Runtime& runtime = self(state);
		const std::string command = lua_tostring(state, lua_upvalueindex(2));
		std::string error;
		try
		{
			Json parameters = lua_isnoneornil(state, 1) ? Json::object() : toJson(state, 1, 0);
			fitToSchema(parameters, runtime.m_parameters[command]);
			const engine::Result result = runtime.m_client.call(command, parameters, g_callTimeout);
			if (result.ok())
			{
				runtime.takeEvents(state);
				push(state, result.value);
				return 1;
			}
			error = result.error;
		}
		catch (const std::exception& exception)
		{
			error = exception.what();
		}
		runtime.takeEvents(state); // a failed command has no events, but others may have arrived
		return luaL_error(state, "%s", error.c_str());
	}

	int Runtime::callFunction(lua_State* state)
	{
		Runtime& runtime = self(state);
		const Function& function = *static_cast<const Function*>(lua_touserdata(state, lua_upvalueindex(2)));
		lua_State* const outer = std::exchange(runtime.m_caller, state);
		std::string error;
		try
		{
			const Json result = function(lua_isnoneornil(state, 1) ? Json::object() : toJson(state, 1, 0));
			runtime.m_caller = outer;
			runtime.takeEvents(state);
			push(state, result);
			return 1;
		}
		catch (const std::exception& exception)
		{
			error = exception.what();
		}
		runtime.m_caller = outer;
		runtime.takeEvents(state);
		return luaL_error(state, "%s", error.c_str());
	}

	std::optional<std::string> Runtime::dispatchEvents(bool* handled)
	{
		m_handledEvents = false;
		lua_State* state = m_state.get();
		const int top = lua_gettop(state);
		lua_pushcfunction(state, traceback);
		lua_pushcfunction(state,
			[](lua_State* inner)
			{
				(*static_cast<Runtime**>(lua_getextraspace(inner)))->takeEvents(inner);
				return 0;
			});
		std::optional<std::string> error;
		if (lua_pcall(state, 0, 0, top + 1) != LUA_OK)
			error = lua_tostring(state, -1) != nullptr ? lua_tostring(state, -1) : "(the error is not a string)";
		lua_settop(state, top);
		if (handled != nullptr)
			*handled = m_handledEvents;
		return error;
	}

	int Runtime::print(lua_State* state)
	{
		std::ostream& output = self(state).m_output;
		const int count = lua_gettop(state);
		for (int i = 1; i <= count; ++i)
		{
			size_t length = 0;
			const char* text = luaL_tolstring(state, i, &length);
			if (i > 1)
				output << '\t';
			output.write(text, static_cast<std::streamsize>(length));
			lua_pop(state, 1);
		}
		output << '\n';
		output.flush();
		return 0;
	}

	int Runtime::on(lua_State* state)
	{
		luaL_checkstring(state, 1);
		luaL_checktype(state, 2, LUA_TFUNCTION);
		lua_getfield(state, LUA_REGISTRYINDEX, g_handlersKey);
		if (lua_getfield(state, -1, lua_tostring(state, 1)) != LUA_TTABLE)
		{
			lua_pop(state, 1);
			lua_newtable(state);
			lua_pushvalue(state, -1);
			lua_setfield(state, -3, lua_tostring(state, 1));
		}
		lua_pushvalue(state, 2);
		lua_rawseti(state, -2, static_cast<lua_Integer>(lua_rawlen(state, -2)) + 1);
		return 0;
	}

	int Runtime::off(lua_State* state)
	{
		luaL_checkstring(state, 1);
		luaL_checktype(state, 2, LUA_TFUNCTION);
		lua_getfield(state, LUA_REGISTRYINDEX, g_handlersKey);
		if (lua_getfield(state, -1, lua_tostring(state, 1)) != LUA_TTABLE)
			return 0;
		// A new list without the handler, so that a dispatch going through the old one goes on unchanged.
		lua_newtable(state);
		const auto count = static_cast<lua_Integer>(lua_rawlen(state, -2));
		lua_Integer kept = 0;
		for (lua_Integer i = 1; i <= count; ++i)
		{
			lua_rawgeti(state, -2, i);
			if (lua_rawequal(state, -1, 2) != 0)
				lua_pop(state, 1);
			else
				lua_rawseti(state, -2, ++kept);
		}
		lua_setfield(state, -3, lua_tostring(state, 1));
		return 0;
	}

	int Runtime::waitFor(lua_State* state)
	{
		Runtime& runtime = self(state);
		const std::string name = luaL_checkstring(state, 1);
		const double seconds = luaL_optnumber(state, 2, 10.0);
		const auto deadline = std::chrono::steady_clock::now() +
			std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(seconds));
		runtime.takeEvents(state);
		for (;;)
		{
			// The hook sees only Lua code, so a wait checks the time limit itself.
			if (runtime.limited())
				runtime.checkTimeLimit(state);
			const auto event = std::find_if(runtime.m_events.begin(), runtime.m_events.end(),
				[&name](const engine::Event& candidate) { return candidate.name == name; });
			if (event != runtime.m_events.end())
			{
				pushEvent(state, *event);
				runtime.m_events.erase(event);
				return 1;
			}
			const auto now = std::chrono::steady_clock::now();
			if (now >= deadline)
			{
				lua_pushnil(state);
				return 1;
			}
			if (!runtime.m_dispatching && !runtime.m_undispatched.empty())
			{
				runtime.takeEvents(state); // what handlers caused just now: their handlers don't wait for a message
				continue;
			}
			const auto until = runtime.limited() ? std::min(deadline, runtime.m_deadline) : deadline;
			const std::optional<engine::Message> message =
				runtime.m_client.wait(std::max(std::chrono::duration_cast<std::chrono::milliseconds>(until - now), {}));
			if (message && std::holds_alternative<engine::Event>(*message))
			{
				runtime.arrived(std::get<engine::Event>(*message));
				runtime.takeEvents(state);
			}
		}
	}

	int Runtime::later(lua_State* state)
	{
		luaL_checktype(state, 1, LUA_TFUNCTION);
		Runtime& runtime = self(state);
		// A function nothing runs would be dropped without a word: a script without the UI that runs them says so.
		if (!runtime.m_runsLater)
			return luaL_error(state, "gnubase.later needs the UI, which runs what it queues: this runtime has none");
		lua_pushvalue(state, 1);
		runtime.m_later.push_back(luaL_ref(state, LUA_REGISTRYINDEX));
		return 0;
	}

	std::optional<std::string> Runtime::runLater(bool* ran)
	{
		if (ran != nullptr)
			*ran = false;
		if (m_later.empty())
			return std::nullopt;
		// The functions that are queued now: one that asks to run later again runs in the next call, so that a
		// function that keeps asking can't hold the UI.
		std::vector<int> queued;
		queued.swap(m_later);
		lua_State* state = m_state.get();
		const int top = lua_gettop(state);
		lua_pushcfunction(state, traceback);
		std::optional<std::string> error;
		for (const int reference : queued)
		{
			lua_rawgeti(state, LUA_REGISTRYINDEX, reference);
			if (lua_pcall(state, 0, 0, top + 1) != LUA_OK && !error)
				error = lua_tostring(state, -1) != nullptr ? lua_tostring(state, -1) : "(the error is not a string)";
			lua_settop(state, top + 1);
			luaL_unref(state, LUA_REGISTRYINDEX, reference);
		}
		lua_settop(state, top);
		if (ran != nullptr)
			*ran = true;
		return error;
	}

	int Runtime::events(lua_State* state)
	{
		Runtime& runtime = self(state);
		runtime.takeEvents(state);
		lua_createtable(state, static_cast<int>(runtime.m_events.size()), 0);
		lua_Integer index = 1;
		for (const engine::Event& event : runtime.m_events)
		{
			pushEvent(state, event);
			lua_rawseti(state, -2, index++);
		}
		runtime.m_events.clear();
		return 1;
	}

	void Runtime::arrived(const engine::Event& event)
	{
		m_events.push_back(event);
		if (m_events.size() > g_maxQueuedEvents)
			m_events.pop_front();
		m_undispatched.push_back(event);
	}

	void Runtime::collectEvents()
	{
		while (const std::optional<engine::Message> message = m_client.poll())
			if (const auto* event = std::get_if<engine::Event>(&*message))
				arrived(*event);
	}

	bool Runtime::eventsLeft()
	{
		collectEvents();
		return !m_undispatched.empty();
	}

	void Runtime::takeEvents(lua_State* state)
	{
		collectEvents();
		// A handler that runs, and calls a command or a function in its middle, still goes on with what its event
		// said: handling a newer one now would let it overwrite that one's state with its own, older one.
		if (m_dispatching)
			return;
		// Only as many as there are now: a handler whose own command causes its event again would never end this.
		for (size_t left = m_undispatched.size(); left > 0; --left)
		{
			const engine::Event event = std::move(m_undispatched.front());
			m_undispatched.pop_front();
			struct End
			{
				bool& dispatching;
				~End() { dispatching = false; } // also when a handler fails: Lua's errors are C++ exceptions here
			};
			const End end{m_dispatching};
			m_dispatching = true;
			dispatch(state, event, m_handledEvents);
		}
	}
}
