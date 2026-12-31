/*
 *  This file is part of nzbget. See <https://nzbget.com>.
 *
 *  Copyright (C) 2007-2019 Andrey Prygunkov <hugbug@users.sourceforge.net>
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


#ifndef UTIL_H
#define UTIL_H

#include <optional>
#include <type_traits>
#include <string_view>
#include "FileSystem.h"
#include "NString.h"

#ifdef WIN32
extern int optind, opterr;
extern char *optarg;
int getopt(int argc, char *argv[], char *optstring);
#endif

class Util
{
public:
	static bool MatchFileExt(const char* filename, const char* extensionList, const char* listSeparator);
	static std::optional<std::string> 
	FindExecutorProgram(const std::string& filename, const std::string& customPath);
	static std::optional<std::string> 
	FindShellOverriddenExecutor(const std::string& fileExt, const std::string& customPath);
	static std::optional<std::string> FindPython();

	static std::optional<fs::path> ResolvePathFromEnv(std::string_view path);

	/*
	* Split command line into arguments.
	* Uses spaces and single quotation marks as separators.
	* May return empty list if bad escaping was detected.
	*/
	static std::vector<CString> SplitCommandLine(const char* commandLine);

	static int64 JoinInt64(uint32 Hi, uint32 Lo);
	static void SplitInt64(int64 Int64, uint32* Hi, uint32* Lo);

	template <typename T>
	static std::optional<T> StrToNum(std::string_view str)
	{
		static_assert(std::is_arithmetic_v<T>, "T must be an arithmetic type");

		T result{};
		errno = 0;
		auto start = str.data();
		char* end{};

		if constexpr (std::is_floating_point_v<T>)
		{
			double value = std::strtod(start, &end);
			if (value < std::numeric_limits<T>::lowest() || value > std::numeric_limits<T>::max())
			{
				return std::nullopt;
			}
			result = static_cast<T>(value);
		}
		else
		{
			if constexpr (std::is_signed_v<T>)
			{
				int64_t value = std::strtoll(start, &end, 10);
				if (value < std::numeric_limits<T>::min() || value > std::numeric_limits<T>::max())
				{
					return std::nullopt;
				}
				result = static_cast<T>(value);
			}
			else
			{
				uint64_t value = std::strtoull(start, &end, 10);
				if (value < std::numeric_limits<T>::min() || value > std::numeric_limits<T>::max())
				{
					return std::nullopt;
				}
				result = static_cast<T>(value);
			}
		}

		if (start == end)
		{
			return std::nullopt;
		}

		return result;
	}

	static void TrimRight(char* str);
	static void TrimRight(std::string& str);
	static void TrimLeft(std::string& str);
	static char* Trim(char* str);
	static void Trim(std::string& str);
	static std::string_view TrimView(std::string_view str) noexcept;
	static constexpr bool IsControlChar(char c) noexcept
	{
		constexpr unsigned char ASCII_SPACE = 32;
		constexpr unsigned char ASCII_DEL = 127;
		return static_cast<unsigned char>(c) < ASCII_SPACE || static_cast<unsigned char>(c) == ASCII_DEL;
	}
	static void SanitizeLine(std::string& str);
	static bool EmptyStr(const char* str) { return !str || !*str; }
	static std::vector<CString> SplitStr(const char* str, const char* separators);
	static bool EndsWith(std::string_view str, std::string_view suffix, bool caseSensitive);
	static bool EndsWith(const char* str, const char* suffix, bool caseSensitive);
	static bool AlphaNum(const char* str);

	template<typename T, typename U>
	static constexpr bool CmpEqual(T t, U u) noexcept
	{
		if constexpr (std::is_signed_v<T> == std::is_signed_v<U>)
		{
			return t == u;
		}
		else if constexpr (std::is_signed_v<T>)
		{
			return t >= 0 && std::make_unsigned_t<T>(t) == u;
		}
		else
		{
			return u >= 0 && std::make_unsigned_t<U>(u) == t;
		}
	}
	
	template<typename T, typename U>
	static constexpr bool CmpNotEqual(T t, U u) noexcept
	{
		return !CmpEqual(t, u);
	}
	
	template<typename T, typename U>
	static constexpr bool CmpLess(T t, U u) noexcept
	{
		if constexpr (std::is_signed_v<T> == std::is_signed_v<U>)
		{
			return t < u;
		}
		else if constexpr (std::is_signed_v<T>)
		{
			return t < 0 || std::make_unsigned_t<T>(t) < u;
		}
		else
		{
			return u >= 0 && t < std::make_unsigned_t<U>(u);
		}
	}
	
	template<typename T, typename U>
	static constexpr bool CmpGreater(T t, U u) noexcept
	{
		return CmpLess(u, t);
	}
	
	template<typename T, typename U>
	static constexpr bool CmpLessEqual(T t, U u) noexcept
	{
		return !CmpLess(u, t);
	}
	
	template<typename T, typename U>
	static constexpr bool CmpGreaterEqual(T t, U u) noexcept
	{
		return !CmpLess(t, u);
	}
	
	template <typename From, typename To,
	 	typename std::enable_if_t<std::is_integral_v<From> && std::is_integral_v<To>, bool> = true>
	static constexpr To SafeIntCast(From num) noexcept
	{
		if constexpr (std::is_unsigned_v<From> && std::is_signed_v<To>)
		{
			if (CmpGreater(num, std::numeric_limits<To>::max()))
			{
				return 0;
			}

			return static_cast<To>(num);
		}
		else if constexpr (std::is_signed_v<From> && std::is_unsigned_v<To>)
		{
			if (num < 0)
			{
				return 0;
			}

			return static_cast<To>(num);
		}
		else if (CmpGreater(num, std::numeric_limits<To>::max()) || CmpLess(num, std::numeric_limits<To>::min()))
		{
			return 0;
		}
		else
		{
			return static_cast<To>(num);
		}
	}
	

	/* replace all occurences of szFrom to szTo in string szStr with a limitation that szTo must be shorter than szFrom */
	static char* ReduceStr(char* str, const char* from, const char* to);

	/* Set "name=value" for each listed option in config text; other lines and line endings are kept as is. */
	static std::string ReplaceOptionValues(std::string_view config,
		const std::vector<std::pair<std::string_view, std::string_view>>& options);

	/* Calculate Hash using Bob Jenkins (1996) algorithm */
	static uint32 HashBJ96(const char* buffer, int bufSize, uint32 initValue);

	static std::unique_ptr<FILE, std::function<void(FILE*)>> MakePipe(const std::string& cmd);

	/* Mark a file descriptor as close-on-exec (no-op on Windows). */
	static bool SetCloseOnExec(int fd);

	static const char* NULL_OUTPUT;
	static const char* FIND_CMD;

