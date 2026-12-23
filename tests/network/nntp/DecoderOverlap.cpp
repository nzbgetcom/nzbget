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
 *  along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

#include "nzbget.h"

#include <boost/test/unit_test.hpp>

#include <cstring>
#include <random>
#include <string>

#include "DecoderTestHelpers.h"
#include "LineReader.h"
#include "RawDecoder.h"
#include "ReadBuffer.h"
#include "UuDecoder.h"
#include "UuFixtures.h"
#include "YencDecoder.h"
#include "YencFixtures.h"

using namespace network::nntp;

namespace
{

constexpr size_t ARTICLE_BYTES = 1200;

std::string RandomPayload()
{
	std::mt19937 rng(20261215);
	std::string data(ARTICLE_BYTES, '\0');
	for (char& c : data)
	{
		c = static_cast<char>(rng() & 0xff); // every byte value, so yEnc escapes occur at every position class
	}
	return data;
}

// Raw body: random lines with no CR or LF, dot-stuffed as the wire carries them and ended by the terminator.
// Returns the text the decoder must output.
std::string RawBody(std::string& wire)
{
	std::mt19937 rng(20261215);
	std::string text;
	for (size_t line = 0; line < 60; line++)
	{
		std::string content(rng() % 40, '\0');
		for (char& c : content)
		{
			c = static_cast<char>(rng() & 0xff);
			if (c == '\r' || c == '\n')
			{
				c = '=';
			}
		}
		text += content + "\r\n";
		wire += (content.starts_with('.') ? "." : "") + content + "\r\n";
	}
	wire += ".\r\n";
	return text;
}

/// Mirrors ArticleFetcher's loop over a real ReadBuffer: decode from Pending() into DecodeDest(), consume,
/// stage, write out, release. The input sits behind `lag` consumed filler bytes, so dest starts before src.
template <DecoderImpl T>
nntp_test::Run DecodeThroughBuffer(T& decoder, const std::string& article, size_t lag, size_t piece)
{
	nntp_test::Run run;
	ReadBuffer buffer;
	size_t fed = 0;
	{
		const std::span<char> space = buffer.Prepare();
		std::fill_n(space.data(), lag, '#');
		const size_t take = std::min({piece, space.size() - lag, article.size()});
		std::memcpy(space.data() + lag, article.data(), take);
		buffer.Commit(lag + take);
		buffer.Consume(lag);
		fed = take;
	}

	for (size_t iterations = 0; iterations < 4 * article.size() + 64; iterations++)
	{
		if (fed < article.size())
		{
			const std::span<char> space = buffer.Prepare();
			const size_t take = std::min({piece, space.size(), article.size() - fed});
			std::memcpy(space.data(), article.data() + fed, take);
			buffer.Commit(take);
			fed += take;
		}

		const std::span<char> pending = buffer.Pending();
		const size_t pendingOrigin = fed - pending.size(); // article offset of pending[0]
		const DecodeStep step = decoder.Decode(pending, buffer.DecodeDest());
		// Decoder writes may only land behind the input it consumed; the unconsumed tail must be untouched.
		BOOST_REQUIRE(step.consumed <= pending.size());
		BOOST_REQUIRE(std::memcmp(pending.data() + step.consumed, article.data() + pendingOrigin + step.consumed,
			pending.size() - step.consumed) == 0);

		buffer.Consume(step.consumed);
		const std::span<char> staged = buffer.Stage(step.produced);
		run.out.append(staged.data(), staged.size());
		buffer.ReleaseStaged();

		if (step.complete)
		{
			run.complete = true;
			break;
		}
		if (step.consumed == 0 && step.produced == 0 && fed == article.size())
		{
			break;
		}
	}

	return run;
}

template <typename Make>
void CheckMatchesSeparateDest(Make make, const std::string& article, const std::string& payload)
{
	auto sampleDecoder = make();
	const nntp_test::Run sample = nntp_test::Decode(sampleDecoder, article, 4096);
	BOOST_REQUIRE(sample.out == payload);
	BOOST_REQUIRE(sample.complete);

	for (const size_t piece : {size_t{1}, size_t{7}, size_t{64}, size_t{512}})
	{
		for (const size_t lag : {size_t{0}, size_t{1}, size_t{2}, size_t{7}, size_t{15}, size_t{31}, size_t{63}, size_t{127}, size_t{255}})
		{
			auto reference = make();
			const nntp_test::Run expected = nntp_test::Decode(reference, article, piece);

			auto decoder = make();
			const nntp_test::Run actual = DecodeThroughBuffer(decoder, article, lag, piece);

			BOOST_REQUIRE_MESSAGE(actual.out == expected.out, "output differs at piece " << piece << " lag " << lag);
			BOOST_REQUIRE_MESSAGE(actual.complete == expected.complete, "complete differs at piece " << piece << " lag " << lag);
			BOOST_REQUIRE_MESSAGE(decoder.Finish() == reference.Finish(), "finish differs at piece " << piece << " lag " << lag);
			BOOST_REQUIRE_MESSAGE(decoder.Meta().calculatedCrc == reference.Meta().calculatedCrc,
				"crc differs at piece " << piece << " lag " << lag);
		}
	}
}

} // namespace

