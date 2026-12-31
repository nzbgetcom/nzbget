/*
 *  This file is part of nzbget. See <https://nzbget.com>.
 *
 *  Copyright (C) 2012-2019 Andrey Prygunkov <hugbug@users.sourceforge.net>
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
#include "WebDownloader.h"

#include <algorithm>
#include <format>
#include <limits>
#include <string>

#include "AsyncRuntime.h"
#include "FileSystem.h"
#include "Log.h"
#include "NetworkComponent.h"
#include "Options.h"
#include "Url.h"
#include "Util.h"
#include "WorkState.h"
#include "http/HttpClient.h"

namespace
{

network::CertVerification MapCertVerification(unsigned int level) noexcept
{
	switch (level)
	{
		case Options::ECertVerifLevel::cvNone:
			return network::CertVerification::None;
		case Options::ECertVerifLevel::cvMinimal:
			return network::CertVerification::Minimal;
		case Options::ECertVerifLevel::cvStrict:
		default:
			return network::CertVerification::Strict;
	}
}

WebDownloader::EStatus MapNetworkError(network::Error err) noexcept
{
	switch (err)
	{
		case network::Error::DiskWriteFailed:
			return WebDownloader::adFatalError;
		case network::Error::ResolveFailed:
		case network::Error::ConnectFailed:
		case network::Error::TlsHandshakeFailed:
		case network::Error::Timeout:
		case network::Error::ConnectionLost:
			return WebDownloader::adConnectError;
		default:
			return WebDownloader::adFailed;
	}
}

} // namespace

WebDownloader::WebDownloader()
{
	debug("Creating WebDownloader");

	SetLastUpdateTimeNow();
}

void WebDownloader::SetUrl(const char* url)
{
	m_url = WebUtil::UrlEncode(url);
}

void WebDownloader::SetStatus(EStatus status)
{
	m_status = status;
	Notify(nullptr);
}

void WebDownloader::SetLastUpdateTimeNow()
{
	m_lastUpdateTime = Util::CurrentTime();
}

std::shared_ptr<network::http::HttpClient> WebDownloader::ResolveHttpClient() const
{
	if (m_httpClient)
	{
		return m_httpClient;
	}

	if (AsyncRuntime* runtime = g_App.load())
	{
		return runtime->GetComponent<network::NetworkComponent>().GetHttpClient();
	}

	return nullptr;
}

void WebDownloader::Run()
{
	debug("Entering WebDownloader-loop");

	SetStatus(adRunning);

	int remainedDownloadRetries = g_Options->GetUrlRetries() > 0 ? g_Options->GetUrlRetries() : 1;
	int remainedConnectRetries = remainedDownloadRetries > 10 ? remainedDownloadRetries : 10;
	if (!m_retry)
	{
		remainedDownloadRetries = 1;
		remainedConnectRetries = 1;
	}

	EStatus Status = adFailed;

	while (!IsStopped() && remainedDownloadRetries > 0 && remainedConnectRetries > 0)
	{
		SetLastUpdateTimeNow();

		Status = DownloadWithRedirects(5);

		if ((((Status == adFailed) && (remainedDownloadRetries > 1)) ||
			((Status == adConnectError) && (remainedConnectRetries > 1)))
			&& !IsStopped() && !(!m_force && g_WorkState->GetPauseDownload()))
		{
			detail("Waiting %i sec to retry", g_Options->GetUrlInterval());
			int msec = 0;
			while (!IsStopped() && (msec < g_Options->GetUrlInterval() * 1000) &&
				!(!m_force && g_WorkState->GetPauseDownload()))
			{
				Util::Sleep(100);
				msec += 100;
			}
		}

		if (IsStopped() || (!m_force && g_WorkState->GetPauseDownload()))
		{
			Status = adRetry;
			break;
		}

		if (Status == adFinished || Status == adFatalError || Status == adNotFound)
		{
			break;
		}

		if (Status != adConnectError)
		{
			remainedDownloadRetries--;
		}
		else
		{
			remainedConnectRetries--;
		}
	}

	if (Status != adFinished && Status != adRetry)
	{
		Status = adFailed;
	}

	if (Status == adFailed)
	{
		if (IsStopped())
		{
			detail("Download %s cancelled", *m_infoName);
		}
		else
		{
			error("Download %s failed", *m_infoName);
		}
	}

	if (Status == adFinished)
	{
		detail("Download %s completed", *m_infoName);
	}

	SetStatus(Status);

	debug("Exiting WebDownloader-loop");
}

WebDownloader::EStatus WebDownloader::Download()
{
	return DownloadWithRedirects(0);
}

WebDownloader::EStatus WebDownloader::DownloadWithRedirects(int maxRedirects)
{
	const std::string_view urlView = m_url ? std::string_view{*m_url} : std::string_view{};
	if (network::ParseUrl(urlView).has_error())
	{
		error("URL is not valid: %s", m_url ? *m_url : "");
		return adFatalError;
	}

	auto client = ResolveHttpClient();
	if (!client)
	{
		warn("URL %s: HTTP client is not available", *m_infoName);
		return adConnectError;
	}

	auto signal = std::make_shared<boost::asio::cancellation_signal>();
	{
		Guard guard(m_cancelMutex);
		if (IsStopped())
		{
			return adFailed;
		}
		m_activeClient = client;
		m_cancelSignal = signal;
	}

	m_outFile.Close();
	m_contentLen = -1;
	m_confirmedLength = false;
	m_originalFilename.Clear();

	detail("Downloading %s", *m_infoName);

	EStatus headStatus = adRunning;
	int64_t writtenLen = 0;

	struct FileBodySink final : network::http::BodySink
	{
		WebDownloader& owner;
		int64_t& written;

		FileBodySink(WebDownloader& ownerRef, int64_t& writtenRef)
			: owner{ownerRef}, written{writtenRef}
		{
		}

		network::Result<void> OnBody(std::string_view data) override
		{
			owner.SetLastUpdateTimeNow();
			size_t offset = 0;
			while (offset < data.size())
			{
				const size_t step = std::min(data.size() - offset,
					static_cast<size_t>(std::numeric_limits<int>::max()));
				if (!owner.Write(data.data() + offset, static_cast<int>(step)))
				{
					return network::Error::DiskWriteFailed;
				}
				offset += step;
				written += static_cast<int64_t>(step);
			}
			return {};
		}
	};

	FileBodySink fileSink{*this, writtenLen};

	network::http::RequestOptions requestOptions;
	requestOptions.certVerification = MapCertVerification(m_certVerifLevel);
#ifndef DISABLE_GZIP
	requestOptions.acceptGzip = true;
#else
	requestOptions.acceptGzip = false;
#endif
	requestOptions.maxRedirects = std::max(0, maxRedirects);
	requestOptions.userAgent = std::format("nzbget/{}", Util::VersionRevision());
	requestOptions.bodySink = &fileSink;
	requestOptions.onActivity = [this] { SetLastUpdateTimeNow(); };
	requestOptions.onRedirect = [](const std::string& from, const std::string& to)
	{
		detail("URL %s redirected to %s", from.c_str(), to.c_str());
	};
	requestOptions.onHead = [this, &headStatus](const network::http::Response& head) -> bool
	{
		SetLastUpdateTimeNow();
		if (head.status == 200)
		{
			for (const auto& [name, value] : head.headers)
			{
				const std::string line = name + ": " + value;
				debug("Header: %s", line.c_str());
				ProcessHeader(line.c_str());
			}
			return true;
		}

		if (head.status == 400 || head.status == 499)
		{
			warn("URL %s failed: HTTP %u", *m_infoName, head.status);
			headStatus = adConnectError;
		}
		else if (head.status == 404)
		{
			warn("URL %s failed: HTTP 404", *m_infoName);
			headStatus = adNotFound;
		}
		else if (head.status == 407)
		{
			warn("URL %s failed: HTTP 407 Proxy Authentication Required", *m_infoName);
			headStatus = adFailed;
		}
		else
		{
			warn("URL %s failed: HTTP %u", *m_infoName, head.status);
			headStatus = adFailed;
		}
		return false;
	};

	auto result = client->SyncGet(std::string{urlView}, std::chrono::milliseconds::zero(),
		std::move(requestOptions), signal);

	{
		Guard guard(m_cancelMutex);
		m_activeClient.reset();
		m_cancelSignal.reset();
	}

	m_outFile.Close();

	EStatus status = adRunning;
	if (IsStopped())
	{
		status = adFailed;
	}
	else if (result.has_error())
	{
		const network::Error err = result.error();
		if (err != network::Error::DiskWriteFailed)
		{
			warn("URL %s failed: %s", *m_infoName, network::ToString(err).data());
		}
		status = MapNetworkError(err);
	}
	else if (headStatus != adRunning)
	{
		status = headStatus;
	}
	else
	{
		if (writtenLen == 0)
		{
			if (!PrepareFile())
			{
				status = adFatalError;
			}
			else
			{
				m_outFile.Close();
				status = adFinished;
			}
		}
		else
		{
			status = adFinished;
		}
	}

	if (status != adFinished)
	{
		// Download failed, delete broken output file
		FileSystem::DeleteFile(m_outputFilename);
	}

	return status;
}

void WebDownloader::ProcessHeader(const char* line)
{
	if (!strncasecmp(line, "Content-Length:", 15))
	{
		if (const auto contentLen = WebUtil::ParseContentLength(line + 15))
		{
			m_contentLen = *contentLen;
			m_confirmedLength = true;
		}
	}
	else if (!strncasecmp(line, "Content-Disposition: ", 21))
	{
		ParseFilename(line);
	}
}

void WebDownloader::ParseFilename(const char* contentDisposition)
{
	CString filename = WebUtil::ParseContentDispositionFilename(contentDisposition);
	if (filename.Empty())
	{
		return;
	}

	m_originalFilename = FileSystem::BaseFileName(filename);

	debug("OriginalFilename: %s", *m_originalFilename);
}

bool WebDownloader::Write(const void* buffer, int len)
{
	if (!m_outFile.Active() && !PrepareFile())
	{
		return false;
	}

	return m_outFile.Write(buffer, len) > 0;
}

bool WebDownloader::PrepareFile()
{
	const char* filename = m_outputFilename;
	if (!m_outFile.Open(filename, DiskFile::omWrite))
	{
		error("Could not %s file %s", "create", filename);
		return false;
	}
	if (g_Options && g_Options->GetWriteBuffer() > 0)
	{
		m_outFile.SetWriteBuffer(g_Options->GetWriteBuffer() * 1024);
	}

	return true;
}

void WebDownloader::LogDebugInfo()
{
	info("      Web-Download: status=%i, LastUpdateTime=%s, filename=%s", m_status,
		*Util::FormatTime(m_lastUpdateTime.load()), FileSystem::BaseFileName(m_outputFilename));
}

void WebDownloader::Stop()
{
	debug("Trying to stop WebDownloader");
	Thread::Stop();

	std::shared_ptr<network::http::HttpClient> client;
	std::shared_ptr<boost::asio::cancellation_signal> signal;
	{
		Guard guard(m_cancelMutex);
		client = m_activeClient;
		signal = m_cancelSignal;
	}

	if (client && signal)
	{
		client->Cancel(std::move(signal));
	}

	debug("WebDownloader stopped successfully");
}
