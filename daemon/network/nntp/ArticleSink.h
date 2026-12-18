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

#ifndef NETWORK_NNTP_ARTICLE_SINK_H
#define NETWORK_NNTP_ARTICLE_SINK_H

#include <cstdint>
#include <functional>
#include <span>

#include "Network.h"
#include "DecodeTypes.h"

namespace network::nntp
{

/// Destination of decoded article bytes. The fetcher calls these on the slot's executor
/// and awaits every call, so an implementation may block without stalling the thread.
class ArticleSink
{
public:
	virtual ~ArticleSink() = default;

	/// Called once per article, after the decoder has parsed the header and before the
	/// first Write. expectedOffset is the file offset the article is supposed to cover.
	virtual Awaitable<Result<void>> Begin(const ArticleMeta& meta, int64_t expectedOffset) = 0;
	/// Decoded bytes in order. The span is valid for the duration of the call only.
	virtual Awaitable<Result<void>> Write(std::span<const char> data) = 0;
	/// Called after the terminating "." line has been consumed and Finish() succeeded.
	virtual Awaitable<Result<void>> End(const ArticleMeta& meta) = 0;
	/// Finishes the output if it is still open: success keeps the article, otherwise its partial output is
	/// discarded. The fetcher's owner calls it on every attempt exit, before the attempt reports; idempotent.
	virtual Awaitable<void> Close(bool success) = 0;
	/// Reports whether the output was written and committed. The report may come after End or Close returned, on
	/// another thread. A sink with nothing to settle reports at once.
	virtual void OnSettled(std::function<void(bool)> settled) { settled(true); }
};

} // namespace network::nntp

#endif // NETWORK_NNTP_ARTICLE_SINK_H
