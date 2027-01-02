// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/plugins/pluginslot.h"

#include "engine/document/document.h"
#include "engine/graph/graph.h"
#include "engine/midi/midivalues.h"
#include "engine/processors/builtinplugin.h"
#include "engine/time/tempomap.h"
#include "platform/log.h"
#include "platform/rt/realtime.h"
#include "plugin/remote/proxy.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <exception>
#include <limits>

namespace gnubase::engine::plugins
{
	static_assert(processors::BuiltinPlugin::g_maxTransportSegments == g_maxTransportSegments);

	namespace
	{
		constexpr uint32_t g_maxBank = 16383; // MIDI's bank select: 14 bits
		constexpr uint32_t g_bankSelect = 0;
		constexpr uint32_t g_bankSelectLsb = 32;
		// How long a rescan looks for moments without a block to read moved values in, all together.
		constexpr std::chrono::milliseconds g_quietReadTime{500};
		constexpr uint32_t g_midi2Voice = 0x40000000; // a MIDI 2.0 channel voice message on group 0

		void silence(const graph::ProcessContext& context) noexcept
		{
			for (int c = 0; c < context.channels; ++c)
				std::fill(context.audio[c], context.audio[c] + context.frames, 0.0f);
		}

		// Values converted through a plugin aren't equal to the last bit.
		bool sameValue(double one, double other) noexcept
		{
			return std::abs(one - other) <= 1e-6 * std::max(1.0, std::abs(other));
		}

		// A plugin's output as a node's audio; a mono output feeds every channel of the node.
		void copyBuffer(const plugin::AudioBuffer& output, const graph::ProcessContext& context) noexcept
		{
			for (int c = 0; c < context.channels; ++c)
			{
				const uint32_t source = output.channelCount == 1 ? 0 : static_cast<uint32_t>(c);
				if (source < output.channelCount)
					std::memcpy(context.audio[c], output.channels[source], context.frames * sizeof(float));
				else
					std::fill(context.audio[c], context.audio[c] + context.frames, 0.0f);
			}
		}
	}

	PluginSlot::PluginSlot(
		std::unique_ptr<plugin::Plugin> plugin, uint64_t slot, rt::MpmcQueue<ParameterChange>* changes)
		: m_slot(slot), m_changeQueue(changes), m_plugin(std::move(plugin)),
		  m_eventsIn(graph::g_maxEventsPerBlock, 65536), m_eventsOut(graph::g_maxEventsPerBlock, 65536),
		  m_transport(g_maxTransportSegments)
	{
		m_ports = plugin::extension<plugin::AudioPorts>(*m_plugin);
		m_portActivation = plugin::extension<plugin::AudioPortsActivation>(*m_plugin);
		m_sideChainOnAudioThread =
			m_portActivation != nullptr && m_portActivation->audioPortsActivatableWhileProcessing();
		m_latency = plugin::extension<plugin::Latency>(*m_plugin);
		m_waitingEnds.reserve(graph::g_maxEventsPerBlock);
		captureParameters();
		capturePorts();
	}

	std::vector<plugin::AudioPortInfo> PluginSlot::outputPorts() const
	{
		const std::scoped_lock lock(m_parameterMutex);
		return m_outputInfos;
	}

	std::vector<plugin::AudioPortInfo> PluginSlot::sideChainInputs() const
	{
		const std::scoped_lock lock(m_parameterMutex);
		return m_sideChainInfos;
	}

	bool PluginSlot::setSideChainEnabled(std::optional<bool> enabled)
	{
		SideChainActivation wanted = SideChainActivation::Default;
		if (enabled.has_value())
			wanted = *enabled ? SideChainActivation::On : SideChainActivation::Off;
		const SideChainActivation previous = m_wantedSideChain.exchange(wanted, std::memory_order_relaxed);
		if (previous == wanted || m_portActivation == nullptr || m_sideChainOnAudioThread)
			return false;
		// Without an explicit switch the ports stay as they are; from on they stay on, so removing the last
		// connection needs no restart.
		if (wanted == SideChainActivation::Default && previous == SideChainActivation::On)
			return false;
		const std::scoped_lock lock(m_parameterMutex);
		return !m_sideChainInfos.empty();
	}

	std::vector<plugin::AudioPortInfo> PluginSlot::readPorts(bool input) const
	{
		std::vector<plugin::AudioPortInfo> infos(m_ports != nullptr ? m_ports->audioPortCount(input) : 0);
		for (uint32_t i = 0; i < infos.size(); ++i)
			m_ports->audioPortInfo(input, i, infos[i]);
		// The port that allocate makes the main one: the first flagged, or the first output without a flag.
		constexpr uint32_t flag = plugin::AudioPortInfo::Main;
		auto main = std::find_if(
			infos.begin(), infos.end(), [](const plugin::AudioPortInfo& info) { return (info.flags & flag) != 0; });
		if (!input && main == infos.end())
			main = infos.begin();
		for (auto info = infos.begin(); info != infos.end(); ++info)
			info->flags = info == main ? info->flags | flag : info->flags & ~flag;
		return infos;
	}

	void PluginSlot::capturePorts()
	{
		std::vector<plugin::AudioPortInfo> outputs = readPorts(false);
		std::vector<plugin::AudioPortInfo> inputs = readPorts(true);
		inputs.erase(std::remove_if(inputs.begin(), inputs.end(), [](const plugin::AudioPortInfo& info)
						 { return (info.flags & plugin::AudioPortInfo::Main) != 0; }),
			inputs.end());
		const std::scoped_lock lock(m_parameterMutex);
		m_outputInfos = std::move(outputs);
		m_sideChainInfos = std::move(inputs);
	}

	bool PluginSlot::setOutputs(const std::set<uint32_t>& outputs)
	{
		const std::scoped_lock lock(m_parameterMutex);
		if (m_wantedOutputs == outputs)
			return false;
		m_wantedOutputs = outputs;
		return true;
	}

	bool PluginSlot::outputsActivated() const
	{
		const std::scoped_lock lock(m_parameterMutex);
		return m_wantedOutputs == m_activeOutputs;
	}

	void PluginSlot::activateOutputs()
	{
		// A failed plugin takes none: activate() switches them once it is reloaded.
		if (const auto* remote = dynamic_cast<const plugin::remote::RemotePlugin*>(m_plugin.get());
			remote != nullptr && remote->failure() != plugin::remote::Failure::None)
			return;
		std::set<uint32_t> wanted;
		{
			const std::scoped_lock lock(m_parameterMutex);
			wanted = m_wantedOutputs;
		}
		// Ports nobody asked for keep the plugin's own default. A plugin without the extension has them all on. The
		// main one stays on: a return kept from another instrument may name it.
		std::set<uint32_t> active = wanted;
		if (auto* activation = plugin::extension<plugin::AudioPortsActivation>(*m_plugin); activation != nullptr)
		{
			const std::vector<plugin::AudioPortInfo> infos = readPorts(false);
			for (uint32_t port = 0; port < infos.size(); ++port)
			{
				const bool on = wanted.count(port) != 0;
				if ((infos[port].flags & plugin::AudioPortInfo::Main) != 0 || (!on && m_activeOutputs.count(port) == 0))
					continue;
				// One that wasn't switched, e.g. as the plugin crashed, counts as the other way round: the next
				// activation tries again.
				if (activation->setAudioPortActive(false, port, on))
					continue;
				if (on)
					active.erase(port);
				else
					active.insert(port);
			}
		}
		m_activeOutputs = std::move(active);
	}

	void PluginSlot::activateSideChain()
	{
		if (const auto* remote = dynamic_cast<const plugin::remote::RemotePlugin*>(m_plugin.get());
			remote != nullptr && remote->failure() != plugin::remote::Failure::None)
			return; // retry after the proxy reloads
		const SideChainActivation wanted = m_wantedSideChain.load(std::memory_order_relaxed);
		bool applied = true;
		if (m_portActivation != nullptr && (wanted != SideChainActivation::Default || wanted != m_appliedSideChain))
		{
			const std::vector<plugin::AudioPortInfo> inputs = readPorts(true);
			for (uint32_t port = 0; port < inputs.size(); ++port)
				if ((inputs[port].flags & plugin::AudioPortInfo::Main) == 0 &&
					!m_portActivation->setAudioPortActive(true, port, wanted != SideChainActivation::Off))
					applied = false;
		}
		m_appliedSideChain = applied ? std::optional<SideChainActivation>(wanted) : std::nullopt;
	}

	void PluginSlot::activateSideChainWhileProcessing(SideChainActivation wanted) noexcept
	{
		if (!m_sideChainOnAudioThread || !m_started || wanted == m_appliedSideChain)
			return;
		bool applied = true;
		for (uint32_t port = 0; port < m_inputSideChain.size(); ++port)
			if (m_inputSideChain[port] >= 0 &&
				!m_portActivation->setAudioPortActiveWhileProcessing(true, port, wanted != SideChainActivation::Off))
				applied = false;
		m_appliedSideChain = applied ? std::optional<SideChainActivation>(wanted) : std::nullopt;
	}

	void PluginSlot::copyOutput(uint32_t port, const graph::ProcessContext& context) const noexcept
	{
		if (m_played && port < m_outputs.size() && port != m_mainOutput && context.frames <= m_maxFrames)
			copyBuffer(m_outputs[port], context);
		else
			silence(context);
	}

	std::vector<PluginParameter> PluginSlot::parameters() const
	{
		const std::scoped_lock lock(m_parameterMutex);
		return m_parameters;
	}

	ParameterText PluginSlot::paramValueToText(uint32_t param, double value) const
	{
		if (failed())
			return {};
		const std::scoped_lock lock(m_pluginMutex);
		if (!m_plugin)
			return {};
		auto* params = plugin::extension<plugin::Params>(*m_plugin);
		if (params == nullptr)
			return {};
		std::string text;
		if (!params->paramValueToText(param, value, text))
		{
			const auto* query = plugin::extension<plugin::ParamTextQuery>(*m_plugin);
			return {std::nullopt, query != nullptr && query->paramTextUnanswered()};
		}
		return {std::move(text), false};
	}

