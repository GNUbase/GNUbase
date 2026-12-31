// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/midi/deviceparameters.h"

#include "engine/engine.h"
#include "platform/audio/device.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <functional>
#include <set>
#include <string_view>
#include <utility>

namespace gnubase::engine::midi
{
	namespace
	{
		// Where Roland's checksum starts unless a message says so: after the manufacturer, device, model and command.
		constexpr int g_checksumFrom = 5;

		const Json& emptyList()
		{
			static const Json none = Json::array();
			return none;
		}

		const Json& listOf(const Json& object, const char* key)
		{
			const auto found = object.find(key);
			return found == object.end() ? emptyList() : *found;
		}

		// The element of list whose key is name, or null.
		const Json* find(const Json& list, const char* key, const std::string& name)
		{
			const auto found =
				std::find_if(list.begin(), list.end(), [&](const Json& each) { return each.at(key) == name; });
			return found == list.end() ? nullptr : &*found;
		}

		std::string parentOf(const std::string& path)
		{
			const size_t slash = path.rfind('/');
			return slash == std::string::npos ? std::string() : path.substr(0, slash);
		}

		// "the parameter Level of Part 1 of Rack", for messages.
		std::string titleOf(const std::string& parameter, const std::string& node)
		{
			return "the parameter " + parameter + (node.empty() ? std::string() : " of " + node);
		}

		bool isWordStart(char c)
		{
			return c == '_' || (std::isalpha(static_cast<unsigned char>(c)) != 0);
		}

		bool isWord(char c)
		{
			return isWordStart(c) || (std::isdigit(static_cast<unsigned char>(c)) != 0);
		}

		// Reads a formula (MIDI Devices p. 25): whole numbers and names with +, -, * and parentheses. In double, which
		// is exact far past any value that fits into a message and doesn't overflow.
		class Formula
		{
		public:
			using Lookup = std::function<double(const std::string& name)>;

			Formula(std::string_view text, const Lookup& lookup) : m_text(text), m_lookup(lookup) {}

			double value()
			{
				const double result = sum();
				if (peek() != '\0')
					fail();
				return result;
			}

		private:
			char peek()
			{
				while (m_at < m_text.size() && m_text[m_at] == ' ')
					++m_at;
				return m_at < m_text.size() ? m_text[m_at] : '\0';
			}

			bool take(char wanted)
			{
				if (peek() != wanted)
					return false;
				++m_at;
				return true;
			}

			[[noreturn]] void fail() const
			{
				throw CommandError("the formula " + std::string(m_text) + " can't be read");
			}

			double sum()
			{
				double result = product();
				for (;;)
				{
					if (take('+'))
						result += product();
					else if (take('-'))
						result -= product();
					else
						return result;
				}
			}

			double product()
			{
				double result = factor();
				while (take('*'))
					result *= factor();
				return result;
			}

			// Recurses once per character at most, and the schema limits a formula to 64.
			double factor()
			{
				if (take('-'))
					return -factor();
				if (take('('))
				{
					const double result = sum();
					if (!take(')'))
						fail();
					return result;
				}
				const char first = peek();
				const size_t start = m_at;
				if (isWordStart(first))
				{
					while (m_at < m_text.size() && isWord(m_text[m_at]))
						++m_at;
					return m_lookup(std::string(m_text.substr(start, m_at - start)));
				}
				double number = 0;
				while (m_at < m_text.size() && std::isdigit(static_cast<unsigned char>(m_text[m_at])) != 0)
					number = (number * 10) + (m_text[m_at++] - '0');
				if (m_at == start)
					fail();
				return number;
			}

			std::string_view m_text;
			const Lookup& m_lookup;
			size_t m_at = 0;
		};

		// The formula of a message's value: the parameter's, else x, the parameter's own value, for the last value and
		// 0 for the others.
		std::string formulaOf(const Json& parameter, const Json& messageValues, size_t index)
		{
			const auto name = messageValues[index].at("name").get<std::string>();
			const auto formulas = parameter.find("values");
			if (formulas != parameter.end() && formulas->contains(name))
				return formulas->at(name).get<std::string>();
			return index + 1 == messageValues.size() ? "x" : "0";
		}

