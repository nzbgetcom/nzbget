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

#ifndef NETWORK_NNTP_ARTICLE_DEADLINE_H
#define NETWORK_NNTP_ARTICLE_DEADLINE_H

#include <chrono>
#include <functional>
#include <optional>

namespace network::nntp
{

/**
 * Bounds one article's download by a budget of time. It is a stopwatch, not a timer: while the clock runs,
 * the end of the budget is published as the connection's read cap, so the read that reaches it fails with Timeout.
 * Time spent in the rate limiter or the sink is not counted: Pause() stops the clock and withdraws the cap,
 * Resume() publishes the budget that is left. A budget of zero means no limit.
 */
class ArticleDeadline
{
public:
	/// Receives the absolute end of the budget (nullopt: no cap). Called on the connection's executor.
	using PublishCap = std::function<void(std::optional<std::chrono::steady_clock::time_point>)>;

	explicit ArticleDeadline(PublishCap publish);
	~ArticleDeadline();
	ArticleDeadline(const ArticleDeadline&) = delete;
	ArticleDeadline& operator=(const ArticleDeadline&) = delete;

	void Start(std::chrono::steady_clock::duration budget);
	void Pause();
	void Resume();
	void Stop() noexcept;
	bool Expired() const noexcept;

private:
	std::chrono::steady_clock::duration Left() const noexcept;
	void Publish(std::optional<std::chrono::steady_clock::time_point> cap);

	PublishCap m_publish;
	bool m_bounded{false};
	bool m_running{false};
	std::chrono::steady_clock::duration m_remaining{};
	std::chrono::steady_clock::time_point m_runningSince{};
};

} // namespace network::nntp

#endif // NETWORK_NNTP_ARTICLE_DEADLINE_H
