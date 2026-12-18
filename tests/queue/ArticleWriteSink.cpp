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

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/use_future.hpp>

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <limits>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "ArticleOutput.h"
#include "ArticleWriteSink.h"
#include "ArticleWriter.h"
#include "DiskComponent.h"
#include "DownloadInfo.h"
#include "NntpComponent.h"

BOOST_AUTO_TEST_SUITE(ArticleWriteSinkSuite)

using namespace network;
using namespace network::nntp;
using namespace disk;

namespace
{

template <typename Awaitable> auto RunBlocking(asio::io_context& ctx, Awaitable&& awaitable)
{
	ctx.restart();
	auto future = asio::co_spawn(ctx, std::forward<Awaitable>(awaitable), asio::use_future);
	std::thread stopper{[&ctx, &future]
						{
							future.wait();
							ctx.stop();
						}};
	ctx.run();
	stopper.join();
	return future.get();
}

// Feeds the article the way the fetcher does: Begin, Write in chunks, End.
Awaitable<Result<void>> Deliver(ArticleSink& sink, ArticleMeta meta, std::string data, size_t chunk)
{
	if (auto begun = co_await sink.Begin(meta, meta.offset); begun.has_error())
	{
		co_return begun.error();
	}
	for (size_t pos = 0; pos < data.size(); pos += chunk)
	{
		const auto part = std::span<const char>(data).subspan(pos, std::min(chunk, data.size() - pos));
		if (auto written = co_await sink.Write(part); written.has_error())
		{
			co_return written.error();
		}
	}
	co_return co_await sink.End(meta);
}

// End returns once its Finish is queued; the lane runs the Finish later. Tests read the output only after the
// settlement.
std::future<bool> ListenForSettlement(ArticleSink& sink)
{
	auto settled = std::make_shared<std::promise<bool>>();
	sink.OnSettled([settled](bool ok) { settled->set_value(ok); });
	return settled->get_future();
}

ArticleMeta YencMeta(int64_t size)
{
	ArticleMeta meta;
	meta.format = ArticleFormat::Yenc;
	meta.name = "file.bin";
	meta.size = size;
	meta.fileSize = size;
	return meta;
}

std::string Pattern(size_t size)
{
	std::string data(size, '\0');
	for (size_t i = 0; i < size; ++i)
	{
		data[i] = static_cast<char>('a' + i % 26);
	}
	return data;
}

class FakeOutput final : public ArticleOutput
{
public:
	StartResult Start(const ArticleMeta& meta, int64_t expectedLength) override
	{
		m_meta = meta;
		m_expected = expectedLength;
		++m_starts;
		if (m_duplicate) return StartResult::Duplicate;
		return m_failStart ? StartResult::Failed : StartResult::Started;
	}
	bool Write(std::span<const char> data) override
	{
		if (m_gate.valid())
		{
			m_gate.wait();
		}
		m_writeSizes.push_back(data.size());
		m_data.append(data.data(), data.size());
		return !m_failWrite;
	}
	bool Finish(bool success, uint32_t crc) override
	{
		m_finished = success;
		m_crc = crc;
		++m_finishes;
		return success && !m_failFinish;
	}

	ArticleMeta m_meta;
	int64_t m_expected{0};
	std::string m_data;
	std::vector<size_t> m_writeSizes; // one entry per output write, in order
	std::shared_future<void> m_gate; // when valid, Write waits for it: holds a lane op while the test queues more
	bool m_failStart{false};
	bool m_failWrite{false};
	bool m_failFinish{false};
	bool m_duplicate{false};
	int m_starts{0};
	int m_finishes{0};
	uint32_t m_crc{0};
	bool m_finished{false};
};

// Records the output calls in order; shared so the lane's last Finish writes to live storage even if an assertion
// aborts before disk.Stop().
class OrderedOutput final : public ArticleOutput
{
public:
	explicit OrderedOutput(std::shared_ptr<std::vector<std::string>> events) : m_events(std::move(events)) {}
	StartResult Start(const ArticleMeta&, int64_t) override
	{
		m_events->push_back("start");
		return StartResult::Started;
	}
	bool Write(std::span<const char> data) override
	{
		m_events->push_back("write:" + std::to_string(data.size()));
		return true;
	}
	bool Finish(bool success, uint32_t) override
	{
		m_events->push_back(success ? "finish:ok" : "finish:failed");
		return success;
	}

private:
	std::shared_ptr<std::vector<std::string>> m_events;
};

} // namespace

BOOST_AUTO_TEST_CASE(ArticleWriteSink_StreamsChunksInOrder)
{
	asio::io_context ctx;
	async::ExecutorPool pool(1);
	DiskComponent disk(pool, 4);
	auto output = std::make_shared<FakeOutput>();
	ArticleWriteSink sink(disk, output);
	const std::string data = Pattern(300);
	auto settled = ListenForSettlement(sink);
	const auto result = RunBlocking(ctx, Deliver(sink, YencMeta(300), data, 64));
	BOOST_REQUIRE(!result.has_error());
	settled.wait();
	BOOST_CHECK_EQUAL(output->m_starts, 1);
	BOOST_CHECK_EQUAL(output->m_finishes, 1);
	BOOST_CHECK(output->m_finished);
	BOOST_CHECK(output->m_data == data);
	BOOST_CHECK_EQUAL(output->m_expected, 300);
}

