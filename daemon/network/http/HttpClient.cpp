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

#include <condition_variable>
#include <future>
#include <memory>
#include <mutex>
#include <vector>
#include <boost/asio/bind_cancellation_slot.hpp>
#include <boost/asio/cancel_after.hpp>
#include <boost/asio/cancellation_type.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/asio/use_future.hpp>

#include "HttpClient.h"
#include "Dial.h"
#include "HostResolver.h"
#include "Url.h"
#include "Util.h"

using namespace network;
using namespace network::http;

struct network::http::HttpClientState
{
	HttpClientState(Executor executor, std::shared_ptr<TlsProvider> tls, std::shared_ptr<EndpointCache> dns,
		HttpOptions options, Dialer dialer)
		: executor{std::move(executor)}, tls{std::move(tls)}, dns{std::move(dns)}, options{options},
		  dialer{std::move(dialer)}
	{
		if (!this->dialer)
		{
			this->dialer = [](Executor executor, Endpoints endpoints, Options options,
				std::shared_ptr<ssl::context> tls) -> Awaitable<Result<DialedTransport>>
			{
				co_return co_await Dial(executor, std::move(endpoints), std::move(options), std::move(tls));
			};
		}
	}

	bool Register(const std::shared_ptr<asio::cancellation_signal>& signal)
	{
		std::lock_guard lock{mutex};
		if (canceled)
		{
			return false;
		}
		active.push_back(signal);
		return true;
	}

	void Unregister(const std::shared_ptr<asio::cancellation_signal>& signal)
	{
		std::lock_guard lock{mutex};
		std::erase(active, signal);
		if (active.empty())
		{
			idle.notify_all();
		}
	}

	Executor executor;
	std::shared_ptr<TlsProvider> tls;
	std::shared_ptr<EndpointCache> dns;
	HttpOptions options;
	Dialer dialer;
	// Guards active and canceled: Get is awaited on the client's executor, CancelAll and WaitIdle on any thread.
	std::mutex mutex;
	std::condition_variable idle;
	std::vector<std::shared_ptr<asio::cancellation_signal>> active;
	bool canceled{false};
};

namespace
{

constexpr int MAX_REDIRECTS = 5;
constexpr std::string_view USER_AGENT = "nzbget";
constexpr size_t READ_CHUNK_SIZE = size_t{16} * 1024;

bool IsRedirect(unsigned status)
{
	return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
}

/** Copies decoded body bytes; the parser itself only hands out views. */
struct StreamSink final : BodySink
{
	explicit StreamSink(std::string& target) : out{target} {}

	std::string& out;

	Result<void> OnBody(std::string_view data) override
	{
		out.append(data);
		return {};
	}
};

/** Maps the exception being handled to an Error; call only from a catch block. */
Error ClassifyCurrentException()
{
	try
	{
		throw;
	}
	catch (const boost::system::system_error& e)
	{
		const Error error = FromAsio(e.code());
		return error == Error::Unknown ? Error::LocalFailure : error;
	}
	catch (const std::bad_alloc&)
	{
		return Error::ResourceExhausted;
	}
	catch (...)
	{
		return Error::LocalFailure;
	}
}

struct FetchOutcome
{
	FetchOutcome() = default;
	FetchOutcome(Error error, bool closed = false) : response{error}, providerClosed{closed} {}
	FetchOutcome(HttpResponse value) : response{std::move(value)} {}

