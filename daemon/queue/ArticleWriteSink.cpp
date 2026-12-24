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

#include <algorithm>
#include <exception>
#include <memory>
#include <utility>
#include <vector>

#include "NntpComponent.h"
#include "ArticleWriteSink.h"
#include "ArticleWriter.h"
#include "DirectRenamer.h"

namespace asio = boost::asio;
using network::Awaitable;
using network::Error;
using network::Result;
using network::nntp::ArticleFormat;
using network::nntp::ArticleMeta;
using network::nntp::MAX_ARTICLE_BYTES;
using network::nntp::StartResult;

namespace
{
// A raw article keeps its headers, which the NZB segment size does not count.
constexpr int64_t RAW_HEADER_ALLOWANCE = int64_t{64} << 10;
// Writes of the article are collected up to this size before one lane op, so the output gets large pieces instead of
// the network's read sizes. Each open article holds at most one such buffer, so memory is one per connection.
constexpr size_t COALESCE_BYTES = size_t{256} << 10;
} // namespace

ArticleWriterOutput::ArticleWriterOutput(std::shared_ptr<ArticleWriter> writer,
										 std::shared_ptr<ArticleContentAnalyzer> analyzer)
	: m_writer(std::move(writer)), m_analyzer(std::move(analyzer))
{
}

StartResult ArticleWriterOutput::Start(const ArticleMeta& meta, int64_t expectedLength)
{
	// A retried article starts here again: bytes of a failed attempt must not reach the analyzer.
	if (m_analyzer)
	{
		m_analyzer->Reset();
	}
	try
	{
		m_writer->Prepare();
		const char* name = meta.name.empty() ? nullptr : meta.name.c_str();
		if (m_writer->Start(meta.format, name, meta.fileSize, meta.offset, static_cast<int>(expectedLength)))
		{
			m_started = true;
			return StartResult::Started;
		}
		if (m_writer->GetDuplicate())
		{
			return StartResult::Duplicate;
		}
		m_writer->Finish(false);
		return StartResult::Failed;
	}
	catch (const std::exception&)
	{
		return StartResult::Failed;
	}
}

bool ArticleWriterOutput::Write(std::span<const char> data)
{
	try
	{
		if (m_analyzer)
		{
			m_analyzer->Append(data.data(), static_cast<int>(data.size()));
		}
		return m_writer->Write(data.data(), static_cast<int>(data.size()));
	}
	catch (const std::exception&)
	{
		return false;
	}
}

bool ArticleWriterOutput::Finish(bool success, uint32_t crc)
{
	if (!m_started)
	{
		return false;
	}
	m_started = false;
	try
	{
		if (success)
		{
			m_writer->SetArticleCrc(crc);
		}
		return m_writer->Finish(success);
	}
	catch (const std::exception&)
	{
		// The failure reaches the settlement as an unwritten article; the writer's temporary file is the only leftover.
		return false;
	}
}

void ArticleWriteSink::LaneOp::Run()
{
	if (start)
	{
		try
		{
			switch (output->Start(*start, expectedLength))
			{
				case StartResult::Started:
					attempt->started = true;
					break;
				case StartResult::Duplicate:
					attempt->duplicate = true;
					break;
				case StartResult::Failed:
					attempt->failed = true;
					break;
			}
		}
		catch (...)
		{
			attempt->failed = true;
		}
	}
	if (!data.empty() && !attempt->failed && !attempt->duplicate)
	{
		try
		{
			if (!output->Write(data))
			{
				attempt->failed = true;
			}
		}
		catch (...)
		{
			attempt->failed = true;
		}
	}
	if (!finish)
	{
		return;
	}
	bool finished = false;
	try
	{
		// A duplicate has nothing to finish; a start that did not happen cannot succeed.
		finished = success && !attempt->failed && (attempt->started || attempt->duplicate);
		// Only a started output is finished: a failed Start has already released its file.
		// The output's verdict decides: a commit it could not make final leaves the article unwritten.
		if (attempt->started)
		{
			finished = output->Finish(finished, crc);
		}
	}
	catch (...)
	{
		finished = false;
	}
	// Always reported: a waiter for the settlement would otherwise never resume.
	if (settled)
	{
		settled(finished);
	}
}