// The output could not make the article final: the settlement reports it unwritten, not as a success.
BOOST_AUTO_TEST_CASE(ArticleWriteSink_FailedFinishSettlesUnwritten)
{
	asio::io_context ctx;
	async::ExecutorPool pool(1);
	DiskComponent disk(pool, 4);
	auto output = std::make_shared<FakeOutput>();
	output->m_failFinish = true;
	ArticleWriteSink sink(disk, output);
	const std::string data = Pattern(300);
	auto settled = ListenForSettlement(sink);
	const auto result = RunBlocking(ctx, Deliver(sink, YencMeta(300), data, 64));
	BOOST_REQUIRE(!result.has_error());
	BOOST_CHECK(!settled.get());
	BOOST_CHECK_EQUAL(output->m_finishes, 1);
}

// Lane ops run in order: once one fails, the op queued behind it is dropped, not written. Two 200 KiB writes make
// the first op flush when the second arrives; the tail is the second op, written by End.
BOOST_AUTO_TEST_CASE(ArticleWriteSink_OpQueuedBehindFailedWriteIsDropped)
{
	asio::io_context ctx;
	async::ExecutorPool pool(1);
	DiskComponent disk(pool, 4);
	auto output = std::make_shared<FakeOutput>();
	output->m_failWrite = true;
	// The first op waits on the gate, so the second is queued behind it before the first one fails.
	std::promise<void> release;
	output->m_gate = release.get_future().share();
	bool written = true;
	int settledCalls = 0;
	{
		ArticleWriteSink sink(disk, output);
		sink.OnSettled(
			[&](bool ok)
			{
				++settledCalls;
				written = ok;
			});
		const ArticleMeta meta = YencMeta(400 << 10);
		const std::string data = Pattern(400 << 10);
		const auto result = RunBlocking(ctx, Deliver(sink, meta, data, 200 << 10));
		BOOST_CHECK(!result.has_error());
		release.set_value();
	}
	disk.Stop();
	BOOST_CHECK(output->m_writeSizes == std::vector<size_t>({200u << 10}));
	BOOST_CHECK_EQUAL(settledCalls, 1);
	BOOST_CHECK(!written);
	BOOST_CHECK_EQUAL(output->m_finishes, 1);
}

// Small writes are coalesced into one output write: the caller's chunk size does not reach the output.
BOOST_AUTO_TEST_CASE(ArticleWriteSink_CoalescesSmallWritesIntoOneOutputWrite)
{
	asio::io_context ctx;
	async::ExecutorPool pool(1);
	DiskComponent disk(pool, 4);
	auto output = std::make_shared<FakeOutput>();
	ArticleWriteSink sink(disk, output);
	const std::string data = Pattern(300);
	auto settled = ListenForSettlement(sink);
	const auto result = RunBlocking(ctx, Deliver(sink, YencMeta(300), data, 64));
	BOOST_REQUIRE(!result.has_error());
	settled.wait();
	BOOST_CHECK(output->m_data == data);
	BOOST_CHECK(output->m_writeSizes == std::vector<size_t>({300}));
}

// A write that does not fit the buffer flushes what is buffered first; the output sees both pieces in order.
BOOST_AUTO_TEST_CASE(ArticleWriteSink_FlushesBufferWhenNextWriteDoesNotFit)
{
	asio::io_context ctx;
	async::ExecutorPool pool(1);
	DiskComponent disk(pool, 4);
	auto output = std::make_shared<FakeOutput>();
	ArticleWriteSink sink(disk, output);
	const ArticleMeta meta = YencMeta(300 << 10);
	const std::string data = Pattern(300 << 10);
	auto settled = ListenForSettlement(sink);
	const auto result = RunBlocking(ctx, Deliver(sink, meta, data, 150 << 10));
	BOOST_REQUIRE(!result.has_error());
	settled.wait();
	BOOST_CHECK(output->m_data == data);
	BOOST_CHECK(output->m_writeSizes == std::vector<size_t>({150u << 10, 150u << 10}));
}

BOOST_AUTO_TEST_CASE(ArticleWriteSink_PassesArticleCrcToOutput)
{
	asio::io_context ctx;
	async::ExecutorPool pool(1);
	DiskComponent disk(pool, 4);
	auto output = std::make_shared<FakeOutput>();
	ArticleWriteSink sink(disk, output);
	ArticleMeta meta = YencMeta(300);
	meta.calculatedCrc = 0xABCD1234;
	auto settled = ListenForSettlement(sink);
	const auto result = RunBlocking(ctx, Deliver(sink, meta, Pattern(300), 64));
	BOOST_REQUIRE(!result.has_error());
	settled.wait();
	BOOST_CHECK(output->m_finished);
	BOOST_CHECK_EQUAL(output->m_crc, 0xABCD1234u);
}

// Write returns before the lane has run the chunk, so End is the point that guarantees all chunks reached the output.
BOOST_AUTO_TEST_CASE(ArticleWriteSink_EndWaitsForEveryChunkToReachOutput)
{
	asio::io_context ctx;
	async::ExecutorPool pool(1);
	DiskComponent disk(pool, 4);
	auto output = std::make_shared<FakeOutput>();
	ArticleWriteSink sink(disk, output);
	const ArticleMeta meta = YencMeta(300);
	const std::string data = Pattern(300);
	auto settled = ListenForSettlement(sink);
	const auto result = RunBlocking(
		ctx,
		[&]() -> Awaitable<Result<void>>
		{
			if (auto begun = co_await sink.Begin(meta, 0); begun.has_error()) co_return begun.error();
			if (auto written = co_await sink.Write(std::span<const char>(data).first(100)); written.has_error())
				co_return written.error();
			if (auto written = co_await sink.Write(std::span<const char>(data).subspan(100)); written.has_error())
				co_return written.error();
			co_return co_await sink.End(meta);
		}());
	BOOST_REQUIRE(!result.has_error());
	settled.wait();
	BOOST_CHECK(output->m_data == data);
	BOOST_CHECK_EQUAL(output->m_finishes, 1);
}

