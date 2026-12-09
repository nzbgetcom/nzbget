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

#include <chrono>
#include <thread>

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/cancel_after.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/experimental/concurrent_channel.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/test/unit_test.hpp>

#include "Types.h"

// Pins the Boost experimental channel behaviour that the write queue relies on. If a Boost upgrade changes
// any of these, this suite fails first. Every receive has a timeout, so a lost message fails a case instead
// of hanging the run.

namespace asio = boost::asio;
namespace experimental = boost::asio::experimental;
using Channel = experimental::concurrent_channel<void(async::ErrorCode, int)>;

namespace
{

constexpr auto RECEIVE_TIMEOUT = std::chrono::seconds(5);

}

BOOST_AUTO_TEST_SUITE(ConcurrentChannelSuite)

BOOST_AUTO_TEST_CASE(ConcurrentChannel_CloseKeepsBufferedMessagesReceivable)
{
	asio::io_context ctx;
	Channel channel(ctx.get_executor(), 4);
	BOOST_REQUIRE(channel.try_send(async::ErrorCode{}, 1));
	BOOST_REQUIRE(channel.try_send(async::ErrorCode{}, 2));
	channel.close();

	async::ErrorCode firstError;
	async::ErrorCode secondError;
	async::ErrorCode thirdError;
	int first = 0;
	int second = 0;
	asio::co_spawn(
		ctx,
		[&]() -> async::Awaitable<void>
		{
			std::tie(firstError, first) = co_await channel.async_receive(asio::as_tuple(asio::use_awaitable));
			std::tie(secondError, second) = co_await channel.async_receive(asio::as_tuple(asio::use_awaitable));
			std::tie(thirdError, std::ignore) = co_await channel.async_receive(asio::as_tuple(asio::use_awaitable));
		},
		asio::detached);
	ctx.run();

	BOOST_CHECK(!firstError);
	BOOST_CHECK_EQUAL(first, 1);
	BOOST_CHECK(!secondError);
	BOOST_CHECK_EQUAL(second, 2);
	BOOST_CHECK(thirdError == experimental::error::channel_closed);
}

// The channel is bound to the receiver's executor: with the producer's executor the receiver never resumed,
// because the producer's io_context stopped once its sends completed.
BOOST_AUTO_TEST_CASE(ConcurrentChannel_DeliversAcrossContextsAndCompletesSendOnSenderThread)
{
	asio::io_context producer;
	asio::io_context consumer;
	Channel channel(consumer.get_executor(), 8);

	std::thread::id receiverThread;
	std::thread::id senderThread;
	async::ErrorCode receiveError;
	int sum = 0;
	asio::co_spawn(
		consumer,
		[&]() -> async::Awaitable<void>
		{
			for (int i = 0; i < 3 && !receiveError; ++i)
			{
				int value = 0;
				std::tie(receiveError, value) = co_await channel.async_receive(
					asio::as_tuple(asio::cancel_after(RECEIVE_TIMEOUT, asio::use_awaitable)));
				sum += value;
			}
			receiverThread = std::this_thread::get_id();
		},
		asio::detached);

	std::thread worker([&] { consumer.run(); });
	asio::co_spawn(
		producer,
		[&]() -> async::Awaitable<void>
		{
			for (int i = 1; i <= 3; ++i)
			{
				co_await channel.async_send(async::ErrorCode{}, i, asio::use_awaitable);
			}
			senderThread = std::this_thread::get_id();
		},
		asio::detached);
	producer.run();
	worker.join();

	BOOST_CHECK(!receiveError);
	BOOST_CHECK_EQUAL(sum, 6);
	BOOST_CHECK(receiverThread != senderThread);
	BOOST_CHECK(senderThread == std::this_thread::get_id());
}

BOOST_AUTO_TEST_SUITE_END()