	Result<HttpResponse> response;
	bool providerClosed{false};
};

Awaitable<FetchOutcome> GetOnce(std::shared_ptr<HttpClientState> state, const Url& url)
{
	std::shared_ptr<ssl::context> tls;
	if (url.tls)
	{
		auto context = co_await state->tls->Get(CertVerification::Strict);
		if (context.has_error())
		{
			// A closed provider returns Canceled without a cancellation signal reaching this coroutine.
			const bool providerClosed = context.error() == Error::Canceled &&
				(co_await asio::this_coro::cancellation_state).cancelled() == asio::cancellation_type::none;
			co_return FetchOutcome{context.error(), providerClosed};
		}
		tls = std::move(context.value());
	}

	Options options;
	options.host = url.host;
	options.verifyHostname = url.tls;
	options.connectTimeout = state->options.connectTimeout;
	options.readTimeout = state->options.readTimeout;
	options.writeTimeout = state->options.writeTimeout;
	options.ipVersion = state->options.ipVersion;
	options.releaseSslBuffers = true;
	const auto version = state->options.ipVersion;
	const auto port = static_cast<uint16_t>(url.port);

	auto resolved = co_await ResolveCached(*state->dns, state->executor, url.host, port, version, options.connectTimeout);
	if (resolved.has_error())
	{
		co_return resolved.error();
	}
	Endpoints endpoints = std::move(resolved.value());

	auto dialed = co_await state->dialer(state->executor, std::move(endpoints), std::move(options), std::move(tls));
	if (dialed.has_error())
	{
		if (detail::IsAddressFailure(dialed.error()))
		{
			co_await state->dns->Invalidate(url.host, port, version);
		}
		co_return dialed.error();
	}
	auto transport = std::move(dialed.value().transport);
	std::string localAddress = transport->LocalEndpoint().address().to_string();

	std::string request = std::format(
		"GET {} HTTP/1.1\r\n"
		"Host: {}\r\n"
		"User-Agent: {}\r\n"
		"Accept: */*\r\n"
		"Connection: close\r\n\r\n",
		url.target, url.HostHeader(), USER_AGENT
	);
	if (auto sent = co_await transport->Send(asio::buffer(request)); sent.has_error())
	{
		co_return sent.error();
	}

	HttpResponse response;
	StreamSink sink{response.body};
	Parser parser;
	std::array<char, READ_CHUNK_SIZE> chunk;
	for (;;)
	{
		auto read = co_await transport->Read(asio::buffer(chunk));
		if (read.has_error())
		{
			// A close-delimited body ends with the connection; a timeout, cancel or other error is not an end.
			if (read.error() == Error::ConnectionLost && parser.Finish().has_value())
			{
				break;
			}
			co_return read.error();
		}

		if (auto fed = parser.Feed({chunk.data(), read.value()}, sink); fed.has_error())
		{
			co_return fed.error();
		}
		if (parser.Done())
		{
			break;
		}
	}

	response.head = std::move(parser.Head());
	std::erase_if(response.head.headers, [](const auto& header)
	{
		return Util::StrCaseCmp(header.first, "transfer-encoding");
	});

	const auto* contentEncoding = response.head.Header("content-encoding");
	if (contentEncoding && !IsRedirect(response.head.status) && !Util::StrCaseCmp(Util::TrimView(*contentEncoding), "identity"))
	{
		co_return Error::HttpUnexpectedResponse;
	}

	response.localAddress = std::move(localAddress);
	// The response is complete; force-close instead of waiting up to 2 s for a TLS shutdown round trip.
	transport->Cancel();
	co_return response;
}

// The coroutine owns the URL across suspension, so it must be taken by value.
// cppcheck-suppress passedByValue
Awaitable<FetchOutcome> Follow(std::shared_ptr<HttpClientState> state, std::string text)
{
	try
	{
		auto parsed = ParseUrl(text);
		if (parsed.has_error())
		{
			co_return parsed.error();
		}

		Url url = std::move(parsed.value());
		for (int redirects = 0;; ++redirects)
		{
			auto outcome = co_await GetOnce(state, url);
			if (outcome.response.has_error() || !IsRedirect(outcome.response.value().head.status))
			{
				co_return outcome;
			}

			const auto* location = outcome.response.value().head.Header("location");
			if (!location || redirects >= MAX_REDIRECTS)
			{
				co_return Error::HttpUnexpectedResponse;
			}

			auto next = ResolveUrl(url, *location);
			if (next.has_error() || (url.tls && !next.value().tls))
			{
				co_return Error::HttpUnexpectedResponse;
			}
			url = std::move(next.value());
		}
	}
	catch (...)
	{
		co_return ClassifyCurrentException();
	}
}

Awaitable<Result<HttpResponse>> Run(std::shared_ptr<HttpClientState> state, std::string url,
	std::chrono::milliseconds timeout)
{
	if (timeout <= std::chrono::milliseconds::zero())
	{
		co_return (co_await Follow(std::move(state), std::move(url))).response;
	}

	FetchOutcome outcome{Error::Canceled};
	try
	{
		// The two std::move(url) calls are in mutually exclusive branches.
		// cppcheck-suppress accessMoved
		outcome = co_await asio::co_spawn(state->executor, Follow(state, std::move(url)),
			asio::cancel_after(timeout, asio::use_awaitable));
	}
	catch (const boost::system::system_error& e)
	{
		if (e.code() != asio::error::operation_aborted)
		{
			co_return FromAsio(e.code());
		}
	}
	catch (...)
	{
		co_return ClassifyCurrentException();
	}

	// Canceled comes from the request deadline, a signal on the request slot, or a closed TLS provider.
	// The deadline cancels Follow without a signal on this coroutine, so map that Canceled to Timeout;
	// request cancellation and a closed provider stay Canceled.
	if (outcome.response.has_error() && outcome.response.error() == Error::Canceled && !outcome.providerClosed)
	{
		const auto cancellation = co_await asio::this_coro::cancellation_state;
		if (cancellation.cancelled() == asio::cancellation_type::none)
		{
			co_return Error::Timeout;
		}
	}
	co_return std::move(outcome.response);
}

Awaitable<Result<HttpResponse>> GetWithState(std::shared_ptr<HttpClientState> state, std::string url,
	std::chrono::milliseconds timeout, std::shared_ptr<asio::cancellation_signal> signal)
{
	auto request = signal ? std::move(signal) : std::make_shared<asio::cancellation_signal>();
	if (!state->Register(request))
	{
		co_return Error::Canceled;
	}

	Result<HttpResponse> result = Error::LocalFailure;
	try
	{
		result = co_await asio::co_spawn(state->executor, Run(state, std::move(url), timeout),
			asio::bind_cancellation_slot(request->slot(), asio::use_awaitable));
	}
	catch (...)
	{
		result = ClassifyCurrentException();
	}

	state->Unregister(request);
	co_return result;
}

}