BOOST_AUTO_TEST_CASE(ArticleWriteSink_UuShorterThanSegmentIsAccepted)
{
	asio::io_context ctx;
	async::ExecutorPool pool(1);
	DiskComponent disk(pool, 4);
	auto output = std::make_shared<FakeOutput>();
	ArticleWriteSink sink(disk, output, 100);
	ArticleMeta meta;
	meta.format = ArticleFormat::Ux;
	auto settled = ListenForSettlement(sink);
	const auto result = RunBlocking(ctx, Deliver(sink, meta, Pattern(80), 32));
	BOOST_REQUIRE(!result.has_error());
	settled.wait();
	BOOST_CHECK_EQUAL(output->m_data.size(), 80U);
}

BOOST_AUTO_TEST_CASE(ArticleWriteSink_UuLongerThanSegmentIsRejected)
{
	asio::io_context ctx;
	async::ExecutorPool pool(1);
	DiskComponent disk(pool, 4);
	auto output = std::make_shared<FakeOutput>();
	ArticleWriteSink sink(disk, output, 100);
	ArticleMeta meta;
	meta.format = ArticleFormat::Ux;
	const auto result = RunBlocking(ctx, Deliver(sink, meta, Pattern(120), 32));
	BOOST_REQUIRE(result.has_error());
	BOOST_CHECK(result.error() == Error::ProtocolViolation);
}

// Nothing reached the output: the article never starts it, so the short article is settled without an output call.
BOOST_AUTO_TEST_CASE(ArticleWriteSink_ShortYencFailsAtEndAndSettlesUnwritten)
{
	asio::io_context ctx;
	async::ExecutorPool pool(1);
	DiskComponent disk(pool, 4);
	auto output = std::make_shared<FakeOutput>();
	{
		ArticleWriteSink sink(disk, output);
		const auto result = RunBlocking(ctx, Deliver(sink, YencMeta(300), Pattern(200), 64));
		BOOST_REQUIRE(result.has_error());
		BOOST_CHECK(result.error() == Error::ProtocolViolation);
	}
	disk.Stop();
	BOOST_CHECK_EQUAL(output->m_starts, 0);
	BOOST_CHECK_EQUAL(output->m_finishes, 0);
}

BOOST_AUTO_TEST_CASE(ArticleWriteSink_BytesBeyondDeclaredSizeAreRejected)
{
	asio::io_context ctx;
	async::ExecutorPool pool(1);
	DiskComponent disk(pool, 4);
	auto output = std::make_shared<FakeOutput>();
	{
		ArticleWriteSink sink(disk, output);
		const auto result = RunBlocking(ctx, Deliver(sink, YencMeta(100), Pattern(120), 40));
		BOOST_REQUIRE(result.has_error());
		BOOST_CHECK(result.error() == Error::ProtocolViolation);
	}
	disk.Stop();
	BOOST_CHECK_EQUAL(output->m_starts, 0);
	BOOST_CHECK_EQUAL(output->m_finishes, 0);
}

// A started output is finished once when the sink is destroyed; the write is large enough to be a lane op of its own.
BOOST_AUTO_TEST_CASE(ArticleWriteSink_DestroyedWhileOpenFinishesFailedOnce)
{
	asio::io_context ctx;
	async::ExecutorPool pool(1);
	DiskComponent disk(pool, 4);
	auto output = std::make_shared<FakeOutput>();
	{
		ArticleWriteSink sink(disk, output);
		const ArticleMeta meta = YencMeta(400 << 10);
		const std::string data = Pattern(300 << 10);
		const auto result = RunBlocking(ctx,
										[&]() -> Awaitable<Result<void>>
										{
											if (auto begun = co_await sink.Begin(meta, 0); begun.has_error())
												co_return begun.error();
											co_return co_await sink.Write(data);
										}());
		BOOST_REQUIRE(!result.has_error());
	}
	disk.Stop();
	BOOST_CHECK_EQUAL(output->m_starts, 1);
	BOOST_CHECK_EQUAL(output->m_finishes, 1);
	BOOST_CHECK(!output->m_finished);
}

// Destroyed before any lane op: the output was never started, so nothing is queued or finished.
BOOST_AUTO_TEST_CASE(ArticleWriteSink_DestroyedBeforeAnyOpTouchesNoOutput)
{
	asio::io_context ctx;
	async::ExecutorPool pool(1);
	DiskComponent disk(pool, 4);
	auto output = std::make_shared<FakeOutput>();
	{
		ArticleWriteSink sink(disk, output);
		const std::string data = Pattern(100);
		const auto result = RunBlocking(ctx,
										[&]() -> Awaitable<Result<void>>
										{
											if (auto begun = co_await sink.Begin(YencMeta(300), 0); begun.has_error())
												co_return begun.error();
											co_return co_await sink.Write(data);
										}());
		BOOST_REQUIRE(!result.has_error());
	}
	disk.Stop();
	BOOST_CHECK_EQUAL(output->m_starts, 0);
	BOOST_CHECK_EQUAL(output->m_finishes, 0);
}