		// The bits of a message's value that go into one of its bytes.
		struct ValuePart
		{
			int byte = 0;
			int shift = 0;  // the value's lowest bit in this byte
			int offset = 0; // where that bit is in the byte
			int mask = 0;   // the byte's bits it uses
		};

		// The lowest bits first.
		std::vector<ValuePart> partsOf(const Json& value)
		{
			const int bits = value.value("bits", 7);
			const int perByte = value.value("bitsPerByte", 7);
			const int offset = value.value("bitOffset", 0);
			const int step = value.value("lowFirst", false) ? 1 : -1;
			std::vector<ValuePart> parts;
			for (int shift = 0, byte = value.at("byte").get<int>(); shift < bits; shift += perByte, byte += step)
				parts.push_back({byte, shift, offset, ((1 << std::min(perByte, bits - shift)) - 1) << offset});
			return parts;
		}

		void checkMessage(const Json& message, const std::string& device)
		{
			const std::string title =
				"the SysEx message " + message.at("name").get<std::string>() + " of " + std::string(device);
			const auto bytes = message.at("bytes").get<std::vector<int>>();
			if (bytes.front() != 0xF0 || bytes.back() != 0xF7 ||
				std::any_of(bytes.begin() + 1, bytes.end() - 1, [](int byte) { return byte > 0x7F; }))
				throw CommandError(title + " needs F0 first, F7 last and bytes up to 7F between them");
			// The last byte that the message's own content may use.
			const bool checksum = message.value("checksum", std::string("none")) == "roland";
			const int last = static_cast<int>(bytes.size()) - (checksum ? 3 : 2);
			if (checksum && message.value("checksumFrom", g_checksumFrom) > last)
				throw CommandError(title + " has nothing for its checksum to cover");
			std::vector<int> used(bytes.size());
			for (const Json& value : listOf(message, "values"))
			{
				const auto refuse = [&](const char* why)
				{ throw CommandError("the value " + value.at("name").get<std::string>() + " of " + title + why); };
				if (std::min(value.value("bitsPerByte", 7), value.value("bits", 7)) + value.value("bitOffset", 0) > 7)
					refuse(" doesn't fit into a byte's 7 bits");
				for (const ValuePart& part : partsOf(value))
				{
					if (part.byte < 1 || part.byte > last)
						refuse(" is outside the message");
					int& taken = used.at(static_cast<size_t>(part.byte));
					if ((taken & part.mask) != 0)
						refuse(" overlaps another one");
					taken |= part.mask;
				}
			}
		}

		void checkParameter(const Json& device, const std::string& node, const Json& parameter)
		{
			const std::string title = titleOf(parameter.at("name").get<std::string>(), node);
			const bool controller = parameter.contains("controller");
			if (controller == parameter.contains("sysex"))
				throw CommandError(title + " needs either a controller or a SysEx message");
			const int min = parameter.value("min", 0);
			const int max = parameter.value("max", 127);
			const int start = parameter.value("default", min);
			if (min > max || start < min || start > max)
				throw CommandError(title + " needs min <= default <= max");
			if (controller)
			{
				if (min < 0 || max > 127)
					throw CommandError(title + " sends a controller, whose range is 0 to 127");
				if (parameter.contains("values"))
					throw CommandError(title + " sends a controller, which has no values");
				return;
			}
			const auto name = parameter.at("sysex").get<std::string>();
			const Json* message = find(listOf(device, "sysexMessages"), "name", name);
			if (message == nullptr)
				throw CommandError(title + " sends the SysEx message " + name + ", which the device doesn't have");
			const Json formulas = parameter.value("values", Json::object());
			for (const auto& [value, formula] : formulas.items())
			{
				if (find(listOf(*message, "values"), "name", value) == nullptr)
					throw CommandError(std::string(title)
							.append(" has a formula for ")
							.append(value)
							.append(", which its message doesn't have"));
				// Names that aren't there yet may come later (MIDI Devices p. 31), so only the form counts.
				const auto text = formula.get<std::string>();
				const Formula::Lookup any = [](const std::string&) { return 0.0; };
				Formula(text, any).value();
			}
		}

