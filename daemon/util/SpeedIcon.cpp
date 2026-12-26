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

#include "nzbget.h"

#include "SpeedIcon.h"

#include <algorithm>
#include <iterator>
#include <utility>

namespace SpeedIcon
{
namespace
{
constexpr uint32_t BACKGROUND = 0xFF000000;
constexpr uint32_t TRANSPARENT_PIXEL = 0x00000000;
constexpr uint32_t FRAME = 0xFF5A5A5A;
constexpr uint32_t TRACK = 0xFF3A3A3A; // empty part of the small bar

// the colors of the standard icons
constexpr uint32_t ARROW_IDLE = 0xFFE0E0E0;
constexpr uint32_t ARROW_WORKING = 0xFF30E030;
constexpr uint32_t ARROW_PAUSED = 0xFFF0920F;

constexpr uint32_t BLUE = 0xFF4AA8FF;
constexpr uint32_t GREEN = 0xFF3DDC64;
constexpr uint32_t ORANGE = 0xFFFF9A1F;
constexpr uint32_t WHITE = 0xFFFFFFFF;
constexpr uint32_t RED = 0xFFF04438;
constexpr uint32_t YELLOW = 0xFFFFD829;

class Canvas
{
public:
	Canvas(int size, uint32_t background) : m_size(size), m_pixels(static_cast<size_t>(size) * size, background) {}

	void Fill(int left, int top, int width, int height, uint32_t color)
	{
		for (int y = std::max(top, 0); y < std::min(top + height, m_size); ++y)
		{
			for (int x = std::max(left, 0); x < std::min(left + width, m_size); ++x)
			{
				m_pixels[static_cast<size_t>(y) * m_size + x] = color;
			}
		}
	}

	void Frame(uint32_t color)
	{
		Fill(0, 0, m_size, 1, color);
		Fill(0, m_size - 1, m_size, 1, color);
		Fill(0, 0, 1, m_size, color);
		Fill(m_size - 1, 0, 1, m_size, color);
	}