BOOST_AUTO_TEST_CASE(ArticleWriteSink_WriteFailureAbortsStartedArticle)
{
	asio::io_context ctx;
	async::ExecutorPool pool(1);
	DiskComponent disk(pool, 4);
	auto output = std::make_shared<FakeOutput>();
	output->m_failWrite = true;
	int settledCalls = 0;
	bool written = true;
	{
		ArticleWriteSink sink(disk, output);
		sink.OnSettled(
			[&](bool ok)
			{
				++settledCalls;
				written = ok;
			});
		const auto result = RunBlocking(ctx, Deliver(sink, YencMeta(10), Pattern(10), 10));
		BOOST_CHECK(!result.has_error());
	}
	disk.Stop();
	BOOST_CHECK_EQUAL(settledCalls, 1);
	BOOST_CHECK(!written);
	BOOST_CHECK_EQUAL(output->m_starts, 1);
	BOOST_CHECK_EQUAL(output->m_finishes, 1);
	BOOST_CHECK(!output->m_finished);
}

// The first lane op fails; the ops queued behind it are dropped, and the failure settles the article. The writes are
// coalesced, so the whole article is one op: the output sees that one write and nothing after it.
BOOST_AUTO_TEST_CASE(ArticleWriteSink_WriteFailureDropsLaterChunksAndFailsArticle)
{
	asio::io_context ctx;
	async::ExecutorPool pool(1);
	DiskComponent disk(pool, 4);
	auto output = std::make_shared<FakeOutput>();
	output->m_failWrite = true;
	int settledCalls = 0;
	bool written = true;
	{
		ArticleWriteSink sink(disk, output);
		sink.OnSettled(
			[&](bool ok)
			{
				++settledCalls;
				written = ok;
			});
		const auto result = RunBlocking(ctx, Deliver(sink, YencMeta(300), Pattern(300), 64));
		BOOST_CHECK(!result.has_error());
	}
	disk.Stop();
	BOOST_CHECK_EQUAL(settledCalls, 1);
	BOOST_CHECK(!written);
	BOOST_CHECK_EQUAL(output->m_starts, 1);
	BOOST_CHECK_EQUAL(output->m_finishes, 1);
	BOOST_CHECK(!output->m_finished);
	BOOST_CHECK(output->m_writeSizes == std::vector<size_t>({300}));
}

BOOST_AUTO_TEST_CASE(ArticleWriteSink_StartFailureIsLocalFailureWithoutFinish)
{
	asio::io_context ctx;
	async::ExecutorPool pool(1);
	DiskComponent disk(pool, 4);
	auto output = std::make_shared<FakeOutput>();
	output->m_failStart = true;
	int settledCalls = 0;
	bool written = true;
	{
		ArticleWriteSink sink(disk, output);
		sink.OnSettled(
			[&](bool ok)
			{
				++settledCalls;
				written = ok;
			});
		const auto result = RunBlocking(ctx, Deliver(sink, YencMeta(10), Pattern(10), 10));
		BOOST_CHECK(!result.has_error());
	}
	disk.Stop();
	BOOST_CHECK_EQUAL(settledCalls, 1);
	BOOST_CHECK(!written);
	BOOST_CHECK_EQUAL(output->m_finishes, 0);
}

BOOST_AUTO_TEST_CASE(ArticleWriteSink_DuplicateIsNotAnError)
{
	asio::io_context ctx;
	async::ExecutorPool pool(1);
	DiskComponent disk(pool, 4);
	auto output = std::make_shared<FakeOutput>();
	output->m_duplicate = true;
	{
		ArticleWriteSink sink(disk, output);
		const auto result = RunBlocking(ctx, Deliver(sink, YencMeta(10), Pattern(10), 10));
		BOOST_REQUIRE(!result.has_error());
	}
	disk.Stop();
	BOOST_CHECK_EQUAL(output->m_finishes, 0);
	BOOST_CHECK(output->m_data.empty());
}

BOOST_AUTO_TEST_CASE(ArticleWriteSink_DuplicateStillChecksLength)
{
	asio::io_context ctx;
	async::ExecutorPool pool(1);
	DiskComponent disk(pool, 4);
	auto output = std::make_shared<FakeOutput>();
	output->m_duplicate = true;
	{
		ArticleWriteSink sink(disk, output);
		const auto result = RunBlocking(ctx, Deliver(sink, YencMeta(300), Pattern(200), 64));
		BOOST_REQUIRE(result.has_error());
		BOOST_CHECK(result.error() == Error::ProtocolViolation);
	}
	disk.Stop();
	BOOST_CHECK_EQUAL(output->m_finishes, 0);
}

BOOST_AUTO_TEST_CASE(ArticleWriteSink_EmptyYencArticleFailsAtEnd)
{
	asio::io_context ctx;
	async::ExecutorPool pool(1);
	DiskComponent disk(pool, 4);
	auto output = std::make_shared<FakeOutput>();
	{
		ArticleWriteSink sink(disk, output);
		const auto result = RunBlocking(ctx, Deliver(sink, YencMeta(10), std::string(), 10));
		BOOST_REQUIRE(result.has_error());
		BOOST_CHECK(result.error() == Error::ProtocolViolation);
	}
	disk.Stop();
	BOOST_CHECK_EQUAL(output->m_starts, 0);
	BOOST_CHECK_EQUAL(output->m_finishes, 0);
}