	ParameterNumber PluginSlot::paramTextToValue(uint32_t param, std::string_view text) const
	{
		if (failed())
			return {};
		const std::scoped_lock lock(m_pluginMutex);
		if (!m_plugin)
			return {};
		auto* params = plugin::extension<plugin::Params>(*m_plugin);
		if (params == nullptr)
			return {};
		double value = 0.0;
		if (!params->paramTextToValue(param, text, value))
		{
			const auto* query = plugin::extension<plugin::ParamTextQuery>(*m_plugin);
			return {std::nullopt, query != nullptr && query->paramTextUnanswered()};
		}
		return {value, false};
	}

	std::vector<plugin::RemoteControlsPage> PluginSlot::remoteControlsPages() const
	{
		if (failed())
			return {};
		const std::scoped_lock lock(m_pluginMutex);
		if (!m_plugin)
			return {};
		auto* controls = plugin::extension<plugin::RemoteControls>(*m_plugin);
		return controls != nullptr ? controls->remoteControlsPages() : std::vector<plugin::RemoteControlsPage>{};
	}

	std::vector<plugin::NoteName> PluginSlot::noteNames() const
	{
		if (failed())
			return {};
		const std::scoped_lock lock(m_pluginMutex);
		if (!m_plugin)
			return {};
		auto* names = plugin::extension<plugin::NoteNames>(*m_plugin);
		return names != nullptr ? names->noteNames() : std::vector<plugin::NoteName>{};
	}

	std::vector<plugin::KeySwitch> PluginSlot::keySwitches() const
	{
		if (failed())
			return {};
		const std::scoped_lock lock(m_pluginMutex);
		if (!m_plugin)
			return {};
		auto* switches = plugin::extension<plugin::KeySwitches>(*m_plugin);
		return switches != nullptr ? switches->keySwitches() : std::vector<plugin::KeySwitch>{};
	}

	std::vector<plugin::NoteExpressionInfo> PluginSlot::noteExpressions(uint32_t port, uint32_t channel) const
	{
		std::vector<plugin::NoteExpressionInfo> list;
		if (failed())
			return list;
		{
			const std::scoped_lock lock(m_pluginMutex);
			if (!m_plugin)
				return list;
			auto* expressions = plugin::extension<plugin::NoteExpressions>(*m_plugin);
			if (expressions == nullptr)
				return list;
			list = expressions->noteExpressions(port, channel);
		}
		// A plugin's mistakes stay out of the engine, as the remote proxy leaves them out.
		const auto valid = [](const plugin::NoteExpressionInfo& each)
		{
			const bool known = each.id <= plugin::expressionId(plugin::NoteExpression::Pressure) ||
				each.id >= plugin::g_firstPluginExpression;
			return known && std::isfinite(each.minValue) && std::isfinite(each.maxValue) &&
				each.minValue < each.maxValue && each.defaultValue >= each.minValue &&
				each.defaultValue <= each.maxValue;
		};
		list.erase(std::remove_if(list.begin(), list.end(),
					   [&valid](const plugin::NoteExpressionInfo& each) { return !valid(each); }),
			list.end());
		return list;
	}

	bool PluginSlot::readParameters(std::vector<PluginParameter>& parameters) const
	{
		parameters.clear();
		const std::scoped_lock lock(m_pluginMutex);
		if (!m_plugin)
			return false;
		auto* params = plugin::extension<plugin::Params>(*m_plugin);
		if (params == nullptr)
			return false;
		const uint32_t count = params->paramCount();
		const bool interpolates = params->paramChangesInterpolated();
		parameters.reserve(count);
		for (uint32_t i = 0; i < count; ++i)
		{
			PluginParameter parameter;
			if (!params->paramInfo(i, parameter.info))
				continue;
			params->paramValue(parameter.info.id, parameter.value);
			parameter.interpolates = interpolates;
			parameters.push_back(std::move(parameter));
		}
		return true;
	}

	PluginSlot::ParameterTable::ParameterTable(const std::vector<PluginParameter>& parameters)
		: targets(std::make_unique<std::atomic<double>[]>(parameters.size())),
		  changed(std::make_unique<std::atomic<bool>[]>(parameters.size())),
		  held(std::make_unique<std::atomic<double>[]>(parameters.size())),
		  withheld(std::make_unique<std::atomic<double>[]>(parameters.size())),
		  heldPending(std::make_unique<std::atomic<uint8_t>[]>(parameters.size())), openGestures(parameters.size(), 0),
		  given(std::make_unique<std::atomic<double>[]>(parameters.size())), ownAt(parameters.size(), -1)
	{
		ids.reserve(parameters.size());
		index.reserve(parameters.size());
		for (size_t i = 0; i < parameters.size(); ++i)
		{
			ids.push_back(parameters[i].info.id);
			index.emplace_back(parameters[i].info.id, static_cast<uint32_t>(i));
			targets[i].store(0.0, std::memory_order_relaxed);
			changed[i].store(false, std::memory_order_relaxed);
			held[i].store(std::numeric_limits<double>::quiet_NaN(), std::memory_order_relaxed);
			withheld[i].store(std::numeric_limits<double>::quiet_NaN(), std::memory_order_relaxed);
			heldPending[i].store(0, std::memory_order_relaxed);
			given[i].store(std::numeric_limits<double>::quiet_NaN(), std::memory_order_relaxed);
		}
		std::sort(index.begin(), index.end());
	}

	std::optional<uint32_t> PluginSlot::ParameterTable::indexOf(uint32_t id) const noexcept
	{
		const auto found = std::lower_bound(index.begin(), index.end(), id,
			[](const std::pair<uint32_t, uint32_t>& entry, uint32_t wanted) { return entry.first < wanted; });
		return found != index.end() && found->first == id ? std::optional(found->second) : std::nullopt;
	}

	uint64_t PluginSlot::settingsSerial() const noexcept
	{
		// Each instance of the host changes the high bits, which m_settings never reaches.
		return m_loading.load(std::memory_order_acquire)
			? 0
			: m_settings.load(std::memory_order_acquire) + (epoch() << 40U);
	}

	void PluginSlot::settingsChanged() noexcept
	{
		// Of all slots, so that another plugin in the slot has another one too.
		static std::atomic<uint64_t> last{1};
		m_settings.store(last.fetch_add(1, std::memory_order_relaxed) + 1, std::memory_order_release);
	}

	bool PluginSlot::load(const std::function<bool()>& action)
	{
		struct Loading
		{
			std::atomic<bool>& loading;
			~Loading() { loading.store(false, std::memory_order_release); }
		};
		m_loading.store(true, std::memory_order_release);
		const Loading end{m_loading};
		const bool loaded = action();
		if (loaded)
			captureParameters(); // its values are the state's now, before setParameters goes on top
		return loaded;
	}

	bool PluginSlot::sameIds(const std::vector<PluginParameter>& parameters) const
	{
		const std::vector<uint32_t>& ids = m_tables.back()->ids;
		return std::equal(parameters.begin(), parameters.end(), ids.begin(), ids.end(),
			[](const PluginParameter& parameter, uint32_t id) { return parameter.info.id == id; });
	}

	void PluginSlot::publishTable(std::unique_ptr<ParameterTable> table)
	{
		table->serial = m_tables.empty() ? 1 : m_tables.back()->serial + 1;
		m_tables.push_back(std::move(table));
		m_published.store(m_tables.back().get(), std::memory_order_release);
		if (!m_active)
		{
			// No block does it: an inactive plugin's blocks are silence. Nor would one bring the end of a gesture.
			if (m_heldTable != nullptr)
				endGestures(m_lastStamp);
			adoptTable();
		}
		freeOldTables();
	}

	void PluginSlot::freeOldTables()
	{
		const uint64_t held = m_heldSerial.load(std::memory_order_acquire);
		m_tables.erase(m_tables.begin(),
			std::find_if(m_tables.begin(), m_tables.end(),
				[held](const std::unique_ptr<ParameterTable>& table) { return table->serial >= held; }));
	}

	void PluginSlot::adoptTable() noexcept
	{
		// A table published after the held one stays until m_heldSerial passes it, so this one can't be freed between
		// the two lines either.
		ParameterTable* const table = m_published.load(std::memory_order_acquire);
		if (table == m_heldTable)
			return;
		if (m_heldTable != nullptr)
		{
			// A gesture that is open goes on with its id, or ends if the new list lacks the parameter. Both indices are
			// sorted by parameter id.
			auto to = table->index.begin();
			for (const auto& [id, from] : m_heldTable->index)
			{
				while (to != table->index.end() && to->first < id)
					++to;
				if (to != table->index.end() && to->first == id)
					table->openGestures[to->second] = std::exchange(m_heldTable->openGestures[from], 0);
			}
			endGestures(m_lastStamp);
		}
		m_heldTable = table;
		m_heldSerial.store(table->serial, std::memory_order_release); // from here on the old one may be freed
	}

	void PluginSlot::captureParameters()
	{
		std::vector<PluginParameter> parameters;
		static_cast<void>(readParameters(parameters));
		const std::scoped_lock dataLock(m_parameterDataMutex);
		m_setBefore.clear();
		for (size_t i = 0; i < m_set.size(); ++i)
			if (const std::optional<double>& set = m_set[i];
				set && !m_tables.back()->changed[i].load(std::memory_order_acquire))
				m_setBefore[m_tables.back()->ids[i]] = *set;
		if (!m_tables.empty() && sameIds(parameters))
		{
			// Values that wait for a block are from before the plugin loaded its own.
			const ParameterTable& table = *m_tables.back();
			for (size_t i = 0; i < table.ids.size(); ++i)
				table.changed[i].store(false, std::memory_order_relaxed);
		}
		else
		{
			publishTable(std::make_unique<ParameterTable>(parameters));
		}
		m_set.assign(parameters.size(), std::nullopt);
		m_own.assign(parameters.size(), false);
		m_flushed.clear();
		m_reread.store(true, std::memory_order_relaxed); // published by settingsChanged
		settingsChanged();
		const std::scoped_lock lock(m_parameterMutex);
		m_parameters = std::move(parameters);
	}

