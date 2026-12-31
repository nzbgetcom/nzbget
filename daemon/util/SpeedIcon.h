/*
 *  This file is part of nzbget. See <https://nzbget.com>.
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

#ifndef SPEEDICON_H
#define SPEEDICON_H

#include <cstdint>
#include <string>
#include <vector>

/// Draws the download speed as a small icon for the Windows tray. Only pixels, nothing of Windows, so it can be tested
/// and looked at on each system.
namespace SpeedIcon
{
enum class Style
{
	Graph,
	GraphWithNumber,
	Bar,
	Number,
	ArrowWithBar, // the NZBGet arrow with a small bar next to it
	ArrowFilling // the NZBGet arrow fills from its tip
};

/// Color of the arrow, as in the standard icons.
enum class State
{
	Idle,
	Working,
	Paused
};

enum class Color
{
	BySpeed,
	Green,
	Orange,
	Blue,
	White
};

struct Settings
{
	Style style = Style::Graph;
	Color color = Color::BySpeed;
};

/// Pixels as 0xAARRGGBB, line by line from the top.
using Pixels = std::vector<uint32_t>;

/// "size" is the width and height in pixels: 16 on a screen with 100 %, 24 with 150 %, 32 with 200 %.
/// "speeds" are the last speeds in bytes per second, the newest at the end; the graph shows one per column.
/// "fullSpeed" is the speed limit or the highest speed so far, it fills the bar and the graph completely.
/// "state" is only used for the styles with an arrow.
Pixels Draw(const Settings& settings, int size, const std::vector<int64_t>& speeds, int64_t fullSpeed, State state);

/// The number on the icon in MB/s, at most three digits: "0", "0.4", "7.5", "36", "112", "999".
std::string FormatNumber(int64_t speed);

/// Color of a speed: red if slow, then orange and yellow, green at full speed. Without a download it is gray.
uint32_t PickColor(Color color, int64_t speed, int64_t fullSpeed);
}

#endif