BOOST_AUTO_TEST_CASE(ArticleWriteSink_TwoArticlesOfOneFileInterleaveOnOneLane)
{
	asio::io_context ctx;
	async::ExecutorPool pool(1);
	DiskComponent disk(pool, 4);
	auto first = std::make_shared<FakeOutput>();
	auto second = std::make_shared<FakeOutput>();
	ArticleWriteSink a(disk, first);
	ArticleWriteSink b(disk, second);
	const std::string dataA = Pattern(200);
	const std::string dataB = Pattern(50);
	const auto result =
		RunBlocking(ctx,
					[&]() -> Awaitable<Result<void>>
					{
						if (auto r = co_await a.Begin(YencMeta(200), 0); r.has_error()) co_return r.error();
						if (auto r = co_await b.Begin(YencMeta(50), 0); r.has_error()) co_return r.error();
						if (auto r = co_await a.Write(std::span<const char>(dataA).first(100)); r.has_error())
							co_return r.error();
						if (auto r = co_await b.Write(dataB); r.has_error()) co_return r.error();
						if (auto r = co_await b.End(YencMeta(50)); r.has_error()) co_return r.error();
						if (auto r = co_await a.Write(std::span<const char>(dataA).subspan(100)); r.has_error())
							co_return r.error();
						co_return co_await a.End(YencMeta(200));
					}());
	BOOST_REQUIRE(!result.has_error());
	disk.Stop();
	BOOST_CHECK(first->m_data == dataA);
	BOOST_CHECK(second->m_data == dataB);
	BOOST_CHECK(first->m_finished);
	BOOST_CHECK(second->m_finished);
}

namespace
{

// Holds the lane in one op until the returned promise is set; returns once the op is running.
std::shared_ptr<std::promise<void>> HoldLane(DiskComponent& disk, size_t lane)
{
	auto release = std::make_shared<std::promise<void>>();
	auto started = std::make_shared<std::promise<void>>();
	std::shared_future<void> gate = release->get_future().share();
	std::future<void> running = started->get_future();
	BOOST_REQUIRE(disk.TrySend(lane,
							   [started, gate]
							   {
								   started->set_value();
								   gate.wait();
							   }));
	running.wait();
	return release;
}

// Returns once every op queued on the lane before this call has run.
void DrainLane(DiskComponent& disk, size_t lane)
{
	auto done = std::make_shared<std::promise<void>>();
	std::future<void> finished = done->get_future();
	BOOST_REQUIRE(disk.TrySend(lane, [done] { done->set_value(); }));
	finished.wait();
}

} // namespace

// Two articles of one file on different lanes write at once; each lands intact at its own offset.
BOOST_AUTO_TEST_CASE(ArticleWriteSink_ArticlesOfOneFileOnDifferentLanesStayIntact)
{
	asio::io_context ctx;
	async::ExecutorPool pool(2);
	DiskComponent disk(pool, 4);
	auto first = std::make_shared<FakeOutput>();
	auto second = std::make_shared<FakeOutput>();
	ArticleWriteSink a(disk, first);
	ArticleWriteSink b(disk, second);
	const std::string dataA = Pattern(200);
	const std::string dataB = Pattern(50);

	// Lane 0 is held while a is bound, so a takes lane 1.
	auto holdLane0 = HoldLane(disk, 0);
	const auto beganA = RunBlocking(ctx, a.Begin(YencMeta(200), 0));
	BOOST_REQUIRE(!beganA.has_error());
	holdLane0->set_value();
	DrainLane(disk, 0);

	// Lane 1 is held while b is bound, so b takes lane 0 and finishes while a's lane is still held.
	auto holdLane1 = HoldLane(disk, 1);
	const auto secondResult = RunBlocking(ctx,
										  [&]() -> Awaitable<Result<void>>
										  {
											  if (auto r = co_await b.Begin(YencMeta(50), 0); r.has_error())
												  co_return r.error();
											  if (auto r = co_await b.Write(dataB); r.has_error()) co_return r.error();
											  co_return co_await b.End(YencMeta(50));
										  }());
	BOOST_REQUIRE(!secondResult.has_error());
	DrainLane(disk, 0);
	BOOST_CHECK(second->m_finished);

	const auto rest =
		RunBlocking(ctx,
					[&]() -> Awaitable<Result<void>>
					{
						if (auto r = co_await a.Write(std::span<const char>(dataA).first(100)); r.has_error())
							co_return r.error();
						if (auto r = co_await a.Write(std::span<const char>(dataA).subspan(100)); r.has_error())
							co_return r.error();
						co_return co_await a.End(YencMeta(200));
					}());
	BOOST_REQUIRE(!rest.has_error());
	holdLane1->set_value();
	disk.Stop();

	BOOST_CHECK(first->m_data == dataA);
	BOOST_CHECK(second->m_data == dataB);
	BOOST_CHECK(first->m_finished);
}

