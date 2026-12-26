// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <CoreFoundation/CoreFoundation.h>

#include <memory>
#include <string>
#include <type_traits>

// Owners of Core Foundation objects and texts, for the Audio Unit adapter.
namespace gnubase::pluginhost::au
{
	struct CfRelease
	{
		void operator()(CFTypeRef object) const { CFRelease(object); }
	};

	// Owns a Core Foundation object, e.g. Cf<CFStringRef>.
	template <typename Ref> using Cf = std::unique_ptr<std::remove_pointer_t<Ref>, CfRelease>;

	// A text as UTF-8; empty for null and for what isn't a text.
	inline std::string textOf(CFTypeRef object)
	{
		if (object == nullptr || CFGetTypeID(object) != CFStringGetTypeID())
			return {};
		const auto text = static_cast<CFStringRef>(object);
		const CFIndex length = CFStringGetLength(text);
		CFIndex bytes = 0;
		CFStringGetBytes(text, {0, length}, kCFStringEncodingUTF8, '?', false, nullptr, 0, &bytes);
		std::string result(static_cast<size_t>(bytes), '\0');
		CFStringGetBytes(text, {0, length}, kCFStringEncodingUTF8, '?', false, reinterpret_cast<UInt8*>(result.data()),
			bytes, nullptr);
		return result;
	}

	// The text of an object that the caller owns, and frees it.
	inline std::string takeText(CFTypeRef object)
	{
		const Cf<CFTypeRef> owner(object);
		return textOf(object);
	}

	// Null if the bytes aren't valid UTF-8.
	inline Cf<CFStringRef> toCf(const std::string& text)
	{
		return Cf<CFStringRef>(CFStringCreateWithBytes(nullptr, reinterpret_cast<const UInt8*>(text.data()),
			static_cast<CFIndex>(text.size()), kCFStringEncodingUTF8, false));
	}
}
