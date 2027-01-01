// SPDX-License-Identifier: GPL-3.0-or-later
// The next line is for clang-format, which takes this header for Objective-C because of the CGRect in it.
// clang-format Language: Cpp
#pragma once

#ifdef __APPLE__
#include <CoreGraphics/CGGeometry.h>
#include <objc/message.h>
#include <objc/runtime.h>

// An editor's view on macOS for the test plugins, which are C++: a plain NSView, which uses no key.
namespace gnubase::test
{
	// The parent, an NSView, keeps it until removeCocoaView.
	inline id addCocoaView(void* parent, double width, double height)
	{
		const auto send = reinterpret_cast<id (*)(id, SEL)>(objc_msgSend);
		id view = send(reinterpret_cast<id>(objc_getClass("NSView")), sel_registerName("alloc"));
		view = reinterpret_cast<id (*)(id, SEL, CGRect)>(objc_msgSend)(
			view, sel_registerName("initWithFrame:"), CGRectMake(0, 0, width, height));
		reinterpret_cast<void (*)(id, SEL, id)>(objc_msgSend)(
			static_cast<id>(parent), sel_registerName("addSubview:"), view);
		send(view, sel_registerName("release"));
		return view;
	}

	inline void removeCocoaView(id& view)
	{
		if (view != nil)
			reinterpret_cast<void (*)(id, SEL)>(objc_msgSend)(view, sel_registerName("removeFromSuperview"));
		view = nil;
	}
}
#endif
