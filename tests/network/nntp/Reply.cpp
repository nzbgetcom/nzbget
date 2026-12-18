#include "nzbget.h"

#include <boost/test/unit_test.hpp>

#include <string>

#include "Reply.h"

BOOST_AUTO_TEST_SUITE(ReplySuite)

using namespace network;
using namespace network::nntp;

namespace
{

Reply Classified(std::string_view line)
{
	auto status = ParseStatusLine(line);
	BOOST_REQUIRE(status);
	return Classify(*status);
}

} // namespace

BOOST_AUTO_TEST_CASE(Reply_SuccessCodesHaveNoError)
{
	BOOST_CHECK(Classified("100 help text").error == Error::None);
	BOOST_CHECK(Classified("200 ready").error == Error::None);
	BOOST_CHECK(Classified("222 0 <a@b> body").error == Error::None);
	BOOST_CHECK(Classified("381 password required").error == Error::None);
}

BOOST_AUTO_TEST_CASE(Reply_KnownErrorCodes)
{
	BOOST_CHECK(ToNntpError(400) == Error::NntpServiceUnavailable);
	BOOST_CHECK(ToNntpError(411) == Error::NntpNoSuchGroup);
	BOOST_CHECK(ToNntpError(412) == Error::NntpUnexpectedResponse);
	BOOST_CHECK(ToNntpError(420) == Error::NntpUnexpectedResponse);
	BOOST_CHECK(ToNntpError(421) == Error::NntpUnexpectedResponse);
	BOOST_CHECK(ToNntpError(422) == Error::NntpUnexpectedResponse);
	BOOST_CHECK(ToNntpError(423) == Error::NntpArticleNotFound);
	BOOST_CHECK(ToNntpError(430) == Error::NntpArticleNotFound);
	BOOST_CHECK(ToNntpError(480) == Error::NntpAuthRequired);
	BOOST_CHECK(ToNntpError(481) == Error::NntpAuthRejected);
	BOOST_CHECK(ToNntpError(483) == Error::NntpEncryptionRequired);
	BOOST_CHECK(ToNntpError(500) == Error::NntpUnknownCommand);
	BOOST_CHECK(ToNntpError(501) == Error::NntpSyntaxError);
	BOOST_CHECK(ToNntpError(502) == Error::NntpPermissionDenied);
	BOOST_CHECK(ToNntpError(410) == Error::NntpUnexpectedResponse);
	BOOST_CHECK(ToNntpError(504) == Error::NntpUnexpectedResponse);
}

BOOST_AUTO_TEST_CASE(Reply_ErrorsForKnownCodes)
{
	BOOST_CHECK(Classified("411 no such group").error == Error::NntpNoSuchGroup);
	BOOST_CHECK(Classified("423 no such article").error == Error::NntpArticleNotFound);
	BOOST_CHECK(Classified("430 no such article").error == Error::NntpArticleNotFound);
	BOOST_CHECK(Classified("480 authentication required").error == Error::NntpAuthRequired);
	BOOST_CHECK(Classified("481 authentication rejected").error == Error::NntpAuthRejected);
	BOOST_CHECK(Classified("483 encryption required").error == Error::NntpEncryptionRequired);
	BOOST_CHECK(Classified("500 unknown command").error == Error::NntpUnknownCommand);
	BOOST_CHECK(Classified("501 syntax error").error == Error::NntpSyntaxError);
	BOOST_CHECK(Classified("502 permission denied").error == Error::NntpPermissionDenied);
	BOOST_CHECK(Classified("400 service discontinued").error == Error::NntpServiceUnavailable);
	BOOST_CHECK(Classified("503 program fault").error == Error::NntpServiceUnavailable);
	BOOST_CHECK(Classified("499 unsupported").error == Error::NntpServiceUnavailable);
}

BOOST_AUTO_TEST_CASE(Reply_TextDoesNotChangeTheError)
{
	// Keywords in the server text do not reclassify the code; the server text is only kept.
	BOOST_CHECK(Classified("502 Too Many Connections").error == Error::NntpPermissionDenied);
	BOOST_CHECK(Classified("400 quota exceeded").error == Error::NntpServiceUnavailable);
	BOOST_CHECK(Classified("430 no such article, account quota").error == Error::NntpArticleNotFound);
}

BOOST_AUTO_TEST_CASE(Reply_DetailPrefersServerText)
{
	BOOST_CHECK_EQUAL(ReplyDetail(ServerReply{502, "service unavailable"}, Error::NntpPermissionDenied),
					  "502 service unavailable");
	BOOST_CHECK_EQUAL(ReplyDetail(ServerReply{}, Error::ConnectionLost), std::string(ToString(Error::ConnectionLost)));
	BOOST_CHECK_EQUAL(ReplyDetail(ServerReply{}, Error::None), std::string(ToString(Error::Unknown)));
	// A code without server text still names the code, so an unmapped reply is not logged as a bare error.
	BOOST_CHECK_EQUAL(ReplyDetail(ServerReply{420, ""}, Error::NntpUnexpectedResponse), "420 Unexpected NNTP response");
}

