// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "plugin/extensions.h"
#include "pluginhost/vst3/vst3ns.h"

#include "pluginterfaces/base/funknownimpl.h"
#include "pluginterfaces/base/ibstream.h"
#include "pluginterfaces/vst/ivstaudioprocessor.h"
#include "pluginterfaces/vst/ivstcomponent.h"
#include "pluginterfaces/vst/ivstcontextmenu.h"
#include "pluginterfaces/vst/ivsteditcontroller.h"
#include "pluginterfaces/vst/ivstevents.h"
#include "pluginterfaces/vst/ivstmessage.h"
#include "pluginterfaces/vst/ivstnoteexpression.h"
#include "pluginterfaces/vst/ivstparameterchanges.h"
#include "pluginterfaces/vst/ivstpluginterfacesupport.h"
#include "pluginterfaces/vst/ivstunits.h"
#include "public.sdk/source/vst/hosting/hostclasses.h"
#ifdef __linux__
#include "pluginhost/vst3/wayland.h"
#endif

#include <cstddef>
#include <cstdint>
#include <thread>
#include <vector>

// What a VST3 host gives its plugins: streams, parameter changes, event lists, the component handler and the host
// application. The parameter changes and event lists have a fixed capacity, allocated up front, so filling and reading
// them on the audio thread is real-time safe. The adapter owns these objects; their reference counts don't delete them.
namespace gnubase::pluginhost::vst3
{
	// A stream in memory, for component and controller states.
	class MemoryStream final : public vst::U::ImplementsNonDestroyable<vst::U::Directly<vst::IBStream>>
	{
	public:
		MemoryStream() = default;
		MemoryStream(const uint8_t* data, size_t size) : m_data(data, data + size) {}

		const std::vector<uint8_t>& data() const { return m_data; }
		void rewind() { m_position = 0; }

		vst::tresult PLUGIN_API read(void* buffer, vst::int32 numBytes, vst::int32* numBytesRead) override;
		vst::tresult PLUGIN_API write(void* buffer, vst::int32 numBytes, vst::int32* numBytesWritten) override;
		vst::tresult PLUGIN_API seek(vst::int64 pos, vst::int32 mode, vst::int64* result) override;
		vst::tresult PLUGIN_API tell(vst::int64* pos) override;

	private:
		std::vector<uint8_t> m_data;
		size_t m_position = 0;
	};

	// The points of one parameter in one block. A full queue takes a later point in place of its last one, so the last
	// value of a block always arrives.
	class ParamValueQueue final : public vst::U::ImplementsNonDestroyable<vst::U::Directly<vst::Vst::IParamValueQueue>>
	{
	public:
		explicit ParamValueQueue(size_t capacity = 0) : m_points(capacity) {}

		void reset(vst::Vst::ParamID id)
		{
			m_id = id;
			m_count = 0;
		}

		vst::Vst::ParamID PLUGIN_API getParameterId() override { return m_id; }
		vst::int32 PLUGIN_API getPointCount() override { return static_cast<vst::int32>(m_count); }
		vst::tresult PLUGIN_API getPoint(
			vst::int32 index, vst::int32& sampleOffset, vst::Vst::ParamValue& value) override;
		vst::tresult PLUGIN_API addPoint(
			vst::int32 sampleOffset, vst::Vst::ParamValue value, vst::int32& index) override;

	private:
		struct Point
		{
			vst::int32 offset = 0;
			vst::Vst::ParamValue value = 0.0;
		};

		vst::Vst::ParamID m_id = 0;
		std::vector<Point> m_points;
		size_t m_count = 0;
	};

	// The parameter changes of one block: up to `queues` parameters with up to `points` points each.
	class ParameterChanges final
		: public vst::U::ImplementsNonDestroyable<vst::U::Directly<vst::Vst::IParameterChanges>>
	{
	public:
		ParameterChanges() = default;
		ParameterChanges(size_t queues, size_t points) { resize(queues, points); }

		// [main] Allocates the queues, e.g. for the parameter count at activation, and drops the changes.
		void resize(size_t queues, size_t points);
		void clear() { m_count = 0; }
		// [audio] Appends a point to the parameter's queue, creating it. False if no queue is left for it.
		bool add(vst::Vst::ParamID id, vst::int32 offset, vst::Vst::ParamValue value);

		vst::int32 PLUGIN_API getParameterCount() override { return static_cast<vst::int32>(m_count); }
		vst::Vst::IParamValueQueue* PLUGIN_API getParameterData(vst::int32 index) override;
		vst::Vst::IParamValueQueue* PLUGIN_API addParameterData(
			const vst::Vst::ParamID& id, vst::int32& index) override;

	private:
		std::vector<ParamValueQueue> m_queues;
		size_t m_count = 0;
	};

	// The events of one block.
	class EventList final : public vst::U::ImplementsNonDestroyable<vst::U::Directly<vst::Vst::IEventList>>
	{
	public:
		explicit EventList(size_t capacity) : m_events(capacity) {}

		void clear() { m_count = 0; }
		size_t size() const { return m_count; }
		const vst::Vst::Event& operator[](size_t index) const { return m_events[index]; }

		vst::int32 PLUGIN_API getEventCount() override { return static_cast<vst::int32>(m_count); }
		vst::tresult PLUGIN_API getEvent(vst::int32 index, vst::Vst::Event& e) override;
		vst::tresult PLUGIN_API addEvent(vst::Vst::Event& e) override;

	private:
		std::vector<vst::Vst::Event> m_events;
		size_t m_count = 0;
	};

	// What the component handler passes on to the adapter, in GNUbase's types. VST3 wants these calls on the main
	// thread, but plugins also make them from their audio thread or threads of their own: the adapter defers those to
	// its main thread.
	class ComponentHandlerListener
	{
	public:
		ComponentHandlerListener() = default;
		ComponentHandlerListener(const ComponentHandlerListener&) = delete;
		ComponentHandlerListener& operator=(const ComponentHandlerListener&) = delete;