#ifdef WIN32
	static bool RegReadStr(HKEY keyRoot, const char* keyName, const char* valueName, char* buffer, int* bufLen);
	static bool IsSessionZero();
	/* Empty string if the folder cannot be resolved. */
	static CString GetKnownFolderPath(const GUID& folderId);
#endif

	static void SetStandByMode(bool standBy);

	static time_t CurrentTime();
	static int64 CurrentTicks();
	static void Sleep(int milliseconds);

	/* cross platform version of GNU timegm, which is similar to mktime but takes an UTC time as parameter */
	static time_t Timegm(tm const *t);

	static bool StrCaseCmp(std::string_view a, std::string_view b);

	static void FormatTime(time_t timeSec, char* buffer, int bufsize);
	static CString FormatTime(time_t timeSec);

	static CString FormatSpeed(int64 bytesPerSecond);
	static CString FormatSize(int64 fileSize);
	static CString FormatBuffer(const char* buf, int len);

	/*
	* Returns program version and revision number as string formatted like "0.7.0-r295".
	* If revision number is not available only version is returned ("0.7.0").
	*/
	static const char* VersionRevision() { return VersionRevisionBuf; }

	static char VersionRevisionBuf[100];

	static void Init();

	/*
	* Returns number of available CPU cores or -1 if it could not be determined
	*/
	static int NumberOfCpuCores();
};

class WebUtil
{
public:
	static uint32 DecodeBase64(char* inputBuffer, int inputBufferLength, char* outputBuffer);

	/*
	* Encodes string to be used as content of xml-tag.
	*/
	static CString XmlEncode(const char* raw);

	/*
	* Decodes string from xml.
	* The string is decoded on the place overwriting the content of raw-data.
	*/
	static void XmlDecode(char* raw);