BOOST_AUTO_TEST_CASE(Reply_OwnedReplyIsCleanedAndCapped)
{
	const ServerReply owned = OwnReply(502, std::string("bad\r\nline ", 11) + std::string(300, 'x'));
	BOOST_CHECK_EQUAL(owned.code, 502);
	BOOST_CHECK(owned.text.size() <= 128);
	BOOST_CHECK(owned.text.find('\n') == std::string::npos);
	BOOST_CHECK(owned.text.find('\r') == std::string::npos);
}

BOOST_AUTO_TEST_CASE(Reply_TextIsKeptForTheCaller)
{
	auto reply = Classified("502 Authentication Failed");
	BOOST_CHECK_EQUAL(reply.code, 502);
	BOOST_CHECK_EQUAL(reply.text, "Authentication Failed");
	BOOST_CHECK(reply.error == Error::NntpPermissionDenied);
}

BOOST_AUTO_TEST_CASE(Describe_AuthorizationFailureMatchesEstablishedFormat)
{
	auto reply = Classified("502 Authentication Failed");
	BOOST_CHECK_EQUAL(Describe(Phase::Authorize, "test server", "news.example.com", reply),
					  "Authorization for test server (news.example.com) failed: 502 Authentication Failed");
}

BOOST_AUTO_TEST_CASE(Describe_ConnectFailure)
{
	auto reply = Classified("400 Service temporarily unavailable");
	BOOST_CHECK_EQUAL(Describe(Phase::Connect, "test server", "news.example.com", reply),
					  "Connection to test server (news.example.com) failed: 400 Service temporarily unavailable");
}

BOOST_AUTO_TEST_CASE(Describe_FallsBackToErrorTextWithoutServerText)
{
	Reply reply;
	reply.error = Error::ConnectionLost;
	BOOST_CHECK_EQUAL(Describe(Phase::Connect, "test server", "news.example.com", reply),
					  "Connection to test server (news.example.com) failed: Connection lost");
}

BOOST_AUTO_TEST_CASE(Describe_UsesErrorWhenTextIsEmpty)
{
	Reply reply;
	reply.code = 502;
	reply.error = Error::NntpPermissionDenied;
	BOOST_CHECK_EQUAL(Describe(Phase::Connect, "test server", "news.example.com", reply),
					  "Connection to test server (news.example.com) failed: " +
						  std::string(ToString(Error::NntpPermissionDenied)));
}

BOOST_AUTO_TEST_CASE(Describe_StripsControlCharactersAndCapsLength)
{
	Reply reply;
	reply.code = 502;
	reply.error = Error::NntpPermissionDenied;
	const std::string hostile = std::string("bad\r\nreply\twith\0nul ", 20) + std::string(300, 'x');
	reply.text = hostile;

	const std::string message = Describe(Phase::Authorize, "test server", "host", reply);
	BOOST_CHECK(message.find('\r') == std::string::npos);
	BOOST_CHECK(message.find('\n') == std::string::npos);
	BOOST_CHECK(message.find('\t') == std::string::npos);
	BOOST_CHECK(message.find('\0') == std::string::npos);
	BOOST_CHECK(message.size() < 200);
}

BOOST_AUTO_TEST_CASE(Reply_ConnectionLimitTextIsMatchedCaseInsensitively)
{
	BOOST_CHECK(IsConnectionLimitReply(OwnReply(502, "Hit Connection Limit")));
	BOOST_CHECK(IsConnectionLimitReply(OwnReply(481, "TOO MANY CONNECTIONS FROM THIS ACCOUNT")));
	BOOST_CHECK(IsConnectionLimitReply(OwnReply(482, "maximum connections reached")));
}

// A source-address restriction is not the account's connection limit, and a limit text on another code is not one.
BOOST_AUTO_TEST_CASE(Reply_OtherRefusalsAreNotConnectionLimits)
{
	BOOST_CHECK(!IsConnectionLimitReply(OwnReply(502, "Authentication Failed")));
	BOOST_CHECK(!IsConnectionLimitReply(OwnReply(502, "Too many simultaneous IP addresses")));
	BOOST_CHECK(!IsConnectionLimitReply(OwnReply(400, "Hit Connection Limit")));
	BOOST_CHECK(!IsConnectionLimitReply(OwnReply(502, "")));
}

BOOST_AUTO_TEST_SUITE_END()
