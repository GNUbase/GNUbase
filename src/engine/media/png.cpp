// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/media/png.h"

#include <miniz.h>

#include <cstddef>
#include <fstream>
#include <memory>
#include <stdexcept>

namespace gnubase::engine
{
	void writePng(const plugin::EditorImage& image, const std::filesystem::path& file)
	{
		size_t size = 0;
		const std::unique_ptr<void, decltype(&mz_free)> png(
			tdefl_write_image_to_png_file_in_memory_ex(image.pixels.data(), static_cast<int>(image.width),
				static_cast<int>(image.height), 4, &size, MZ_DEFAULT_LEVEL, MZ_FALSE),
			&mz_free);
		if (!png)
			throw std::runtime_error("can't encode the picture");
		std::ofstream out(file, std::ios::binary | std::ios::trunc);
		out.write(static_cast<const char*>(png.get()), static_cast<std::streamsize>(size));
		out.close();
		if (!out)
			throw std::runtime_error("can't write " + file.u8string());
	}
}