		void checkNode(const Json& device, const Json& node, std::set<std::string>& paths)
		{
			const auto path = node.at("path").get<std::string>();
			const Json& nodes = device.at("nodes");
			if (!paths.insert(path).second)
				throw CommandError(path.empty() ? "the device is twice in its nodes" : "there are two nodes " + path);
			if (!path.empty())
			{
				if (path.back() == '/' || path.front() == '/' || path.find("//") != std::string::npos)
					throw CommandError("the node " + path + " needs a name");
				if (const std::string parent = parentOf(path);
					!parent.empty() && find(nodes, "path", parent) == nullptr)
					throw CommandError("the node " + path + " needs its parent " + parent);
			}
			const Json variables = node.value("variables", Json::object());
			for (const auto& [name, value] : variables.items())
				if (name.empty() || !isWordStart(name.front()) || !std::all_of(name.begin(), name.end(), isWord) ||
					name == "x" || name == "channel")
					throw CommandError(std::string("a variable needs a name of letters, digits and _, other than x and "
												   "channel, not ")
							.append(name));
			const Json& parameters = listOf(node, "parameters");
			if (node.contains("sameAs"))
			{
				const auto shared = node.at("sameAs").get<std::string>();
				const Json* original = find(nodes, "path", shared);
				if (shared == path || original == nullptr || original->contains("sameAs"))
					throw CommandError("the node " + path + " can't have the parameters of " + shared);
				if (!parameters.empty())
					throw CommandError(
						"the node " + path + " has the parameters of " + shared + ", so none of its own");
			}
			std::set<std::string> names;
			for (const Json& parameter : parameters)
			{
				const auto name = parameter.at("name").get<std::string>();
				if (!names.insert(name).second)
					throw CommandError(titleOf(name, path) + " is there twice");
				checkParameter(device, path, parameter);
			}
		}
	}

