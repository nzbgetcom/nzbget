/*
 *  This file is part of nzbget. See <https://nzbget.com>.
 *
 *  Copyright (C) 2012-2016 Andrey Prygunkov <hugbug@users.sourceforge.net>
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


#ifndef WEBDOWNLOADER_H
#define WEBDOWNLOADER_H

#include <atomic>
#include <memory>

#include <boost/asio/cancellation_signal.hpp>

#include "NString.h"
#include "Observer.h"
#include "Thread.h"
#include "FileSystem.h"
#include "Util.h"
#include "Options.h"

namespace network::http
{
class HttpClient;
}

class WebDownloader : public Thread, public Subject
{
public:
	enum EStatus
	{
		adUndefined,
		adRunning,
		adFinished,
		adFailed,
		adRetry,
		adNotFound,
		adRedirect,
		adConnectError,
		adFatalError
	};

	WebDownloader();
	EStatus GetStatus() { return m_status; }
	virtual void Run();
	virtual void Stop();
	EStatus Download();
	EStatus DownloadWithRedirects(int maxRedirects);
	void SetInfoName(const char* infoName) { m_infoName = infoName; }
	const char* GetInfoName() { return m_infoName; }
	void SetUrl(const char* url);
	const char* GetOutputFilename() { return m_outputFilename; }
	void SetOutputFilename(const char* outputFilename) { m_outputFilename = outputFilename; }
	time_t GetLastUpdateTime() { return m_lastUpdateTime; }
	void SetLastUpdateTimeNow();
	bool GetConfirmedLength() { return m_confirmedLength; }
	const char* GetOriginalFilename() { return m_originalFilename; }
	void SetForce(bool force) { m_force = force; }
	void SetRetry(bool retry) { m_retry = retry; }
	void SetCertVerifLevel(unsigned int level) { m_certVerifLevel = level; }
	void SetHttpClient(std::shared_ptr<network::http::HttpClient> client) { m_httpClient = std::move(client); }

	void LogDebugInfo();

protected:
	virtual void ProcessHeader(const char* line);

private:
	CString m_url;
	CString m_outputFilename;
	std::shared_ptr<network::http::HttpClient> m_httpClient;
	std::shared_ptr<network::http::HttpClient> m_activeClient;
	std::shared_ptr<boost::asio::cancellation_signal> m_cancelSignal;
	Mutex m_cancelMutex;
	EStatus m_status = adUndefined;
	std::atomic<time_t> m_lastUpdateTime{0};
	CString m_infoName;
	DiskFile m_outFile;
	int64_t m_contentLen = -1;
	bool m_confirmedLength = false;
	CString m_originalFilename;
	bool m_force = false;
	bool m_retry = true;
	unsigned int m_certVerifLevel = Options::ECertVerifLevel::cvStrict;

	void SetStatus(EStatus status);
	bool Write(const void* buffer, int len);
	bool PrepareFile();
	void ParseFilename(const char* contentDisposition);
	std::shared_ptr<network::http::HttpClient> ResolveHttpClient() const;
};

#endif
