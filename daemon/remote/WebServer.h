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


#ifndef WEBSERVER_H
#define WEBSERVER_H

#include "Connection.h"
#include "EmbeddedWebUi.h"
#include "NString.h"
#include <string>

inline constexpr int TOKEN_SIZE = 48 + 1;

class WebProcessor
{
public:
	enum EHttpMethod
	{
		hmPost,
		hmGet,
		hmOptions
	};

	static void Init();
	static void SendEarlyErrorResponse(Connection& connection, const char* errCode);
	void Execute();
	void SetConnection(Connection* connection) { m_connection = connection; }
	void SetUrl(const char* url) { m_url = url; }
	void SetHttpMethod(EHttpMethod httpMethod) { m_httpMethod = httpMethod; }
	bool GetKeepAlive() { return m_keepAlive; }
	// The request body was not consumed; it must be drained before the socket is closed.
	bool HasUnreadBody() const { return m_bodyPending; }
	void DiscardUnreadBody();

private:
	enum EUserAccess
	{
		uaControl,
		uaRestricted,
		uaAdd
	};

	Connection* m_connection = nullptr;
	std::string m_request;
	std::string m_cookieHeader;
	std::string m_contentType;
	std::string m_forwardedProto;
	std::string m_origin;
	std::string m_requestHeaders;
	CString m_url;
	CString m_oldETag;
	CString m_forwardedFor;
	std::hash<std::string> m_hasher;
	EHttpMethod m_httpMethod;
	EUserAccess m_userAccess;
	int64_t m_contentLen;
	bool m_rpcRequest = false;
	bool m_authorized;
	bool m_corsAllowed = false;
	bool m_gzip;
	bool m_authInfoFromUi = false;
	bool m_uiClient = false;
	bool m_keepAlive = false;
	bool m_bodyPending = false;
	bool m_authInfoFromUrl = false;
	char m_authInfo[256+1];
	static char m_serverAuthToken[3][TOKEN_SIZE];
	

	void Dispatch();
	void SendAuthResponse();
	void SendLogoutResponse();
	void SendOptionsResponse();
	void SendErrorResponse(const char* errCode, bool printWarning);
	void SendSingleFileResponse();
	void SendMultiFileResponse();
	void SendBodyResponse(const char* body, int bodyLen, const char* contentType, bool cachable,
						  const char* eTag = nullptr, bool bodyGzipped = false);
	// Sends a file of the web-interface built into the program (see EmbeddedWebUi.h).
	void SendEmbeddedFileResponse(const EmbeddedWebUi::Asset& asset);
	// Loads a file of the web-interface: from WebDir if it is there, else from the built-in copy.
	bool LoadWebFile(const char* relPath, std::string& content);
	void SendRedirectResponse(const char* url);
	std::string BuildCorsHeaders(bool preflight);
	const char* DetectContentType(const char* filename);
	bool IsAuthorizedIp(const char* remoteAddr);
	bool HasAmbientAuth();
	bool IsSecureConnection();
	const char* ParseHeaders();
	bool ParseUrl();
	bool CheckCredentials();
	bool CheckAuthToken();
};

#endif