	Pixels Take() { return std::move(m_pixels); }

private:
	int m_size;
	Pixels m_pixels;
};

uint32_t Mix(uint32_t from, uint32_t to, double part)
{
	uint32_t result = 0xFF000000;
	for (int shift = 0; shift < 24; shift += 8)
	{
		const double a = (from >> shift) & 0xFF;
		const double b = (to >> shift) & 0xFF;
		result |= static_cast<uint32_t>(a + (b - a) * part + 0.5) << shift;
	}
	return result;
}

double Part(int64_t speed, int64_t fullSpeed)
{
	return fullSpeed <= 0 ? 0.0 : std::clamp(static_cast<double>(speed) / static_cast<double>(fullSpeed), 0.0, 1.0);
}

// Height or width of a speed; also a slow download is visible.
int Length(int64_t speed, int64_t fullSpeed, int space)
{
	const int length = static_cast<int>(Part(speed, fullSpeed) * space + 0.5);
	return speed > 0 ? std::max(length, 1) : 0;
}

// Digits out of seven bars like on a calculator: made of whole pixels, so they stay sharp in each size.
void DrawDigit(Canvas& canvas, char digit, int left, int top, int width, int height, int line, uint32_t color)
{
	//   0
	// 5   1
	//   6
	// 4   2
	//   3
	static constexpr uint8_t BARS[] = { 0x3F, 0x06, 0x5B, 0x4F, 0x66, 0x6D, 0x7D, 0x07, 0x7F, 0x6F };
	const uint8_t bars = BARS[digit - '0'];
	const int middle = top + (height - line) / 2;
	const int right = left + width - line;
	const int upper = middle - top + line;
	const int lower = top + height - middle;

	if (bars & 0x01) canvas.Fill(left, top, width, line, color);
	if (bars & 0x02) canvas.Fill(right, top, line, upper, color);
	if (bars & 0x04) canvas.Fill(right, middle, line, lower, color);
	if (bars & 0x08) canvas.Fill(left, top + height - line, width, line, color);
	if (bars & 0x10) canvas.Fill(left, middle, line, lower, color);
	if (bars & 0x20) canvas.Fill(left, top, line, upper, color);
	if (bars & 0x40) canvas.Fill(left, middle, width, line, color);
}

// Size of the digits on an icon
struct DigitSize
{
	int top;
	int height;
	int line; // thickness
	int gap; // between two digits
	int maxWidth;
};

// Digits as large as possible
DigitSize LargeDigits(int size, size_t digits)
{
	const int height = size * 13 / 16;
	return { (size - height) / 2, height, std::max(size / (digits > 2 ? 12 : 8), 1), std::max(size / 12, 1), size * 7 / 16 };
}

// Digits in the upper half, so that a graph can still be seen
DigitSize SmallDigits(int size)
{
	const int line = std::max(size / 14, 1);
	return { line + 1, size * 7 / 16, line, line, size / 4 };
}

size_t CountDigits(const std::string& text)
{
	return text.size() - std::count(text.begin(), text.end(), '.');
}

void DrawNumber(Canvas& canvas, int size, const std::string& text, const DigitSize& digit, uint32_t color, int moveX = 0, int moveY = 0)
{
	// the point is as wide as a line and "1" as two, the other digits share the rest
	const int line = digit.line;
	const int points = static_cast<int>(std::count(text.begin(), text.end(), '.'));
	const int ones = static_cast<int>(std::count(text.begin(), text.end(), '1'));
	const int wide = static_cast<int>(CountDigits(text)) - ones;
	const int fixed = (points + ones * 2) * line + (static_cast<int>(text.size()) - 1) * digit.gap;
	const int width = wide == 0 ? 0 : std::min((size - fixed) / wide, digit.maxWidth);

	const int top = digit.top + moveY;
	int left = (size - fixed - width * wide) / 2 + moveX;
	for (const char ch : text)
	{
		if (ch == '.')
		{
			canvas.Fill(left, top + digit.height - line, line, line, color);
			left += line + digit.gap;
		}
		else
		{
			const int digitWidth = ch == '1' ? line * 2 : width;
			DrawDigit(canvas, ch, left, top, digitWidth, digit.height, line, color);
			if (ch == '1')
			{
				canvas.Fill(left, top + line, line, line, color); // otherwise "11" looks like two lines
			}
			left += digitWidth + digit.gap;
		}
	}
}

void DrawGraph(Canvas& canvas, const Settings& settings, int size, const std::vector<int64_t>& speeds, int64_t fullSpeed)
{
	const int inner = size - 2;
	canvas.Frame(FRAME);
	for (int column = 0; column < inner && column < static_cast<int>(speeds.size()); ++column)
	{
		const int64_t speed = speeds[speeds.size() - 1 - column];
		const int height = Length(speed, fullSpeed, inner);
		canvas.Fill(size - 2 - column, size - 1 - height, 1, height, PickColor(settings.color, speed, fullSpeed));
	}
}

// The arrow of the standard icons, "width" wide and as high as the icon. The lowest "filled" lines get "fillColor".
void DrawArrow(Canvas& canvas, int size, int width, uint32_t color, int filled, uint32_t fillColor)
{
	const int line = std::max(size / 16, 1);
	const int shoulder = size / 2; // here the shaft ends and the head begins
	const int shaftLeft = width * 9 / 32;

	// distance of the shape from the left and right side in each line of pixels
	const auto side = [&](int y)
	{
		return y < shoulder ? shaftLeft : (y - shoulder) * (width / 2) / std::max(size - shoulder, 1);
	};
	const auto inside = [&](int x, int y)
	{
		return y >= 0 && y < size && x >= side(y) && x < width - side(y);
	};

	for (int y = 0; y < size; ++y)
	{
		for (int x = 0; x < width; ++x)
		{
			if (inside(x, y))
			{
				const bool border = !inside(x - line, y) || !inside(x + line, y) || !inside(x, y - line) || !inside(x, y + line);
				canvas.Fill(x, y, 1, 1, border ? color : y >= size - filled ? fillColor : BACKGROUND);
			}
		}
	}
}

uint32_t ArrowColor(State state)
{
	switch (state)
	{
		case State::Working:
			return ARROW_WORKING;
		case State::Paused:
			return ARROW_PAUSED;
		case State::Idle:
			break;
	}
	return ARROW_IDLE;
}
}

std::string FormatNumber(int64_t speed)
{
	const double megabytes = static_cast<double>(std::max<int64_t>(speed, 0)) / 1024 / 1024;
	const int tenths = static_cast<int>(std::min(megabytes, 1000.0) * 10 + 0.5);
	if (tenths == 0)
	{
		return "0";
	}
	if (tenths < 100)
	{
		return std::to_string(tenths / 10) + "." + std::to_string(tenths % 10);
	}
	return std::to_string(std::min(static_cast<int>(megabytes + 0.5), 999));
}

uint32_t PickColor(Color color, int64_t speed, int64_t fullSpeed)
{
	switch (color)
	{
		case Color::Green:
			return GREEN;
		case Color::Orange:
			return ORANGE;
		case Color::Blue:
			return BLUE;
		case Color::White:
			return WHITE;
		case Color::BySpeed:
			break;
	}
	if (speed <= 0)
	{
		return ARROW_IDLE;
	}
	// Mixed directly, orange and green would be a dull olive in the middle.
	static constexpr uint32_t SCALE[] = {RED, ORANGE, YELLOW, GREEN};
	const double position = Part(speed, fullSpeed) * (std::size(SCALE) - 1);
	const size_t step = std::min(static_cast<size_t>(position), std::size(SCALE) - 2);
	return Mix(SCALE[step], SCALE[step + 1], position - static_cast<double>(step));
}

Pixels Draw(const Settings& settings, int size, const std::vector<int64_t>& speeds, int64_t fullSpeed, State state)
{
	const bool arrow = settings.style == Style::ArrowWithBar || settings.style == Style::ArrowFilling;
	Canvas canvas(size, arrow ? TRANSPARENT_PIXEL : BACKGROUND);
	const int64_t current = speeds.empty() ? 0 : speeds.back();
	const uint32_t color = PickColor(settings.color, current, fullSpeed);

	switch (settings.style)
	{
		case Style::Graph:
			DrawGraph(canvas, settings, size, speeds, fullSpeed);
			break;

		case Style::GraphWithNumber:
		{
			// a white number with a black edge, so it can be read on each color
			const std::string text = FormatNumber(current);
			const DigitSize digits = SmallDigits(size);
			DrawGraph(canvas, settings, size, speeds, fullSpeed);
			for (int x = -1; x <= 1; ++x)
			{
				for (int y = -1; y <= 1; ++y)
				{
					DrawNumber(canvas, size, text, digits, BACKGROUND, x, y);
				}
			}
			DrawNumber(canvas, size, text, digits, WHITE);
			break;
		}

		case Style::Bar:
		{
			const int inner = size - 2;
			const int height = Length(current, fullSpeed, inner);
			canvas.Frame(FRAME);
			canvas.Fill(1, size - 1 - height, inner, height, color);
			break;
		}

		case Style::Number:
		{
			const std::string text = FormatNumber(current);
			DrawNumber(canvas, size, text, LargeDigits(size, CountDigits(text)), color);
			break;
		}

		case Style::ArrowWithBar:
		{
			const int barWidth = std::max(size / 5, 3);
			const int gap = std::max(size / 16, 1);
			const int height = Length(current, fullSpeed, size);
			DrawArrow(canvas, size, size - barWidth - gap, ArrowColor(state), 0, 0);
			canvas.Fill(size - barWidth, 0, barWidth, size, TRACK);
			canvas.Fill(size - barWidth, size - height, barWidth, height, color);
			break;
		}

		case Style::ArrowFilling:
		{
			// the tip is only border, the first lines inside begin above it
			const int tip = size / 8;
			const int filled = current > 0 ? tip + Length(current, fullSpeed, size - tip) : 0;
			DrawArrow(canvas, size, size, ArrowColor(state), filled, color);
			break;
		}
	}
	return canvas.Take();
}
}
