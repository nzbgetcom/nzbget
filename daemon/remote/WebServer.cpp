/*
 *  This file is part of nzbget. See <https://nzbget.com>.
 *
 *  Copyright (C) 2012-2017 Andrey Prygunkov <hugbug@users.sourceforge.net>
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

#include "WebServer.h"
#include "EmbeddedWebUi.h"
#include "FileSystem.h"
#include "Log.h"
#include "Options.h"
#include "Util.h"
#include "XmlRpc.h"

#include <format>
#include <string>
#include <openssl/rand.h>

static const char* ERR_HTTP_OK = "200 OK";
static const char* ERR_HTTP_NOT_MODIFIED = "304 Not Modified";
static const char* ERR_HTTP_BAD_REQUEST = "400 Bad Request";
static const char* ERR_HTTP_NOT_FOUND = "404 Not Found";
static const char* ERR_HTTP_PAYLOAD_TOO_LARGE = "413 Payload Too Large";
static const char* ERR_HTTP_SERVICE_UNAVAILABLE = "503 Service Unavailable";

static const int MAX_UNCOMPRESSED_SIZE = 500;
static const int MAX_REQUEST_BODY_SIZE = 64 * 1024 * 1024;
char WebProcessor::m_serverAuthToken[3][TOKEN_SIZE];

static void GenerateSecureToken(char* token)
{
	// 1 byte = 2 hex characters.
	// For a token string of size TOKEN_SIZE (including \0), we need half that many random bytes.
	constexpr size_t BYTES_NEEDED = (TOKEN_SIZE - 1) / 2;

	unsigned char randBytes[BYTES_NEEDED];
	if (RAND_bytes(randBytes, static_cast<int>(BYTES_NEEDED)) == 1)
	{
		for (size_t i = 0; i < BYTES_NEEDED; ++i)
		{
			sprintf(&token[i * 2], "%02x", randBytes[i]);
		}

		token[TOKEN_SIZE - 1] = '\0';
		return;
	}

	try
	{
		std::random_device rd;
		std::uniform_int_distribution<unsigned int> dist(0, 0xFF);
		for (size_t i = 0; i < BYTES_NEEDED; ++i)
		{
			sprintf(&token[i * 2], "%02x", dist(rd));
		}
	}
	catch (const std::exception& ex)
	{
		error("Could not generate secure authentication token: %s", ex.what());
		exit(1);
	}
	token[TOKEN_SIZE - 1] = '\0';
}

//*****************************************************************
// WebProcessor

void WebProcessor::Init()
{
	if (m_serverAuthToken[0][0] != 0)
	{
		// already initialized
		return;
	}

	for (size_t j = uaControl; j <= uaAdd; ++j)
	{
		GenerateSecureToken(m_serverAuthToken[j]);
	}
}

void WebProcessor::Execute()
{
	m_gzip =false;
	m_userAccess = uaControl;
	m_authInfo[0] = '\0';
	m_authInfoFromUi = false;
	m_uiClient = false;
	m_authInfoFromUrl = false;
	m_cookieHeader.clear();
	m_forwardedProto.clear();
	m_contentType.clear();

	ParseHeaders();
	m_bodyPending = m_httpMethod == hmPost && m_contentLen > 0;

	if (!ParseUrl())
	{
		return;
	}

	if (!strncmp(m_url, "/logout", 7) && (m_url[7] == '\0' || m_url[7] == '?'))
	{
		if (m_httpMethod != hmPost || !CheckCredentials())
		{
			SendAuthResponse();
			return;
		}
		SendLogoutResponse();
		return;
	}

	if (m_httpMethod == hmPost && m_contentLen <= 0)
	{
		error("Invalid-request: content length is 0");
		return;
	}

	if (m_httpMethod == hmPost && m_contentLen > MAX_REQUEST_BODY_SIZE)
	{
		SendErrorResponse(ERR_HTTP_PAYLOAD_TOO_LARGE, true);
		return;
	}

	if (m_httpMethod == hmOptions)
	{
		SendOptionsResponse();
		return;
	}

	m_rpcRequest = XmlRpcProcessor::IsRpcRequest(m_url);
	if (g_Options->GetFormAuth() && (!m_rpcRequest || m_uiClient) && !m_authInfoFromUi)
	{
		m_authInfo[0] = '\0';
	}

	if (!strncmp(m_url, "/jsonprpc", 9) && !m_authInfoFromUrl && !m_authInfoFromUi)
	{
		m_authInfo[0] = '\0';
	}
	m_authorized = CheckCredentials();

	if ((!g_Options->GetFormAuth() || m_rpcRequest) && !m_authorized)
	{
		SendAuthResponse();
		return;
	}

	// Only RPC requests use the body; other POSTs are rejected by Dispatch() and their body is drained by the caller.
	if (m_httpMethod == hmPost && m_rpcRequest)
	{
		if (!strncasecmp(m_contentType.c_str(), "application/x-www-form-urlencoded", 33) ||
			!strncasecmp(m_contentType.c_str(), "multipart/form-data", 19) ||
			!strncasecmp(m_contentType.c_str(), "text/plain", 10))
		{
			SendErrorResponse(ERR_HTTP_BAD_REQUEST, true);
			return;
		}

		m_request.resize(m_contentLen);

		if (!m_connection->Recv(m_request.data(), m_contentLen))
		{
			error("Invalid-request: could not read data");
			return;
		}
		m_bodyPending = false;
		debug("Request=%s", m_request.c_str());
	}

	debug("request received from %s", m_connection->GetRemoteAddr());

	Dispatch();
}

void WebProcessor::DiscardUnreadBody()
{
	// Closing a socket with unread input can reset the connection and discard the reply still queued for the client.
	char buffer[4096];
	int remaining = m_contentLen;
	while (remaining > 0)
	{
		const int chunk = std::min(remaining, static_cast<int>(sizeof(buffer)));
		if (!m_connection->Recv(buffer, chunk))
		{
			return;
		}
		remaining -= chunk;
	}
	m_bodyPending = false;
}

void WebProcessor::ParseHeaders()
{
	// reading http header
	char buffer[1024];
	m_contentLen = 0;
	while (char* p = m_connection->ReadLine(buffer, sizeof(buffer), nullptr))
	{
		if (char* pe = strrchr(p, '\r')) *pe = '\0';
		debug("header=%s", p);
		if (!strncasecmp(p, "Content-Length: ", 16))
		{
			m_contentLen = static_cast<int>(WebUtil::ParseContentLength(p + 16, MAX_REQUEST_BODY_SIZE));
		}
		else if (!strncasecmp(p, "X-Authorization: Basic ", 23) && !m_authInfoFromUi)
		{
			// The web-interface credentials win over the browser's cached HTTP auth.
			char* authInfo64 = p + 23;
			if (strlen(authInfo64) > sizeof(m_authInfo))
			{
				error("Invalid-request: auth-info too big");
				return;
			}
			m_authInfo[WebUtil::DecodeBase64(authInfo64, 0, m_authInfo)] = '\0';
			m_authInfoFromUi = true;
		}
		else if (!strncasecmp(p, "Authorization: Basic ", 21) && Util::EmptyStr(m_authInfo))
		{
			char* authInfo64 = p + 21;
			if (strlen(authInfo64) > sizeof(m_authInfo))
			{
				error("Invalid-request: auth-info too big");
				return;
			}
			m_authInfo[WebUtil::DecodeBase64(authInfo64, 0, m_authInfo)] = '\0';
		}
		else if (!strncasecmp(p, "Accept-Encoding: ", 17))
		{
			m_gzip = strstr(p, "gzip");
		}
		else if (!strncasecmp(p, "Cookie: ", 8))
		{
			// Kept whole: browsers may send several Auth-Token cookies for stale paths.
			m_cookieHeader = p + 8;
		}
		else if (!strncasecmp(p, "X-Forwarded-For: ", 17))
		{
			m_forwardedFor = p + 17;
		}
		else if (!strncasecmp(p, "X-Forwarded-Proto: ", 19))
		{
			m_forwardedProto = p + 19;
		}
		else if (!strncasecmp(p, "X-NZBGet-Client: ", 17))
		{
			m_uiClient = !strcasecmp(p + 17, "nzbget-webui");
		}
		else if (!strncasecmp(p, "If-None-Match: ", 15))
		{
			m_oldETag = p + 15;
		}
		else if (!strncasecmp(p, "Connection: keep-alive", 22))
		{
			m_keepAlive = true;
		}
		else if (!strncasecmp(p, "Content-Type: ", 14))
		{
			m_contentType = p + 14;
		}
		else if (*p == '\0')
		{
			break;
		}
	}

	debug("URL=%s", *m_url);
}

bool WebProcessor::ParseUrl()
{
	// remove subfolder "nzbget" from the path (if exists)
	// http://localhost:6789/nzbget/username:password/jsonrpc -> http://localhost:6789/username:password/jsonrpc
	if (!strncmp(m_url, "/nzbget/", 8))
	{
		m_url = CString(m_url + 7);
	}
	// http://localhost:6789/nzbget -> http://localhost:6789
	if (!strcmp(m_url, "/nzbget"))
	{
		SendRedirectResponse(BString<1024>("%s/", *m_url));
		return false;
	}

	// authorization via URL in format:
	// http://localhost:6789/username:password/jsonrpc
	// an empty request target has no byte at m_url + 1 to search from
	char* pauth1 = m_url.Empty() ? nullptr : strchr(m_url + 1, ':');
	char* pauth2 = m_url.Empty() ? nullptr : strchr(m_url + 1, '/');
	if (pauth1 && pauth1 < pauth2)
	{
		char* pstart = m_url + 1;
		char* pend = pauth2;
		int len = std::min((int)(pend - pstart), (int)sizeof(m_authInfo) - 1);
		strncpy(m_authInfo, pstart, len);
		m_authInfo[len] = '\0';
		WebUtil::UrlDecode(m_authInfo);
		m_url = CString(pend);
		m_authInfoFromUrl = true;
	}

	debug("Final URL=%s", *m_url);

	return true;
}

bool WebProcessor::CheckCredentials()
{
	if (!Util::EmptyStr(g_Options->GetControlPassword()) &&
		!(!Util::EmptyStr(g_Options->GetAuthorizedIp()) && IsAuthorizedIp(m_connection->GetRemoteAddr())))
	{
		if (Util::EmptyStr(m_authInfo))
		{
			// Authorization via X-Auth-Token
			return CheckAuthToken();
		}

		// Authorization via username:password
		char* pw = strchr(m_authInfo, ':');
		if (pw) *pw++ = '\0';

		if ((Util::EmptyStr(g_Options->GetControlUsername()) ||
			 !strcmp(m_authInfo, g_Options->GetControlUsername())) &&
			pw && !strcmp(pw, g_Options->GetControlPassword()))
		{
			m_userAccess = uaControl;
		}
		else if (!Util::EmptyStr(g_Options->GetRestrictedUsername()) &&
			!strcmp(m_authInfo, g_Options->GetRestrictedUsername()) &&
			pw && !strcmp(pw, g_Options->GetRestrictedPassword()))
		{
			m_userAccess = uaRestricted;
		}
		else if (!Util::EmptyStr(g_Options->GetAddUsername()) &&
			!strcmp(m_authInfo, g_Options->GetAddUsername()) &&
			pw && !strcmp(pw, g_Options->GetAddPassword()))
		{
			m_userAccess = uaAdd;
		}
		else
		{
			warn("Request received on port %i from %s%s, but username (%s) or password invalid",
				g_Options->GetControlPort(), m_connection->GetRemoteAddr(),
				!m_forwardedFor.Empty() ? (char*)BString<1024>(" (forwarded for: %s)", *m_forwardedFor) : "",
				m_authInfo);
			return false;
		}
	}

	return true;
}

bool WebProcessor::CheckAuthToken()
{
	if (!g_Options->GetFormAuth() || !strncmp(m_url, "/jsonprpc", 9))
	{
		return false;
	}

	// Accept any valid token: a stale cookie must not shadow a fresh one.
	const char* p = m_cookieHeader.c_str();
	while ((p = strstr(p, "Auth-Token=")) != nullptr)
	{
		p += 11;
		const char* end = strchr(p, ';');
		const size_t len = end ? (size_t)(end - p) : strlen(p);
		if (len > 0 && len < TOKEN_SIZE)
		{
			for (int j = uaControl; j <= uaAdd; j++)
			{
				if (len == strlen(m_serverAuthToken[j]) && !strncmp(p, m_serverAuthToken[j], len))
				{
					m_userAccess = (EUserAccess)j;
					return true;
				}
			}
		}
	}

	return false;
}

bool WebProcessor::IsSecureConnection()
{
	if (m_connection->GetTls())
	{
		return true;
	}

	// A reverse proxy may terminate TLS: trust the forwarded protocol for the cookie flag
	// only if the request originated from a trusted source (loopback or AuthorizedIP).
	if (!m_forwardedProto.empty())
	{
		const char* remoteIp = m_connection->GetRemoteAddr();
		const bool trustedProxy = remoteIp && (!strcmp(remoteIp, "127.0.0.1") ||
											   !strcmp(remoteIp, "::1") ||
											   !strcmp(remoteIp, "localhost") ||
											   (!Util::EmptyStr(g_Options->GetAuthorizedIp()) && IsAuthorizedIp(remoteIp)));
		if (trustedProxy)
		{
			const char* proto = m_forwardedProto.c_str();
			return !strncasecmp(proto, "https", 5) &&
				   (proto[5] == '\0' || proto[5] == ',' || proto[5] == ' ');
		}
	}

	return false;
}

bool WebProcessor::IsAuthorizedIp(const char* remoteAddr)
{
	const char* remoteIp = m_connection->GetRemoteAddr();

	// split option AuthorizedIP into tokens and check each token
	bool authorized = false;
	Tokenizer tok(g_Options->GetAuthorizedIp(), ",;");
	while (const char* ip = tok.Next())
	{
		WildMask mask(ip);
		if (mask.Match(remoteIp))
		{
			authorized = true;
			break;
		}
	}

	return authorized;
}

void WebProcessor::Dispatch()
{
	if (m_url[0] != '/')
	{
		SendErrorResponse(ERR_HTTP_BAD_REQUEST, true);
		return;
	}

	if (m_rpcRequest)
	{
		XmlRpcProcessor processor;
		processor.SetRequest(m_request.data());
		processor.SetHttpMethod(m_httpMethod == hmGet ? XmlRpcProcessor::hmGet : XmlRpcProcessor::hmPost);
		processor.SetUserAccess((XmlRpcProcessor::EUserAccess)m_userAccess);
		processor.SetUrl(m_url);
		processor.Execute();
		SendBodyResponse(processor.GetResponse(), strlen(processor.GetResponse()), processor.GetContentType(), processor.IsSafeMethod());
		return;
	}

	if (m_httpMethod != hmGet)
	{
		SendErrorResponse(ERR_HTTP_BAD_REQUEST, true);
		return;
	}

	// for security reasons we allow only characters "0..9 A..Z a..z . - + _ / ?" in the URLs
	// we also don't allow ".." in the URLs
	for (char *p = m_url; *p; p++)
	{
		if (!((*p >= '0' && *p <= '9') || (*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') ||
			*p == '.' || *p == '-' || *p == '+' || *p == '?' || *p == '_' || *p == '/') || (*p == '.' && p[1] == '.'))
		{
			SendErrorResponse(ERR_HTTP_NOT_FOUND, true);
			return;
		}
	}

	if (!strncmp(m_url, "/extensions/", 12))
	{
		if (!m_authorized)
		{
			SendAuthResponse();
			return;
		}

		const auto& scriptDirs = g_Options->GetScriptDirPaths();
		if (scriptDirs.empty())
		{
			SendErrorResponse(ERR_HTTP_SERVICE_UNAVAILABLE, true);
			return;
		}

		// URL format: /extensions/{extname}/{path}
		// maps to: {ScriptDir}/{extname}/{path}
		std::string_view extUrl = m_url + 12;
		auto slash = extUrl.find('/');
		// reject missing path separator and reject absolute extUrl (e.g. //etc/passwd)
		if (slash == std::string_view::npos || slash == 0)
		{
			SendErrorResponse(ERR_HTTP_NOT_FOUND, false);
			return;
		}

		bool found = false;
		for (const auto& scriptDir : scriptDirs)
		{
			fs::path filePath = scriptDir / extUrl;
			fs::error_code ec;
			auto resolvedDir = fs::canonical(scriptDir, ec);
			if (ec) continue;

			auto resolvedPath = fs::canonical(filePath, ec);
			if (ec) continue;

			auto rel = resolvedPath.lexically_relative(resolvedDir);
			if (rel.empty() || rel.native().front() == '.') continue;

			CharBuffer body;
			std::string filePathStr = fs::u8string(resolvedPath);
			if (FileSystem::LoadFileIntoBuffer(filePathStr.c_str(), body, true))
			{
				const char* contentType = DetectContentType(filePathStr.c_str());
				int len = body.Size() - 1;
				SendBodyResponse(body, len, contentType, true);
				found = true;
				break;
			}
		}

		if (!found)
		{
			SendErrorResponse(ERR_HTTP_NOT_FOUND, false);
		}
		return;
	}

	// Without WebDir the web-interface comes from the copy built into the program (EMBED_WEBUI);
	// a build without it has nothing to serve.
	if (Util::EmptyStr(g_Options->GetWebDir()) && !EmbeddedWebUi::IsAvailable())
	{
		SendErrorResponse(ERR_HTTP_SERVICE_UNAVAILABLE, true);
		return;
	}

	if (!strncmp(m_url, "/combined.", 10) && strchr(m_url, '?'))
	{
		SendMultiFileResponse();
	}
	else
	{
		SendSingleFileResponse();
	}
}

void WebProcessor::SendAuthResponse()
{
	const char* AUTH_RESPONSE_HEADER =
		"HTTP/1.1 401 Unauthorized\r\n"
		"%s"
		"Connection: %s\r\n"
		"Content-Type: text/plain\r\n"
		"Content-Length: 0\r\n"
		"Server: nzbget-%s\r\n"
		"\r\n";

	// Form-authentication: no basic-auth challenge for browsers, but keep it for RPC clients.
	const bool sendChallenge = !g_Options->GetFormAuth() || !m_uiClient;
	BString<1024> responseHeader(AUTH_RESPONSE_HEADER,
		sendChallenge ? "WWW-Authenticate: Basic realm=\"NZBGet\"\r\n" : "",
		m_keepAlive ? "keep-alive" : "close", Util::VersionRevision());

	// Send the response answer
	debug("ResponseHeader=%s", *responseHeader);
	m_connection->Send(responseHeader, responseHeader.Length());
}

void WebProcessor::SendLogoutResponse()
{
	const char* secureCookie = IsSecureConnection() ? "; Secure" : "";
	std::string responseHeader = std::format(
		"HTTP/1.1 200 OK\r\n"
		"Connection: {}\r\n"
		"Cache-Control: no-store\r\n"
		"Set-Cookie: Auth-Type={}; SameSite=Lax; Path=/{}\r\n"
		"Set-Cookie: Auth-Type=; Max-Age=0; Path=/xmlrpc\r\n"
		"Set-Cookie: Auth-Token=; Max-Age=0; HttpOnly; SameSite=Lax; Path=/{}\r\n"
		"Set-Cookie: Auth-Token=; Max-Age=0; HttpOnly; SameSite=Lax; Path=/jsonrpc{}\r\n"
		"Set-Cookie: Auth-Token=; Max-Age=0; HttpOnly; SameSite=Lax; Path=/xmlrpc{}\r\n"
		"Content-Type: text/plain\r\n"
		"Content-Length: 0\r\n"
		"Server: nzbget-{}\r\n"
		"\r\n",
		m_keepAlive ? "keep-alive" : "close",
		g_Options->GetFormAuth() ? "form" : "http",
		secureCookie, secureCookie, secureCookie, secureCookie,
		Util::VersionRevision());

	// Send the response answer
	debug("ResponseHeader=%s", responseHeader.c_str());
	m_connection->Send(responseHeader.data(), responseHeader.length());
}

void WebProcessor::SendOptionsResponse()
{
	const char* OPTIONS_RESPONSE_HEADER =
		"HTTP/1.1 200 OK\r\n"
		"Connection: %s\r\n"
		//"Content-Type: plain/text\r\n"
		"Content-Length: 0\r\n"
		"Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
		"Access-Control-Max-Age: 86400\r\n"
		"Access-Control-Allow-Headers: Content-Type, Authorization, X-NZBGet-Client\r\n"
		"Server: nzbget-%s\r\n"
		"\r\n";
	BString<1024> responseHeader(OPTIONS_RESPONSE_HEADER,
		m_keepAlive ? "keep-alive" : "close", Util::VersionRevision());

	// Send the response answer
	debug("ResponseHeader=%s", *responseHeader);
	m_connection->Send(responseHeader, responseHeader.Length());
}

void WebProcessor::SendErrorResponse(const char* errCode, bool printWarning)
{
	const char* RESPONSE_HEADER =
		"HTTP/1.1 %s\r\n"
		"Connection: %s\r\n"
		"Content-Length: %i\r\n"
		"Content-Type: text/html\r\n"
		"Server: nzbget-%s\r\n"
		"\r\n";

	if (printWarning)
	{
		warn("Web-Server: %s, Resource: %s", errCode, *m_url);
	}

	BString<1024> responseBody("<html><head><title>%s</title></head><body>Error: %s</body></html>",
		errCode, errCode);
	int pageContentLen = responseBody.Length();

	BString<1024> responseHeader(RESPONSE_HEADER, errCode,
		m_keepAlive ? "keep-alive" : "close",
		pageContentLen, Util::VersionRevision());

	// Send the response answer
	m_connection->Send(responseHeader, responseHeader.Length());
	m_connection->Send(responseBody, pageContentLen);
}

void WebProcessor::SendRedirectResponse(const char* url)
{
	const char* REDIRECT_RESPONSE_HEADER =
		"HTTP/1.1 301 Moved Permanently\r\n"
		"Location: %s\r\n"
		"Connection: %s\r\n"
		"Content-Length: 0\r\n"
		"Server: nzbget-%s\r\n"
		"\r\n";
	BString<1024> responseHeader(REDIRECT_RESPONSE_HEADER, url,
		m_keepAlive ? "keep-alive" : "close", Util::VersionRevision());

	// Send the response answer
	debug("ResponseHeader=%s", *responseHeader);
	m_connection->Send(responseHeader, responseHeader.Length());
}

// eTag: ETag to use (with quotes); nullptr to compute one from the body.
// bodyGzipped: body is already a gzip stream, sent with "Content-Encoding: gzip" as it is
// (only passed when the client accepts gzip).
void WebProcessor::SendBodyResponse(const char* body, int bodyLen, const char* contentType, bool cachable,
									const char* eTag, bool bodyGzipped)
{
	const char* RESPONSE_HEADER =
		"HTTP/1.1 %s\r\n"
		"Connection: %s\r\n"
		"Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
		"Access-Control-Max-Age: 86400\r\n"
		"Access-Control-Allow-Headers: Content-Type, Authorization, X-NZBGet-Client\r\n"
		"Set-Cookie: Auth-Type=%s; SameSite=Lax; Path=/%s\r\n"
		"%s"
		"Content-Length: %i\r\n"
		"%s"					// Content-Type: xxx
		"%s"					// Content-Encoding: gzip
		"%s"					// ETag
		"Server: nzbget-%s\r\n"
		"\r\n";

	BString<1024> eTagHeader;
	bool unchanged = false;

	if (cachable)
	{
		BString<1024> newETag;

		if (eTag)
		{
			newETag = eTag;
		}
		else
		{
			size_t hash = m_hasher(body);
			newETag.Format("\"%zx\"", hash);
		}

		unchanged = m_oldETag && !strcmp(newETag, m_oldETag);
		if (unchanged)
		{
			body = "";
			bodyLen = 0;
		}
		eTagHeader.Format("Cache-Control: no-cache\r\nETag: %s\r\n", *newETag);
	}

#ifndef DISABLE_GZIP
	CharBuffer gbuf;
	// an unchanged response (304) has no body, so there is nothing gzipped to announce
	bool gzip = bodyGzipped ? !unchanged : m_gzip && bodyLen > MAX_UNCOMPRESSED_SIZE;
	if (gzip && !bodyGzipped)
	{
		uint32 outLen = ZLib::GZipLen(bodyLen);
		gbuf.Reserve(outLen);
		int gzippedLen = ZLib::GZip(body, bodyLen, *gbuf, outLen);
		if (gzippedLen > 0 && gzippedLen < bodyLen)
		{
			body = gbuf;
			bodyLen = gzippedLen;
		}
		else
		{
			gzip = false;
		}
	}
#else
	// builds without zlib store the built-in files uncompressed, so a gzipped body is not passed here
	bool gzip = bodyGzipped && !unchanged;
#endif

	BString<1024> contentTypeHeader;
	if (contentType)
	{
		contentTypeHeader.Format("Content-Type: %s\r\n", contentType);
	}

	const char* secureCookie = IsSecureConnection() ? "; Secure" : "";
	std::string authTokenHeader;
	if (g_Options->GetFormAuth())
	{
		if (!m_authorized || !Util::EmptyStr(m_authInfo))
		{
			authTokenHeader = std::format("Set-Cookie: Auth-Token={}; HttpOnly; SameSite=Lax; Path=/{}\r\n",
				m_authorized ? m_serverAuthToken[m_userAccess] : "", secureCookie);
		}
	}
	else
	{
		authTokenHeader = std::format(
			"Set-Cookie: Auth-Token=; Max-Age=0; HttpOnly; SameSite=Lax; Path=/{}\r\n"
			"Set-Cookie: Auth-Token=; Max-Age=0; HttpOnly; SameSite=Lax; Path=/jsonrpc{}\r\n"
			"Set-Cookie: Auth-Token=; Max-Age=0; HttpOnly; SameSite=Lax; Path=/xmlrpc{}\r\n",
			secureCookie, secureCookie, secureCookie);
	}
	BString<1024> responseHeader(RESPONSE_HEADER,
		unchanged ? ERR_HTTP_NOT_MODIFIED : ERR_HTTP_OK,
		m_keepAlive ? "keep-alive" : "close",
		g_Options->GetFormAuth() ? "form" : "http",
		secureCookie,
		authTokenHeader.c_str(),
		bodyLen,
		*contentTypeHeader,
		gzip ? "Content-Encoding: gzip\r\n" : "",
		cachable ? *eTagHeader : "",
		Util::VersionRevision());

	debug("[%s] (%s) %s", *m_url, *m_oldETag, *responseHeader);

	// Send the request answer
	m_connection->Send(responseHeader, responseHeader.Length());
	m_connection->Send(body, bodyLen);
}

// Removes the parts of index.html that are only for release builds (or only for debug builds).
// Debug builds load the scripts one by one instead of the combined file, which makes debugging easier.
#ifdef DEBUG
static void PrepareHtmlForDebug(char* html)
{
	Util::ReduceStr(html, "<!-- %if-debug%", "");
	Util::ReduceStr(html, "<!-- %if-not-debug% -->", "<!--");
	Util::ReduceStr(html, "<!-- %end% -->", "-->");
	Util::ReduceStr(html, "%end% -->", "");
}
#endif

bool WebProcessor::LoadWebFile(const char* relPath, std::string& content)
{
	// 1. WebDir on disk: installed packages and local changes to the web-interface keep working as before.
	if (!Util::EmptyStr(g_Options->GetWebDir()))
	{
		BString<1024> diskFilename("%s%c%s", g_Options->GetWebDir(), PATH_SEPARATOR, relPath);
		CharBuffer body;
		if (FileSystem::LoadFileIntoBuffer(diskFilename, body, true))
		{
			content.assign(body, body.Size() - 1);
			return true;
		}
	}

	// 2. The copy built into the program, for files that are not in WebDir.
	const EmbeddedWebUi::Asset* asset = EmbeddedWebUi::FindWebFile(relPath);
	return asset && EmbeddedWebUi::Unpack(*asset, content);
}

void WebProcessor::SendSingleFileResponse()
{
	const char *defRes = "";
	if (m_url[strlen(m_url)-1] == '/')
	{
		// default file in directory (if not specified) is "index.html"
		defRes = "index.html";
	}

	// m_url starts with '/' (checked in Dispatch); the path is relative to the web-interface folder
	BString<1024> relPath("%s%s", m_url + 1, defRes);

	debug("serving file: %s", *relPath);

	// 1. WebDir on disk: installed packages and local changes to the web-interface keep working as before.
	if (!Util::EmptyStr(g_Options->GetWebDir()))
	{
		BString<1024> filename("%s%s%s", g_Options->GetWebDir(), *m_url, defRes);

		CharBuffer body;
		if (FileSystem::LoadFileIntoBuffer(filename, body, true))
		{
			const char* contentType = DetectContentType(filename);
			int len = body.Size() - 1;

#ifdef DEBUG
			if (contentType && !strcmp(contentType, "text/html"))
			{
				PrepareHtmlForDebug(body);
				len = strlen(body);
			}
#endif

			SendBodyResponse(body, len, contentType, true);
			return;
		}
	}

	// 2. The copy built into the program, for files that are not in WebDir (or when WebDir is empty).
	if (const EmbeddedWebUi::Asset* asset = EmbeddedWebUi::FindWebFile(*relPath))
	{
		SendEmbeddedFileResponse(*asset);
		return;
	}

	// do not print warnings "404 not found" for certain files
	bool ignorable = !strcmp(relPath, "package-info.json") || !strcmp(relPath, "favicon.ico") ||
					 !strncmp(relPath, "apple-touch-icon", 16);

	SendErrorResponse(ERR_HTTP_NOT_FOUND, !ignorable);
}

void WebProcessor::SendEmbeddedFileResponse(const EmbeddedWebUi::Asset& asset)
{
	const char* contentType = DetectContentType(asset.path);
	const std::string eTag = std::format("\"{}\"", asset.etag);

	bool sendStored = asset.gzipped && m_gzip;
#ifdef DEBUG
	// index.html is changed for debug builds before it is sent, so it is unpacked
	if (contentType && !strcmp(contentType, "text/html"))
	{
		sendStored = false;
	}
#endif

	if (sendStored)
	{
		// The stored gzip stream is exactly what a browser accepts with "Content-Encoding: gzip":
		// no unpacking and no compression at run time.
		SendBodyResponse(reinterpret_cast<const char*>(asset.data), static_cast<int>(asset.size), contentType, true,
						 eTag.c_str(), true);
		return;
	}

	std::string body;
	if (!EmbeddedWebUi::Unpack(asset, body))
	{
		error("Web-Server: could not unpack the built-in file %s", asset.path);
		SendErrorResponse(ERR_HTTP_NOT_FOUND, false);
		return;
	}

#ifdef DEBUG
	if (contentType && !strcmp(contentType, "text/html"))
	{
		PrepareHtmlForDebug(body.data());
		body.resize(strlen(body.c_str()));
	}
#endif

	SendBodyResponse(body.data(), static_cast<int>(body.size()), contentType, true, eTag.c_str(), false);
}

void WebProcessor::SendMultiFileResponse()
{
	debug("serving multiple files: %s", *m_url);

	StringBuilder response;
	char* filelist = strchr(m_url, '?');
	*filelist++ = '\0';

	Tokenizer tok(filelist, "+");
	while (const char* filename = tok.Next())
	{
		// each file from WebDir if it is there, else from the copy built into the program
		std::string content;
		if (!LoadWebFile(filename, content))
		{
			warn("Web-Server: %s, Resource: /%s", ERR_HTTP_NOT_FOUND, filename);
			SendErrorResponse(ERR_HTTP_NOT_FOUND, false);
			return;
		}

		response.Append(content.c_str());
	}

	SendBodyResponse(response, response.Length(), DetectContentType(m_url), true);
}

const char* WebProcessor::DetectContentType(const char* filename)
{
	if (const char *ext = strrchr(filename, '.'))
	{
		if (!strcasecmp(ext, ".css"))
		{
			return "text/css";
		}
		else if (!strcasecmp(ext, ".html"))
		{
			return "text/html";
		}
		else if (!strcasecmp(ext, ".js"))
		{
			return "application/javascript";
		}
		else if (!strcasecmp(ext, ".png"))
		{
			return "image/png";
		}
		else if (!strcasecmp(ext, ".jpeg"))
		{
			return "image/jpeg";
		}
		else if (!strcasecmp(ext, ".gif"))
		{
			return "image/gif";
		}
		else if (!strcasecmp(ext, ".svg"))
		{
			return "image/svg+xml";
		}
		else if (!strcasecmp(ext, ".json"))
		{
			return "application/json";
		}
	}
	return nullptr;
}
