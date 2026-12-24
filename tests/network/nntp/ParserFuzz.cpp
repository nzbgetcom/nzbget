/*
 *  This file is part of nzbget. See <https://nzbget.com>.
 *
 *  Copyright (C) 2026 Denis <denis@nzbget.com>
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
 *  along with this program. If not, see <https://www.gnu.org/licenses/>.
 */

#include "nzbget.h"

#include <boost/test/unit_test.hpp>

#include <random>
#include <string>
#include <vector>

#include "ArticleDecoder.h"
#include "Reply.h"
#include "StatusLine.h"

BOOST_AUTO_TEST_SUITE(NetworkTest)

using namespace network::nntp;

namespace
{

/** Biased toward the bytes the parsers care about, so terminators and status codes show up often. */
std::string RandomText(std::mt19937& rng, size_t maxLength)
{
	static constexpr std::string_view ALPHABET = "\r\n. 0123456789<>@abcXYZ-";
	std::uniform_int_distribution<size_t> length(0, maxLength);
	std::uniform_int_distribution<size_t> pick(0, ALPHABET.size() - 1);
	std::string text(length(rng), '\0');
	for (char& c : text)
	{
		c = ALPHABET[pick(rng)];
	}
	return text;
}

} // namespace

BOOST_AUTO_TEST_CASE(ParserFuzz_StatusLineNeverOverreads)
{
	std::mt19937 rng(20261124);
	for (int i = 0; i < 5000; ++i)
	{
		const std::string line = RandomText(rng, 64);
		auto status = ParseStatusLine(line);
		if (status)
		{
			BOOST_REQUIRE(status->code >= 0 && status->code <= 999);
			BOOST_REQUIRE(status->text.size() <= line.size());
		}
	}
}

BOOST_AUTO_TEST_CASE(ParserFuzz_RawDecoderNeverOverreads)
{
	std::mt19937 rng(20261125);
	for (int i = 0; i < 5000; ++i)
	{
		std::vector<char> buffer;
		const std::string data = RandomText(rng, 48);
		buffer.assign(data.begin(), data.end());

		ArticleDecoder decoder;
		decoder.Create(ArticleFormat::Raw, false);
		size_t begin = 0;
		while (begin < buffer.size())
		{
			const std::span<char> rest{buffer.data() + begin, buffer.size() - begin};
			const DecodeStep step = decoder.Decode(rest, rest);
			BOOST_REQUIRE(step.consumed <= rest.size());
			begin += step.consumed;
			if (step.complete || (step.consumed == 0 && step.produced == 0))
			{
				break;
			}
		}
	}
}

BOOST_AUTO_TEST_CASE(ParserFuzz_EchoAndCodeMappingNeverCrash)
{
	std::mt19937 rng(20261126);
	std::uniform_int_distribution<int> code(-5, 1000);
	for (int i = 0; i < 5000; ++i)
	{
		const std::string text = RandomText(rng, 48);
		const std::string expected = RandomText(rng, 24);
		(void)MatchesEchoedMessageId(text, expected);
		(void)ToNntpError(code(rng));
	}
}

BOOST_AUTO_TEST_SUITE_END()