BOOST_AUTO_TEST_CASE(ArticleWriteSink_RawWithoutSegmentIsRejected)
{
	asio::io_context ctx;
	async::ExecutorPool pool(1);
	DiskComponent disk(pool, 4);
	auto output = std::make_shared<FakeOutput>();
	ArticleWriteSink sink(disk, output, 0);
	ArticleMeta raw;
	raw.format = ArticleFormat::Raw;
	const auto result = RunBlocking(ctx, Deliver(sink, raw, "Subject: x\r\n", 4));
	BOOST_REQUIRE(result.has_error());
	BOOST_CHECK(result.error() == Error::ProtocolViolation);
}

BOOST_AUTO_TEST_CASE(ArticleWriteSink_FactoryPassesSegmentSize)
{
	asio::io_context ctx;
	async::ExecutorPool pool(1);
	DiskComponent disk(pool, 4);
	auto output = std::make_shared<FakeOutput>();
	ArticleJob job;
	job.fileId = 3;
	job.encodedBytes = 100;
	job.output = output;
	const auto sink = MakeArticleWriteSink(disk, job);
	ArticleMeta meta;
	meta.format = ArticleFormat::Ux;
	auto settled = ListenForSettlement(*sink);
	const auto result = RunBlocking(ctx, Deliver(*sink, meta, Pattern(80), 16));
	BOOST_REQUIRE(!result.has_error());
	settled.wait();
	BOOST_CHECK_EQUAL(output->m_data.size(), 80U);
}

namespace
{

// Each lane op an article queues takes one slot; the slots left show how many it used.
size_t CountFreeLaneSlots(DiskComponent& disk, size_t lane)
{
	size_t freeSlots = 0;
	while (disk.TrySend(lane, [] {}))
	{
		++freeSlots;
	}
	return freeSlots;
}

} // namespace

// Start rides in the article's only op, with its write and Finish: a 64 KiB article queues one lane op, not three.
BOOST_AUTO_TEST_CASE(ArticleWriteSink_SmallArticleQueuesOneLaneOp)
{
	asio::io_context ctx;
	async::ExecutorPool pool(1);
	DiskComponent disk(pool, 4);
	auto output = std::make_shared<FakeOutput>();
	const std::string data = Pattern(64 << 10);
	auto release = HoldLane(disk, 0);
	ArticleWriteSink sink(disk, output);
	auto settled = ListenForSettlement(sink);
	const auto result = RunBlocking(ctx, Deliver(sink, YencMeta(64 << 10), data, 16 << 10));
	BOOST_REQUIRE(!result.has_error());
	const size_t freeSlots = CountFreeLaneSlots(disk, 0);
	release->set_value();
	BOOST_CHECK(settled.get());
	disk.Stop();
	BOOST_CHECK_EQUAL(freeSlots, DiskComponent::ChannelCapacity(4, 1) - 1);
	BOOST_CHECK(output->m_writeSizes == std::vector<size_t>({64u << 10}));
	BOOST_CHECK(output->m_finished);
}

// Two full windows and a tail: three ops, the Start in the first and the Finish in the last.
BOOST_AUTO_TEST_CASE(ArticleWriteSink_SixHundredKbArticleQueuesThreeLaneOps)
{
	asio::io_context ctx;
	async::ExecutorPool pool(1);
	DiskComponent disk(pool, 4);
	auto output = std::make_shared<FakeOutput>();
	const std::string data = Pattern(600 << 10);
	auto release = HoldLane(disk, 0);
	ArticleWriteSink sink(disk, output);
	auto settled = ListenForSettlement(sink);
	const auto result = RunBlocking(ctx, Deliver(sink, YencMeta(600 << 10), data, 200 << 10));
	BOOST_REQUIRE(!result.has_error());
	const size_t freeSlots = CountFreeLaneSlots(disk, 0);
	release->set_value();
	BOOST_CHECK(settled.get());
	disk.Stop();
	BOOST_CHECK_EQUAL(freeSlots, DiskComponent::ChannelCapacity(4, 1) - 3);
	BOOST_CHECK(output->m_writeSizes == std::vector<size_t>({200u << 10, 200u << 10, 200u << 10}));
	BOOST_CHECK(output->m_finished);
}

// A failed verdict after a started write finishes the output as failed, after the bytes it already has.
BOOST_AUTO_TEST_CASE(ArticleWriteSink_FailedVerdictFinishesStartedOutputAsFailed)
{
	asio::io_context ctx;
	async::ExecutorPool pool(1);
	DiskComponent disk(pool, 4);
	auto events = std::make_shared<std::vector<std::string>>();
	auto output = std::make_shared<OrderedOutput>(events);
	const std::string data = Pattern(300 << 10);
	{
		ArticleWriteSink sink(disk, output);
		const auto begun = RunBlocking(ctx,
									   [&]() -> Awaitable<Result<void>>
									   {
										   if (auto r = co_await sink.Begin(YencMeta(400 << 10), 0); r.has_error())
											   co_return r.error();
										   co_return co_await sink.Write(data);
									   }());
		BOOST_REQUIRE(!begun.has_error());
		RunBlocking(ctx, [&]() -> Awaitable<void> { co_await sink.Close(false); }());
	}
	disk.Stop();
	const std::vector<std::string> expected{"start", "write:307200", "finish:failed"};
	BOOST_CHECK(*events == expected);
}