	/*
	* Returns pointer to tag-content and length of content in iValueLength
	* The returned pointer points to the part of source-string, no additional strings are allocated.
	*/
	static const char* XmlFindTag(const char* xml, const char* tag, int* valueLength);

	/*
	* Parses tag-content into szValueBuf.
	*/
	static bool XmlParseTagValue(const char* xml, const char* tag, char* valueBuf, int valueBufSize, const char** tagEnd);

	/*
	* Replaces all tags with spaces effectively providing the text content only.
	* The string is transformed in-place overwriting the previous content.
	*/
	static void XmlStripTags(char* xml);

	/*
	* Replaces all entities with spaces.
	* The string is transformed in-place overwriting the previous content.
	*/
	static void XmlRemoveEntities(char* raw);

	/*
	* Creates JSON-string by replace the certain characters with escape-sequences.
	*/
	static CString JsonEncode(const char* raw);

	/*
	* Decodes JSON-string.
	* The string is decoded on the place overwriting the content of raw-data.
	*/
	static void JsonDecode(char* raw);

	/*
	* Returns pointer to field-content and length of content in iValueLength
	* The returned pointer points to the part of source-string, no additional strings are allocated.
	*/
	static const char* JsonFindField(const char* jsonText, const char* fieldName, int* valueLength);

	/*
	* Returns pointer to field-content and length of content in iValueLength
	* The returned pointer points to the part of source-string, no additional strings are allocated.
	*/
	static const char* JsonNextValue(const char* jsonText, int* valueLength);

	/*
	* Unquote http quoted string.
	* The string is decoded on the place overwriting the content of raw-data.
	*/
	static void HttpUnquote(char* raw);

	/*
	* Extracts file name from the value of "Content-Disposition" HTTP header (RFC 6266).
	* The extended parameter "filename*" (RFC 5987) takes precedence over "filename".
	* Returns an empty string if the header doesn't contain a file name.
	*/
	static CString ParseContentDispositionFilename(const char* contentDisposition);

	/*
	* Decodes URL-string.
	* The string is decoded on the place overwriting the content of raw-data.
	*/
	static void UrlDecode(char* raw);

	/*
	* Makes valid URL by replacing of spaces with "%20".
	*/
	static CString UrlEncode(const char* raw);

	/*
	* Converts ISO-8859-1 (aka Latin-1) into UTF-8.
	*/
	static CString Latin1ToUtf8(const char* str);

	/*
	* Same conversion into out, which is cleared first. Keeps out's capacity,
	* so a reused buffer does not allocate once it has grown.
	* in must not point into out's storage: out is cleared and may be reallocated.
	*/
	static void Latin1ToUtf8(std::string_view in, std::string& out);

	/*
	 * Converts an article name: valid UTF-8 is kept as is, otherwise the bytes are
	 * treated as Latin-1. The result is untrusted metadata; sanitize it before using
	 * it as a path. in must not point into out's storage.
	 */
	static void DecodeName(std::string_view in, std::string& out);

	/*
	 * True if in is well-formed UTF-8 (Unicode Table 3-7): no overlong forms, no surrogates,
	 * nothing above U+10FFFF. Empty input and embedded NUL are valid.
	 */
	static bool IsValidUtf8(std::string_view in) noexcept;

	static time_t ParseRfc822DateTime(const char* dateTimeStr);

	/*
	* Parses an HTTP Content-Length value; leading and trailing spaces and tabs are ignored.
	* Returns nullopt unless the remaining value is a non-empty decimal number fitting int64_t.
	*/
	static std::optional<int64_t> ParseContentLength(std::string_view value);

	/*
	* Returns true for a single browser-extension origin (scheme://id) such as
	* chrome-extension://<id>, moz-extension://<id> or safari-web-extension://<id>.
	*/
	static bool IsExtensionOrigin(std::string_view origin);

	/*
	* Returns true for a single serialized origin: lowercase scheme, "://" and
	* an authority without path, query, userinfo or whitespace.
	*/
	static bool IsValidOrigin(std::string_view origin);

	/*
	* Returns true for a comma-separated list of HTTP header names.
	*/
	static bool IsValidHeaderList(std::string_view headers);