	std::map<uint32_t, double> PluginSlot::givenValues() const
	{
		const std::scoped_lock lock(m_parameterDataMutex);
		std::map<uint32_t, double> values;
		const uint64_t held = m_heldSerial.load(std::memory_order_acquire); // the table that the audio thread uses
		for (const std::unique_ptr<ParameterTable>& table : m_tables)
			if (table->serial == held)
				for (size_t i = 0; i < table->ids.size(); ++i)
					if (const double given = table->given[i].load(std::memory_order_acquire); !std::isnan(given))
						values[table->ids[i]] = given;
		return values;
	}

	std::optional<bool> PluginSlot::readBetweenBlocks(
		PluginParameter& parameter, std::chrono::steady_clock::time_point until) const
	{
		for (;;)
		{
			const uint64_t ended = m_blocksEnded.load(std::memory_order_acquire);
			if (m_blocksStarted.load(std::memory_order_acquire) == ended)
			{
				double value = parameter.value;
				{
					const std::scoped_lock lock(m_pluginMutex);
					auto* params = m_plugin ? plugin::extension<plugin::Params>(*m_plugin) : nullptr;
					if (params == nullptr || !params->paramValue(parameter.info.id, value))
						return std::nullopt;
				}
				const std::map<uint32_t, double> values = givenValues();
				if (m_blocksStarted.load(std::memory_order_acquire) == ended)
				{
					parameter.value = value;
					const auto given = values.find(parameter.info.id);
					return given != values.end() && !sameValue(value, given->second);
				}
			}
			if (std::chrono::steady_clock::now() >= until)
				return std::nullopt;
			std::this_thread::sleep_for(std::chrono::microseconds(200));
		}
	}

	bool PluginSlot::refreshParameters(uint32_t what)
	{
		rt::assertNotRealtime("PluginSlot::refreshParameters");
		if (what == 0 || failed())
			return false;
		std::map<uint32_t, std::optional<double>> setBefore;
		{
			const std::scoped_lock lock(m_parameterDataMutex);
			const std::vector<uint32_t>& ids = m_tables.back()->ids;
			for (size_t i = 0; i < ids.size(); ++i)
				setBefore[ids[i]] = m_set[i];
		}
		// The values that the audio thread last gave the parameters that automation or modulation moves, before and
		// after reading them all from the plugin.
		const std::map<uint32_t, double> givenBefore = givenValues();
		std::vector<PluginParameter> parameters;
		if (!readParameters(parameters))
			return false;
		const std::map<uint32_t, double> givenAfter = givenValues();
		std::set<uint32_t> moved;
		std::set<uint32_t> changedItself; // of moved, those whose value the plugin changed itself
		// For all of them: blocks that never leave a gap mustn't hold the plugin's main thread for long.
		const auto until = std::chrono::steady_clock::now() + g_quietReadTime;
		for (PluginParameter& parameter : parameters)
		{
			const uint32_t id = parameter.info.id;
			const auto given = givenAfter.find(id);
			if (given == givenAfter.end() && givenBefore.count(id) == 0)
				continue;
			moved.insert(id);
			if (given != givenAfter.end() && sameValue(parameter.value, given->second))
				continue;
			// A block that ran meanwhile gave it another value, or notes one now that its plugin gets only later in
			// the block: a read that no block overlaps tells.
			if (const std::optional<bool> changed = readBetweenBlocks(parameter, until); changed.value_or(false))
				changedItself.insert(id);
		}
		for (PluginParameter& parameter : parameters)
			if (const auto before = setBefore.find(parameter.info.id); before != setBefore.end())
			{
				parameter.known = true;
				parameter.set = before->second;
			}
		const std::scoped_lock dataLock(m_parameterDataMutex);
		ParameterTable& table = *m_tables.back();
		if (sameIds(parameters))
		{
			for (size_t i = 0; i < parameters.size(); ++i)
			{
				// A value that waits for a block is what the parameter will have, not what the plugin says yet, e.g. of
				// the state it was just made with.
				if (table.changed[i].load(std::memory_order_acquire))
					parameters[i].value = table.targets[i].load(std::memory_order_relaxed);
				const double old = i < m_parameters.size() ? m_parameters[i].value : parameters[i].value;
				const uint32_t id = parameters[i].info.id;
				parameters[i].changed =
					moved.count(id) != 0 ? changedItself.count(id) != 0 : !sameValue(parameters[i].value, old);
			}
			const std::scoped_lock parameterLock(m_parameterMutex);
			// Not for the values it had already: it may ask again for each value it gets.
			if (!std::equal(parameters.begin(), parameters.end(), m_parameters.begin(), m_parameters.end(),
					[](const PluginParameter& a, const PluginParameter& b) { return a.value == b.value; }))
			{
				m_reread.store(true, std::memory_order_relaxed); // published by settingsChanged
				settingsChanged();
			}
			m_parameters = std::move(parameters);
			return true;
		}
		if (m_active)
		{
			logging::warning(
				"Plugin slot {}: its plugin changed its parameter list while active; the change is ignored", m_slot);
			return false;
		}
		const size_t count = parameters.size();
		std::vector<std::optional<double>> set(count);
		std::vector<bool> own(count);
		auto fresh = std::make_unique<ParameterTable>(parameters);
		bool pending = false;
		for (size_t i = 0; i < count; ++i)
		{
			PluginParameter& parameter = parameters[i];
			const auto old = std::lower_bound(
				table.index.begin(), table.index.end(), std::pair<uint32_t, uint32_t>{parameter.info.id, 0});
			if (old == table.index.end() || old->first != parameter.info.id)
				continue;
			const uint32_t from = old->second;
			set[i] = m_set[from];
			own[i] = m_own[from];
			if (!set[i].has_value())
				continue;
			fresh->targets[i].store(table.targets[from].load(std::memory_order_relaxed), std::memory_order_relaxed);
			const bool wasChanged = table.changed[from].load(std::memory_order_acquire);
			fresh->changed[i].store(wasChanged, std::memory_order_relaxed);
			if (wasChanged) // what the parameter will have, as above
				parameter.value = table.targets[from].load(std::memory_order_relaxed);
			pending = pending || wasChanged;
		}
		if (pending)
			fresh->changes.store(1, std::memory_order_relaxed);
		publishTable(std::move(fresh)); // which may free table
		m_set = std::move(set);
		m_own = std::move(own);
		const std::scoped_lock parameterLock(m_parameterMutex);
		m_parameters = std::move(parameters);
		return true;
	}

	PluginSlot::~PluginSlot()
	{
		// No graph processes the slot any more.
		deactivate();
	}

	void PluginSlot::deactivate()
	{
		rt::assertNotRealtime("PluginSlot::deactivate");
		if (!m_active)
		{
			// A failed plugin is activated by its reload, unless it hears that the slot doesn't want that any more.
			if (auto* remote = dynamic_cast<plugin::remote::RemotePlugin*>(m_plugin.get()))
				remote->deactivate();
			return;
		}
		if (m_started)
			m_plugin->stopProcessing();
		m_plugin->deactivate();
		m_active = false;
		m_started = false;
		m_failed.store(false, std::memory_order_relaxed); // its next blocks say whether it still fails
		endGestures(m_lastStamp);
		{
			// No graph processes the slot: this thread takes over the current table for the audio thread.
			const std::scoped_lock lock(m_parameterDataMutex);
			adoptTable();
			freeOldTables();
		}
		m_activeRate.store(0.0, std::memory_order_relaxed);
		m_activeFrames.store(0, std::memory_order_relaxed);
	}

	void PluginSlot::destroy()
	{
		const std::scoped_lock lock(m_pluginMutex);
		if (!m_plugin)
			return;
		deactivate();
		endGestures(m_lastStamp); // of an inactive plugin's editor
		m_plugin = nullptr;
		m_ports = nullptr;
		m_latency = nullptr;
	}

	bool PluginSlot::activeFor(double sampleRate, uint32_t maxFrames) const
	{
		return m_activeRate.load(std::memory_order_relaxed) == sampleRate &&
			m_activeFrames.load(std::memory_order_relaxed) == maxFrames;
	}

	bool PluginSlot::failed() const noexcept
	{
		if (m_failed.load(std::memory_order_relaxed))
			return true;
		const auto* remote = dynamic_cast<const plugin::remote::RemotePlugin*>(m_plugin.get());
		return remote != nullptr && remote->failure() != plugin::remote::Failure::None;
	}

	bool PluginSlot::lost() const noexcept
	{
		const auto* remote = dynamic_cast<const plugin::remote::RemotePlugin*>(m_plugin.get());
		return remote != nullptr ? remote->failure() != plugin::remote::Failure::None
								 : m_failed.load(std::memory_order_relaxed);
	}

	uint64_t PluginSlot::epoch() const noexcept
	{
		const auto* remote = dynamic_cast<const plugin::remote::RemotePlugin*>(m_plugin.get());
		return remote != nullptr ? remote->epoch() : 0;
	}

	bool PluginSlot::loadState(const std::vector<uint8_t>& state, plugin::StateContext context)
	{
		rt::assertNotRealtime("PluginSlot::loadState");
		auto* extension = m_plugin ? plugin::extension<plugin::State>(*m_plugin) : nullptr;
		return extension != nullptr && load([&] { return extension->loadState(state.data(), state.size(), context); });
	}

	bool PluginSlot::restoreState(const std::vector<uint8_t>& before)
	{
		std::map<uint32_t, double> set;
		{
			const std::scoped_lock lock(m_parameterDataMutex);
			set = m_setBefore;
		}
		if (!loadState(before))
			return false;
		const std::scoped_lock lock(m_parameterDataMutex);
		const std::vector<uint32_t>& ids = m_tables.back()->ids;
		for (size_t i = 0; i < ids.size(); ++i)
			if (const auto value = set.find(ids[i]); value != set.end())
				m_set[i] = value->second;
		return true;
	}