// Nothing was queued, so the output is never started: the settlement is reported once, on the caller, unwritten.
BOOST_AUTO_TEST_CASE(ArticleWriteSink_CloseBeforeAnyOpSettlesOnceWithoutOutput)
{
	asio::io_context ctx;
	async::ExecutorPool pool(1);
	DiskComponent disk(pool, 4);
	auto output = std::make_shared<FakeOutput>();
	const std::string data = Pattern(100);
	ArticleWriteSink sink(disk, output);
	const auto begun = RunBlocking(ctx,
								   [&]() -> Awaitable<Result<void>>
								   {
									   if (auto r = co_await sink.Begin(YencMeta(300), 0); r.has_error())
										   co_return r.error();
									   co_return co_await sink.Write(std::span<const char>(data));
								   }());
	BOOST_REQUIRE(!begun.has_error());
	int settlements = 0;
	bool written = true;
	sink.OnSettled(
		[&](bool ok)
		{
			settlements++;
			written = ok;
		});
	RunBlocking(ctx, [&]() -> Awaitable<void> { co_await sink.Close(false); }());
	disk.Stop();
	BOOST_CHECK_EQUAL(settlements, 1);
	BOOST_CHECK(!written);
	BOOST_CHECK_EQUAL(output->m_starts, 0);
	BOOST_CHECK_EQUAL(output->m_finishes, 0);
}

// The lane stops before the article's first op: the Start is lost with that op, so the output is never started and
// the later Close settles once, unwritten, with no output call.
BOOST_AUTO_TEST_CASE(ArticleWriteSink_StoppedLaneAtFirstOpSettlesOnceWithoutOutput)
{
	asio::io_context ctx;
	async::ExecutorPool pool(1);
	DiskComponent disk(pool, 4);
	auto output = std::make_shared<FakeOutput>();
	const std::string data = Pattern(300 << 10);
	ArticleWriteSink sink(disk, output);
	const auto begun = RunBlocking(ctx, [&]() -> Awaitable<Result<void>> { co_return co_await sink.Begin(YencMeta(400 << 10), 0); }());
	BOOST_REQUIRE(!begun.has_error());
	int settlements = 0;
	bool written = true;
	sink.OnSettled(
		[&](bool ok)
		{
			settlements++;
			written = ok;
		});
	disk.Stop();
	const auto result =
		RunBlocking(ctx, [&]() -> Awaitable<Result<void>> { co_return co_await sink.Write(std::span<const char>(data)); }());
	BOOST_CHECK(result.has_error());
	RunBlocking(ctx, [&]() -> Awaitable<void> { co_await sink.Close(false); }());
	BOOST_CHECK_EQUAL(settlements, 1);
	BOOST_CHECK(!written);
	BOOST_CHECK_EQUAL(output->m_starts, 0);
	BOOST_CHECK_EQUAL(output->m_finishes, 0);
	BOOST_CHECK(output->m_writeSizes.empty());
}

// G4 guard: a retry on the same file starts only after the dropped attempt's Finish(false) has run.
// The order is FIFO on the lane today; the fix must keep it, without relying on FIFO.
BOOST_AUTO_TEST_CASE(ArticleWriteSink_RetryStartsAfterDroppedAttemptFinished)
{
	asio::io_context ctx;
	async::ExecutorPool pool(1);
	DiskComponent disk(pool, 4);
	auto events = std::make_shared<std::vector<std::string>>();
	auto output = std::make_shared<OrderedOutput>(events);
	const std::string data = Pattern(50);
	const std::string attemptData = Pattern(300 << 10);
	{
		ArticleWriteSink attempt(disk, output);
		const auto begun = RunBlocking(ctx,
									   [&]() -> Awaitable<Result<void>>
									   {
										   if (auto r = co_await attempt.Begin(YencMeta(400 << 10), 0); r.has_error())
											   co_return r.error();
										   co_return co_await attempt.Write(attemptData);
									   }());
		BOOST_REQUIRE(!begun.has_error());
	} // dropped without End: its Finish(false) is queued on lane 1
	ArticleWriteSink retry(disk, output);
	const auto retried = RunBlocking(ctx, Deliver(retry, YencMeta(50), data, 50));
	BOOST_REQUIRE(!retried.has_error());
	disk.Stop();
	const std::vector<std::string> expected{"start", "write:307200", "finish:failed", "start", "write:50", "finish:ok"};
	BOOST_CHECK(*events == expected);
}

BOOST_AUTO_TEST_CASE(ArticleWriteSink_FactoryBindsLaneOnTheJobForRetries)
{
	asio::io_context ctx;
	async::ExecutorPool pool(2);
	DiskComponent disk(pool, 4);
	auto output = std::make_shared<FakeOutput>();
	ArticleJob job;
	job.output = output;
	job.diskLane = std::make_shared<std::atomic<size_t>>(UNBOUND_LANE);
	const auto first = MakeArticleWriteSink(disk, job);
	const auto begun =
		RunBlocking(ctx, [&]() -> Awaitable<Result<void>> { co_return co_await first->Begin(YencMeta(10), 0); }());
	BOOST_REQUIRE(!begun.has_error());
	const size_t bound = job.diskLane->load();
	BOOST_REQUIRE(bound < 2);
	RunBlocking(ctx, [&]() -> Awaitable<void> { co_await first->Close(false); }());
	const auto retry = MakeArticleWriteSink(disk, job);
	const auto retried =
		RunBlocking(ctx, [&]() -> Awaitable<Result<void>> { co_return co_await retry->Begin(YencMeta(10), 0); }());
	BOOST_REQUIRE(!retried.has_error());
	BOOST_CHECK_EQUAL(job.diskLane->load(), bound);
	RunBlocking(ctx, [&]() -> Awaitable<void> { co_await retry->Close(false); }());
	disk.Stop();
}

