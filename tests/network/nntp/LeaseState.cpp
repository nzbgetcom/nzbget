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

#include "LeaseState.h"

BOOST_AUTO_TEST_SUITE(NetworkTest)

using namespace network::nntp;
using network::Error;

namespace
{

ArticleReport Report(ArticleOutcome outcome, Error error = Error::None)
{
	ArticleReport report;
	report.outcome = outcome;
	report.error = error;
	return report;
}

ArticleReport Refusal(Error error, int code, std::string_view text)
{
	ArticleReport report = Report(ArticleOutcome::Failed, error);
	report.reply = OwnReply(code, text);
	return report;
}

} // namespace

BOOST_AUTO_TEST_CASE(BatchOutcome_OkFinishes)
{
	BOOST_CHECK(ClassifyReport(Report(ArticleOutcome::Ok)) == Outcome::Finished);
}

BOOST_AUTO_TEST_CASE(BatchOutcome_NotFoundIsNotFound)
{
	BOOST_CHECK(ClassifyReport(Report(ArticleOutcome::NotFound, Error::NntpArticleNotFound)) == Outcome::NotFound);
}

BOOST_AUTO_TEST_CASE(BatchOutcome_CrcErrorIsRejected)
{
	BOOST_CHECK(ClassifyReport(Report(ArticleOutcome::Failed, Error::CrcMismatch)) == Outcome::Rejected);
}

// The header of an article that does not match the NZB is the same on every retry of this server, so it fails over
// like a CRC error instead of being asked again.
BOOST_AUTO_TEST_CASE(BatchOutcome_ArticleMismatchIsRejected)
{
	BOOST_CHECK(ClassifyReport(Report(ArticleOutcome::Failed, Error::ArticleMismatch)) == Outcome::Rejected);
}

BOOST_AUTO_TEST_CASE(BatchOutcome_OtherFailureIsFailed)
{
	BOOST_CHECK(ClassifyReport(Report(ArticleOutcome::Failed, Error::ProtocolViolation)) == Outcome::Failed);
}

// The account is at its connection limit: the article was never served, so it is not charged.
BOOST_AUTO_TEST_CASE(BatchOutcome_ConnectionLimitAnswerIsConnectionLimited)
{
	BOOST_CHECK(ClassifyReport(Refusal(Error::NntpPermissionDenied, 502, "Hit Connection Limit")) ==
				Outcome::ConnectionLimited);
	BOOST_CHECK(ClassifyReport(Refusal(Error::NntpAuthRejected, 481, "Too many connections")) ==
				Outcome::ConnectionLimited);
	ArticleReport pending = Report(ArticleOutcome::Pending, Error::NntpPermissionDenied);
	pending.reply = OwnReply(502, "Too many connections");
	BOOST_CHECK(ClassifyReport(pending) == Outcome::ConnectionLimited);
}

// A 502 without a limit text is a permission failure: it stays charged, or a denied article would be asked forever.
BOOST_AUTO_TEST_CASE(BatchOutcome_PlainPermissionRefusalIsFailed)
{
	BOOST_CHECK(ClassifyReport(Refusal(Error::NntpPermissionDenied, 502, "Authentication Failed")) == Outcome::Failed);
}

BOOST_AUTO_TEST_CASE(BatchOutcome_CrcMismatchWithoutLimitTextIsRejected)
{
	BOOST_CHECK(ClassifyReport(Refusal(Error::CrcMismatch, 0, "")) == Outcome::Rejected);
}

// A lone 500 on ARTICLE leaves its article Pending: the article is charged, the session is kept by the caller.
BOOST_AUTO_TEST_CASE(BatchOutcome_PendingIsCharged)
{
	BOOST_CHECK(ClassifyReport(Report(ArticleOutcome::Pending)) == Outcome::Disconnected);
}

// A cancel is the owner's decision, so the article keeps its retries.
BOOST_AUTO_TEST_CASE(BatchOutcome_CanceledIsNotCharged)
{
	BOOST_CHECK(ClassifyReport(Report(ArticleOutcome::Canceled, Error::Canceled)) == Outcome::NotAttempted);
}

// A pipelined command the server refused was never executed: its article keeps its retries.
BOOST_AUTO_TEST_CASE(BatchOutcome_RefusedIsNotCharged)
{
	BOOST_CHECK(ClassifyReport(Report(ArticleOutcome::Refused, Error::NntpUnknownCommand)) == Outcome::NotAttempted);
}

// The first undecided article takes the outcome and the report; the ones behind it were never attempted.
BOOST_AUTO_TEST_CASE(DecideUndecided_FirstArticleIsChargedTheRestNotAttempted)
{
	std::deque<Member> members(3);
	DecideUndecided(members, Outcome::Disconnected, Report(ArticleOutcome::Failed, Error::ConnectionLost));

	BOOST_CHECK(members[0].outcome == Outcome::Disconnected);
	BOOST_CHECK(members[0].report.outcome == ArticleOutcome::Failed);
	BOOST_CHECK(members[1].outcome == Outcome::NotAttempted);
	BOOST_CHECK(members[1].report.outcome == ArticleOutcome::Pending);
	BOOST_CHECK(members[2].outcome == Outcome::NotAttempted);
	BOOST_CHECK(members[2].decided);
}

// A cancel is not an article's failure: every undecided article reports it, so none is requeued.
BOOST_AUTO_TEST_CASE(DecideUndecided_CancelReachesEveryUndecidedArticle)
{
	std::deque<Member> members(2);
	DecideUndecided(members, Outcome::Disconnected, Report(ArticleOutcome::Canceled, Error::Canceled));

	BOOST_CHECK(members[0].report.IsCanceled());
	BOOST_CHECK(members[1].report.IsCanceled());
}

// An article settled before the session error keeps its outcome.
BOOST_AUTO_TEST_CASE(DecideUndecided_KeepsDecidedArticles)
{
	std::deque<Member> members(2);
	members[0].decided = true;
	members[0].outcome = Outcome::Finished;
	DecideUndecided(members, Outcome::Disconnected, Report(ArticleOutcome::Failed, Error::ConnectionLost));

	BOOST_CHECK(members[0].outcome == Outcome::Finished);
	BOOST_CHECK(members[1].outcome == Outcome::Disconnected);
}

BOOST_AUTO_TEST_SUITE_END()
