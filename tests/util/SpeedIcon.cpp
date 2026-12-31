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

#include <boost/test/unit_test.hpp>

#include <algorithm>
#include <map>
#include <set>

#include "SpeedIcon.h"

BOOST_AUTO_TEST_SUITE(UtilTest)
BOOST_AUTO_TEST_SUITE(SpeedIconSuite)

namespace
{
constexpr int64_t MB = 1024 * 1024;
constexpr uint32_t BLACK = 0xFF000000;

uint32_t At(const SpeedIcon::Pixels& pixels, int size, int x, int y)
{
	return pixels.at(static_cast<size_t>(y) * size + x);
}
}

BOOST_AUTO_TEST_CASE(NumbersHaveAtMostThreeDigits)
{
	using SpeedIcon::FormatNumber;
	BOOST_CHECK_EQUAL(FormatNumber(0), "0");
	BOOST_CHECK_EQUAL(FormatNumber(-5), "0");
	BOOST_CHECK_EQUAL(FormatNumber(20 * 1024), "0");
	BOOST_CHECK_EQUAL(FormatNumber(450 * 1024), "0.4");
	BOOST_CHECK_EQUAL(FormatNumber(7 * MB + MB / 2), "7.5");
	BOOST_CHECK_EQUAL(FormatNumber(10 * MB - 1), "10"); // not "10.0"
	BOOST_CHECK_EQUAL(FormatNumber(36 * MB + 1), "36");
	BOOST_CHECK_EQUAL(FormatNumber(112 * MB), "112");
	BOOST_CHECK_EQUAL(FormatNumber(5000 * MB), "999");
}

BOOST_AUTO_TEST_CASE(ColorFollowsTheSpeed)
{
	using SpeedIcon::Color;
	const uint32_t orange = SpeedIcon::PickColor(Color::Orange, 0, 100);
	const uint32_t green = SpeedIcon::PickColor(Color::Green, 0, 100);
	const uint32_t none = SpeedIcon::PickColor(Color::BySpeed, 0, 100);
	const uint32_t slow = SpeedIcon::PickColor(Color::BySpeed, 1, 1000000);
	BOOST_CHECK(slow != none && slow != orange && slow != green);
	BOOST_CHECK_EQUAL(SpeedIcon::PickColor(Color::BySpeed, 100, 300), orange);
	const uint32_t yellow = SpeedIcon::PickColor(Color::BySpeed, 200, 300);
	BOOST_CHECK(yellow != orange && yellow != green);
	BOOST_CHECK_EQUAL(SpeedIcon::PickColor(Color::BySpeed, 100, 100), green);
	BOOST_CHECK_EQUAL(SpeedIcon::PickColor(Color::BySpeed, 500, 100), green); // faster than the limit
	BOOST_CHECK_EQUAL(SpeedIcon::PickColor(Color::BySpeed, 50, 0), slow); // nothing known yet
}

BOOST_AUTO_TEST_CASE(GraphAndBarShowTheHeight)
{
	const int size = 16;
	const uint32_t white = SpeedIcon::PickColor(SpeedIcon::Color::White, 0, 1);

	const auto bar = SpeedIcon::Draw({ SpeedIcon::Style::Bar, SpeedIcon::Color::White }, size, { 50 }, 100, SpeedIcon::State::Idle);
	BOOST_CHECK_EQUAL(std::count(bar.begin(), bar.end(), white), 14 * 7);
	BOOST_CHECK_EQUAL(At(bar, size, 5, 14), white);
	BOOST_CHECK_EQUAL(At(bar, size, 5, 1), BLACK);

	const auto graph = SpeedIcon::Draw({ SpeedIcon::Style::Graph, SpeedIcon::Color::White }, size, { 100, 0, 1 }, 100, SpeedIcon::State::Idle);
	BOOST_CHECK_EQUAL(At(graph, size, 14, 14), white); // the newest is on the right, also a slow one is visible
	BOOST_CHECK_EQUAL(At(graph, size, 14, 13), BLACK);
	BOOST_CHECK_EQUAL(At(graph, size, 13, 14), BLACK);
	BOOST_CHECK_EQUAL(At(graph, size, 12, 1), white);
	BOOST_CHECK_EQUAL(At(graph, size, 11, 14), BLACK);
}

BOOST_AUTO_TEST_CASE(EverySizeAndSpeedStaysInside)
{
	using namespace SpeedIcon;
	const std::vector<int64_t> many(200, 80 * MB);
	for (int size = 16; size <= 64; ++size)
	{
		for (const Style style : { Style::Graph, Style::GraphWithNumber, Style::Bar, Style::Number,
			Style::ArrowWithBar, Style::ArrowFilling })
		{
			BOOST_CHECK_EQUAL(Draw({ style, Color::BySpeed }, size, many, 100 * MB, State::Working).size(), static_cast<size_t>(size * size));
			BOOST_CHECK_EQUAL(Draw({ style, Color::BySpeed }, size, {}, 0, State::Paused).size(), static_cast<size_t>(size * size));
		}
	}
}

BOOST_AUTO_TEST_CASE(ArrowShowsStateAndSpeed)
{
	using namespace SpeedIcon;
	const uint32_t white = PickColor(Color::White, 0, 1);
	for (const int size : { 16, 20, 24, 32 })
	{
		for (const Style style : { Style::ArrowWithBar, Style::ArrowFilling })
		{
			const Settings settings{ style, Color::White };
			std::ptrdiff_t previous = -1;
			for (const int64_t speed : { 0, 1, 50, 100 })
			{
				const auto pixels = Draw(settings, size, { speed }, 100, State::Working);
				const auto filled = std::count(pixels.begin(), pixels.end(), white);
				BOOST_CHECK_GT(filled, previous); // also a slow download is visible
				previous = filled;
			}

			const auto idle = Draw(settings, size, { 0 }, 100, State::Idle);
			BOOST_CHECK(idle != Draw(settings, size, { 0 }, 100, State::Working));
			BOOST_CHECK(idle != Draw(settings, size, { 0 }, 100, State::Paused));
			BOOST_CHECK_EQUAL(At(idle, size, 0, 0), 0); // transparent next to the arrow
		}
	}
}

BOOST_AUTO_TEST_CASE(EachNumberLooksDifferent)
{
	using namespace SpeedIcon;
	for (const Style style : { Style::Number, Style::GraphWithNumber })
	{
		for (const int size : { 16, 20, 24, 32 })
		{
			std::map<std::string, Pixels> numbers;
			for (int64_t tenths = 0; tenths <= 10000; ++tenths)
			{
				const int64_t speed = tenths * MB / 10;
				numbers[FormatNumber(speed)] = Draw({ style, Color::White }, size, { speed }, 0, State::Idle);
			}
			std::set<Pixels> pictures;
			for (const auto& [text, pixels] : numbers)
			{
				pictures.insert(pixels);
			}
			BOOST_CHECK_EQUAL(numbers.size(), 100 + 990);
			BOOST_CHECK_EQUAL(pictures.size(), numbers.size());
		}
	}
}

BOOST_AUTO_TEST_SUITE_END()
BOOST_AUTO_TEST_SUITE_END()