ArticleWriteSink::ArticleWriteSink(disk::DiskComponent& disk, std::shared_ptr<network::nntp::ArticleOutput> output,
								   int64_t segmentSize, std::shared_ptr<std::atomic<size_t>> laneBinding)
	: m_disk(disk), m_output(std::move(output)), m_segmentSize(segmentSize),
	  m_laneBinding(laneBinding ? std::move(laneBinding) : std::make_shared<std::atomic<size_t>>(UNBOUND_LANE))
{
}

ArticleWriteSink::~ArticleWriteSink()
{
	if (!m_open || m_startPending)
	{
		return;
	}
	// Defensive path only: the fetcher closes every sink before its attempt reports. The Finish is queued behind the
	// article's own ops on its lane.
	// shortcut: a full or stopped lane at destruction leaves the temporary file behind, upgrade if this path becomes
	// reachable.
	auto finish = [output = m_output] { output->Finish(false, 0); };
	m_disk.TrySend(m_lane, std::move(finish));
}

Awaitable<void> ArticleWriteSink::Close(bool success)
{
	if (!m_open)
	{
		co_return;
	}
	// Cleared before the hop: the sink must not finish the same output twice.
	m_open = false;
	// A close that does not succeed drops the buffered bytes; a success queues them with its Finish.
	if (!success)
	{
		m_pending = {}; // releases the capacity: a dropped article must not keep its buffer
	}
	co_await Settle(success, 0);
}

void ArticleWriteSink::OnSettled(std::function<void(bool)> settled) { m_settled = std::move(settled); }

std::shared_ptr<ArticleWriteSink::LaneOp> ArticleWriteSink::NewOp(std::vector<char> bytes)
{
	auto op = std::make_shared<LaneOp>();
	op->output = m_output;
	op->attempt = m_attempt;
	op->start = std::exchange(m_startPending, std::nullopt);
	op->expectedLength = m_expected;
	op->data = std::move(bytes);
	return op;
}

Awaitable<bool> ArticleWriteSink::Settle(bool success, uint32_t crc)
{
	if (!success && m_startPending)
	{
		// No op was queued, so the output was never started: nothing to finish.
		if (m_settled)
		{
			m_settled(false);
		}
		co_return false;
	}
	auto op = NewOp(std::exchange(m_pending, {}));
	op->finish = true;
	op->success = success;
	op->crc = crc;
	op->settled = m_settled;
	const bool queued = co_await m_disk.Send(m_lane, [op] { op->Run(); });
	// Not queued means the op will never run, so the settlement is reported here.
	if (!queued && m_settled)
	{
		m_settled(false);
	}
	co_return queued;
}

Awaitable<Result<void>> ArticleWriteSink::Begin(const ArticleMeta& meta, int64_t)
{
	// yEnc declares its size; UU is bounded by the NZB segment; raw adds its headers.
	int64_t expected = 0;
	if (meta.format == ArticleFormat::Yenc)
	{
		expected = meta.size;
	}
	else if (meta.format == ArticleFormat::Ux)
	{
		expected = m_segmentSize;
	}
	else if (meta.format == ArticleFormat::Raw && m_segmentSize > 0 && m_segmentSize <= MAX_ARTICLE_BYTES)
	{
		expected = m_segmentSize + RAW_HEADER_ALLOWANCE;
	}
	if (expected <= 0 || expected > MAX_ARTICLE_BYTES)
	{
		co_return Error::ProtocolViolation;
	}
	m_expected = expected;
	m_written = 0;
	m_attempt = std::make_shared<AttemptState>();
	// The first attempt binds the article's lane; a retry reuses it, so its ops queue behind the dropped attempt's
	// Finish.
	// A compare-and-swap, so attempts of one article can never bind two lanes; the first binding wins.
	if (m_laneBinding->load() == UNBOUND_LANE)
	{
		size_t unbound = UNBOUND_LANE;
		m_laneBinding->compare_exchange_strong(unbound, m_disk.AssignLane());
	}
	m_lane = m_laneBinding->load();
	m_startPending = meta;
	m_open = true;
	co_return Result<void>{};
}