BOOST_AUTO_TEST_SUITE(NetworkTest)

BOOST_AUTO_TEST_CASE(DecoderOverlap_Yenc_MatchesSeparateDest)
{
	const std::string payload = RandomPayload();
	CheckMatchesSeparateDest([] { return YencDecoder(true); }, yenc_fixtures::MakeArticle(payload),
		payload);
}

// Mirrors ArticleFetcher's staged decode with several responses buffered and staged bytes kept until the body ends.
BOOST_AUTO_TEST_CASE(DecoderOverlap_Yenc_MatchesStagedPipelinedResponses)
{
	constexpr size_t SIZE = 4096;
	std::mt19937 rng(20261221);
	std::string payload(SIZE, '\0');
	for (char& c : payload)
	{
		c = static_cast<char>(rng() & 0xff);
	}
	const std::string body = yenc_fixtures::MakeArticle(payload, 1, 0, true);
	std::string wire;
	for (int i = 0; i < 4; i++)
	{
		wire += "222 0 <test" + std::to_string(i) + "@x>\r\n" + body;
	}

	for (const size_t piece : {size_t{1}, size_t{17}, size_t{64}, size_t{1023}, wire.size()})
	{
		ReadBuffer buffer;
		size_t fed = 0;
		auto feed = [&]
		{
			const std::span<char> space = buffer.Prepare();
			const size_t take = std::min({piece, space.size(), wire.size() - fed});
			if (take > 0)
			{
				std::memcpy(space.data(), wire.data() + fed, take);
				buffer.Commit(take);
				fed += take;
			}
		};
		auto takeLine = [&]() -> std::optional<std::string>
		{
			for (;;)
			{
				const Line line = TakeLine(buffer, 510);
				if (line.status == LineStatus::Complete)
				{
					return std::string(line.text);
				}
				if (line.status == LineStatus::TooLong || fed == wire.size())
				{
					return std::nullopt;
				}
				feed();
			}
		};

		for (int i = 0; i < 4; i++)
		{
			const auto status = takeLine();
			BOOST_REQUIRE(status);
			BOOST_CHECK(status->starts_with("222 0 <test"));
			YencDecoder decoder(true);
			std::string decoded;
			bool complete = false;
			for (;;)
			{
				const std::span<const char> pending = buffer.Pending();
				if (pending.empty())
				{
					if (fed == wire.size())
					{
						break;
					}
					feed();
					continue;
				}
				const DecodeStep step = decoder.Decode(pending, buffer.DecodeDest());
				buffer.Consume(step.consumed);
				const std::span<char> staged = buffer.Stage(step.produced);
				decoded.append(staged.data(), staged.size());
				BOOST_REQUIRE_LE(decoded.size(), SIZE);
				if (step.complete)
				{
					complete = true;
					buffer.ReleaseStaged();
					break;
				}
				if (step.consumed == 0 && step.produced == 0)
				{
					if (fed == wire.size())
					{
						break;
					}
					feed();
				}
			}
			BOOST_TEST_CONTEXT("piece=" << piece << " response=" << i)
			{
				BOOST_CHECK(complete);
				BOOST_CHECK_EQUAL(decoded.size(), SIZE);
				BOOST_CHECK(decoded == payload);
				BOOST_CHECK(decoder.Finish() == DecodeStatus::Finished);
			}
		}
	}
}

BOOST_AUTO_TEST_CASE(DecoderOverlap_Uu_MatchesSeparateDest)
{
	const std::string payload = RandomPayload();
	CheckMatchesSeparateDest([] { return UuDecoder(); }, uu_fixtures::EncodeUuArticle("test.bin", payload),
		payload);
}

BOOST_AUTO_TEST_CASE(DecoderOverlap_Raw_MatchesSeparateDest)
{
	std::string wire;
	const std::string text = RawBody(wire);
	CheckMatchesSeparateDest([] { return RawDecoder(); }, wire, text);
}

BOOST_AUTO_TEST_SUITE_END()