	bool PluginSlot::saveState(
		std::vector<uint8_t>& data, plugin::StateContext context, const std::map<uint32_t, double>& own)
	{
		rt::assertNotRealtime("PluginSlot::saveState");
		auto* state = m_plugin ? plugin::extension<plugin::State>(*m_plugin) : nullptr;
		if (state == nullptr)
			return false;
		auto* params = plugin::extension<plugin::Params>(*m_plugin);
		const bool hold = params != nullptr && !own.empty() &&
			(context == plugin::StateContext::Preset || context == plugin::StateContext::Duplicate);
		if (!hold)
			return state->saveState(data, context);

		struct Held
		{
			uint32_t id = 0;
			double own = 0.0;
			std::optional<double> before;
			double restore = std::numeric_limits<double>::quiet_NaN();
		};
		std::vector<Held> held;
		held.reserve(own.size());
		{
			const std::scoped_lock lock(m_parameterDataMutex);
			const ParameterTable& table = *m_tables.back();
			for (const auto& [id, value] : own)
				if (table.indexOf(id))
				{
					Held item;
					item.id = id;
					item.own = value;
					held.push_back(item);
				}
		}
		if (held.empty())
			return state->saveState(data, context);
		std::vector<std::pair<uint32_t, double>> ownValues;
		ownValues.reserve(held.size());
		for (Held& item : held)
		{
			double previous = 0.0;
			if (params->paramValue(item.id, previous))
				item.before = previous;
			ownValues.emplace_back(item.id, item.own);
		}

		const auto idleLimit = [this]() -> std::chrono::steady_clock::duration
		{
			const auto base =
				std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::milliseconds(50));
			const double rate = m_activeRate.load(std::memory_order_relaxed);
			const uint32_t frames = m_activeFrames.load(std::memory_order_relaxed);
			if (!m_active || rate <= 0.0 || frames == 0)
				return base;
			const auto block = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
				std::chrono::duration<double>(static_cast<double>(frames) / rate));
			return std::max(base, 2 * block);
		};
		// Stores held values for the block to send at its start. Returns the serial that marks their delivery, or 0.
		const auto beginHold = [this](const std::vector<std::pair<uint32_t, double>>& values, bool resetWithheld)
		{
			const std::scoped_lock lock(m_parameterDataMutex);
			ParameterTable& table = *m_tables.back();
			bool matched = false;
			uint32_t added = 0;
			for (const auto& [id, value] : values)
				if (const std::optional<uint32_t> index = table.indexOf(id))
				{
					matched = true;
					table.held[*index].store(value, std::memory_order_release);
					if (resetWithheld)
						table.withheld[*index].store(
							std::numeric_limits<double>::quiet_NaN(), std::memory_order_relaxed);
					if (table.heldPending[*index].exchange(1, std::memory_order_acq_rel) == 0)
						++added;
				}
			if (!matched)
				return uint64_t{0};
			if (added > 0)
				table.heldPendingCount.fetch_add(added, std::memory_order_release);
			const uint64_t serial = table.heldSerial.load(std::memory_order_relaxed) + 1;
			table.heldSerial.store(serial, std::memory_order_release);
			return serial;
		};
		// Whether a block sent the held values of that serial and ended, which gave them to the plugin.
		const auto waitDelivered = [this, &idleLimit](uint64_t serial)
		{
			const auto limit = idleLimit();
			uint64_t seenStarted = m_blocksStarted.load(std::memory_order_acquire);
			uint64_t seenEnded = m_blocksEnded.load(std::memory_order_acquire);
			auto idleSince = std::chrono::steady_clock::now();
			for (;;)
			{
				{
					const std::scoped_lock lock(m_parameterDataMutex);
					if (m_tables.back()->heldDelivered.load(std::memory_order_acquire) >= serial)
						return true;
				}
				const uint64_t started = m_blocksStarted.load(std::memory_order_acquire);
				const uint64_t ended = m_blocksEnded.load(std::memory_order_acquire);
				const auto now = std::chrono::steady_clock::now();
				if (started != seenStarted || ended != seenEnded)
				{
					seenStarted = started;
					seenEnded = ended;
					idleSince = now;
				}
				else if (started == ended && now - idleSince >= limit)
				{
					return false;
				}
				std::this_thread::sleep_for(std::chrono::microseconds(200));
			}
		};
		const auto claimPlugin = [this]
		{
			for (;;)
			{
				bool free = false;
				if (m_pluginBusy.compare_exchange_weak(free, true, std::memory_order_acq_rel))
					return;
				std::this_thread::sleep_for(std::chrono::microseconds(50));
			}
		};
		const auto flushValues = [params](const std::vector<std::pair<uint32_t, double>>& list)
		{
			for (size_t at = 0; at < list.size(); at += 512)
			{
				const size_t count = std::min<size_t>(512, list.size() - at);
				plugin::EventList in(count);
				plugin::EventList out(4);
				for (size_t i = 0; i < count; ++i)
				{
					plugin::Event event;
					event.type = plugin::EventType::ParamValue;
					event.port = -1;
					event.channel = -1;
					event.key = -1;
					event.param = list[at + i].first;
					event.value = list[at + i].second;
					in.push(event);
				}
				params->flushParams(in, out);
			}
		};
		const auto clearPending = [this](const std::vector<std::pair<uint32_t, double>>& list)
		{
			const std::scoped_lock lock(m_parameterDataMutex);
			ParameterTable& table = *m_tables.back();
			for (const auto& [id, value] : list)
				if (const std::optional<uint32_t> index = table.indexOf(id))
					if (table.heldPending[*index].exchange(0, std::memory_order_acq_rel) != 0)
						table.heldPendingCount.fetch_sub(1, std::memory_order_acq_rel);
		};
		// Gives the values to the plugin: through its next block when blocks run, or a flush when they don't. The
		// flush claims the plugin so a block that starts meanwhile plays without it instead of sharing its connection.
		const auto deliver = [&](const std::vector<std::pair<uint32_t, double>>& values, bool resetWithheld)
		{
			const uint64_t serial = beginHold(values, resetWithheld);
			if (serial == 0)
				return;
			if (m_active && waitDelivered(serial))
				return;
			struct Release
			{
				std::atomic<bool>& busy;
				~Release() { busy.store(false, std::memory_order_release); }
			};
			std::optional<Release> busy;
			if (m_active)
			{
				claimPlugin();
				busy.emplace(Release{m_pluginBusy});
			}
			flushValues(values);
			clearPending(values);
		};

		deliver(ownValues, true);
		const bool saved = state->saveState(data, context);

		// Takes the last signal values withheld during the save and clears the held values, then gives the plugin its
		// live values back as a second held set. Everything between happens while a block can't process the plugin.
		uint64_t restoreSerial = 0;
		std::vector<std::pair<uint32_t, double>> restoreValues;
		if (m_active)
			claimPlugin();
		{
			const std::scoped_lock lock(m_parameterDataMutex);
			ParameterTable& table = *m_tables.back();
			uint32_t added = 0;
			for (Held& item : held)
			{
				const std::optional<uint32_t> index = table.indexOf(item.id);
				if (!index)
					continue;
				const double withheld = table.withheld[*index].exchange(
					std::numeric_limits<double>::quiet_NaN(), std::memory_order_acq_rel);
				table.held[*index].store(std::numeric_limits<double>::quiet_NaN(), std::memory_order_release);
				if (table.heldPending[*index].exchange(0, std::memory_order_acq_rel) != 0)
					table.heldPendingCount.fetch_sub(1, std::memory_order_acq_rel);
				double restore = std::numeric_limits<double>::quiet_NaN();
				if (!std::isnan(withheld))
					restore = withheld;
				else if (item.before)
					restore = *item.before;
				if (std::isnan(restore))
					continue;
				item.restore = restore;
				restoreValues.emplace_back(item.id, restore);
				table.held[*index].store(restore, std::memory_order_release);
				table.withheld[*index].store(std::numeric_limits<double>::quiet_NaN(), std::memory_order_relaxed);
				if (table.heldPending[*index].exchange(1, std::memory_order_acq_rel) == 0)
					++added;
			}
			if (!restoreValues.empty())
			{
				if (added > 0)
					table.heldPendingCount.fetch_add(added, std::memory_order_release);
				restoreSerial = table.heldSerial.load(std::memory_order_relaxed) + 1;
				table.heldSerial.store(restoreSerial, std::memory_order_release);
			}
		}
		if (m_active)
			m_pluginBusy.store(false, std::memory_order_release);
		if (!restoreValues.empty())
		{
			if (!m_active || !waitDelivered(restoreSerial))
			{
				struct Release
				{
					std::atomic<bool>& busy;
					~Release() { busy.store(false, std::memory_order_release); }
				};
				std::optional<Release> busy;
				if (m_active)
				{
					claimPlugin();
					busy.emplace(Release{m_pluginBusy});
				}
				flushValues(restoreValues);
				clearPending(restoreValues);
			}
		}

		// Clears the restore hold and gives any newer signal value withheld meanwhile its next block.
		if (m_active)
			claimPlugin();
		bool resend = false;
		{
			const std::scoped_lock lock(m_parameterDataMutex);
			ParameterTable& table = *m_tables.back();
			for (const Held& item : held)
			{
				const std::optional<uint32_t> index = table.indexOf(item.id);
				if (!index)
					continue;
				const double leftover = table.withheld[*index].exchange(
					std::numeric_limits<double>::quiet_NaN(), std::memory_order_acq_rel);
				table.held[*index].store(std::numeric_limits<double>::quiet_NaN(), std::memory_order_release);
				if (table.heldPending[*index].exchange(0, std::memory_order_acq_rel) != 0)
					table.heldPendingCount.fetch_sub(1, std::memory_order_acq_rel);
				if (table.changed[*index].load(std::memory_order_acquire))
					resend = true;
				if (!std::isnan(leftover) && leftover != item.restore)
				{
					if (!table.changed[*index].load(std::memory_order_acquire))
					{
						table.targets[*index].store(leftover, std::memory_order_relaxed);
						table.changed[*index].store(true, std::memory_order_release);
					}
					resend = true;
				}
			}
			if (resend)
				table.changes.fetch_add(1, std::memory_order_release);
		}
		if (m_active)
			m_pluginBusy.store(false, std::memory_order_release);
		settingsChanged();
		return saved;
	}

	bool PluginSlot::hasState() const
	{
		return m_plugin && plugin::extension<plugin::State>(*m_plugin) != nullptr;
	}

	bool PluginSlot::loadPreset(const plugin::PresetInfo& preset)
	{
		rt::assertNotRealtime("PluginSlot::loadPreset");
		auto* extension = m_plugin ? plugin::extension<plugin::Presets>(*m_plugin) : nullptr;
		return extension != nullptr && load([&] { return extension->loadPreset(preset); });
	}

	bool PluginSlot::setParameters(const std::map<uint32_t, double>& values, const std::set<uint32_t>& own)
	{
		const std::scoped_lock lock(m_parameterDataMutex);
		ParameterTable& table = *m_tables.back();
		bool changed = false;
		for (size_t i = 0; i < table.ids.size(); ++i)
		{
			const auto value = values.find(table.ids[i]);
			if (value == values.end())
			{
				// The plugin keeps what it has. A value on its way still gets there: undo sets the one before.
				m_set[i].reset();
				m_own[i] = false;
				continue;
			}
			const bool plugins = own.count(table.ids[i]) != 0;
			const bool send = !plugins && (m_set[i] != value->second || m_own[i]);
			m_set[i] = value->second;
			m_own[i] = plugins;
			if (!send)
				continue;
			table.targets[i].store(value->second, std::memory_order_relaxed);
			table.changed[i].store(true, std::memory_order_release);
			changed = true;
		}
		if (changed)
		{
			table.changes.fetch_add(1, std::memory_order_release);
			settingsChanged(); // so that a modulator's values follow them in the same block
		}
		return changed;
	}

	void PluginSlot::flushParameters()
	{
		rt::assertNotRealtime("PluginSlot::flushParameters");
		if (!m_plugin || m_active || (failed() && gone()))
			return;
		auto* params = plugin::extension<plugin::Params>(*m_plugin);
		if (params == nullptr)
			return;
		if (m_processed.exchange(false, std::memory_order_acq_rel))
			m_flushed.clear();
		// No block uses the event lists while the plugin is inactive.
		do
		{
			m_eventsIn.clear();
			m_eventsOut.clear();
			addParameterChanges();
			for (const plugin::Event& event : m_eventsIn)
				m_flushed.insert(event.param);
			params->flushParams(m_eventsIn, m_eventsOut);
			m_delivering.store(false, std::memory_order_release);
			reportParameterChanges(nullptr);
		} while (
			!m_eventsIn.empty() && m_heldTable->seenChanges != m_heldTable->changes.load(std::memory_order_acquire));
	}

	void PluginSlot::giveParameters(const std::map<uint32_t, double>& values)
	{
		rt::assertNotRealtime("PluginSlot::giveParameters");
		auto* params = m_plugin && !m_active ? plugin::extension<plugin::Params>(*m_plugin) : nullptr;
		if (params == nullptr)
			return;
		const auto flush = [this, params]
		{
			params->flushParams(m_eventsIn, m_eventsOut);
			m_eventsIn.clear();
			m_eventsOut.clear();
		};
		m_eventsIn.clear();
		m_eventsOut.clear();
		for (const auto& [parameter, value] : values)
		{
			plugin::Event event;
			event.type = plugin::EventType::ParamValue;
			event.port = -1;
			event.channel = -1;
			event.key = -1;
			event.param = parameter;
			event.value = value;
			if (m_eventsIn.push(event))
				continue;
			flush();
			m_eventsIn.push(event);
		}
		flush();
	}

	std::map<uint32_t, PluginSlot::Delivered> PluginSlot::deliveredParameters() const
	{
		rt::assertNotRealtime("PluginSlot::deliveredParameters");
		std::map<uint32_t, Delivered> delivered;
		{
			const std::scoped_lock lock(m_parameterDataMutex);
			const ParameterTable& table = *m_tables.back();
			for (size_t i = 0; i < table.ids.size(); ++i)
				if (const std::optional<double>& set = m_set[i];
					set && !table.changed[i].load(std::memory_order_acquire))
					delivered[table.ids[i]].set = *set;
		}
		// Some may be in the block that runs now, which ends soon unless the plugin hangs.
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
		while (m_delivering.load(std::memory_order_acquire))
		{
			if (std::chrono::steady_clock::now() > deadline)
				return {};
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		auto* params = m_plugin ? plugin::extension<plugin::Params>(*m_plugin) : nullptr;
		if (params == nullptr || m_processed.load(std::memory_order_acquire))
			return delivered;
		for (const uint32_t id : m_flushed)
			if (const auto found = delivered.find(id); found != delivered.end())
			{
				double value = found->second.set;
				params->paramValue(id, value);
				found->second.reported = value;
			}
		return delivered;
	}

	void PluginSlot::allocate(bool input, uint32_t maxFrames)
	{
		std::vector<Port>& ports = input ? m_inputPorts : m_outputPorts;
		std::vector<plugin::AudioBuffer>& buffers = input ? m_inputs : m_outputs;
		uint32_t& main = input ? m_mainInput : m_mainOutput;
		const uint32_t count = m_ports != nullptr ? m_ports->audioPortCount(input) : 0;
		ports.assign(count, Port{});
		buffers.assign(count, plugin::AudioBuffer{});
		main = 0;
		bool foundMain = false;
		for (uint32_t i = 0; i < count; ++i)
		{
			plugin::AudioPortInfo info;
			m_ports->audioPortInfo(input, i, info);
			Port& port = ports[i];
			port.samples.assign(size_t{info.channelCount} * maxFrames, 0.0f);
			port.channels.resize(info.channelCount);
			for (uint32_t c = 0; c < info.channelCount; ++c)
				port.channels[c] = port.samples.data() + (size_t{c} * maxFrames);
			buffers[i].channels = port.channels.data();
			buffers[i].channelCount = info.channelCount;
			if (!foundMain && (info.flags & plugin::AudioPortInfo::Main) != 0)
			{
				main = i;
				foundMain = true;
			}
		}
		if (input)
		{
			// The node's side-chain buses go to the other input ports, in their order. A plugin without a main input
			// (an instrument) has only side-chain inputs, in port order.
			m_inputSideChain.assign(count, -1);
			m_hasMainInput = foundMain;
			uint32_t sideChain = 0;
			for (uint32_t i = 0; i < count; ++i)
				if (!foundMain || i != main)
					m_inputSideChain[i] = static_cast<int>(sideChain++);
		}
	}

	void PluginSlot::prepare(double sampleRate, uint32_t maxFrames)
	{
		activate(sampleRate, maxFrames);
	}

	bool PluginSlot::activate(double sampleRate, uint32_t maxFrames)
	{
		rt::assertNotRealtime("PluginSlot::activate");
		if (!m_plugin)
			return false;
		if (m_active && activeFor(sampleRate, maxFrames))
			return true;
		const plugin::ProcessMode mode = m_mode.load(std::memory_order_relaxed);
		auto* remote = dynamic_cast<plugin::remote::RemotePlugin*>(m_plugin.get());
		if (!m_active && remote != nullptr && outputsActivated() &&
			m_wantedSideChain.load(std::memory_order_relaxed) == m_appliedSideChain &&
			remote->activeFor(sampleRate, maxFrames, mode))
		{
			m_active = true; // its reload activated it
		}
		else
		{
			deactivate();
			m_plugin->setProcessMode(mode);
			activateOutputs();
			activateSideChain();
			m_active = m_plugin->activate(sampleRate, 1, maxFrames);
		}
		// A latency that no plugin can have is a bug of the plugin: a host process's is refused where it is read
		// (plugin/remote/protocol.cpp), so this is for whatever gets here another way. The ring below and the graph's
		// delay lines are sized by the latency, so the plugin stays inactive, which shows, instead of playing with
		// another latency than it reports, which nobody would notice.
		if (m_active && m_latency != nullptr && m_latency->latency() > plugin::g_maxPluginLatency)
		{
			logging::warning("The plugin {} reports a latency of {} samples, more than the {} a plugin can have: it is "
							 "not activated",
				m_plugin->descriptor().id, m_latency->latency(), plugin::g_maxPluginLatency);
			deactivate();
		}
		// The ports as activate left them: a plugin may change them while inactive, and a remote one reads them again.
		allocate(true, maxFrames);
		allocate(false, maxFrames);
		capturePorts();
		m_delay = m_active && m_latency != nullptr ? m_latency->latency() : 0;
		// In size_t: the latency is g_maxPluginLatency at most, but the length is never left to wrap around.
		m_dryLength = size_t{m_delay} + maxFrames;
		m_dry.assign(size_t{g_maxAudioChannels} * m_dryLength, 0.0f);
		m_dryWrite = 0;
		m_maxFrames = maxFrames;
		m_bypassed = bypassed();
		m_keptNoteOffs = m_sounding;
		if (m_active)
		{
			m_activeRate.store(sampleRate, std::memory_order_relaxed);
			m_activeFrames.store(maxFrames, std::memory_order_relaxed);
		}
		return m_active;
	}

	uint32_t PluginSlot::latency() const
	{
		// Bypassed too: the input is delayed by as much.
		return m_active ? m_delay : 0;
	}

	void PluginSlot::addParameterChanges() noexcept
	{
		ParameterTable& table = *m_heldTable;
		if (m_reread.exchange(false, std::memory_order_relaxed))
			for (size_t i = 0; i < table.ids.size(); ++i)
				table.given[i].store(std::numeric_limits<double>::quiet_NaN(), std::memory_order_release);
		const uint64_t changes = table.changes.load(std::memory_order_acquire);
		if (changes == table.seenChanges)
			return;
		m_delivering.store(true, std::memory_order_relaxed); // published by the exchange below
		settingsChanged(); // for the ones that go out in a later block than setParameters
		// At most half a block's events, so the block's own events have room; the rest follow in the next blocks.
		size_t room = graph::g_maxEventsPerBlock / 2;
		for (size_t i = 0; i < table.ids.size(); ++i)
		{
			if (room == 0)
				return; // seenChanges stays behind: the next block looks again
			if (!table.changed[i].load(std::memory_order_acquire))
				continue;
			// A held parameter waits for the save to release it: its own value is what the plugin has now.
			if (!std::isnan(table.held[i].load(std::memory_order_acquire)))
				continue;
			if (!table.changed[i].exchange(false, std::memory_order_acq_rel))
				continue;
			plugin::Event event;
			event.type = plugin::EventType::ParamValue;
			event.port = -1;
			event.channel = -1;
			event.key = -1;
			event.param = table.ids[i];
			event.value = table.targets[i].load(std::memory_order_relaxed);
			if (!m_eventsIn.push(event))
			{
				table.changed[i].store(true, std::memory_order_relaxed);
				return;
			}
			if (!std::isnan(table.given[i].load(std::memory_order_relaxed)))
				table.given[i].store(event.value, std::memory_order_release);
			--room;
		}
		table.seenChanges = changes;
	}

	void convertEvent(const graph::ProcessEvent& event, uint32_t frames, plugin::EventList& out, bool midi2) noexcept
	{
		using Type = graph::ProcessEvent::Type;
		plugin::Event converted;
		converted.offset = std::min(event.offset, frames - 1);
		converted.output = event.output;
		converted.port = 0;
		converted.channel = event.channel;
		converted.key = event.key;
		// A MIDI 1.0 message of up to three bytes, on the event's channel.
		const auto midi1 = [&](uint32_t status, uint32_t data1, uint32_t data2 = 0)
		{
			converted.type = plugin::EventType::Midi;
			converted.key = -1;
			converted.data[0] = (status | (event.channel & 0x0FU)) | ((data1 & 0x7FU) << 8) | ((data2 & 0x7FU) << 16);
			out.push(converted);
		};
		// A MIDI 2.0 channel voice message: status and two bytes in the first word, the value in the second.
		const auto packet = [&](uint32_t status, uint32_t byte3, uint32_t byte4, uint32_t value)
		{
			converted.type = plugin::EventType::Midi2;
			converted.key = -1;
			converted.data[0] =
				g_midi2Voice | ((status | (event.channel & 0x0FU)) << 16) | ((byte3 & 0xFFU) << 8) | (byte4 & 0xFFU);
			converted.data[1] = value;
			out.push(converted);
		};
		if (midi2)
		{
			switch (event.type)
			{
			case Type::Controller:
				packet(0xB0U, event.key, 0, event.value);
				return;
			case Type::PitchBend:
				packet(0xE0U, 0, 0, event.value);
				return;
			case Type::ChannelPressure:
				packet(0xD0U, 0, 0, event.value);
				return;
			case Type::PolyPressure:
				packet(0xA0U, event.key, 0, event.value);
				return;
			case Type::Program:
			{
				const bool bank = event.value <= g_maxBank;
				packet(0xC0U, 0, bank ? 1 : 0,
					(uint32_t{event.key} << 24) | (bank ? (((event.value >> 7U) << 8) | (event.value & 0x7FU)) : 0));
				return;
			}
			default:
				break;
			}
		}
		switch (event.type)
		{
		case Type::NoteOn:
		case Type::NoteOff:
			converted.type = event.type == Type::NoteOn ? plugin::EventType::NoteOn : plugin::EventType::NoteOff;
			converted.value = event.velocity / 65535.0;
			converted.flags = event.drumSound ? plugin::Event::DrumSound : 0;
			if (event.type == Type::NoteOn && event.attributeType != 0)
				converted.data[0] = plugin::packNoteAttribute(event.attributeType, event.attributeData);
			out.push(converted);
			break;
		case Type::Controller:
			midi1(0xB0U, event.key, midi::controllerToMidi1(event.value));
			break;
		case Type::PitchBend:
		{
			const uint16_t bend = midi::pitchBendToMidi1(event.value);
			midi1(0xE0U, bend & 0x7FU, bend >> 7U);
			break;
		}
		case Type::ChannelPressure:
			midi1(0xD0U, midi::controllerToMidi1(event.value));
			break;
		case Type::PolyPressure:
			midi1(0xA0U, event.key, midi::controllerToMidi1(event.value));
			break;
		case Type::Program:
			if (event.value <= g_maxBank)
			{
				midi1(0xB0U, g_bankSelect, event.value >> 7U);
				midi1(0xB0U, g_bankSelectLsb, event.value);
			}
			midi1(0xC0U, event.key);
			break;
		case Type::SysEx:
			out.pushSysex(converted.offset, 0, event.data, event.data != nullptr ? event.size : 0);
			break;
		case Type::Parameter:
			converted.type = plugin::EventType::ParamValue;
			converted.port = -1;
			converted.channel = -1;
			converted.key = -1;
			converted.param = event.parameter;
			converted.value = event.parameterValue;
			out.push(converted);
			break;
		case Type::NoteExpression:
			converted.type = plugin::EventType::NoteExpression;
			converted.expression = event.parameter;
			converted.value = event.parameterValue;
			out.push(converted);
			break;
		}
	}

	namespace
	{
		// The index of a note in PluginSlot::Notes, none for a note event with a wildcard.
		std::optional<size_t> noteIndex(int channel, int key)
		{
			if (channel < 0 || channel > 15 || key < 0 || key > 127)
				return std::nullopt;
			return (static_cast<size_t>(channel) * 128) + static_cast<size_t>(key);
		}
	}

	void PluginSlot::keepNoteOffs(const graph::EventBuffer& events) noexcept
	{
		if (m_sounding.none())
			return;
		for (const graph::ProcessEvent& event : events)
			if (event.type == graph::ProcessEvent::Type::NoteOff)
				if (const std::optional<size_t> note = noteIndex(event.channel, event.key); note && m_sounding[*note])
					m_keptNoteOffs[*note] = true;
	}

	void PluginSlot::addKeptNoteOffs() noexcept
	{
		if (m_keptNoteOffs.none())
			return;
		for (size_t note = 0; note < m_keptNoteOffs.size(); ++note)
		{
			if (!m_keptNoteOffs[note])
				continue;
			plugin::Event off;
			off.type = plugin::EventType::NoteOff;
			off.port = 0;
			off.channel = static_cast<int16_t>(note / 128);
			off.key = static_cast<int16_t>(note % 128);
			off.value = g_defaultReleaseVelocity / 65535.0;
			if (!m_eventsIn.push(off))
				return; // the rest in the next block
			m_keptNoteOffs[note] = false;
		}
	}

	void PluginSlot::followNotes() noexcept
	{
		for (const plugin::Event& event : m_eventsIn)
			if (event.space == plugin::g_coreEventSpace &&
				(event.type == plugin::EventType::NoteOn || event.type == plugin::EventType::NoteOff))
				if (const std::optional<size_t> note = noteIndex(event.channel, event.key))
					m_sounding[*note] = event.type == plugin::EventType::NoteOn;
	}

	void PluginSlot::convertEvents(const graph::ProcessContext& context) noexcept
	{
		m_eventsIn.clear();
		m_sentHeldSerial = 0;
		addParameterChanges(); // at offset 0, before the block's own events
		ParameterTable& table = *m_heldTable;
		// Held values reach the plugin at the block's start, once, whatever events the block carries.
		const uint64_t heldSerial = table.heldSerial.load(std::memory_order_acquire);
		if (heldSerial != table.seenHeld)
		{
			size_t room = graph::g_maxEventsPerBlock / 2;
			for (size_t i = 0; i < table.ids.size() && room > 0; ++i)
			{
				if (table.heldPending[i].load(std::memory_order_relaxed) == 0)
					continue;
				const double own = table.held[i].load(std::memory_order_acquire);
				if (!std::isnan(own))
				{
					plugin::Event event;
					event.type = plugin::EventType::ParamValue;
					event.port = -1;
					event.channel = -1;
					event.key = -1;
					event.param = table.ids[i];
					event.value = own;
					if (!m_eventsIn.push(event))
						break;
					table.given[i].store(own, std::memory_order_release);
					--room;
				}
				if (table.heldPending[i].exchange(0, std::memory_order_acq_rel) != 0)
					table.heldPendingCount.fetch_sub(1, std::memory_order_acq_rel);
			}
			if (table.heldPendingCount.load(std::memory_order_acquire) == 0)
			{
				table.seenHeld = heldSerial;
				m_sentHeldSerial = heldSerial;
			}
		}
		addKeptNoteOffs();
		for (const graph::ProcessEvent& event : context.eventsIn)
		{
			if (event.type == graph::ProcessEvent::Type::Parameter)
				if (const std::optional<uint32_t> index = table.indexOf(event.parameter))
				{
					const double own = table.held[*index].load(std::memory_order_acquire);
					if (!std::isnan(own))
					{
						// A signal value while the plugin saves is withheld; its latest one is given back afterwards.
						table.withheld[*index].store(event.parameterValue, std::memory_order_relaxed);
						graph::ProcessEvent replaced = event;
						replaced.parameterValue = own;
						convertEvent(replaced, context.frames, m_eventsIn);
						table.given[*index].store(own, std::memory_order_release);
						continue;
					}
					table.given[*index].store(event.parameterValue, std::memory_order_release);
				}
			convertEvent(event, context.frames, m_eventsIn);
		}
	}

	uint32_t convertTransport(const graph::TransportBlock& transport, double sampleRate,
		std::vector<plugin::TransportSegment>& segments) noexcept
	{
		const auto segmentAt = [](uint32_t offset, int64_t position, uint32_t flags, double tempo)
		{
			plugin::TransportSegment converted;
			converted.offset = offset;
			converted.transport.flags = flags | plugin::Transport::TempoValid;
			converted.transport.tempo = tempo;
			converted.transport.position = position;
			return converted;
		};
		if (!transport.playing || transport.segmentCount == 0)
		{
			segments[0] = segmentAt(0, transport.position, 0, transport.tempo);
			return 1;
		}
		// After a count-in, playback starts within the block: until then it is stopped.
		uint32_t count = 0;
		if (transport.segments[0].offset > 0)
			segments[count++] = segmentAt(0, transport.position, 0, transport.tempo);
		const time::TempoMap* map = sampleRate > 0.0 ? transport.tempoMap : nullptr;
		for (size_t i = 0; i < transport.segmentCount && count < segments.size(); ++i)
		{
			const graph::TransportSegment& segment = transport.segments[i];
			const uint32_t flags =
				plugin::Transport::Playing | (segment.recording ? uint32_t{plugin::Transport::Recording} : 0U);
			if (map == nullptr)
			{
				segments[count++] = segmentAt(segment.offset, segment.position, flags, transport.tempo);
				continue;
			}
			const time::Ticks start = map->toTicks(segment.position, sampleRate);
			const size_t first = count;
			segments[count++] = segmentAt(segment.offset, segment.position, flags, map->bpmAt(start));
			// The tempo map's points within the segment start new ones; one that rounds to its first frame sets its
			// tempo.
			const std::vector<time::TempoPoint>& points = map->points();
			for (auto point = std::upper_bound(points.begin(), points.end(), start,
					 [](time::Ticks tick, const time::TempoPoint& at) { return tick < at.position; });
				point != points.end() && count < segments.size(); ++point)
			{
				const int64_t into = map->toSamples(point->position, sampleRate) - segment.position;
				if (into >= segment.frames)
					break;
				// One on the first frame of the last segment, or on the same sample as the point before, sets its
				// tempo: a segment has at least a frame.
				if (into <= 0)
					segments[first].transport.tempo = point->bpm;
				else if (segments[count - 1].transport.position == segment.position + into)
					segments[count - 1].transport.tempo = point->bpm;
				else
					segments[count++] = segmentAt(
						segment.offset + static_cast<uint32_t>(into), segment.position + into, flags, point->bpm);
			}
		}
		return count;
	}

	bool toGraphEvent(const plugin::Event& event, const plugin::EventList& list, graph::ProcessEvent& out) noexcept
	{
		using Type = graph::ProcessEvent::Type;
		if (event.space != plugin::g_coreEventSpace)
			return false;
		out = graph::ProcessEvent{};
		out.offset = event.offset;
		out.output = event.output;
		out.channel = static_cast<uint8_t>(std::clamp<int>(event.channel, 0, 15));
		out.key = static_cast<uint8_t>(std::clamp<int>(event.key, 0, 127));
		switch (event.type)
		{
		case plugin::EventType::NoteOn:
		case plugin::EventType::NoteOff:
			out.type = event.type == plugin::EventType::NoteOn ? Type::NoteOn : Type::NoteOff;
			out.velocity = static_cast<uint16_t>(std::lround(std::clamp(event.value, 0.0, 1.0) * 65535.0));
			out.drumSound = (event.flags & plugin::Event::DrumSound) != 0;
			if (event.type == plugin::EventType::NoteOn)
			{
				out.attributeType = plugin::noteAttributeType(event);
				out.attributeData = plugin::noteAttributeData(event);
			}
			return true;
		case plugin::EventType::ParamValue:
			out.type = Type::Parameter;
			out.channel = 0;
			out.key = 0;
			out.parameter = event.param;
			out.parameterValue = event.value;
			return true;
		case plugin::EventType::NoteExpression:
			out.type = Type::NoteExpression;
			out.parameter = event.expression;
			out.parameterValue = event.value;
			return true;
		case plugin::EventType::Sysex:
			out.type = Type::SysEx;
			out.channel = 0;
			out.key = 0;
			out.data = list.bytes(event);
			out.size = event.data[1];
			return true;
		case plugin::EventType::Midi2:
			break;
		default:
			return false;
		}
		const uint32_t word = event.data[0];
		if ((word & 0xF0000000U) != g_midi2Voice)
			return false;
		out.channel = static_cast<uint8_t>((word >> 16) & 0x0FU);
		out.key = static_cast<uint8_t>((word >> 8) & 0xFFU); // all 8 bits, as the graph has them
		out.value = event.data[1];
		switch ((word >> 16) & 0xF0U)
		{
		case 0x90U:
			out.type = Type::NoteOn;
			out.velocity = static_cast<uint16_t>(event.data[1] >> 16U);
			out.attributeType = static_cast<uint8_t>(word & 0xFFU);
			out.attributeData = static_cast<uint16_t>(event.data[1] & 0xFFFFU);
			return true;
		case 0x80U:
			out.type = Type::NoteOff;
			out.velocity = static_cast<uint16_t>(event.data[1] >> 16U);
			return true;
		case 0xB0U:
			out.type = Type::Controller;
			return true;
		case 0xE0U:
			out.type = Type::PitchBend;
			out.key = 0;
			return true;
		case 0xD0U:
			out.type = Type::ChannelPressure;
			out.key = 0;
			return true;
		case 0xA0U:
			out.type = Type::PolyPressure;
			return true;
		case 0xC0U:
			out.type = Type::Program;
			out.key = static_cast<uint8_t>((event.data[1] >> 24) & 0x7FU);
			out.value =
				(word & 1U) != 0 ? (((event.data[1] >> 8) & 0x7FU) << 7) | (event.data[1] & 0x7FU) : 0xFFFFFFFFU;
			return true;
		default:
			return false;
		}
	}

	void PluginSlot::process(const graph::ProcessContext& context) noexcept
	{
		m_played = false;
		if (!m_active || context.frames == 0)
		{
			keepNoteOffs(context.eventsIn);
			silence(context);
			return;
		}
		// The job thread holds this while it flushes parameters or changes the held ones: this block then plays
		// without the plugin rather than sharing its connection with that call.
		bool free = false;
		if (!m_pluginBusy.compare_exchange_strong(free, true, std::memory_order_acq_rel))
		{
			keepNoteOffs(context.eventsIn);
			silence(context);
			return;
		}
		struct BusyEnd
		{
			std::atomic<bool>& busy;
			~BusyEnd() { busy.store(false, std::memory_order_release); }
		};
		const BusyEnd busyEnd{m_pluginBusy};
		m_blocksStarted.fetch_add(1, std::memory_order_acq_rel);
		struct BlockEnd
		{
			std::atomic<uint64_t>& ended;
			~BlockEnd() { ended.fetch_add(1, std::memory_order_release); }
		};
		const BlockEnd blockEnd{m_blocksEnded};
		struct Timed
		{
			PluginLoad& load;
			double blockSeconds;
			std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
			~Timed()
			{
				load.add(std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(), blockSeconds);
			}
		};
		const Timed timed{m_load, context.frames / m_activeRate.load(std::memory_order_relaxed)};
		adoptTable(); // the block uses this one throughout, whatever the main thread publishes meanwhile
		if (!m_started)
			m_started = m_plugin->startProcessing();
		const bool bypass = bypassed();
		const bool crossfade = bypass != m_bypassed;
		m_bypassed = bypass;
		const int dryChannels = std::min(context.channels, g_maxAudioChannels);
		const bool fits = context.frames <= m_maxFrames;
		const bool dry = (bypass || crossfade) && fits;
		// Every block's input goes into the ring, so a bypass that starts has the delayed input at hand.
		const size_t written = m_dryWrite;
		if (fits)
		{
			for (int c = 0; c < dryChannels; ++c)
			{
				float* ring = m_dry.data() + (static_cast<size_t>(c) * m_dryLength);
				const size_t first = std::min<size_t>(context.frames, m_dryLength - written);
				std::memcpy(ring + written, context.audio[c], first * sizeof(float));
				std::memcpy(ring, context.audio[c] + first, (context.frames - first) * sizeof(float));
			}
			m_dryWrite = (written + context.frames) % m_dryLength;
		}

		// The node's audio goes to the main input; a mono node feeds every channel of it. Its side-chain buses go to
		// the plugin's side-chain inputs, in their order.
		const SideChainActivation sideChainActivation = m_wantedSideChain.load(std::memory_order_relaxed);
		activateSideChainWhileProcessing(sideChainActivation);
		for (uint32_t port = 0; port < m_inputs.size(); ++port)
		{
			plugin::AudioBuffer& buffer = m_inputs[port];
			const int sideChain = port < m_inputSideChain.size() ? m_inputSideChain[port] : -1;
			const bool sideChainOff = sideChain >= 0 && sideChainActivation == SideChainActivation::Off;
			buffer.constantMask = sideChainOff ? ~uint64_t{0} : 0;
			const graph::AudioBus* bus = sideChain >= 0 && sideChain < context.sideChainCount && !sideChainOff
				? &context.sideChain[sideChain]
				: nullptr;
			for (uint32_t c = 0; c < buffer.channelCount; ++c)
			{
				float* samples = m_inputPorts[port].channels[c];
				if (m_hasMainInput && port == m_mainInput)
				{
					const int source = context.channels == 1 ? 0 : static_cast<int>(c);
					if (source < context.channels)
					{
						std::memcpy(samples, context.audio[source], context.frames * sizeof(float));
						continue;
					}
				}
				else if (bus != nullptr && bus->audio != nullptr && bus->channels > 0)
				{
					const int source = bus->channels == 1 ? 0 : static_cast<int>(c);
					if (source < bus->channels)
					{
						std::memcpy(samples, bus->audio[source], context.frames * sizeof(float));
						continue;
					}
				}
				std::fill(samples, samples + context.frames, 0.0f);
			}
		}
		convertEvents(context);
		m_eventsOut.clear();
		const uint32_t segments =
			convertTransport(context.transport, m_activeRate.load(std::memory_order_relaxed), m_transport);
		for (uint32_t i = 0; i < segments; ++i)
			m_transport[i].transport.position -= context.transport.origin;
		const plugin::Process process{context.frames, m_steadyTime, m_mode.load(std::memory_order_relaxed),
			m_inputs.data(), static_cast<uint32_t>(m_inputs.size()), m_outputs.data(),
			static_cast<uint32_t>(m_outputs.size()), m_eventsIn, m_eventsOut, m_transport.data(), segments};
		const plugin::ProcessStatus status = m_started ? m_plugin->process(process) : plugin::ProcessStatus::Error;
		// A host process that is still busy with the blocks before, as with a plugin's first note, never gets this one.
		const auto* const remote = status == plugin::ProcessStatus::Error
			? dynamic_cast<const plugin::remote::RemotePlugin*>(m_plugin.get())
			: nullptr;
		if (!m_started || (remote != nullptr && !remote->tookBlock()))
		{
			for (const plugin::Event& event : m_eventsIn)
				if (event.type == plugin::EventType::NoteOff)
					if (const std::optional<size_t> note = noteIndex(event.channel, event.key);
						note && m_sounding[*note])
						m_keptNoteOffs[*note] = true;
		}
		else
		{
			followNotes();
		}
		if (m_sentHeldSerial != 0)
			m_heldTable->heldDelivered.store(m_sentHeldSerial, std::memory_order_release);
		m_processed.store(true, std::memory_order_release);
		m_delivering.store(false, std::memory_order_release);
		m_steadyTime += context.frames;
		// Logged once while it lasts, so that a steady overload doesn't fill the logger's queue.
		const size_t dropped = m_eventsIn.dropped() + m_eventsOut.dropped();
		if (dropped > 0 && !m_dropping)
			logging::warning("The plugin {} dropped events that didn't fit its event lists: {} in a block; its drops "
							 "aren't logged again until a block drops none",
				m_plugin->descriptor().id, dropped);
		m_dropping = dropped > 0;

		const bool failed = status == plugin::ProcessStatus::Error || m_outputs.empty();
		m_failed.store(failed, std::memory_order_relaxed);
		m_played = !failed;
		// What the plugin changed and the gestures it opened and closed, for the document and touch automation.
		reportParameterChanges(&context);
		if (status == plugin::ProcessStatus::Error && gone())
			endGestures(m_lastStamp);
		else
			m_lastStamp = stampAt(context, context.frames - 1);
		if (failed)
			silence(context);
		else
			output(context, bypass);
		if (!dry)
			return;
		// The delayed input instead, or a crossfade to or from it over the block.
		const size_t start = (written + m_dryLength - m_delay) % m_dryLength;
		for (int c = 0; c < dryChannels; ++c)
		{
			const float* ring = m_dry.data() + (static_cast<size_t>(c) * m_dryLength);
			float* samples = context.audio[c];
			size_t read = start;
			for (uint32_t i = 0; i < context.frames; ++i)
			{
				const float input = ring[read];
				read = read + 1 == m_dryLength ? 0 : read + 1;
				if (!crossfade)
				{
					samples[i] = input;
					continue;
				}
				const float t = static_cast<float>(i + 1) / static_cast<float>(context.frames);
				samples[i] += (bypass ? t : 1.0f - t) * (input - samples[i]);
			}
		}
	}

	TransportStamp PluginSlot::stampAt(const graph::ProcessContext& context, uint32_t offset) noexcept
	{
		TransportStamp stamp;
		const graph::TransportBlock& transport = context.transport;
		if (!transport.playing)
			return stamp;
		const graph::TransportSegment* found = nullptr;
		for (size_t i = 0; i < transport.segmentCount; ++i)
			if (transport.segments[i].offset <= offset)
				found = &transport.segments[i];
		// A frame after the block's last segment (a stop in it) didn't play.
		if (found == nullptr || offset >= found->offset + found->frames)
			return stamp;
		stamp.playing = true;
		stamp.position = found->position + (static_cast<int64_t>(offset) - static_cast<int64_t>(found->offset));
		stamp.lap = found->cycleLaps;
		stamp.arrangerJumps = found->arrangerJumps;
		stamp.locates = found->locates;
		stamp.lapFrom = found->lapFrom;
		stamp.arrangerJumpFrom = found->arrangerJumpFrom;
		return stamp;
	}

	bool PluginSlot::gone() const noexcept
	{
		const auto* remote = dynamic_cast<const plugin::remote::RemotePlugin*>(m_plugin.get());
		return remote == nullptr || remote->failure() != plugin::remote::Failure::None;
	}

	bool PluginSlot::report(const ParameterChange& change) noexcept
	{
		if (m_waitingEnds.empty() && m_changeQueue->tryPush(change))
			return true;
		if (change.kind == ParameterChange::Kind::GestureEnd && m_waitingEnds.size() < m_waitingEnds.capacity())
		{
			m_waitingEnds.push_back(change);
			return true;
		}
		++m_droppedChanges;
		return false;
	}

	void PluginSlot::endGestures(const TransportStamp& stamp) noexcept
	{
		if (m_changeQueue == nullptr)
			return;
		std::vector<uint64_t>& openGestures = m_heldTable->openGestures;
		for (const auto& [id, index] : m_heldTable->index)
		{
			if (openGestures[index] == 0)
				continue;
			ParameterChange end;
			end.slot = m_slot;
			end.kind = ParameterChange::Kind::GestureEnd;
			end.parameter = id;
			end.stamp = stamp;
			end.gesture = openGestures[index];
			if (report(end))
				openGestures[index] = 0;
		}
	}

	bool PluginSlot::repeatsGiven(const plugin::Event& event, uint32_t index, int64_t blockStart) const noexcept
	{
		if ((event.flags & plugin::Event::DontRecord) == 0 || m_heldTable->openGestures[index] != 0)
			return false;
		// Converted values aren't the same to the last bit.
		const auto same = [&event](double given)
		{ return std::abs(event.value - given) <= 1e-6 * std::max(1.0, std::abs(given)); };
		// Any value of the block's events, but none from before the plugin's own last change: it changed back to that.
		// ponytail: every such report looks through the block's events; an index by parameter if that ever costs much.
		return same(m_heldTable->given[index].load(std::memory_order_relaxed)) ||
			std::any_of(m_eventsIn.begin(), m_eventsIn.end(),
				[&](const plugin::Event& in)
				{
					return in.space == plugin::g_coreEventSpace && in.type == plugin::EventType::ParamValue &&
						in.param == event.param && blockStart + in.offset > m_heldTable->ownAt[index] && same(in.value);
				});
	}

	void PluginSlot::reportParameterChanges(const graph::ProcessContext* context) noexcept
	{
		if (m_changeQueue == nullptr)
			return;
		ParameterTable& table = *m_heldTable;
		const int64_t blockStart = m_steadyTime - (context != nullptr ? context->frames : 0);
		const size_t droppedBefore = m_droppedChanges;
		const auto sent = std::find_if_not(m_waitingEnds.begin(), m_waitingEnds.end(),
			[this](const ParameterChange& end) { return m_changeQueue->tryPush(end); });
		m_waitingEnds.erase(m_waitingEnds.begin(), sent);
		for (const plugin::Event& event : m_eventsOut)
		{
			if (event.space != plugin::g_coreEventSpace)
				continue;
			if (event.type != plugin::EventType::ParamValue && event.type != plugin::EventType::ParamGestureBegin &&
				event.type != plugin::EventType::ParamGestureEnd)
				continue;
			const std::optional<uint32_t> found = table.indexOf(event.param);
			const bool known = found.has_value();
			// Without an entry to keep its gesture in, an end couldn't name the begin it belongs to.
			if (!known && event.type != plugin::EventType::ParamValue)
				continue;
			const uint32_t index = found.value_or(0);
			const bool followed = known && event.type == plugin::EventType::ParamValue &&
				!std::isnan(table.given[index].load(std::memory_order_relaxed));
			if (followed)
			{
				// A processor that only tells the values it got changed nothing: taken as the plugin's own value, a
				// modulator would move it from there again.
				if (repeatsGiven(event, index, blockStart))
					continue;
				settingsChanged();
			}
			ParameterChange change;
			change.slot = m_slot;
			change.parameter = event.param;
			change.value = event.value;
			if (context != nullptr)
				change.stamp = stampAt(*context, event.offset);
			change.record = (event.flags & plugin::Event::DontRecord) == 0;
			switch (event.type)
			{
			case plugin::EventType::ParamGestureBegin:
				change.kind = ParameterChange::Kind::GestureBegin;
				if (table.openGestures[index] != 0) // its end got lost
				{
					ParameterChange end = change;
					end.kind = ParameterChange::Kind::GestureEnd;
					end.gesture = table.openGestures[index];
					report(end);
					table.openGestures[index] = 0;
				}
				change.gesture = ++m_nextGesture;
				break;
			case plugin::EventType::ParamGestureEnd:
				change.kind = ParameterChange::Kind::GestureEnd;
				change.gesture = table.openGestures[index];
				table.openGestures[index] = 0;
				break;
			default:
				change.kind = ParameterChange::Kind::Value;
				if (known)
					change.gesture = table.openGestures[index];
				break;
			}
			// A gesture whose begin the engine never gets isn't one: its values are changes of their own.
			if (!report(change))
				continue;
			if (change.kind == ParameterChange::Kind::GestureBegin)
				table.openGestures[index] = change.gesture;
			if (followed)
			{
				table.given[index].store(event.value, std::memory_order_release);
				table.ownAt[index] = blockStart + event.offset;
			}
		}
		// Logged once while it lasts, so that a steady overflow doesn't fill the logger's queue.
		const bool dropping = m_droppedChanges > droppedBefore;
		if (dropping && !m_droppingChanges)
			logging::warning("The plugin {} dropped its own parameter changes: the engine's queue was full",
				m_plugin->descriptor().id);
		m_droppingChanges = dropping;
	}

	void PluginSlot::output(const graph::ProcessContext& context, bool bypass) noexcept
	{
		copyBuffer(m_outputs[m_mainOutput], context); // the main output becomes the node's audio
		if (bypass)
			return; // nor its notes
		for (const plugin::Event& event : m_eventsOut)
		{
			if (event.type != plugin::EventType::NoteOn && event.type != plugin::EventType::NoteOff)
				continue;
			graph::ProcessEvent converted;
			converted.offset = event.offset;
			converted.type = event.type == plugin::EventType::NoteOn ? graph::ProcessEvent::Type::NoteOn
																	 : graph::ProcessEvent::Type::NoteOff;
			converted.channel = static_cast<uint8_t>(std::clamp<int>(event.channel, 0, 15));
			converted.key = static_cast<uint8_t>(std::clamp<int>(event.key, 0, 127));
			converted.velocity = static_cast<uint16_t>(std::clamp(event.value, 0.0, 1.0) * 65535.0);
			if (event.type == plugin::EventType::NoteOn)
			{
				converted.attributeType = plugin::noteAttributeType(event);
				converted.attributeData = plugin::noteAttributeData(event);
			}
			context.eventsOut.add(converted);
		}
	}
}
