// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/schema.h"

#include <cstdint>
#include <string>
#include <vector>

// The structure of a MIDI device (#877, the separate document MIDI Devices pp. 7-8 and 23-32,
// docs/features/midi-devices.md): its nodes with their variables and parameters, the SysEx messages that parameters
// send, and snapshots of their values, all kept with the device in the user setting midi.devices.
namespace gnubase::engine::midi
{
	// The largest value a parameter can have: four SysEx bytes of seven bits.
	inline constexpr int g_maxParameterValue = (1 << 28) - 1;

	// The schemas of a device's nodes, sysexMessages and snapshots.
	Json deviceNodesSchema();
	Json sysexMessagesSchema();
	Json deviceSnapshotsSchema();

	// What the schemas can't say, for the device of that name: nodes have parents and names of their own, a node that
	// shares another's parameters has none itself, parameters send a controller or a SysEx message the device has with
	// formulas that can be read, a message's values fit into its bytes without overlapping, and a panel's controls name
	// parameters that are there. Throws CommandError.
	void checkDeviceParameters(const Json& device, const std::string& name);

	// The parameter of a node (its path, "" for the device itself), the shared one if the node has another's (sameAs).
	// Null if there is none.
	const Json* deviceParameter(const Json& device, const std::string& node, const std::string& name);

	// The parameters of a node, its own or the shared ones; an empty list if there is no such node.
	const Json& deviceParameters(const Json& device, const std::string& node);

	// Whether a device has a node of that path.
	bool deviceHasNode(const Json& device, const std::string& node);

	// The nodes that share a node's parameters (sameAs): the node whose parameters they are, which is the node itself
	// unless it has another's, and the nodes that have them.
	std::vector<std::string> nodeGroup(const Json& device, const std::string& node);

	// Whether a panel is shown for a node: for the node it belongs to, or for one that shares that node's parameters.
	// Such a panel is the identical nodes' one panel (the separate document MIDI Devices p. 19).
	bool panelShownFor(const Json& device, const Json& panel, const std::string& node);

	// The MIDI channel that a node's messages go on: its own, or the nearest parent's with one, 1 without any.
	int nodeChannel(const Json& device, const std::string& node);

	// The node that a panel's control acts on: the node it names, or the device itself for a control without one. A
	// control that names the node of its panel acts on the node whose view of the panel it is, shownFor, which is the
	// panel's own node when left out.
	std::string controlNode(const Json& panel, const Json& control, const std::string& shownFor);

	// The panel of a device by its name, or null: the one that a subpanel control of another panel embeds, and that
	// midiDevice.sendControl and midiDevice.panelValues name.
	const Json* devicePanel(const Json& device, const std::string& name);

	// A panel of the device whose controls that are assigned to parameters have the parameters' min, max and default,
	// as the node shownFor sees them: empty for the panel's own node.
	Json resolvedPanel(const Json& device, Json panel, const std::string& shownFor = {});

	// The MIDI message that sends the node's parameter at value: a controller on the node's MIDI channel, or the
	// parameter's SysEx message. values are those of the node's parameters by name, for formulas that name them.
	// Throws CommandError if a formula names what isn't there or gives a value that its bits can't hold.
	std::vector<uint8_t> parameterMessage(
		const Json& device, const std::string& node, const Json& parameter, int value, const Json& values);
}
