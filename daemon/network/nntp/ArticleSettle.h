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

#ifndef NETWORK_NNTP_ARTICLE_SETTLE_H
#define NETWORK_NNTP_ARTICLE_SETTLE_H

#include <memory>
#include <mutex>
#include <optional>

#include "CompletionQueue.h"

namespace network::nntp
{

/// Meets an article's network result and its disk result. The connection is released as soon as the network
/// side is done; the article's result is published once the disk side has settled too, so a write that fails
/// after the network side is reported as a failure, not as a finished article.
class ArticleSettle final
{
public:
	/// Network side: the article finished on the wire. Published at once when the disk side has already settled,
	/// otherwise when it does. Keeps the queue alive: a disk settlement may arrive after the component is gone.
	void Hold(ArticleResult result, std::shared_ptr<CompletionQueue> completions);

	/// Disk side: the output is settled. written is false when the write or the commit failed.
	void Settle(bool written);

private:
	std::mutex m_mutex;
	std::optional<ArticleResult> m_held;
	std::shared_ptr<CompletionQueue> m_completions;
	bool m_settled{false};
	bool m_written{false};
};

} // namespace network::nntp

#endif // NETWORK_NNTP_ARTICLE_SETTLE_H
