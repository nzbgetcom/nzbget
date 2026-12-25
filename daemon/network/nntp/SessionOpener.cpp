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

#include "SessionOpener.h"

#include <limits>

#include "Dial.h"
#include "EndpointSelector.h"
#include "HostResolver.h"
#include "Handshake.h"

namespace network::nntp
{

DialConnector::DialConnector(Executor executor, Options options, int port, std::shared_ptr<TlsProvider> tls,
							 CertVerification verification, std::string cipher, std::shared_ptr<EndpointCache> dns,
							 std::shared_ptr<EndpointSelector> selector)
	: m_executor(std::move(executor)), m_options(std::move(options)), m_tls(std::move(tls)), m_dns(std::move(dns)),
	  m_selector(std::move(selector)), m_cipher(std::move(cipher)), m_port(port), m_verification(verification)
{
}

Awaitable<Result<std::shared_ptr<Transport>>> DialConnector::Connect()
{
	std::shared_ptr<ssl::context> tls;
	if (m_tls)
	{
		// Awaited here, not in the factory: the connect runs under the owner's tracking, so Stop() waits for it.
		auto context = co_await m_tls->Get(m_verification, m_cipher);
		if (context.has_error())
		{
			co_return context.error();
		}
		tls = std::move(context.value());
	}

	// The port is checked before the cache key narrows it; ResolveHost applies the same range.
	if (m_port < 0 || m_port > std::numeric_limits<uint16_t>::max())
	{
		co_return Error::ResolveFailed;
	}
	const auto port = static_cast<uint16_t>(m_port);
	Result<Endpoints> endpoints{Error::ResolveFailed};
	if (m_dns)
	{
		endpoints = co_await ResolveCached(*m_dns, m_executor, m_options.host, port, m_options.ipVersion,
			m_options.connectTimeout);
	}
	else
	{
		endpoints = co_await ResolveHost(m_executor, m_options.host, m_port, m_options.ipVersion, m_options.connectTimeout);
	}
	if (endpoints.has_error())
	{
		co_return endpoints.error();
	}
	Result<DialedTransport> dialed{Error::ResolveFailed};
	if (m_selector)
	{
		dialed = co_await m_selector->Connect(m_executor, port, std::move(endpoints.value()), m_options, std::move(tls));
	}
	else
	{
		dialed = co_await Dial(m_executor, std::move(endpoints.value()), m_options, std::move(tls));
	}
	if (dialed.has_error())
	{
		// A cancelled dial says nothing about the endpoints, and awaiting here would throw under cancellation.
		if (m_dns && dialed.error() != Error::Canceled)
		{
			co_await m_dns->Invalidate(m_options.host, port, m_options.ipVersion);
		}
		co_return dialed.error();
	}
	co_return std::shared_ptr<Transport>(std::move(dialed.value().transport));
}

Result<std::unique_ptr<Connector>> DialConnectorFactory::Make(const ServerCheck& server, Executor executor)
{
	// Without a provider a TLS server would be dialed as plain text, with the credentials on the wire.
	if (server.tls && !m_tls)
	{
		return Error::LocalFailure;
	}

	Options options;
	options.host = server.host;
	options.connectTimeout = DialBudget(server);
	options.ipVersion = server.ipVersion;
	options.readTimeout = server.timeout;
	options.writeTimeout = server.timeout;

	if (server.tls)
	{
		options.verifyHostname = server.verification == CertVerification::Strict;
	}
	return std::unique_ptr<Connector>(std::make_unique<DialConnector>(executor, std::move(options), server.port,
		server.tls ? m_tls : nullptr, server.verification, server.cipher, m_dns, m_selector));
}

std::string SessionOutcome::Describe(std::string_view name, std::string_view host) const
{
	// The aggregate view is used only for the call; the owned text keeps it alive.
	return nntp::Describe(phase, name, host, Reply{code, error, text});
}

Awaitable<OpenedSession> OpenSession(Connector& connector, std::string_view username, std::string_view password,
									 std::chrono::milliseconds budget, const std::function<void(size_t)>& onReceived)
{
	OpenedSession opened;

	auto connection = co_await connector.Connect();
	if (connection.has_error())
	{
		opened.outcome = SessionOutcome{Phase::Connect, connection.error(), 0, {}};
		co_return opened;
	}

	// Expiry cancels the transport, so a silent server cannot hold the dial for the server timeout. The read it
	// interrupts reports Timeout rather than Canceled, so the caller paces the server like any other refusal.
	// An expiry queued behind the last read must not cancel a session that is already open: the watch is finished
	// when this frame exits, and a session whose expiry fired first is refused below.
	auto expired = std::make_shared<bool>(false);
	auto finished = std::make_shared<bool>(false);
	struct WatchEnd
	{
		std::shared_ptr<bool> finished;
		~WatchEnd() { *finished = true; }
	} watchEnd{finished};
	std::shared_ptr<Transport> transport = connection.value();
	asio::steady_timer deadline(co_await asio::this_coro::executor);
	if (budget.count() > 0)
	{
		deadline.expires_after(budget);
		deadline.async_wait(
			[transport, expired, finished](const boost::system::error_code& ec)
			{
				if (!ec && !*finished)
				{
					*expired = true;
					transport->Cancel();
				}
			});
	}
	const auto expiredAs = [&expired](Error error) { return *expired ? Error::Timeout : error; };

	auto client = std::make_unique<NntpClient>(std::move(connection.value()));
	client->SetReceivedListener(onReceived);
	auto greeting = co_await client->ReadReply();
	if (greeting.has_error())
	{
		opened.outcome = SessionOutcome{Phase::Greeting, expiredAs(greeting.error()), 0, {}};
		co_return opened;
	}

	Handshake handshake(username, password);
	bool authorizing = false;
	StatusLine status = *greeting;
	for (;;)
	{
		const Handshake::Step step = handshake.OnReply(status);
		if (step.type == Handshake::Type::Done)
		{
			if (*expired)
			{
				opened.outcome =
					SessionOutcome{authorizing ? Phase::Authorize : Phase::Greeting, Error::Timeout, 0, {}};
				co_return opened;
			}
			opened.client = std::move(client);
			co_return opened;
		}
		if (step.type == Handshake::Type::Failed)
		{
			opened.outcome = SessionOutcome{authorizing ? Phase::Authorize : Phase::Greeting, step.reply.error,
											step.reply.code, std::string(step.reply.text)};
			co_return opened;
		}
		authorizing = true;
		auto reply = co_await client->Command(step.command, step.argument);
		if (reply.has_error())
		{
			opened.outcome = SessionOutcome{Phase::Authorize, expiredAs(reply.error()), 0, {}};
			co_return opened;
		}
		status = *reply;
	}
}

} // namespace network::nntp
