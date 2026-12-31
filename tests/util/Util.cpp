/*
 *  This file is part of nzbget. See <https://nzbget.com>.
 *
 *  Copyright (C) 2015-2016 Andrey Prygunkov <hugbug@users.sourceforge.net>
 *  Copyright (C) 2024-2026 Denis <denis@nzbget.com>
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
#include <limits>
#include "Util.h"

BOOST_AUTO_TEST_SUITE(UtilTest)

BOOST_AUTO_TEST_CASE(XmlStripTagsTest)
{
	const char* xml  = "<div><img style=\"margin-left:10px;margin-bottom:10px;float:right;\" src=\"https://xxx/cover.jpg\"/><ul><li>ID: 12345678</li><li>Name: <a href=\"https://xxx/12344\">Show name</a></li><li>Size: 3.00 GB </li><li>Attributes: Category - <a href=\"https://xxx/2040\">Movies > HD</a></li></li></ul></div>";
	const char* text = "                                                                                                        ID: 12345678         Name:                             Show name             Size: 3.00 GB          Attributes: Category -                            Movies > HD                         ";
	char* testString = strdup(xml);
	WebUtil::XmlStripTags(testString);

	BOOST_CHECK(strcmp(testString, text) == 0);

	free(testString);
}

BOOST_AUTO_TEST_CASE(XmlDecodeTest)
{
	const char* xml  = "Poster: Bob &lt;bob@home&gt; bad&mdash;and there&#039;s one thing";
	const char* text = "Poster: Bob <bob@home> bad&mdash;and there's one thing";
	char* testString = strdup(xml);
	WebUtil::XmlDecode(testString);

	BOOST_CHECK(strcmp(testString, text) == 0);

	free(testString);
}

BOOST_AUTO_TEST_CASE(XmlRemoveEntitiesTest)
{
	const char* xml  = "Poster: Bob &lt;bob@home&gt; bad&mdash;and there&#039;s one thing";
	const char* text = "Poster: Bob  bob@home  bad and there s one thing";
	char* testString = strdup(xml);
	WebUtil::XmlRemoveEntities(testString);

	BOOST_CHECK(strcmp(testString, text) == 0);

	free(testString);
}

BOOST_AUTO_TEST_CASE(URLEncodeTest)
{
	const char* badUrl = "http://www.example.com/nzb_get/12344/Debian V7 6 64 bit OS.nzb";
	const char* correctedUrl = "http://www.example.com/nzb_get/12344/Debian%20V7%206%2064%20bit%20OS.nzb";
	CString testString = WebUtil::UrlEncode(badUrl);

	BOOST_CHECK(strcmp(testString, correctedUrl) == 0);
}

BOOST_AUTO_TEST_CASE(ParseContentDispositionFilenameTest)
{
	// quoted and unquoted parameter values
	BOOST_CHECK(strcmp(WebUtil::ParseContentDispositionFilename("Content-Disposition: attachment; filename=\"fname.ext\"").Str(), "fname.ext") == 0);
	BOOST_CHECK(strcmp(WebUtil::ParseContentDispositionFilename("Content-Disposition: attachement;filename=fname.ext").Str(), "fname.ext") == 0);
	BOOST_CHECK(strcmp(WebUtil::ParseContentDispositionFilename("Content-Disposition: attachement;filename=fname.ext;").Str(), "fname.ext") == 0);

	// unquoted value must end at the parameter delimiter
	BOOST_CHECK(strcmp(WebUtil::ParseContentDispositionFilename("Content-Disposition: attachment; filename=1313961.nzb; filename*=UTF-8''1313961.nzb").Str(), "1313961.nzb") == 0);

	// the extended parameter "filename*" (RFC 5987) takes precedence over "filename"
	BOOST_CHECK(strcmp(WebUtil::ParseContentDispositionFilename("Content-Disposition: attachment; filename=fallback.nzb; filename*=UTF-8''na%C3%AFve%20file.nzb").Str(), "na\xC3\xAFve file.nzb") == 0);
	BOOST_CHECK(strcmp(WebUtil::ParseContentDispositionFilename("Content-Disposition: attachment; filename*=UTF-8'en'fname.ext").Str(), "fname.ext") == 0);
	BOOST_CHECK(strcmp(WebUtil::ParseContentDispositionFilename("Content-Disposition: attachment; filename*=ISO-8859-1''na%EFve.nzb").Str(), "na\xC3\xAFve.nzb") == 0);

	// quoted value can contain the parameter delimiter
	BOOST_CHECK(strcmp(WebUtil::ParseContentDispositionFilename("Content-Disposition: attachment; filename=\"semi;colon.nzb\"; foo=bar").Str(), "semi;colon.nzb") == 0);

	// parameter names are case-insensitive
	BOOST_CHECK(strcmp(WebUtil::ParseContentDispositionFilename("Content-Disposition: attachment; FileName=\"fname.ext\"").Str(), "fname.ext") == 0);

	// trailing end-of-line characters of the raw header line
	BOOST_CHECK(strcmp(WebUtil::ParseContentDispositionFilename("Content-Disposition: attachment; filename=fname.ext\r\n").Str(), "fname.ext") == 0);

	// no filename
	BOOST_CHECK(WebUtil::ParseContentDispositionFilename("Content-Disposition: inline").Empty());
	BOOST_CHECK(WebUtil::ParseContentDispositionFilename("Content-Disposition: attachment; filename=").Empty());

	// malformed percent-encoding must not crash
	BOOST_CHECK(strcmp(WebUtil::ParseContentDispositionFilename("Content-Disposition: attachment; filename*=UTF-8''fname%").Str(), "fname%") == 0);
}

BOOST_AUTO_TEST_CASE(WildMaskTest)
{
	WildMask mask("*.par2", true);
	BOOST_CHECK(mask.Match("Debian V7 6 64 bit OS.nzb") == false);
	BOOST_CHECK(mask.Match("Debian V7 6 64 bit OS.par2.nzb") == false);
	BOOST_CHECK(mask.Match("Debian V7 6 64 bit OS.par2"));
	BOOST_CHECK(mask.Match(".par2"));
	BOOST_CHECK(mask.Match("par2") == false);
}

BOOST_AUTO_TEST_CASE(RegExTest)
{
	RegEx regExRar(".*\\.rar$");
	RegEx regExRarMultiSeq(".*\\.[r-z][0-9][0-9]$");
	RegEx regExSevenZip(".*\\.7z$|.*\\.7z\\.[0-9]+$");
	RegEx regExNumExt(".*\\.[0-9]+$");

	BOOST_CHECK(regExRar.Match("filename.rar"));
	BOOST_CHECK(regExRar.Match("filename.part001.rar"));
	BOOST_CHECK(regExRar.Match("filename.rar.txt") == false);

	BOOST_CHECK(regExRarMultiSeq.Match("filename.rar") == false);
	BOOST_CHECK(regExRarMultiSeq.Match("filename.r01"));
	BOOST_CHECK(regExRarMultiSeq.Match("filename.r99"));
	BOOST_CHECK(regExRarMultiSeq.Match("filename.r001") == false);
	BOOST_CHECK(regExRarMultiSeq.Match("filename.s01"));
	BOOST_CHECK(regExRarMultiSeq.Match("filename.t99"));

	BOOST_CHECK(regExSevenZip.Match("filename.7z"));
	BOOST_CHECK(regExSevenZip.Match("filename.7z.rar") == false);
	BOOST_CHECK(regExSevenZip.Match("filename.7z.1"));
	BOOST_CHECK(regExSevenZip.Match("filename.7z.001"));
	BOOST_CHECK(regExSevenZip.Match("filename.7z.123"));
	BOOST_CHECK(regExSevenZip.Match("filename.7z.999"));

	BOOST_CHECK(regExNumExt.Match("filename.7z.1"));
	BOOST_CHECK(regExNumExt.Match("filename.7z.9"));
	BOOST_CHECK(regExNumExt.Match("filename.7z.001"));
	BOOST_CHECK(regExNumExt.Match("filename.7z.123"));
	BOOST_CHECK(regExNumExt.Match("filename.7z.999"));

	const char* testStr = "My.Show.Name.S01E02.ABC.720";
	RegEx seasonEpisode(".*S([0-9]+)E([0-9]+).*");
	BOOST_CHECK(seasonEpisode.IsValid());
	BOOST_CHECK(seasonEpisode.Match(testStr));
	BOOST_CHECK(seasonEpisode.GetMatchCount() == 3);
	BOOST_CHECK(seasonEpisode.GetMatchStart(1) == 14);
	BOOST_CHECK(seasonEpisode.GetMatchLen(1) == 2);
}

BOOST_AUTO_TEST_CASE(RegExSyntaxTest)
{
	// patterns of users: RSS filters and the selection of downloads by name
	const std::pair<const char*, const char*> matching[] = {
		{"720p|1080p", "Show.1080P.x264"}, {"^the\\.", "The.Show"}, {"[[:digit:]]{4}", "Show 2024"}, {"\\d{4}$", "Show 2024"},
		{"\\bfoo\\b", "a foo b"}, {"(.)\\1", "hello"}, {"a.b", "a\nb"}, {"\xC3\xA4", "K\xC3\xA4se"}, {"", "anything"}, {"^$", ""}};
	for (const auto& [pattern, text] : matching)
	{
		RegEx regEx(pattern);
		BOOST_CHECK_MESSAGE(regEx.IsValid() && regEx.Match(text), pattern);
	}
	const std::pair<const char*, const char*> notMatching[] = {
		{"^b", "a\nb"}, {"a$", "a\nb"}, {"720p|1080p", "Show.480p"}, {"\\d", "Show"}};
	for (const auto& [pattern, text] : notMatching)
	{
		RegEx regEx(pattern);
		BOOST_CHECK_MESSAGE(regEx.IsValid() && !regEx.Match(text), pattern);
	}
	for (const char* pattern : {"(", "[", "a{2,1}", "*a"})
	{
		RegEx regEx(pattern);
		BOOST_CHECK(!regEx.IsValid());
		BOOST_CHECK(!regEx.Match("a"));
		BOOST_CHECK_EQUAL(regEx.GetMatchCount(), 0);
	}

	RegEx groups("(a)(x)?(b)");
	BOOST_CHECK_EQUAL(groups.GetMatchCount(), 0); // before the first search
	BOOST_CHECK(groups.Match("-ab"));
	BOOST_CHECK_EQUAL(groups.GetMatchCount(), 2); // up to the first group without a match
	BOOST_CHECK_EQUAL(groups.GetMatchStart(1), 1);
	BOOST_CHECK(!groups.Match("-"));
	BOOST_CHECK_EQUAL(groups.GetMatchCount(), 0);
	RegEx noGroups("(a)", 0);
	BOOST_CHECK(noGroups.Match("a"));
	BOOST_CHECK_EQUAL(noGroups.GetMatchCount(), 0);

	// These would need an endless time or an enormous stack in other implementations.
	BOOST_CHECK(!RegEx("(a+)+$").Match((std::string(5000, 'a') + "b").c_str()));
	BOOST_CHECK(RegEx("^[a-z]+-(.*)$").Match((std::string(500000, 'a') + "-" + std::string(500000, 'b')).c_str()));
}

BOOST_AUTO_TEST_CASE(ParseContentLengthTest)
{
	auto checkValue = [](std::string_view input, int64_t expected)
	{
		const auto parsed = WebUtil::ParseContentLength(input);
		BOOST_REQUIRE(parsed.has_value());
		BOOST_CHECK_EQUAL(*parsed, expected);
	};
	auto checkInvalid = [](std::string_view input)
	{
		BOOST_CHECK(!WebUtil::ParseContentLength(input).has_value());
	};

	checkValue("0", 0);
	checkValue("5", 5);
	checkValue(" \t5", 5);
	checkValue("5 \t", 5);
	checkValue(" \t5 \t", 5);
	checkValue("2147483647", 2147483647);
	checkValue("9223372036854775807", std::numeric_limits<int64_t>::max());
	checkInvalid("-5");
	checkInvalid("-99999999999999999999999");
	checkInvalid("9223372036854775808");
	checkInvalid("99999999999999999999999");
	checkInvalid("abc");
	checkInvalid("");
	checkInvalid(" \t");
	checkInvalid("5x");
	checkInvalid("+5");
	checkInvalid("5 5");
}

BOOST_AUTO_TEST_CASE(IsExtensionOriginTest)
{
	BOOST_CHECK(WebUtil::IsExtensionOrigin("chrome-extension://edkhpdceeinkcacjdgebjehipmnbomce"));
	BOOST_CHECK(WebUtil::IsExtensionOrigin("moz-extension://12345678-1234-1234-1234-123456789abc"));
	BOOST_CHECK(WebUtil::IsExtensionOrigin("safari-web-extension://12345678-1234-1234-1234-123456789abc"));

	BOOST_CHECK(!WebUtil::IsExtensionOrigin(""));
	BOOST_CHECK(!WebUtil::IsExtensionOrigin("https://example.com"));
	BOOST_CHECK(!WebUtil::IsExtensionOrigin("http://localhost:6789"));
	BOOST_CHECK(!WebUtil::IsExtensionOrigin("null"));
	BOOST_CHECK(!WebUtil::IsExtensionOrigin("file://"));
	BOOST_CHECK(!WebUtil::IsExtensionOrigin("chrome-extension://"));
	BOOST_CHECK(!WebUtil::IsExtensionOrigin("chrome-extension://id/path"));
	BOOST_CHECK(!WebUtil::IsExtensionOrigin("chrome-extension://id/"));
	BOOST_CHECK(!WebUtil::IsExtensionOrigin("chrome-extension://id:1234"));
	BOOST_CHECK(!WebUtil::IsExtensionOrigin("chrome-extension://id?query"));
	BOOST_CHECK(!WebUtil::IsExtensionOrigin("chrome-extension://id\n"));
	BOOST_CHECK(!WebUtil::IsExtensionOrigin("chrome-extension://id with-space"));
	BOOST_CHECK(!WebUtil::IsExtensionOrigin("chrome-extension://id_with_underscore"));
	BOOST_CHECK(!WebUtil::IsExtensionOrigin("Chrome-Extension://id"));
	BOOST_CHECK(!WebUtil::IsExtensionOrigin("https://chrome-extension://id"));
	BOOST_CHECK(!WebUtil::IsExtensionOrigin("chrome-extension://id, https://example.com"));
	BOOST_CHECK(!WebUtil::IsExtensionOrigin(std::string("chrome-extension://") + std::string(129, 'a')));
}

BOOST_AUTO_TEST_CASE(IsValidOriginTest)
{
	BOOST_CHECK(WebUtil::IsValidOrigin("https://example.com"));
	BOOST_CHECK(WebUtil::IsValidOrigin("http://localhost:6789"));
	BOOST_CHECK(WebUtil::IsValidOrigin("http://127.0.0.1:6789"));
	BOOST_CHECK(WebUtil::IsValidOrigin("http://[::1]:6789"));
	BOOST_CHECK(WebUtil::IsValidOrigin("chrome-extension://edkhpdceeinkcacjdgebjehipmnbomce"));
	BOOST_CHECK(WebUtil::IsValidOrigin("moz-extension://12345678-1234-1234-1234-123456789abc"));
	BOOST_CHECK(WebUtil::IsValidOrigin("safari-web-extension://id"));
	BOOST_CHECK(WebUtil::IsValidOrigin("http://sub.domain-test.example:80"));
	BOOST_CHECK(WebUtil::IsValidOrigin("svn+ssh.v2-test://example.com"));

	BOOST_CHECK(!WebUtil::IsValidOrigin(""));
	BOOST_CHECK(!WebUtil::IsValidOrigin("null"));
	BOOST_CHECK(!WebUtil::IsValidOrigin("file://"));
	BOOST_CHECK(!WebUtil::IsValidOrigin("file:///path"));
	BOOST_CHECK(!WebUtil::IsValidOrigin("https://"));
	BOOST_CHECK(!WebUtil::IsValidOrigin("://example.com"));
	BOOST_CHECK(!WebUtil::IsValidOrigin("https://example.com/"));
	BOOST_CHECK(!WebUtil::IsValidOrigin("https://example.com/path"));
	BOOST_CHECK(!WebUtil::IsValidOrigin("https://example.com?query"));
	BOOST_CHECK(!WebUtil::IsValidOrigin("https://example.com#hash"));
	BOOST_CHECK(!WebUtil::IsValidOrigin("https://user@example.com"));
	BOOST_CHECK(!WebUtil::IsValidOrigin("https://example.com:80, https://evil.example"));
	BOOST_CHECK(!WebUtil::IsValidOrigin("https://example.com "));
	BOOST_CHECK(!WebUtil::IsValidOrigin(" https://example.com"));
	BOOST_CHECK(!WebUtil::IsValidOrigin("https://example.com\n"));
	BOOST_CHECK(!WebUtil::IsValidOrigin("https://exa mple.com"));
	BOOST_CHECK(!WebUtil::IsValidOrigin("https://exa_mple.com"));
	BOOST_CHECK(!WebUtil::IsValidOrigin("HTTPS://example.com"));
	BOOST_CHECK(!WebUtil::IsValidOrigin("1https://example.com"));
	BOOST_CHECK(!WebUtil::IsValidOrigin(std::string("https://example.com\0x", 21)));
	BOOST_CHECK(!WebUtil::IsValidOrigin(std::string(257, 'a')));
}

BOOST_AUTO_TEST_CASE(IsValidHeaderListTest)
{
	BOOST_CHECK(WebUtil::IsValidHeaderList("authorization"));
	BOOST_CHECK(WebUtil::IsValidHeaderList("authorization, content-type"));
	BOOST_CHECK(WebUtil::IsValidHeaderList("Content-Type, X-NZBDonkey"));
	BOOST_CHECK(WebUtil::IsValidHeaderList("\tAuthorization ,  x-foo_bar "));
	BOOST_CHECK(WebUtil::IsValidHeaderList("!#$%&'*+-.^_`|~"));

	BOOST_CHECK(!WebUtil::IsValidHeaderList(""));
	BOOST_CHECK(!WebUtil::IsValidHeaderList(","));
	BOOST_CHECK(!WebUtil::IsValidHeaderList("authorization,"));
	BOOST_CHECK(!WebUtil::IsValidHeaderList(",authorization"));
	BOOST_CHECK(!WebUtil::IsValidHeaderList("authorization,,content-type"));
	BOOST_CHECK(!WebUtil::IsValidHeaderList("authorization content-type"));
	BOOST_CHECK(!WebUtil::IsValidHeaderList("content-type: text/plain"));
	BOOST_CHECK(!WebUtil::IsValidHeaderList("content-type\n"));
	BOOST_CHECK(!WebUtil::IsValidHeaderList("content-type\r"));
	BOOST_CHECK(!WebUtil::IsValidHeaderList("content-type\r\nX-Injected: 1"));
	BOOST_CHECK(!WebUtil::IsValidHeaderList(std::string(257, 'a')));
}

BOOST_AUTO_TEST_CASE(IsLocalControlIpTest)
{
	BOOST_CHECK(WebUtil::IsLocalControlIp("127.0.0.1"));
	BOOST_CHECK(WebUtil::IsLocalControlIp("::1"));
	BOOST_CHECK(WebUtil::IsLocalControlIp("localhost"));
	BOOST_CHECK(WebUtil::IsLocalControlIp("/var/run/nzbget.sock"));
	BOOST_CHECK(WebUtil::IsLocalControlIp("./nzbget.sock"));

	BOOST_CHECK(!WebUtil::IsLocalControlIp(""));
	BOOST_CHECK(!WebUtil::IsLocalControlIp("0.0.0.0"));
	BOOST_CHECK(!WebUtil::IsLocalControlIp("192.168.1.10"));
	BOOST_CHECK(!WebUtil::IsLocalControlIp("127.0.0.2"));
}

BOOST_AUTO_TEST_CASE(IsRpcPostAllowedTest)
{
	const std::string extension = "chrome-extension://edkhpdceeinkcacjdgebjehipmnbomce";
	const std::string web = "https://web.example";

	BOOST_CHECK(WebUtil::IsRpcPostAllowed("application/json", ""));
	BOOST_CHECK(WebUtil::IsRpcPostAllowed("application/json", web));
	BOOST_CHECK(WebUtil::IsRpcPostAllowed("application/json", extension));
	BOOST_CHECK(WebUtil::IsRpcPostAllowed("application/xml", web));

	BOOST_CHECK(WebUtil::IsRpcPostAllowed("application/x-www-form-urlencoded", ""));
	BOOST_CHECK(!WebUtil::IsRpcPostAllowed("application/x-www-form-urlencoded", web));
	BOOST_CHECK(!WebUtil::IsRpcPostAllowed(" \tapplication/x-www-form-urlencoded; charset=UTF-8", web));
	BOOST_CHECK(WebUtil::IsRpcPostAllowed("multipart/form-data; boundary=x", ""));
	BOOST_CHECK(!WebUtil::IsRpcPostAllowed("multipart/form-data; boundary=x", web));
	BOOST_CHECK(WebUtil::IsRpcPostAllowed("application/x-www-form-urlencoded", extension));
	BOOST_CHECK(WebUtil::IsRpcPostAllowed("multipart/form-data", extension));

	BOOST_CHECK(WebUtil::IsRpcPostAllowed("text/plain", extension));
	BOOST_CHECK(WebUtil::IsRpcPostAllowed("text/plain;charset=UTF-8", extension));
	BOOST_CHECK(WebUtil::IsRpcPostAllowed("TEXT/PLAIN;charset=UTF-8", "moz-extension://abcdef12-3456-7890"));
	BOOST_CHECK(WebUtil::IsRpcPostAllowed("text/plain", ""));
	BOOST_CHECK(!WebUtil::IsRpcPostAllowed("text/plain", web));
	BOOST_CHECK(!WebUtil::IsRpcPostAllowed("text/plain", "null"));
	BOOST_CHECK(!WebUtil::IsRpcPostAllowed("text/plain", "chrome-extension://id/path"));

	BOOST_CHECK(WebUtil::IsRpcPostAllowed("", ""));
	BOOST_CHECK(WebUtil::IsRpcPostAllowed(" \t", ""));
	BOOST_CHECK(!WebUtil::IsRpcPostAllowed("", web));
	BOOST_CHECK(!WebUtil::IsRpcPostAllowed(" \t", web));
	BOOST_CHECK(WebUtil::IsRpcPostAllowed("", extension));
	BOOST_CHECK(!WebUtil::IsRpcPostAllowed("", "null"));
	BOOST_CHECK(WebUtil::IsRpcPostAllowed(" \t", extension));
}

BOOST_AUTO_TEST_CASE(StrToNumTest)
{
	BOOST_CHECK_LT(Util::StrToNum<float>("3.14").value() - 3.14f, std::numeric_limits<float>::epsilon());
	BOOST_CHECK_LT(Util::StrToNum<float>("3.14 abc").value() - 3.14f, std::numeric_limits<float>::epsilon());
	BOOST_CHECK_EQUAL(Util::StrToNum<double>("3.").value(), 3.0);
	BOOST_CHECK_EQUAL(Util::StrToNum<int>("3.").value(), 3);
	BOOST_CHECK_EQUAL(Util::StrToNum<int>("3").value(), 3);
	BOOST_CHECK_EQUAL(Util::StrToNum<int>("-3").value(), -3);
	BOOST_CHECK_EQUAL(Util::StrToNum<int>("+3").value(), 3);
	BOOST_CHECK_EQUAL(Util::StrToNum<int>("   3").value(), 3);
	BOOST_CHECK_EQUAL(Util::StrToNum<int>("3   ").value(), 3);
	BOOST_CHECK_EQUAL(Util::StrToNum<int>("3 not a number").value(), 3);
	BOOST_CHECK_EQUAL(Util::StrToNum<uint8_t>("256").has_value(), false);
	BOOST_CHECK_EQUAL(Util::StrToNum<int>("not a number").has_value(), false);
	BOOST_CHECK_EQUAL(Util::StrToNum<float>("").has_value(), false);
	BOOST_CHECK_EQUAL(Util::StrToNum<float>("  ").has_value(), false);
}

BOOST_AUTO_TEST_CASE(StrCaseCmpTest)
{
	BOOST_CHECK(Util::StrCaseCmp("OPTIONS", "options"));
	BOOST_CHECK(Util::StrCaseCmp("OPTIONS", "opt1ons") == false);
	BOOST_CHECK(Util::StrCaseCmp("0PTIONS", "0ptions"));
	BOOST_CHECK(Util::StrCaseCmp("", ""));
	BOOST_CHECK(Util::StrCaseCmp("3.14", "3.12") == false);
}

BOOST_AUTO_TEST_CASE(SplitInt64Test)
{
	{
		uint32 hi, lo;
		int64 value = std::numeric_limits<int64>::max();
		Util::SplitInt64(value, &hi, &lo);
		int64 res = Util::JoinInt64(hi, lo);
		BOOST_CHECK(res == value);
	}

	{
		uint32 hi, lo;
		int64 value = std::numeric_limits<int64>::min();
		Util::SplitInt64(value, &hi, &lo);
		int64 res = Util::JoinInt64(hi, lo);
		BOOST_CHECK(res == value);
	}

	{
		uint32 hi, lo;
		int64 value = 0;
		Util::SplitInt64(value, &hi, &lo);
		int64 res = Util::JoinInt64(hi, lo);
		BOOST_CHECK(res == value);
	}
}

BOOST_AUTO_TEST_CASE(FormatSpeedTest)
{
	int64 speed1GB = 1000ll * 1000 * 1000;
	BOOST_CHECK(Util::FormatSpeed(speed1GB) == "1.00 GB/s");

	int64 speed10GB = 1000ll * 1000 * 1000 * 10;
	BOOST_CHECK(Util::FormatSpeed(speed10GB) == "10.0 GB/s");

	int64 speed100GB = 1000ll * 1000 * 1000 * 100;
	BOOST_CHECK(Util::FormatSpeed(speed100GB) == "100 GB/s");

	int64 speed1MB = 1000ll * 1000;
	BOOST_CHECK(Util::FormatSpeed(speed1MB) == "1.00 MB/s");

	int64 speed10MB = 1000ll * 1000 * 10;
	BOOST_CHECK(Util::FormatSpeed(speed10MB) == "10.0 MB/s");

	int64 speed100MB = 1000ll * 1000 * 100;
	BOOST_CHECK(Util::FormatSpeed(speed100MB) == "100 MB/s");

	int64 speed1KB = 1000;
	BOOST_CHECK(Util::FormatSpeed(speed1KB) == "1 KB/s");

	int64 speed10KB = 1000 * 10;
	BOOST_CHECK(Util::FormatSpeed(speed10KB) == "10 KB/s");

	int64 speed100KB = 1000 * 100;
	BOOST_CHECK(Util::FormatSpeed(speed100KB) == "100 KB/s");
}

BOOST_AUTO_TEST_CASE(SafeIntCastTest)
{
	{
		int64 max = std::numeric_limits<int64>::max();
		int32 res = Util::SafeIntCast<int64, int32>(max);
		BOOST_CHECK(res == 0);
	}

	{
		int64 min = std::numeric_limits<int64>::min();
		int32 res = Util::SafeIntCast<int64, int32>(min);
		BOOST_CHECK(res == 0);
	}

	{
		int64 max = std::numeric_limits<int32>::max();
		int32 res = Util::SafeIntCast<int64, int32>(max);
		BOOST_CHECK(res == std::numeric_limits<int32>::max());
	}

	{
		int64 min = std::numeric_limits<int32>::min();
		int32 res = Util::SafeIntCast<int64, int32>(min);
		BOOST_CHECK(res == std::numeric_limits<int32>::min());
	}

	{
		uint64 max = std::numeric_limits<uint64>::max();
		int32 res = Util::SafeIntCast<uint64, int32>(max);
		BOOST_CHECK(res == 0);
	}

	{
		uint64 min = std::numeric_limits<uint64>::min();
		int32 res = Util::SafeIntCast<uint64, int32>(min);
		BOOST_CHECK(res == 0);
	}

	{
		uint64 max = std::numeric_limits<int32>::max();
		int32 res = Util::SafeIntCast<uint64, int32>(max);
		BOOST_CHECK(res == std::numeric_limits<int32>::max());
	}

	{
		uint64 min = std::numeric_limits<int32>::min();
		int32 res = Util::SafeIntCast<uint64, int32>(min);
		BOOST_CHECK(res == 0);
	}

	{
		int32 max = std::numeric_limits<int32>::max();
		uint32 res = Util::SafeIntCast<int32, uint32>(max);
		BOOST_CHECK(res == std::numeric_limits<int32>::max());
	}

	{
		int32 min = std::numeric_limits<int32>::min();
		uint32 res = Util::SafeIntCast<int32, uint32>(min);
		BOOST_CHECK(res == 0);
	}
}

BOOST_AUTO_TEST_CASE(TrimTest)
{
	{
		std::string str = "  \n\r\ttext \n\r\t";
		Util::TrimLeft(str);
		BOOST_CHECK_EQUAL(str, "text \n\r\t");
	}

	{
		std::string str = "  \n\r\ttext\n\r\t";
		Util::TrimRight(str);
		BOOST_CHECK_EQUAL(str, "  \n\r\ttext");
	}

		{
		std::string str = "  \n\r\ttext \n\r\t";
		Util::TrimLeft(str);
		BOOST_CHECK_EQUAL(str, "text \n\r\t");
	}

	{
		std::string str = "  \n\r\ttext\n\r\t  ";
		Util::Trim(str);
		BOOST_CHECK_EQUAL(str, "text");
	}

	{
		std::string str = "";
		Util::Trim(str);
		BOOST_CHECK_EQUAL(str, "");
	}
}

BOOST_AUTO_TEST_CASE(EscapedQuotesAndSlashesTest)
{
	const char* json = R"("hello\"\"\\ world")";
	const char* expected = R"("hello\"\"\\ world")";
	int length = 0;
	const char* resultPtr = WebUtil::JsonNextValue(json, &length);

	BOOST_REQUIRE(resultPtr != nullptr);
	BOOST_CHECK_EQUAL(length, strlen(expected));
	BOOST_CHECK_EQUAL(std::string(resultPtr, length), std::string(expected));
}

BOOST_AUTO_TEST_CASE(SimpleValuesTest)
{
	// Test: "hello world"
	const char* input1 = R"(  "hello world"  )";
	const char* expected1 = R"("hello world")";
	int length1 = 0;
	const char* resultPtr1 = WebUtil::JsonNextValue(input1, &length1);
	BOOST_REQUIRE(resultPtr1 != nullptr);
	BOOST_CHECK_EQUAL(length1, strlen(expected1));
	BOOST_CHECK_EQUAL(std::string(resultPtr1, length1), std::string(expected1));

	// Test: 12345
	const char* input2 = "12345,";
	const char* expected2 = "12345";
	int length2 = 0;
	const char* resultPtr2 = WebUtil::JsonNextValue(input2, &length2);
	BOOST_REQUIRE(resultPtr2 != nullptr);
	BOOST_CHECK_EQUAL(length2, strlen(expected2));
	BOOST_CHECK_EQUAL(std::string(resultPtr2, length2), std::string(expected2));

	// Test: true
	const char* input3 = "  true  }";
	const char* expected3 = "true";
	int length3 = 0;
	const char* resultPtr3 = WebUtil::JsonNextValue(input3, &length3);
	BOOST_REQUIRE(resultPtr3 != nullptr);
	BOOST_CHECK_EQUAL(length3, strlen(expected3));
	BOOST_CHECK_EQUAL(std::string(resultPtr3, length3), std::string(expected3));

	// Test: null
	const char* input4 = "\tnull\n";
	const char* expected4 = "null";
	int length4 = 0;
	const char* resultPtr4 = WebUtil::JsonNextValue(input4, &length4);
	BOOST_REQUIRE(resultPtr4 != nullptr);
	BOOST_CHECK_EQUAL(length4, strlen(expected4));
	BOOST_CHECK_EQUAL(std::string(resultPtr4, length4), std::string(expected4));
}

BOOST_AUTO_TEST_CASE(StringEdgeCasesTest)
{
	// Test: Empty string
	const char* input1 = R"("")";
	const char* expected1 = R"("")";
	int length1 = 0;
	const char* resultPtr1 = WebUtil::JsonNextValue(input1, &length1);
	BOOST_REQUIRE(resultPtr1 != nullptr);
	BOOST_CHECK_EQUAL(length1, strlen(expected1));
	BOOST_CHECK_EQUAL(std::string(resultPtr1, length1), std::string(expected1));

	// Test: Just an escaped quote
	const char* input2 = R"(" \" ")";
	const char* expected2 = R"(" \" ")";
	int length2 = 0;
	const char* resultPtr2 = WebUtil::JsonNextValue(input2, &length2);
	BOOST_REQUIRE(resultPtr2 != nullptr);
	BOOST_CHECK_EQUAL(length2, strlen(expected2));
	BOOST_CHECK_EQUAL(std::string(resultPtr2, length2), std::string(expected2));

	// Test: Just an escaped backslash
	const char* input3 = R"(" \\ ")";
	const char* expected3 = R"(" \\ ")";
	int length3 = 0;
	const char* resultPtr3 = WebUtil::JsonNextValue(input3, &length3);
	BOOST_REQUIRE(resultPtr3 != nullptr);
	BOOST_CHECK_EQUAL(length3, strlen(expected3));
	BOOST_CHECK_EQUAL(std::string(resultPtr3, length3), std::string(expected3));
}

BOOST_AUTO_TEST_CASE(ParsingInContextTest)
{
	const char* json = R"({ "key": "value" })";
	int length = 0;
	const char* keyPtr = WebUtil::JsonNextValue(json, &length);
	const char* valuePtr = WebUtil::JsonNextValue(keyPtr + length, &length);
	BOOST_REQUIRE(valuePtr != nullptr);
	BOOST_CHECK_EQUAL(std::string(valuePtr, length), R"("value")");

	const char* arrayJson = R"([ 123, "abc", true ])";
	const char* firstVal = WebUtil::JsonNextValue(arrayJson, &length);
	const char* secondVal = WebUtil::JsonNextValue(firstVal + length, &length);
	BOOST_REQUIRE(secondVal != nullptr);
	BOOST_CHECK_EQUAL(std::string(secondVal, length), R"("abc")");
}

BOOST_AUTO_TEST_CASE(ValidAndInvalidInputsTest)
{
	int length = 0;

	const char* inputValue = R"("hello\\")";
	const char* expectedValue = R"("hello\\")";
	const char* resultPtr = WebUtil::JsonNextValue(inputValue, &length);
	BOOST_REQUIRE(resultPtr != nullptr);
	BOOST_CHECK_EQUAL(length, strlen(expectedValue));
	BOOST_CHECK_EQUAL(std::string(resultPtr, length), std::string(expectedValue));

	BOOST_CHECK(WebUtil::JsonNextValue("", &length) == nullptr);
	BOOST_CHECK(WebUtil::JsonNextValue("   \t\n ", &length) == nullptr);

	BOOST_CHECK(WebUtil::JsonNextValue("\"dangling\\\"", &length) == nullptr);
}

BOOST_AUTO_TEST_CASE(TestAppendRPCJsonParsing)
{
	const std::string jsonInput = R"({
      "method": "append",
      "params": [
        "test.nzb",
        "nzbcontent",
        "category",
        1,
        true,
        true,
        "",
        0,
        "SCORE",
        false,
        [
          {
            "*unpack:": "yes"
          }
        ]
      ],
      "id": 8098671763609112523
    })";

	const std::vector<std::string> expectedTokens = {"\"method\"",
													 "\"append\"",
													 "\"params\"",
													 "\"test.nzb\"",
													 "\"nzbcontent\"",
													 "\"category\"",
													 "1",
													 "true",
													 "true",
													 "\"\"",
													 "0",
													 "\"SCORE\"",
													 "false",
													 "\"*unpack:\"",
													 "\"yes\"",
													 "\"id\"",
													 "8098671763609112523"};

	const char* currentPos = jsonInput.c_str();

	for (const auto& expected : expectedTokens)
	{
		int valLen = 0;
		const char* valStart = nullptr;
		while (true)
		{
			valStart = WebUtil::JsonNextValue(currentPos, &valLen);

			BOOST_REQUIRE_MESSAGE(valStart != nullptr, "Parser hit end of string unexpectedly");
			if (valLen > 0)
			{
				break;
			}

			char stuckChar = *valStart;
			if (stuckChar == ']' || stuckChar == '}')
			{
				currentPos++;
				continue;
			}

			break;
		}

		std::string actual(valStart, valLen);
		BOOST_CHECK_EQUAL(actual, expected);

		currentPos = valStart + valLen;
	}
}

#ifndef WIN32
BOOST_AUTO_TEST_CASE(SetCloseOnExecTest)
{
	int fds[2];
	BOOST_REQUIRE(pipe(fds) == 0);
	BOOST_REQUIRE(Util::SetCloseOnExec(fds[0]));

	int flags = fcntl(fds[0], F_GETFD);
	BOOST_REQUIRE(flags != -1);
#ifdef FD_CLOEXEC
	BOOST_CHECK((flags & FD_CLOEXEC) != 0);
#else
	BOOST_CHECK((flags & 1) != 0);
#endif

	close(fds[0]);
	close(fds[1]);
}
#endif

BOOST_AUTO_TEST_CASE(SanitizeLineTest)
{
	// IsControlChar checks
	BOOST_CHECK(Util::IsControlChar('\0'));
	BOOST_CHECK(Util::IsControlChar('\r'));
	BOOST_CHECK(Util::IsControlChar('\n'));
	BOOST_CHECK(Util::IsControlChar('\t'));
	BOOST_CHECK(Util::IsControlChar(127));
	BOOST_CHECK(!Util::IsControlChar(' '));
	BOOST_CHECK(!Util::IsControlChar('A'));
	BOOST_CHECK(!Util::IsControlChar('z'));
	// UTF-8 bytes (> 127) must NOT be identified as control characters
	BOOST_CHECK(!Util::IsControlChar(static_cast<char>(0xC3)));
	BOOST_CHECK(!Util::IsControlChar(static_cast<char>(0xA9)));

	// SanitizeLine trimming and replacement
	std::string s1 = "\r\n\t  hello  \r\n";
	Util::SanitizeLine(s1);
	BOOST_CHECK_EQUAL(s1, "hello");

	std::string s2 = "TV\r\nHD";
	Util::SanitizeLine(s2);
	BOOST_CHECK_EQUAL(s2, "TV  HD");

	std::string s3 = "Movies\t4K";
	Util::SanitizeLine(s3);
	BOOST_CHECK_EQUAL(s3, "Movies 4K");

	// UTF-8 multi-byte characters must be preserved intact
	std::string s4 = "\r\n  Séries / Vidéo  \n";
	Util::SanitizeLine(s4);
	BOOST_CHECK_EQUAL(s4, "Séries / Vidéo");

	std::string s5 = "Mädchen\r\n4K";
	Util::SanitizeLine(s5);
	BOOST_CHECK_EQUAL(s5, "Mädchen  4K");
}

BOOST_AUTO_TEST_CASE(Crc32KnownVectorTest)
{
	std::string data = "123456789";
	Crc32 crc;
	crc.Append((uchar*)data.data(), (uint32)data.size());
	BOOST_CHECK_EQUAL(crc.Finish(), 0xCBF43926u);
}

BOOST_AUTO_TEST_CASE(Crc32AppendInPiecesTest)
{
	std::string data = "The quick brown fox jumps over the lazy dog";
	Crc32 whole;
	whole.Append((uchar*)data.data(), (uint32)data.size());
	Crc32 pieces;
	pieces.Append((uchar*)data.data(), 5);
	pieces.Append((uchar*)data.data() + 5, (uint32)data.size() - 5);
	BOOST_CHECK_EQUAL(pieces.Finish(), whole.Finish());
}

BOOST_AUTO_TEST_CASE(Crc32CombineTest)
{
	std::string a = "The quick brown fox ";
	std::string b = "jumps over the lazy dog";
	std::string ab = a + b;
	Crc32 crcA, crcB, crcAB;
	crcA.Append((uchar*)a.data(), (uint32)a.size());
	crcB.Append((uchar*)b.data(), (uint32)b.size());
	crcAB.Append((uchar*)ab.data(), (uint32)ab.size());
	BOOST_CHECK_EQUAL(Crc32::Combine(crcA.Finish(), crcB.Finish(), (uint32)b.size()), crcAB.Finish());
}

BOOST_AUTO_TEST_CASE(Crc32CombineLongSegmentTest)
{
	std::string a(70000, 'x');
	std::string b;
	for (int i = 0; i < 100000; i++)
	{
		b += (char)(i * 31 + 7);
	}
	std::string ab = a + b;
	Crc32 crcA, crcB, crcAB;
	crcA.Append((uchar*)a.data(), (uint32)a.size());
	crcB.Append((uchar*)b.data(), (uint32)b.size());
	crcAB.Append((uchar*)ab.data(), (uint32)ab.size());
	BOOST_CHECK_EQUAL(Crc32::Combine(crcA.Finish(), crcB.Finish(), (uint32)b.size()), crcAB.Finish());
}

BOOST_AUTO_TEST_CASE(Crc32CombineEmptySecondTest)
{
	BOOST_CHECK_EQUAL(Crc32::Combine(0xCBF43926u, 0, 0), 0xCBF43926u);
}

BOOST_AUTO_TEST_CASE(Latin1ToUtf8IntoBufferTest)
{
	std::string out = "stale";
	WebUtil::Latin1ToUtf8("", out);
	BOOST_CHECK_EQUAL(out, "");

	WebUtil::Latin1ToUtf8("abc", out);
	BOOST_CHECK_EQUAL(out, "abc");

	WebUtil::Latin1ToUtf8(std::string_view("\xe9", 1), out);
	BOOST_CHECK_EQUAL(out, "\xc3\xa9");

	WebUtil::Latin1ToUtf8(std::string_view("a\xe9z\xff", 4), out);
	BOOST_CHECK_EQUAL(out, "a\xc3\xa9z\xc3\xbf");

	WebUtil::Latin1ToUtf8(std::string_view("a\0b", 3), out);
	BOOST_CHECK_EQUAL(out, "a");
}

BOOST_AUTO_TEST_CASE(Latin1ToUtf8IntoBufferKeepsCapacityTest)
{
	std::string out;
	WebUtil::Latin1ToUtf8(std::string(100, 'x') + "\xe9", out);
	const size_t capacity = out.capacity();
	const char* data = out.data();

	WebUtil::Latin1ToUtf8(std::string_view("short"), out);
	BOOST_CHECK_EQUAL(out, "short");
	BOOST_CHECK_EQUAL(out.capacity(), capacity);
	BOOST_CHECK_EQUAL(out.data(), data);
}

BOOST_AUTO_TEST_CASE(DecodeNameKeepsValidUtf8Test)
{
	std::string out;
	WebUtil::DecodeName("caf\xc3\xa9", out);
	BOOST_CHECK_EQUAL(out, "caf\xc3\xa9");

	WebUtil::DecodeName("\xf0\x9f\x98\x80", out);
	BOOST_CHECK_EQUAL(out, "\xf0\x9f\x98\x80");

	WebUtil::DecodeName("", out);
	BOOST_CHECK_EQUAL(out, "");
}

BOOST_AUTO_TEST_CASE(DecodeNameFallsBackToLatin1Test)
{
	std::string out;
	WebUtil::DecodeName(std::string_view("caf\xe9", 4), out);
	BOOST_CHECK_EQUAL(out, "caf\xc3\xa9");

	WebUtil::DecodeName(std::string_view("\xff", 1), out);
	BOOST_CHECK_EQUAL(out, "\xc3\xbf");
}

BOOST_AUTO_TEST_CASE(DecodeNameRejectsMalformedUtf8Test)
{
	std::string out;
	WebUtil::DecodeName(std::string_view("\xc0\xaf", 2), out);
	BOOST_CHECK_EQUAL(out, "\xc3\x80\xc2\xaf");

	WebUtil::DecodeName(std::string_view("\xed\xa0\x80", 3), out);
	BOOST_CHECK_EQUAL(out, "\xc3\xad\xc2\xa0\xc2\x80");

	WebUtil::DecodeName(std::string_view("\xe2\x82", 2), out);
	BOOST_CHECK_EQUAL(out, "\xc3\xa2\xc2\x82");

	WebUtil::DecodeName(std::string_view("\xf4\x90\x80\x80", 4), out);
	BOOST_CHECK_EQUAL(out, "\xc3\xb4\xc2\x90\xc2\x80\xc2\x80");
}

BOOST_AUTO_TEST_CASE(DecodeNameStripsNulTest)
{
	std::string out;
	WebUtil::DecodeName(std::string_view("a\0b", 3), out);
	BOOST_CHECK_EQUAL(out, "a");

	WebUtil::DecodeName(std::string_view("caf\xc3\xa9\0x", 7), out);
	BOOST_CHECK_EQUAL(out, "caf\xc3\xa9");
}

BOOST_AUTO_TEST_CASE(DecodeNameUtf8BoundariesTest)
{
	std::string out;
	// Edges of the valid ranges are kept as is
	WebUtil::DecodeName(std::string_view("\xed\x9f\xbf", 3), out);      // U+D7FF
	BOOST_CHECK_EQUAL(out, "\xed\x9f\xbf");
	WebUtil::DecodeName(std::string_view("\xee\x80\x80", 3), out);      // U+E000
	BOOST_CHECK_EQUAL(out, "\xee\x80\x80");
	WebUtil::DecodeName(std::string_view("\xf0\x90\x80\x80", 4), out);  // U+10000
	BOOST_CHECK_EQUAL(out, "\xf0\x90\x80\x80");
	WebUtil::DecodeName(std::string_view("\xf4\x8f\xbf\xbf", 4), out);  // U+10FFFF
	BOOST_CHECK_EQUAL(out, "\xf4\x8f\xbf\xbf");

	// Overlong, bad continuation, out of range and lone bytes fall back to Latin-1
	WebUtil::DecodeName(std::string_view("\xe0\x9f\xbf", 3), out);
	BOOST_CHECK_EQUAL(out, "\xc3\xa0\xc2\x9f\xc2\xbf");
	WebUtil::DecodeName(std::string_view("\xf0\x8f\xbf\xbf", 4), out);
	BOOST_CHECK_EQUAL(out, "\xc3\xb0\xc2\x8f\xc2\xbf\xc2\xbf");
	WebUtil::DecodeName(std::string_view("\xe2\x82\x41", 3), out);
	BOOST_CHECK_EQUAL(out, "\xc3\xa2\xc2\x82" "A");
	WebUtil::DecodeName(std::string_view("\xf0\x9f\x98\x41", 4), out);
	BOOST_CHECK_EQUAL(out, "\xc3\xb0\xc2\x9f\xc2\x98" "A");
	WebUtil::DecodeName(std::string_view("\xf5\x80\x80\x80", 4), out);
	BOOST_CHECK_EQUAL(out, "\xc3\xb5\xc2\x80\xc2\x80\xc2\x80");
	WebUtil::DecodeName(std::string_view("\x80", 1), out);
	BOOST_CHECK_EQUAL(out, "\xc2\x80");
}

BOOST_AUTO_TEST_CASE(IsValidUtf8Test)
{
	// Valid: empty, ASCII, embedded NUL, first and last code point of each length
	BOOST_CHECK(WebUtil::IsValidUtf8(""));
	BOOST_CHECK(WebUtil::IsValidUtf8(std::string_view("a\0b", 3)));
	BOOST_CHECK(WebUtil::IsValidUtf8("\xc2\x80"));          // U+0080
	BOOST_CHECK(WebUtil::IsValidUtf8("\xdf\xbf"));          // U+07FF
	BOOST_CHECK(WebUtil::IsValidUtf8("\xe0\xa0\x80"));      // U+0800
	BOOST_CHECK(WebUtil::IsValidUtf8("\xed\x9f\xbf"));      // U+D7FF
	BOOST_CHECK(WebUtil::IsValidUtf8("\xee\x80\x80"));      // U+E000
	BOOST_CHECK(WebUtil::IsValidUtf8("\xef\xbf\xbf"));      // U+FFFF
	BOOST_CHECK(WebUtil::IsValidUtf8("\xf0\x90\x80\x80"));  // U+10000
	BOOST_CHECK(WebUtil::IsValidUtf8("\xf4\x8f\xbf\xbf"));  // U+10FFFF
	BOOST_CHECK(WebUtil::IsValidUtf8("caf\xc3\xa9 \xf0\x9f\x98\x80"));

	// Invalid: overlong, surrogates, above U+10FFFF, bad lead or continuation bytes, truncated
	BOOST_CHECK(!WebUtil::IsValidUtf8("\xc0\xaf"));
	BOOST_CHECK(!WebUtil::IsValidUtf8("\xc1\xbf"));
	BOOST_CHECK(!WebUtil::IsValidUtf8("\xe0\x9f\xbf"));
	BOOST_CHECK(!WebUtil::IsValidUtf8("\xed\xa0\x80"));      // U+D800
	BOOST_CHECK(!WebUtil::IsValidUtf8("\xf0\x8f\xbf\xbf"));
	BOOST_CHECK(!WebUtil::IsValidUtf8("\xf4\x90\x80\x80"));  // U+110000
	BOOST_CHECK(!WebUtil::IsValidUtf8("\xf5\x80\x80\x80"));
	BOOST_CHECK(!WebUtil::IsValidUtf8("\xf8\x88\x80\x80\x80"));
	BOOST_CHECK(!WebUtil::IsValidUtf8("\x80"));
	BOOST_CHECK(!WebUtil::IsValidUtf8("\xbf"));
	BOOST_CHECK(!WebUtil::IsValidUtf8("\xff"));
	BOOST_CHECK(!WebUtil::IsValidUtf8("\xc3"));              // truncated at end
	BOOST_CHECK(!WebUtil::IsValidUtf8("\xe2\x82"));
	BOOST_CHECK(!WebUtil::IsValidUtf8("\xf0\x9f\x98"));
	BOOST_CHECK(!WebUtil::IsValidUtf8("\xe2\x82\x41"));      // bad continuation
	BOOST_CHECK(!WebUtil::IsValidUtf8("\xf0\x9f\x98\x41"));
	BOOST_CHECK(!WebUtil::IsValidUtf8("\xc3\x41"));
	BOOST_CHECK(!WebUtil::IsValidUtf8("ok\xe9"));            // Latin-1 tail after valid text
}

BOOST_AUTO_TEST_CASE(ReplaceOptionValuesKeepsOtherLinesAndLineEndings)
{
	const std::string config = "# MainDir=old\r\nMainDir=old\r\n\r\nDestDir=old\nInterDir=keep";
	const std::string result = Util::ReplaceOptionValues(config, {{"MainDir", "C:\\data"}, {"DestDir", "D:\\dst"}});
	BOOST_CHECK_EQUAL(result, "# MainDir=old\r\nMainDir=C:\\data\r\n\r\nDestDir=D:\\dst\nInterDir=keep");
}

BOOST_AUTO_TEST_CASE(ReplaceOptionValuesMatchesWholeOptionName)
{
	BOOST_CHECK_EQUAL(Util::ReplaceOptionValues("MainDirX=1\n", {{"MainDir", "C:"}}), "MainDirX=1\n");
	BOOST_CHECK_EQUAL(Util::ReplaceOptionValues("MainDir=1", {{"MainDir", "C:"}}), "MainDir=C:");
}

#ifndef DISABLE_GZIP
BOOST_AUTO_TEST_CASE(GZipRoundTripTest)
{
	// Repetitive input so the gzip output is clearly smaller than the input
	const std::string input(4096, 'a');
	std::vector<char> packed(ZLib::GZipLen(input.size()));
	const uint32 packedLen = ZLib::GZip(input.data(), input.size(), packed.data(), packed.size());
	BOOST_REQUIRE(packedLen > 0);
	BOOST_CHECK(packedLen < input.size());

	GUnzipStream stream(1024);
	stream.Write(packed.data(), packedLen);

	std::string output;
	GUnzipStream::EStatus status;
	do
	{
		const void* chunk = nullptr;
		int chunkLen = 0;
		status = stream.Read(&chunk, &chunkLen);
		if (chunkLen > 0)
		{
			output.append(static_cast<const char*>(chunk), chunkLen);
		}
	} while (status == GUnzipStream::zlOK);

	BOOST_CHECK(status == GUnzipStream::zlFinished);
	BOOST_CHECK(output == input);
}
#endif

BOOST_AUTO_TEST_SUITE_END()
