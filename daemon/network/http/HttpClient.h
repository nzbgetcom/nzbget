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

#ifndef NETWORK_HTTP_CLIENT_H
#define NETWORK_HTTP_CLIENT_H

#include <chrono>
#include <functional>
#include <memory>
#include <string>

#include <boost/asio/cancellation_signal.hpp>

#include "Dial.h"
#include "EndpointCache.h"
#include "HttpProxy.h"
#include "Network.h"
#include "TlsProvider.h"
#include "Parser.h"

namespace network
{

namespace http
{

struct HttpClientState;

/** Per-client transport settings; a request still supplies its own timeout. */
struct HttpOptions
{
	std::chrono::milliseconds connectTimeout{30000};
	std::chrono::milliseconds readTimeout{30000};
	std::chrono::milliseconds writeTimeout{30000};
	IPVersion ipVersion{IPVersion::Auto};
	ProxyConfig proxy{};
};

/** Per-request options; default-constructed values preserve strict minimal GET semantics. */
struct RequestOptions
{
	CertVerification certVerification{CertVerification::Strict};
	bool acceptGzip{false};
	int maxRedirects{5};
	std::string userAgent;
	/** Optional streaming sink for non-redirect response body; when null, body is collected into HttpResponse::body. */
	BodySink* bodySink{nullptr};
	/** Called once for the final (non-redirect) response head; returning false skips reading the body. */
	std::function<bool(const Response&)> onHead;
	/** Called whenever response bytes arrive. */
	std::function<void()> onActivity;
	/** Called when following a redirect (fromUrl, toUrl). */
	std::function<void(const std::string&, const std::string&)> onRedirect;
};

/** Resolves endpoints to a connected transport; production uses Dial, tests substitute a fake. */
using Dialer = std::function<Awaitable<Result<DialedTransport>>(Executor, Endpoints, Options,
	std::shared_ptr<ssl::context>)>;

/** Parsed head plus the decoded body. */
struct HttpResponse
{
	Response head;
	std::string body;
	std::string localAddress;
};

/**
 * Minimal HTTP/1.1 GET client. One instance per owner: after CancelAll() every
 * later request fails with Canceled, so a restarted component creates a new one.
 * Requests run on the client's executor, which must be single-threaded; Get must be awaited on it.
 */
class HttpClient final
{
public:
	HttpClient(Executor executor, std::shared_ptr<TlsProvider> tls, std::shared_ptr<EndpointCache> dns,
			   HttpOptions options = {}, Dialer dialer = {});

	/**
	 * Runs the request on the client's executor, following redirects.
	 * @param timeout bounds the whole request, redirects included; <= 0 disables it.
	 * The deadline does not interrupt a DNS lookup that has already started: the OS resolver is waited out.
	 * shortcut: bounded lookup needs a separate thread per lookup, upgrade if a stalled resolver hurts users.
	 * @param signal optional caller-owned handle for cancelling just this request.
	 */
	Awaitable<Result<HttpResponse>> Get(std::string url, std::chrono::milliseconds timeout,
		std::shared_ptr<asio::cancellation_signal> signal = nullptr);

	Awaitable<Result<HttpResponse>> Get(std::string url, std::chrono::milliseconds timeout,
		RequestOptions requestOptions, std::shared_ptr<asio::cancellation_signal> signal = nullptr);

	/**
	 * Blocking bridge for synchronous callers; replace it with Get when callers are async.
	 * Only from foreign threads: on the client's executor it blocks the completion it waits for.
	 * Returns Canceled if the result is not ready within timeout + 1 s; timeout <= 0 waits without a deadline.
	 */
	Result<HttpResponse> SyncGet(std::string url, std::chrono::milliseconds timeout);

	Result<HttpResponse> SyncGet(std::string url, std::chrono::milliseconds timeout,
		RequestOptions requestOptions, std::shared_ptr<asio::cancellation_signal> signal = nullptr);

	/** Cancels a single request signal on the client's executor. Callable from any thread. */
	void Cancel(std::shared_ptr<asio::cancellation_signal> signal) noexcept;

	/** Cancels every request in flight and rejects the ones started afterwards. Callable from any thread. */
	void CancelAll() noexcept;

	/** Waits for in-flight requests to finish; unbounded on a stalled resolver or an uncancelled request without a timeout. Callable from any thread except the executor's; the executor must keep running so the requests can finish. */
	void WaitIdle() noexcept;

private:
	std::shared_ptr<HttpClientState> m_state;
};

}

}

#endif // NETWORK_HTTP_CLIENT_H
