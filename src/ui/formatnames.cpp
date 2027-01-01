// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/formatnames.h"

#include "ui/stringtable.h"

#include <map>

namespace gnubase::ui
{
	std::string formatLabel(const std::string& format, const StringTable& strings)
	{
		static const std::map<std::string, const char*> ids = {{"mono", "format.mono"}, {"stereo", "format.stereo"},
			{"LRC", "format.lrc"}, {"LRS", "format.lrs"}, {"LRC+LFE", "format.lrcLfe"}, {"LRS+LFE", "format.lrsLfe"},
			{"LRCS", "format.lrcs"}, {"LRCS+LFE", "format.lrcsLfe"}, {"quadro", "format.quadro"},
			{"quadro+LFE", "format.quadroLfe"}, {"6.0 cine", "format.cine60"}, {"6.0 music", "format.music60"},
			{"1OA", "format.ambisonics1"}, {"2OA", "format.ambisonics2"}, {"3OA", "format.ambisonics3"},
			{"4OA", "format.ambisonics4"}};
		const auto found = ids.find(format);
		return found != ids.end() ? strings.text(found->second) : format;
	}
}
