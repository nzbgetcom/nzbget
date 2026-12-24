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

#include "ArticleSettle.h"

namespace network::nntp
{

namespace
{

void Publish(ArticleResult result, bool written, CompletionQueue& completions)
{
	if (!written)
	{
		result.report.outcome = ArticleOutcome::Failed;
		result.report.error = Error::DiskWriteFailed;
		// The server's answer was good and the article downloads again, so this attempt is not counted.
		if (!result.attempts.empty())
		{
			result.attempts.pop_back();
		}
	}
	completions.Push(std::move(result));
}

} // namespace

void ArticleSettle::Hold(ArticleResult result, std::shared_ptr<CompletionQueue> completions)
{
	std::unique_lock lock(m_mutex);
	if (!m_settled)
	{
		m_held = std::move(result);
		m_completions = std::move(completions);
		return;
	}
	const bool written = m_written;
	lock.unlock();
	if (completions)
	{
		Publish(std::move(result), written, *completions);
	}
}

void ArticleSettle::Settle(bool written)
{
	ArticleResult held;
	std::shared_ptr<CompletionQueue> completions;
	{
		std::unique_lock lock(m_mutex);
		m_settled = true;
		m_written = written;
		if (!m_held)
		{
			return;
		}
		held = std::move(*m_held);
		m_held.reset();
		completions = std::move(m_completions);
	}
	if (completions)
	{
		Publish(std::move(held), written, *completions);
	}
}

} // namespace network::nntp
