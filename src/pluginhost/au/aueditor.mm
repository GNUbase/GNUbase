// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginhost/au/aueditor.h"

#include "platform/log.h"
#include "pluginhost/au/cfutil.h"

#import <AppKit/AppKit.h>
#import <AudioToolbox/AUCocoaUIView.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <utility>
#include <vector>

namespace gnubase::pluginhost::au
{
	struct AuEditor::Cocoa
	{
		NSView* view = nil;
		id resizeObserver = nil;
	};

	namespace
	{
		uint32_t points(CGFloat length)
		{
			return static_cast<uint32_t>(std::max(std::ceil(length), 0.0));
		}

		// The view of a unit with a Cocoa view, or nil.
		NSView* makeView(AudioUnit unit)
		{
			UInt32 size = 0;
			if (AudioUnitGetPropertyInfo(unit, kAudioUnitProperty_CocoaUI, kAudioUnitScope_Global, 0, &size, nullptr) !=
					noErr ||
				size < sizeof(AudioUnitCocoaViewInfo))
				return nil;
			// A unit may list several views; the first is the one to show.
			std::vector<std::byte> bytes(size);
			auto* const info = reinterpret_cast<AudioUnitCocoaViewInfo*>(bytes.data());
			if (AudioUnitGetProperty(unit, kAudioUnitProperty_CocoaUI, kAudioUnitScope_Global, 0, info, &size) != noErr)
				return nil;
			const size_t classes = (size - offsetof(AudioUnitCocoaViewInfo, mCocoaAUViewClass)) / sizeof(CFStringRef);
			NSURL* const location = CFBridgingRelease(info->mCocoaAUViewBundleLocation);
			NSMutableArray<NSString*>* const names = [NSMutableArray array];
			for (size_t i = 0; i < classes; ++i)
				if (info->mCocoaAUViewClass[i] != nullptr)
					[names addObject:CFBridgingRelease(info->mCocoaAUViewClass[i])];
			if (location == nil || names.count == 0)
				return nil;
			NSBundle* const bundle = [NSBundle bundleWithURL:location];
			const Class factory = [bundle classNamed:names[0]];
			if (factory == nil || ![factory instancesRespondToSelector:@selector(uiViewForAudioUnit:withSize:)])
			{
				logging::error("An Audio Unit's view {} can't be loaded", names[0].UTF8String);
				return nil;
			}
			const id<AUCocoaUIBase> maker = [[factory alloc] init];
			return [maker uiViewForAudioUnit:unit withSize:NSZeroSize];
		}
	}

	AuEditor::AuEditor() : m_cocoa(std::make_unique<Cocoa>())
	{
	}

	AuEditor::~AuEditor()
	{
		guiDestroy();
	}

	void AuEditor::connect(AudioUnit unit, plugin::Host& host)
	{
		m_unit = unit;
		m_hostGui = plugin::extension<plugin::HostGui>(host);
		UInt32 size = 0;
		m_available = AudioUnitGetPropertyInfo(
						  unit, kAudioUnitProperty_CocoaUI, kAudioUnitScope_Global, 0, &size, nullptr) == noErr &&
			size >= sizeof(AudioUnitCocoaViewInfo);
	}

	bool AuEditor::guiIsApiSupported(plugin::WindowApi api, bool floating) const
	{
		return m_available && api == plugin::WindowApi::Cocoa && !floating;
	}

	bool AuEditor::guiCreate(plugin::WindowApi api, bool floating)
	{
		if (open() || !guiIsApiSupported(api, floating))
			return false;
		@autoreleasepool
		{
			[NSApplication sharedApplication]; // controls and fonts need it
			@try
			{
				m_cocoa->view = makeView(m_unit);
			}
			@catch (NSException* exception)
			{
				logging::error("An Audio Unit's view failed: {}", exception.reason.UTF8String);
			}
			if (m_cocoa->view == nil)
				return false;
			m_cocoa->view.postsFrameChangedNotifications = YES;
			m_cocoa->resizeObserver =
				[NSNotificationCenter.defaultCenter addObserverForName:NSViewFrameDidChangeNotification
																object:m_cocoa->view
																 queue:nil
															usingBlock:^(NSNotification*) {
															  viewResized();
															}];
		}
		m_open.store(true, std::memory_order_release);
		return true;
	}

	void AuEditor::guiDestroy()
	{
		if (!m_open.exchange(false, std::memory_order_acq_rel))
			return;
		@autoreleasepool
		{
			[NSNotificationCenter.defaultCenter removeObserver:m_cocoa->resizeObserver];
			[m_cocoa->view removeFromSuperview];
			*m_cocoa = {};
		}
	}

	bool AuEditor::guiSize(uint32_t& width, uint32_t& height) const
	{
		if (!open())
			return false;
		const NSSize size = m_cocoa->view.frame.size;
		width = points(size.width);
		height = points(size.height);
		return width > 0 && height > 0;
	}

	bool AuEditor::guiCanResize() const
	{
		return open() && (m_cocoa->view.autoresizingMask & (NSViewWidthSizable | NSViewHeightSizable)) != 0;
	}

	bool AuEditor::guiAdjustSize(uint32_t& width, uint32_t& height) const
	{
		uint32_t currentWidth = 0;
		uint32_t currentHeight = 0;
		if (!guiSize(currentWidth, currentHeight))
			return false;
		if ((m_cocoa->view.autoresizingMask & NSViewWidthSizable) == 0)
			width = currentWidth;
		if ((m_cocoa->view.autoresizingMask & NSViewHeightSizable) == 0)
			height = currentHeight;
		return true;
	}

	bool AuEditor::guiSetSize(uint32_t width, uint32_t height)
	{
		if (!guiCanResize() || width == 0 || height == 0)
			return false;
		const bool before = std::exchange(m_setting, true);
		[m_cocoa->view setFrameSize:NSMakeSize(width, height)];
		m_setting = before;
		return true;
	}

	bool AuEditor::guiSetParent(const plugin::WindowHandle& parent)
	{
		if (!open() || parent.api != plugin::WindowApi::Cocoa || parent.handle == 0)
			return false;
		// NOLINTNEXTLINE(performance-no-int-to-ptr): a native window handle
		NSView* const frame = (__bridge NSView*)reinterpret_cast<void*>(static_cast<uintptr_t>(parent.handle));
		// The frame has the view's size already, and tells it of new ones with guiSetSize: AppKit must not as well.
		frame.autoresizesSubviews = NO;
		[m_cocoa->view setFrameOrigin:NSZeroPoint];
		[frame addSubview:m_cocoa->view];
		return true;
	}

	bool AuEditor::guiShow()
	{
		m_cocoa->view.hidden = NO;
		return open();
	}

	bool AuEditor::guiHide()
	{
		m_cocoa->view.hidden = YES;
		return open();
	}

	void AuEditor::viewResized()
	{
		uint32_t width = 0;
		uint32_t height = 0;
		if (!m_setting && m_hostGui != nullptr && guiSize(width, height))
			static_cast<void>(m_hostGui->guiRequestResize(width, height));
	}
}