HttpClient::HttpClient(Executor executor, std::shared_ptr<TlsProvider> tls, std::shared_ptr<EndpointCache> dns,
					   HttpOptions options, Dialer dialer)
	: m_state{std::make_shared<HttpClientState>(std::move(executor), std::move(tls), std::move(dns), options,
		std::move(dialer))}
{
}

Result<HttpResponse> HttpClient::SyncGet(std::string url, std::chrono::milliseconds timeout)
{
	auto state = m_state;
	// Get keeps its own copy of the signal in its frame, so it stays valid after the early return below.
	auto signal = std::make_shared<asio::cancellation_signal>();
	auto future = asio::co_spawn(state->executor, GetWithState(state, std::move(url), timeout, signal), asio::use_future);

	if (timeout <= std::chrono::milliseconds::zero())
	{
		future.wait();
	}
	else if (future.wait_for(timeout + std::chrono::seconds{1}) != std::future_status::ready)
	{
		asio::post(state->executor, [signal] { signal->emit(asio::cancellation_type::all); });
		return Error::Canceled;
	}

	try
	{
		return future.get();
	}
	catch (...)
	{
		return ClassifyCurrentException();
	}
}

Awaitable<Result<HttpResponse>> HttpClient::Get(std::string url, std::chrono::milliseconds timeout,
	std::shared_ptr<asio::cancellation_signal> signal)
{
	return GetWithState(m_state, std::move(url), timeout, std::move(signal));
}

void HttpClient::CancelAll() noexcept
{
	auto state = m_state;
	std::vector<std::shared_ptr<asio::cancellation_signal>> active;
	{
		std::lock_guard lock(state->mutex);
		state->canceled = true;
		active = state->active;
	}

	// asio::cancellation_signal is not thread-safe: its handler is installed on
	// the executor thread, so the emit has to run there as well.
	auto signals = std::make_shared<std::vector<std::shared_ptr<asio::cancellation_signal>>>(std::move(active));
	try
	{
		asio::post(state->executor, [signals]
		{
			for (const auto& signal : *signals)
			{
				signal->emit(asio::cancellation_type::all);
			}
		});
	}
	catch (...)
	{
		// Out of memory while queueing: a request with a timeout still ends by it, one without runs on.
	}
}

void HttpClient::WaitIdle() noexcept
{
	auto state = m_state;
	std::unique_lock lock(state->mutex);
	state->idle.wait(lock, [&state] { return state->active.empty(); });
}