// M1: a retry stays on the lane its article's first attempt bound, even while that lane is busy and another is idle.
BOOST_AUTO_TEST_CASE(ArticleWriteSink_RetryKeepsArticleLaneWhileItIsBusy)
{
	asio::io_context ctx;
	async::ExecutorPool pool(2);
	DiskComponent disk(pool, 4);
	auto events = std::make_shared<std::vector<std::string>>();
	auto output = std::make_shared<OrderedOutput>(events);
	auto lane = std::make_shared<std::atomic<size_t>>(std::numeric_limits<size_t>::max());
	// Destroyed before disk: an unreleased promise breaks the future, so the blocking op cannot outlive the test.
	auto release = std::make_shared<std::promise<void>>();
	const std::string data = Pattern(50);
	const std::string attemptData = Pattern(300 << 10);
	ArticleWriteSink attempt(disk, output, 0, lane);
	const auto begun = RunBlocking(ctx,
								   [&]() -> Awaitable<Result<void>>
								   {
									   if (auto r = co_await attempt.Begin(YencMeta(400 << 10), 0); r.has_error())
										   co_return r.error();
									   co_return co_await attempt.Write(attemptData);
								   }());
	BOOST_REQUIRE(!begun.has_error());
	// The first attempt's lane is busy when the attempt is dropped, so its Finish waits behind the blocking op.
	const size_t busyLane = lane->load();
	BOOST_REQUIRE(busyLane < 2);
	auto gate = release->get_future().share();
	BOOST_REQUIRE(disk.TrySend(busyLane, [gate] { gate.wait(); }));
	RunBlocking(ctx, [&]() -> Awaitable<void> { co_await attempt.Close(false); }());
	// The retry must queue on the busy lane behind that Finish, not start on the idle one.
	ArticleWriteSink retry(disk, output, 0, lane);
	const auto retried = RunBlocking(ctx,
									 [&]() -> Awaitable<Result<void>>
									 {
										 if (auto r = co_await retry.Begin(YencMeta(50), 0); r.has_error())
											 co_return r.error();
										 release->set_value();
										 if (auto r = co_await retry.Write(data); r.has_error()) co_return r.error();
										 co_return co_await retry.End(YencMeta(50));
									 }());
	BOOST_REQUIRE(!retried.has_error());
	disk.Stop();
	const std::vector<std::string> expected{"start", "write:307200", "finish:failed", "start", "write:50", "finish:ok"};
	BOOST_CHECK(*events == expected);
}

// Close finishes the output once; a second Close and the destructor leave it alone.
BOOST_AUTO_TEST_CASE(ArticleWriteSink_CloseFinishesOnceAndIsIdempotent)
{
	asio::io_context ctx;
	async::ExecutorPool pool(1);
	DiskComponent disk(pool, 4);
	auto output = std::make_shared<FakeOutput>();
	const std::string data = Pattern(300 << 10);
	{
		ArticleWriteSink sink(disk, output);
		const auto begun = RunBlocking(ctx,
									   [&]() -> Awaitable<Result<void>>
									   {
										   if (auto r = co_await sink.Begin(YencMeta(400 << 10), 0); r.has_error())
											   co_return r.error();
										   co_return co_await sink.Write(std::span<const char>(data));
									   }());
		BOOST_REQUIRE(!begun.has_error());
		auto settled = ListenForSettlement(sink);
		RunBlocking(ctx,
					[&]() -> Awaitable<void>
					{
						co_await sink.Close(false);
						co_await sink.Close(false);
					}());
		settled.wait();
		BOOST_CHECK_EQUAL(output->m_finishes, 1);
	}
	disk.Stop();
	BOOST_CHECK_EQUAL(output->m_finishes, 1);
	BOOST_CHECK(!output->m_finished);
}

// End() on a stopped lane cannot queue the settlement: it reports the output as not written once, and the Close()
// that follows has nothing left to settle.
BOOST_AUTO_TEST_CASE(ArticleWriteSink_EndOnStoppedLaneSettlesOnceAsNotWritten)
{
	asio::io_context ctx;
	async::ExecutorPool pool(1);
	DiskComponent disk(pool, 4);
	auto output = std::make_shared<FakeOutput>();
	const std::string data = Pattern(300);
	ArticleWriteSink sink(disk, output);
	const auto begun = RunBlocking(ctx,
								   [&]() -> Awaitable<Result<void>>
								   {
									   if (auto r = co_await sink.Begin(YencMeta(300), 0); r.has_error())
										   co_return r.error();
									   co_return co_await sink.Write(std::span<const char>(data));
								   }());
	BOOST_REQUIRE(!begun.has_error());
	int settlements = 0;
	bool written = true;
	sink.OnSettled(
		[&](bool ok)
		{
			settlements++;
			written = ok;
		});
	disk.Stop();
	const auto ended =
		RunBlocking(ctx, [&]() -> Awaitable<Result<void>> { co_return co_await sink.End(YencMeta(300)); }());
	RunBlocking(ctx, [&]() -> Awaitable<void> { co_await sink.Close(true); }());

	BOOST_CHECK(ended.has_error());
	BOOST_CHECK_EQUAL(settlements, 1);
	BOOST_CHECK(!written);
	BOOST_CHECK_EQUAL(output->m_finishes, 0);
}

BOOST_AUTO_TEST_SUITE_END()
