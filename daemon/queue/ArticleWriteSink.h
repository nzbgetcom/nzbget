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

#ifndef ARTICLE_WRITE_SINK_H
#define ARTICLE_WRITE_SINK_H

#include <atomic>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "DiskComponent.h"
#include "ArticleOutput.h"
#include "ArticleSink.h"

class ArticleWriter;
class ArticleContentAnalyzer;

namespace network::nntp
{
struct ArticleJob;
}

/// ArticleOutput backed by the ArticleWriter. Its methods run on a disk lane.
class ArticleWriterOutput final : public network::nntp::ArticleOutput
{
public:
	ArticleWriterOutput(std::shared_ptr<ArticleWriter> writer, std::shared_ptr<ArticleContentAnalyzer> analyzer);
	network::nntp::StartResult Start(const network::nntp::ArticleMeta& meta, int64_t expectedLength) override;
	bool Write(std::span<const char> data) override;
	bool Finish(bool success, uint32_t crc) override;

private:
	std::shared_ptr<ArticleWriter> m_writer;
	std::shared_ptr<ArticleContentAnalyzer> m_analyzer;
	bool m_started{false};
};

/// Value of an article's lane binding before its first attempt binds a lane.
inline constexpr size_t UNBOUND_LANE = std::numeric_limits<size_t>::max();

/// Streams one article to its output through the disk component. Begin binds the article to a lane and queues nothing;
/// the article's first lane op carries its Start, and its last op carries the Finish. Ops wait only while the lane is
/// full. The write's outcome reaches OnSettled. Start and write failures make an attempt drop its remaining bytes and
/// settle as failed. A sink serves one article attempt; one destroyed after a lane op started its output finishes it
/// as failed.
class ArticleWriteSink final : public network::nntp::ArticleSink
{
public:
	/// segmentSize is the NZB segment size: the upper bound of articles that declare no size (UU),
	/// and the base of a raw article's bound. laneBinding is shared by the attempts of one article; null binds a
	/// private one.
	ArticleWriteSink(disk::DiskComponent& disk, std::shared_ptr<network::nntp::ArticleOutput> output,
					 int64_t segmentSize = 0, std::shared_ptr<std::atomic<size_t>> laneBinding = nullptr);
	// Queues the failing Finish on the article's lane; the disk component outlives every sink, so the destructor never
	// awaits.
	~ArticleWriteSink() override;

	network::Awaitable<network::Result<void>> Begin(const network::nntp::ArticleMeta& meta,
													int64_t expectedOffset) override;
	network::Awaitable<network::Result<void>> Write(std::span<const char> data) override;
	network::Awaitable<network::Result<void>> End(const network::nntp::ArticleMeta& meta) override;
	network::Awaitable<void> Close(bool success) override;
	void OnSettled(std::function<void(bool)> settled) override;

private:
	// Written on the article's lane, which runs the ops of one attempt in order. failed and duplicate are also read by
	// the sink's caller, so they are atomic.
	struct AttemptState
	{
		bool started{false};				// Start succeeded: the output is open and must be finished
		std::atomic<bool> failed{false};	// an op failed: the sink stops copying, End reports failure
		std::atomic<bool> duplicate{false}; // the file already exists: nothing is written or finished; read by the
											// caller before copying a chunk
	};

	// One lane op of an article: Start (first op only), the bytes, then the verdict (last op only). A failed or duplicate
	// attempt skips the bytes. The bytes are copied in, since the caller reuses its buffer after Write returns. One
	// allocation holds the op, so the lane's closure captures one pointer, which libc++ keeps in std::function's small
	// buffer.
	struct LaneOp
	{
		std::shared_ptr<network::nntp::ArticleOutput> output;
		std::shared_ptr<AttemptState> attempt;
		std::optional<network::nntp::ArticleMeta> start;
		int64_t expectedLength{0};
		std::vector<char> data;
		bool finish{false};
		bool success{false}; // the verdict End or Close asked for; read only when finish is set
		uint32_t crc{0};
		std::function<void(bool)> settled;
		void Run();
	};

	/// A lane op carrying the bytes; takes the pending Start, so the first op sent is the one that starts the output.
	std::shared_ptr<LaneOp> NewOp(std::vector<char> bytes);
	/// Queues the buffered bytes and the verdict as the article's last op. @return false when nothing was queued; the
	/// settlement is then reported to OnSettled as failed. Without a started output, a failed verdict is reported
	/// directly, since there is nothing to finish.
	network::Awaitable<bool> Settle(bool success, uint32_t crc);
	/// Queues the bytes as one lane op.
	network::Awaitable<network::Result<void>> Enqueue(std::vector<char> bytes);
	/// Queues the buffered bytes, if any, and empties the buffer. Dropped when the attempt has failed.
	network::Awaitable<network::Result<void>> Flush();

	disk::DiskComponent& m_disk;
	std::shared_ptr<network::nntp::ArticleOutput> m_output;
	int64_t m_segmentSize;
	std::shared_ptr<std::atomic<size_t>> m_laneBinding;
	size_t m_lane{0};
	std::shared_ptr<AttemptState> m_attempt;
	std::function<void(bool)> m_settled;
	int64_t m_expected{0};
	int64_t m_written{0};
	// Bytes of the article that are not yet a lane op: small writes collect here so the output sees few large writes.
	std::vector<char> m_pending;
	// Set by Begin, taken by the first lane op: an article that queues no op never starts its output.
	std::optional<network::nntp::ArticleMeta> m_startPending;
	uint32_t m_crc{0};	// article CRC set by End, handed to the output on success
	bool m_open{false}; // Begin succeeded and Finish has not been requested yet
};

/// The sink factory of an article job: the NZB segment size bounds articles that declare no size.
std::unique_ptr<network::nntp::ArticleSink> MakeArticleWriteSink(disk::DiskComponent& disk,
																 const network::nntp::ArticleJob& job);

#endif // ARTICLE_WRITE_SINK_H