	/*
	* Decides whether an RPC POST body may be accepted for the given content type and origin.
	* Requests without an Origin header (non-browser clients) and browser-extension origins are always
	* accepted. Form encodings, text/plain and a missing Content-Type are refused for other origins: browsers
	* send such POSTs without a CORS preflight.
	*/
	static bool IsRpcPostAllowed(std::string_view contentType, std::string_view origin);

	/*
	* Returns true when ControlIP only accepts local clients: loopback, localhost or a Unix socket path.
	*/
	static bool IsLocalControlIp(std::string_view ip);
};

class URL
{
public:
	URL(const char* address);
	bool IsValid() { return m_valid; }
	const char* GetAddress() { return m_address; }
	const char* GetProtocol() { return m_protocol; }
	const char* GetUser() { return m_user; }
	const char* GetPassword() { return m_password; }
	const char* GetHost() { return m_host; }
	const char* GetResource() { return m_resource; }
	int GetPort() { return m_port; }
	bool GetTls() { return m_tls; }

private:
	CString m_address;
	CString m_protocol;
	CString m_user;
	CString m_password;
	CString m_host;
	CString m_resource;
	int m_port = 0;
	bool m_tls = false;
	bool m_valid = false;

	void ParseUrl();
};

// Regular expression, always without regard to case. The syntax is the one of Perl, so both the POSIX classes
// ("[[:digit:]]") and the short forms ("\d") work. With "matchBufSize" 0 the positions of the groups are not needed.
class RegEx
{
public:
	RegEx(const char *pattern, int matchBufSize = 100);
	~RegEx();
	bool IsValid() { return m_impl != nullptr; }
	bool Match(const char* str);
	int GetMatchCount();
	int GetMatchStart(int index);
	int GetMatchLen(int index);

private:
	struct Impl; // keeps the large header of Boost.Regex out of this one
	std::unique_ptr<Impl> m_impl; // nullptr if the pattern is not valid
	int m_matchBufSize;
};

class WildMask
{
public:
	WildMask(const char* pattern, bool wantsPositions = false):
		m_pattern(pattern), m_wantsPositions(wantsPositions), m_wildCount(0) {}
	bool Match(const char* text);
	int GetMatchCount() { return m_wildCount; }
	int GetMatchStart(int index) { return m_wildStart[index]; }
	int GetMatchLen(int index) { return m_wildLen[index]; }

private:
	typedef std::vector<int> IntList;

	CString m_pattern;
	bool m_wantsPositions;
	int m_wildCount;
	IntList m_wildStart;
	IntList m_wildLen;

	void ExpandArray();
};

#ifndef DISABLE_GZIP
class ZLib
{
public:
	/*
	* calculates the size required for output buffer
	*/
	static uint32 GZipLen(int inputBufferLength);

	/*
	* compresses inputBuffer and returns the size of bytes written to
	* outputBuffer or 0 if the buffer is too small or an error occured.
	*/
	static uint32 GZip(const void* inputBuffer, int inputBufferLength, void* outputBuffer, int outputBufferLength);
};

class GUnzipStream
{
public:
	enum EStatus
	{
		zlError,
		zlFinished,
		zlOK
	};

	GUnzipStream(int BufferSize);
	~GUnzipStream();

	/*
	* set next memory block for uncompression
	*/
	void Write(const void *inputBuffer, int inputBufferLength);

	/*
	* get next uncompressed memory block.
	* iOutputBufferLength - the size of uncompressed block. if it is "0" the next compressed block must be provided via "Write".
	*/
	EStatus Read(const void **outputBuffer, int *outputBufferLength);

private:
	z_stream m_zStream{};
	std::unique_ptr<Bytef[]> m_outputBuffer;
	int m_bufferSize;
	bool m_active = false;
};
#endif

class Tokenizer
{
public:
	Tokenizer(const char* dataString, const char* separators);
	Tokenizer(char* dataString, const char* separators, bool inplaceBuf);
	char* Next();

private:
	BString<1024> m_shortString;
	CString m_longString;
	char* m_dataString;
	const char* m_separators;
	char* m_savePtr = nullptr;
	bool m_working = false;
};

class Crc32
{
public:
	void Reset();
	void Append(const void* block, uint32 length);
	uint32 Finish() const;
	static uint32 Combine(uint32 crc1, uint32 crc2, uint32 len2);

private:
	uint32 m_crc{0};
};

#endif