	Json deviceNodesSchema()
	{
		Json schema = Json::parse(R"({"type": "array", "items": {"type": "object", "additionalProperties": false,
			"required": ["path"], "properties": {"path": {"type": "string"},
			"channel": {"type": "integer", "minimum": 1, "maximum": 16}, "sameAs": {"type": "string"},
			"variables": {"type": "object", "additionalProperties": {"type": "integer"}},
			"parameters": {"type": "array", "items": {"type": "object", "additionalProperties": false,
			"required": ["name"], "properties": {"name": {"type": "string", "minLength": 1},
			"controller": {"type": "integer", "minimum": 0, "maximum": 127}, "sysex": {"type": "string"},
			"values": {"type": "object", "additionalProperties": {"type": "string", "maxLength": 64}}}}}}}})");
		const Json value = {{"type", "integer"}, {"minimum", -g_maxParameterValue}, {"maximum", g_maxParameterValue}};
		Json& node = schema["items"]["properties"];
		node["variables"]["additionalProperties"] = value;
		for (const char* key : {"min", "max", "default"})
			node["parameters"]["items"]["properties"][key] = value;
		return schema;
	}

	Json sysexMessagesSchema()
	{
		Json schema = Json::parse(R"({"type": "array", "uniqueBy": "name", "items": {"type": "object",
			"additionalProperties": false, "required": ["name", "bytes"], "properties": {
			"name": {"type": "string", "minLength": 1},
			"bytes": {"type": "array", "minItems": 3, "items": {"type": "integer", "minimum": 0, "maximum": 255}},
			"checksum": {"type": "string", "enum": ["none", "roland"]},
			"checksumFrom": {"type": "integer", "minimum": 1},
			"values": {"type": "array", "uniqueBy": "name", "items": {"type": "object", "additionalProperties": false,
			"required": ["name", "byte"], "properties": {"name": {"type": "string", "minLength": 1},
			"byte": {"type": "integer", "minimum": 1},
			"bits": {"type": "integer", "minimum": 1, "maximum": 28},
			"bitsPerByte": {"type": "integer", "minimum": 1, "maximum": 7},
			"bitOffset": {"type": "integer", "minimum": 0, "maximum": 6}, "lowFirst": {"type": "boolean"}}}}}}})");
		schema["items"]["properties"]["bytes"]["maxItems"] = audio::MidiMessage::g_maxBytes;
		return schema;
	}

	Json deviceSnapshotsSchema()
	{
		return Json::parse(R"({"type": "array", "uniqueBy": ["folder", "name"], "items": {"type": "object",
			"additionalProperties": false, "required": ["name"], "properties": {
			"name": {"type": "string", "minLength": 1}, "folder": {"type": "string"}, "node": {"type": "string"},
			"parameters": {"type": "object", "additionalProperties": {"type": "object",
				"additionalProperties": {"type": "integer"}}},
			"controls": {"type": "object", "additionalProperties": {"type": "object",
				"additionalProperties": {"type": "integer"}}}}}})");
	}

	void checkDeviceParameters(const Json& device, const std::string& name)
	{
		for (const Json& message : listOf(device, "sysexMessages"))
			checkMessage(message, name);
		std::set<std::string> paths;
		for (const Json& node : listOf(device, "nodes"))
			checkNode(device, node, paths);
		for (const Json& panel : listOf(device, "panels"))
		{
			if (const auto node = panel.find("node");
				node != panel.end() && !node->get<std::string>().empty() && paths.count(node->get<std::string>()) == 0)
			{
				const auto panelName = panel.at("name").get<std::string>();
				const auto nodePath = node->get<std::string>();
				throw CommandError(std::string("the panel ")
						.append(panelName)
						.append(" of ")
						.append(name)
						.append(" is assigned to node ")
						.append(nodePath)
						.append(", which ")
						.append(name)
						.append(" doesn't have"));
			}
			for (const Json& control : panel.at("controls"))
				if (control.contains("parameter"))
				{
					const auto parameter = control.at("parameter").get<std::string>();
					const auto node = controlNode(panel, control, panel.value("node", std::string()));
					if (deviceParameter(device, node, parameter) == nullptr)
						throw CommandError("the control " + control.at("name").get<std::string>() + " of " +
							panel.at("name").get<std::string>() + " is assigned to " + titleOf(parameter, node) +
							", which " + name + " doesn't have");
				}
		}
	}

	const Json& deviceParameters(const Json& device, const std::string& node)
	{
		const Json& nodes = listOf(device, "nodes");
		const Json* found = find(nodes, "path", node);
		if (found != nullptr && found->contains("sameAs"))
			found = find(nodes, "path", found->at("sameAs").get<std::string>());
		return found == nullptr ? emptyList() : listOf(*found, "parameters");
	}

	const Json* deviceParameter(const Json& device, const std::string& node, const std::string& name)
	{
		return find(deviceParameters(device, node), "name", name);
	}

	bool deviceHasNode(const Json& device, const std::string& node)
	{
		return find(listOf(device, "nodes"), "path", node) != nullptr;
	}

	std::vector<std::string> nodeGroup(const Json& device, const std::string& node)
	{
		const Json& nodes = listOf(device, "nodes");
		// The node whose parameters the others have: the node itself unless it has another's.
		std::string shared = node;
		if (const Json* found = find(nodes, "path", node); found != nullptr && found->contains("sameAs"))
			shared = found->at("sameAs").get<std::string>();
		std::vector<std::string> group{shared};
		for (const Json& each : nodes)
			// Only a node that shares another one's parameters does: the device itself shares nobody's, although its
			// path is empty as a node without sameAs looks.
			if (each.contains("sameAs") && each.at("path") != shared && each.at("sameAs").get<std::string>() == shared)
				group.push_back(each.at("path").get<std::string>());
		return group;
	}

	bool panelShownFor(const Json& device, const Json& panel, const std::string& node)
	{
		const auto own = panel.value("node", std::string());
		if (own == node)
			return true;
		const std::vector<std::string> group = nodeGroup(device, own);
		return std::find(group.begin(), group.end(), node) != group.end();
	}

	int nodeChannel(const Json& device, const std::string& node)
	{
		const Json& nodes = listOf(device, "nodes");
		for (std::string path = node;; path = parentOf(path))
		{
			const Json* found = find(nodes, "path", path);
			if (found != nullptr)
			{
				const int channel = found->value("channel", 0);
				if (channel != 0)
					return std::max(channel, 1);
			}
			if (path.empty())
				return 1;
		}
	}

	std::string controlNode(const Json& panel, const Json& control, const std::string& shownFor)
	{
		const auto own = panel.value("node", std::string());
		if (const auto node = control.find("node"); node != control.end())
		{
			const auto named = node->get<std::string>();
			// A control that names the node of its panel acts on the node whose view of the panel it is, as the Edit
			// Panel window writes the node of the parameter that a control is assigned to: one panel serves every
			// node that shares its node's parameters, and each of them sets and sends its own.
			if (named == own)
				return shownFor.empty() ? own : shownFor;
			return named;
		}
		// A control without a node of its own acts on the device itself, as it always has.
		return {};
	}

	const Json* devicePanel(const Json& device, const std::string& name)
	{
		return find(listOf(device, "panels"), "name", name);
	}

	Json resolvedPanel(const Json& device, Json panel, const std::string& shownFor)
	{
		const std::string view = shownFor.empty() ? panel.value("node", std::string()) : shownFor;
		for (Json& control : panel.at("controls"))
			if (control.contains("parameter"))
				if (const Json* parameter = deviceParameter(
						device, controlNode(panel, control, view), control.at("parameter").get<std::string>()))
					for (const char* key : {"min", "max", "default"})
						if (parameter->contains(key))
							control[key] = parameter->at(key);
		return panel;
	}

	std::vector<uint8_t> parameterMessage(
		const Json& device, const std::string& node, const Json& parameter, int value, const Json& values)
	{
		const Json& nodes = listOf(device, "nodes");
		// From the node up to the device: calls each(node) until it returns true.
		const auto upwards = [&](const auto& each)
		{
			for (std::string path = node;; path = parentOf(path))
			{
				const Json* found = find(nodes, "path", path);
				if ((found != nullptr && each(*found)) || path.empty())
					return;
			}
		};
		const int channel = nodeChannel(device, node);
		if (parameter.contains("controller"))
			return {static_cast<uint8_t>(0xB0 | (channel - 1)), parameter.at("controller").get<uint8_t>(),
				static_cast<uint8_t>(value)};

		const auto name = parameter.at("sysex").get<std::string>();
		const std::string title = titleOf(parameter.at("name").get<std::string>(), node);
		const Json* message = find(listOf(device, "sysexMessages"), "name", name);
		if (message == nullptr)
			throw CommandError(title + " sends the SysEx message " + name + ", which the device doesn't have");
		const Formula::Lookup lookup = [&](const std::string& word) -> double
		{
			if (word == "x")
				return value;
			if (word == "channel")
				return channel;
			const Json* variable = nullptr;
			upwards(
				[&](const Json& each)
				{
					const auto variables = each.find("variables");
					if (variables != each.end() && variables->contains(word))
						variable = &variables->at(word);
					return variable != nullptr;
				});
			if (variable != nullptr)
				return variable->get<double>();
			if (values.contains(word))
				return values.at(word).get<double>();
			throw CommandError(std::string("a formula of ")
					.append(title)
					.append(" names ")
					.append(word)
					.append(", which is neither a variable nor a parameter there"));
		};
		auto bytes = message->at("bytes").get<std::vector<uint8_t>>();
		const Json& messageValues = listOf(*message, "values");
		for (size_t i = 0; i < messageValues.size(); ++i)
		{
			const Json& messageValue = messageValues[i];
			const std::string formula = formulaOf(parameter, messageValues, i);
			const double result = Formula(formula, lookup).value();
			const int most = (1 << messageValue.value("bits", 7)) - 1;
			if (std::isnan(result) || result < 0 || result > most)
				throw CommandError("the value " + messageValue.at("name").get<std::string>() + " of " + title +
					" is outside 0 to " + std::to_string(most));
			const auto whole = static_cast<unsigned>(result);
			for (const ValuePart& part : partsOf(messageValue))
			{
				// at, as the setting may come from a file nobody checked.
				uint8_t& byte = bytes.at(static_cast<size_t>(part.byte));
				const auto mask = static_cast<unsigned>(part.mask);
				byte = static_cast<uint8_t>((byte & ~mask) | (((whole >> part.shift) << part.offset) & mask));
			}
		}
		if (message->value("checksum", std::string("none")) == "roland" && bytes.size() >= 3)
		{
			unsigned sum = 0;
			for (size_t i = message->value("checksumFrom", size_t{g_checksumFrom}); i + 2 < bytes.size(); ++i)
				sum += bytes[i];
			bytes[bytes.size() - 2] = static_cast<uint8_t>((128 - (sum % 128)) % 128);
		}
		return bytes;
	}
}