Awaitable<Result<void>> ArticleWriteSink::Write(std::span<const char> data)
{
	if (!m_open)
	{
		co_return Error::InvalidState;
	}
	const int64_t size = static_cast<int64_t>(data.size());
	if (size > m_expected - m_written)
	{
		co_await Close(false);
		co_return Error::ProtocolViolation;
	}
	m_written += size;
	if (m_attempt->failed || m_attempt->duplicate)
	{
		// The lane already failed or found a duplicate: its chunks would only be dropped, so they are not copied.
		co_return Result<void>{};
	}

	// The caller reuses its buffer once Write returns, so the bytes are copied here, into the buffer of the article.
	if (m_pending.size() + data.size() > COALESCE_BYTES)
	{
		if (auto flushed = co_await Flush(); flushed.has_error())
		{
			co_return flushed.error();
		}
	}
	if (data.size() > COALESCE_BYTES)
	{
		co_return co_await Enqueue(std::vector<char>(data.begin(), data.end()));
	}
	if (m_pending.empty())
	{
		m_pending.reserve(std::min(COALESCE_BYTES, static_cast<size_t>(m_expected)));
	}
	m_pending.insert(m_pending.end(), data.begin(), data.end());
	co_return Result<void>{};
}

Awaitable<Result<void>> ArticleWriteSink::Flush()
{
	if (m_attempt->failed || m_attempt->duplicate)
	{
		m_pending = {}; // releases the capacity: a dropped article must not keep its buffer
		co_return Result<void>{};
	}
	if (m_pending.empty())
	{
		co_return Result<void>{};
	}
	co_return co_await Enqueue(std::exchange(m_pending, {}));
}

Awaitable<Result<void>> ArticleWriteSink::Enqueue(std::vector<char> bytes)
{
	auto op = NewOp(std::move(bytes));
	const bool queued = co_await m_disk.Send(m_lane, [op] { op->Run(); });
	if (!queued)
	{
		// Stopped lane: the bytes are gone, so the attempt must not finish as written.
		m_attempt->failed = true;
		co_return Error::LocalFailure;
	}
	co_return Result<void>{};
}

Awaitable<Result<void>> ArticleWriteSink::End(const ArticleMeta& meta)
{
	if (!m_open)
	{
		co_return Error::InvalidState;
	}
	// yEnc must match its declared size; UU is an upper bound (checked in Write) and must carry data.
	const bool lengthOk = meta.format == ArticleFormat::Yenc ? m_written == m_expected
						  : meta.format == ArticleFormat::Ux ? m_written > 0
															 : true;
	if (!lengthOk)
	{
		co_await Close(false);
		co_return Error::ProtocolViolation;
	}
	// The verified CRC: the one the decoder computed when checking is on, otherwise the one the header declares.
	m_crc = meta.calculatedCrc != 0 ? meta.calculatedCrc : meta.crc;
	// The buffered tail rides in the last op, before its Finish. Cleared after the settlement: if queuing it throws,
	// Close() still settles the output once with failure.
	const bool queued = co_await Settle(true, m_crc);
	m_open = false;
	if (!queued)
	{
		co_return Error::LocalFailure;
	}
	co_return Result<void>{};
}

std::unique_ptr<network::nntp::ArticleSink> MakeArticleWriteSink(disk::DiskComponent& disk,
																 const network::nntp::ArticleJob& job)
{
	return std::make_unique<ArticleWriteSink>(disk, job.output, job.encodedBytes, job.diskLane);
}