		// [any] An edit in the plugin's editor: a gesture begins or ends, or the value changes.
		virtual bool editBegin(uint32_t id) = 0;
		virtual bool editValue(uint32_t id, double normalized) = 0;
		virtual bool editEnd(uint32_t id) = 0;
		// [any] VST3's RestartFlags.
		virtual bool restart(int32_t flags) = 0;
		virtual void stateDirty() = 0;
		virtual void programListChanged() = 0;

	protected:
		~ComponentHandlerListener() = default;
	};

	// The target of a plugin's entry in the host's menu, and the tag it is called with.
	struct MenuTarget
	{
		vst::IPtr<vst::Vst::IContextMenuTarget> target;
		vst::int32 tag = 0;
	};

	// The host's side of a controller: edits, restarts, the dirty state, program list changes and the host's context
	// menu for the editor.
	class ComponentHandler final
		: public vst::U::ImplementsNonDestroyable<vst::U::Directly<vst::Vst::IComponentHandler,
			  vst::Vst::IComponentHandler2, vst::Vst::IUnitHandler, vst::Vst::IComponentHandler3>>
	{
	public:
		explicit ComponentHandler(ComponentHandlerListener& listener) : m_listener(listener) {}

		vst::tresult PLUGIN_API beginEdit(vst::Vst::ParamID id) override;
		vst::tresult PLUGIN_API performEdit(vst::Vst::ParamID id, vst::Vst::ParamValue valueNormalized) override;
		vst::tresult PLUGIN_API endEdit(vst::Vst::ParamID id) override;
		vst::tresult PLUGIN_API restartComponent(vst::int32 flags) override;

		vst::tresult PLUGIN_API setDirty(vst::TBool state) override;
		vst::tresult PLUGIN_API requestOpenEditor(vst::FIDString name) override;
		vst::tresult PLUGIN_API startGroupEdit() override { return vst::kResultOk; }
		vst::tresult PLUGIN_API finishGroupEdit() override { return vst::kResultOk; }

		vst::tresult PLUGIN_API notifyUnitSelection(vst::Vst::UnitID unitId) override;
		vst::tresult PLUGIN_API notifyProgramListChange(
			vst::Vst::ProgramListID listId, vst::int32 programIndex) override;

		// [main] GNUbase's parameter menu for the plugin's editor, null while the host has none.
		void setHostContextMenu(plugin::HostContextMenu* menu) { m_hostContextMenu = menu; }
		vst::Vst::IContextMenu* PLUGIN_API createContextMenu(
			vst::IPlugView* plugView, const vst::Vst::ParamID* paramID) override;

		// [main] GNUbase's popup with a plugin's own entries, null while the host has none. The handler holds the
		// targets of the open popup, whose items' actions are indices into them, until it closes, since the plugin
		// releases its menu right after IContextMenu::popup.
		void setHostMenuPopup(plugin::HostMenuPopup* popup) { m_hostMenuPopup = popup; }
		bool canPopUpMenu() const { return m_hostMenuPopup != nullptr; }
		bool popUpMenu(uint32_t param, const std::vector<plugin::MenuItem>& items, std::vector<MenuTarget> targets,
			vst::UCoord x, vst::UCoord y);
		// [main] The popup closed: calls the chosen entry's target and lets go of all of them.
		void menuClosed(uint32_t popup, bool chosen, uint32_t action) noexcept;
		// [main] Lets go of the open popup's targets, so that a later choice is ignored: when another popup replaced
		// it, before the plugin terminates, and before the editor removes its view (Editor), as a target may be called
		// only while that exists.
		void dropMenu() noexcept;

	private:
		ComponentHandlerListener& m_listener;
		plugin::HostContextMenu* m_hostContextMenu = nullptr;
		plugin::HostMenuPopup* m_hostMenuPopup = nullptr;
		uint32_t m_popup = 0; // the open popup; 0: none
		std::vector<MenuTarget> m_popupTargets;
		std::thread::id m_mainThread = std::this_thread::get_id();
	};

	// The host application: GNUbase's name, messages and attribute lists for plugins that talk between their component
	// and controller (the SDK's host classes), and the plug-in interfaces the adapter uses for plugins that ask.
	class HostApplication final : public vst::Vst::HostApplication
	{
	public:
		// module: the one that the plugin's module got, for the one of a plugin.
		explicit HostApplication([[maybe_unused]] const HostApplication* module = nullptr)
#ifdef __linux__
			: m_moduleApplication(module)
#endif
		{
		}

		vst::tresult PLUGIN_API queryInterface(const vst::TUID interfaceId, void** obj) override;
		vst::tresult PLUGIN_API getName(vst::Vst::String128 name) override;
		// The SDK's messages and attribute lists, and IWaylandHost on Linux.
		vst::tresult PLUGIN_API createInstance(vst::TUID classId, vst::TUID interfaceId, void** obj) override;

		// Whether the plugin or its module has a connection to the Wayland compositor from here, not from a frame.
		bool waylandConnected() const;

	private:
		// Answers IPlugInterfaceSupport with the plug-in interfaces the adapter queries and calls.
		class InterfaceSupport final
			: public vst::U::ImplementsNonDestroyable<vst::U::Directly<vst::Vst::IPlugInterfaceSupport>>
		{
		public:
			vst::tresult PLUGIN_API isPlugInterfaceSupported(const vst::TUID interfaceId) override;
		};

		InterfaceSupport m_interfaceSupport;
#ifdef __linux__
		WaylandHost m_waylandHost;
		const HostApplication* m_moduleApplication;
#endif
	};
}
