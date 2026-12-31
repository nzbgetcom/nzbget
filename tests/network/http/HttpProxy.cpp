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

#include <boost/test/unit_test.hpp>

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/read.hpp>
#include <boost/asio/read_until.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/asio/write.hpp>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include <array>
#include <chrono>
#include <fstream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "../TestSupport.h"
#include "daemon/async/ExecutorPool.h"
#include "daemon/connect/WebDownloader.h"
#include "daemon/network/DnsCache.h"
#include "daemon/network/TlsProvider.h"
#include "daemon/network/http/HttpClient.h"
#include "daemon/network/http/HttpProxy.h"
#include "daemon/util/Util.h"

using namespace network;
using namespace network::http;
using namespace std::chrono_literals;

BOOST_AUTO_TEST_SUITE(NetworkTest)

namespace
{

struct GeneratedCert
{
	std::string certPem;
	std::string keyPem;
};

/** Generates a short-lived self-signed EC P-256 certificate with a DNS SAN for @p hostname. */
GeneratedCert MakeSelfSignedCert(const std::string& hostname)
{
	using EvpKeyPtr = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
	using X509Ptr = std::unique_ptr<X509, decltype(&X509_free)>;
	using BioPtr = std::unique_ptr<BIO, decltype(&BIO_free)>;
	using ExtPtr = std::unique_ptr<X509_EXTENSION, decltype(&X509_EXTENSION_free)>;

	EvpKeyPtr key{EVP_EC_gen("P-256"), &EVP_PKEY_free};
	BOOST_REQUIRE(key);

	X509Ptr cert{X509_new(), &X509_free};
	BOOST_REQUIRE(cert);
	BOOST_REQUIRE_EQUAL(X509_set_version(cert.get(), 2), 1);
	ASN1_INTEGER_set(X509_get_serialNumber(cert.get()), 1);
	X509_gmtime_adj(X509_getm_notBefore(cert.get()), -3600);
	X509_gmtime_adj(X509_getm_notAfter(cert.get()), 86400);
	BOOST_REQUIRE_EQUAL(X509_set_pubkey(cert.get(), key.get()), 1);

	X509_NAME* name = X509_get_subject_name(cert.get());
	X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
		reinterpret_cast<const unsigned char*>(hostname.c_str()), -1, -1, 0);
	X509_set_issuer_name(cert.get(), name);

	X509V3_CTX v3ctx;
	X509V3_set_ctx_nodb(&v3ctx);
	X509V3_set_ctx(&v3ctx, cert.get(), cert.get(), nullptr, nullptr, 0);
	const std::string san = "DNS:" + hostname;
	ExtPtr sanExt{X509V3_EXT_conf_nid(nullptr, &v3ctx, NID_subject_alt_name, san.c_str()), &X509_EXTENSION_free};
	BOOST_REQUIRE(sanExt);
	BOOST_REQUIRE_EQUAL(X509_add_ext(cert.get(), sanExt.get(), -1), 1);

	BOOST_REQUIRE(X509_sign(cert.get(), key.get(), EVP_sha256()) > 0);

	BioPtr certBio{BIO_new(BIO_s_mem()), &BIO_free};
	BioPtr keyBio{BIO_new(BIO_s_mem()), &BIO_free};
	BOOST_REQUIRE(certBio && keyBio);
	BOOST_REQUIRE_EQUAL(PEM_write_bio_X509(certBio.get(), cert.get()), 1);
	BOOST_REQUIRE_EQUAL(PEM_write_bio_PrivateKey(keyBio.get(), key.get(), nullptr, nullptr, 0, nullptr, nullptr), 1);

	const auto readBio = [](BIO* bio)
	{
		BUF_MEM* mem = nullptr;
		BIO_get_mem_ptr(bio, &mem);
		return std::string(mem->data, mem->length);
	};

	return GeneratedCert{readBio(certBio.get()), readBio(keyBio.get())};
}

class StaticTlsProvider final : public TlsProvider
{
public:
	explicit StaticTlsProvider(std::string caPem) : m_caPem{std::move(caPem)} {}

	Awaitable<Result<std::shared_ptr<ssl::context>>> Get(CertVerification verification, std::string) override
	{
		auto ctx = std::make_shared<ssl::context>(ssl::context::tls_client);
		if (verification != CertVerification::None)
		{
			ctx->set_verify_mode(ssl::verify_peer);
			ErrorCode ec;
			ctx->add_certificate_authority(asio::buffer(m_caPem), ec);
			if (ec)
			{
				co_return Error::LocalFailure;
			}
		}
		else
		{
			ctx->set_verify_mode(ssl::verify_none);
		}
		co_return ctx;
	}

private:
	std::string m_caPem;
};

/** Reads one HTTP request head up to "\r\n\r\n" from any Asio stream. */
template <typename Stream>
Awaitable<std::string> ReadHttpRequestHead(Stream& stream)
{
	std::string buf;
	auto [ec, n] = co_await asio::async_read_until(
		stream, asio::dynamic_buffer(buf), "\r\n\r\n", asio::as_tuple(asio::use_awaitable));
	if (ec)
	{
		co_return std::string{};
	}
	co_return buf.substr(0, n);
}

/** Relays bytes in one direction until EOF/error. */
Awaitable<void> PumpDirection(tcp::socket& from, tcp::socket& to)
{
	std::array<char, 4096> buf{};
	for (;;)
	{
		auto [readEc, n] = co_await from.async_read_some(asio::buffer(buf), asio::as_tuple(asio::use_awaitable));
		if (readEc || n == 0)
		{
			ErrorCode shutdownEc;
			std::ignore = to.shutdown(tcp::socket::shutdown_send, shutdownEc);
			co_return;
		}
		auto [writeEc, written] = co_await asio::async_write(
			to, asio::buffer(buf.data(), n), asio::as_tuple(asio::use_awaitable));
		if (writeEc || written != n)
		{
			co_return;
		}
	}
}

/** Serves one HTTPS request over a loopback acceptor, recording SNI and raw HTTP request head. */
struct TlsOriginState
{
	std::string sni;
	std::string receivedRequest;
	int connections{0};
};

int RecordSniCallback(SSL* ssl, int*, void* arg)
{
	auto* originState = static_cast<TlsOriginState*>(arg);
	const char* serverName = SSL_get_servername(ssl, TLSEXT_NAMETYPE_host_name);
	if (serverName)
	{
		originState->sni = serverName;
	}
	return SSL_TLSEXT_ERR_OK;
}

Awaitable<void> RunTlsOriginOnce(tcp::acceptor& acceptor, const GeneratedCert& cert, std::string response,
	TlsOriginState& state)
{
	auto serverCtx = std::make_shared<ssl::context>(ssl::context::tls_server);
	serverCtx->use_certificate_chain(asio::buffer(cert.certPem));
	serverCtx->use_private_key(asio::buffer(cert.keyPem), ssl::context::pem);

	SSL_CTX_set_tlsext_servername_arg(serverCtx->native_handle(), &state);
	SSL_CTX_set_tlsext_servername_callback(serverCtx->native_handle(), &RecordSniCallback);

	auto [acceptEc, socket] = co_await acceptor.async_accept(asio::as_tuple(asio::use_awaitable));
	if (acceptEc)
	{
		co_return;
	}
	++state.connections;

	ssl::stream<tcp::socket> tlsStream{std::move(socket), *serverCtx};
	auto [hsEc] = co_await tlsStream.async_handshake(ssl::stream_base::server, asio::as_tuple(asio::use_awaitable));
	if (hsEc)
	{
		co_return;
	}

	state.receivedRequest = co_await ReadHttpRequestHead(tlsStream);
	if (!state.receivedRequest.empty())
	{
		std::ignore = co_await asio::async_write(
			tlsStream, asio::buffer(response), asio::as_tuple(asio::use_awaitable));
	}
	ErrorCode ec;
	std::ignore = tlsStream.lowest_layer().shutdown(tcp::socket::shutdown_both, ec);
	std::ignore = tlsStream.lowest_layer().close(ec);
}

/** Serves one HTTP CONNECT tunnel on @p proxyAcceptor and relays it to @p upstreamEndpoint. */
struct ProxyState
{
	std::vector<std::string> requests;
};

Awaitable<void> RunConnectProxyOnce(tcp::acceptor& proxyAcceptor, tcp::endpoint upstreamEndpoint,
	std::string expectedAuthHeader, std::string connectReply, ProxyState& state)
{
	auto [acceptEc, clientSocket] = co_await proxyAcceptor.async_accept(asio::as_tuple(asio::use_awaitable));
	if (acceptEc)
	{
		co_return;
	}

	std::string reqHead = co_await ReadHttpRequestHead(clientSocket);
	state.requests.push_back(reqHead);

	if (!expectedAuthHeader.empty() && reqHead.find(expectedAuthHeader) == std::string::npos)
	{
		const std::string denied = "HTTP/1.1 407 Proxy Authentication Required\r\nContent-Length: 0\r\n\r\n";
		std::ignore = co_await asio::async_write(clientSocket, asio::buffer(denied), asio::as_tuple(asio::use_awaitable));
		co_return;
	}

	std::ignore = co_await asio::async_write(
		clientSocket, asio::buffer(connectReply), asio::as_tuple(asio::use_awaitable));

	if (connectReply.find(" 200 ") == std::string::npos)
	{
		co_return;
	}

	auto executor = co_await asio::this_coro::executor;
	auto client = std::make_shared<tcp::socket>(std::move(clientSocket));
	auto upstream = std::make_shared<tcp::socket>(executor);
	auto [connEc] = co_await upstream->async_connect(upstreamEndpoint, asio::as_tuple(asio::use_awaitable));
	if (connEc)
	{
		co_return;
	}

	asio::co_spawn(executor, [client, upstream]() -> Awaitable<void>
	{
		co_await PumpDirection(*upstream, *client);
	}, asio::detached);
	co_await PumpDirection(*client, *upstream);
}

Awaitable<void> RunPlainHttpServerOnce(tcp::acceptor& acceptor, std::string response, std::vector<std::string>& log)
{
	auto [acceptEc, socket] = co_await acceptor.async_accept(asio::as_tuple(asio::use_awaitable));
	if (acceptEc)
	{
		co_return;
	}
	log.push_back(co_await ReadHttpRequestHead(socket));
	std::ignore = co_await asio::async_write(socket, asio::buffer(response), asio::as_tuple(asio::use_awaitable));
	ErrorCode ec;
	std::ignore = socket.shutdown(tcp::socket::shutdown_both, ec);
	std::ignore = socket.close(ec);
}

} // namespace

BOOST_AUTO_TEST_CASE(HttpProxy_ConfigEnableNormalizeAndPortValidation)
{
	ProxyConfig cfg;
	BOOST_CHECK(!cfg.Enabled());
	BOOST_CHECK(cfg.HasValidPort());

	cfg.host = "   \t  ";
	BOOST_CHECK(!cfg.Enabled());

	cfg.host = "  proxy.local  ";
	BOOST_CHECK(cfg.Enabled());
	BOOST_CHECK_EQUAL(cfg.NormalizedHost(), "proxy.local");

	cfg.host = " [::1] ";
	BOOST_CHECK(cfg.Enabled());
	BOOST_CHECK_EQUAL(cfg.NormalizedHost(), "::1");

	cfg.port = 0;
	BOOST_CHECK(!cfg.HasValidPort());
	cfg.port = -1;
	BOOST_CHECK(!cfg.HasValidPort());
	cfg.port = 65536;
	BOOST_CHECK(!cfg.HasValidPort());
	cfg.port = 1;
	BOOST_CHECK(cfg.HasValidPort());
	cfg.port = 65535;
	BOOST_CHECK(cfg.HasValidPort());
}

BOOST_AUTO_TEST_CASE(HttpProxy_EncodeBasicAuth)
{
	BOOST_CHECK(EncodeProxyBasicAuth("", "").empty());
	BOOST_CHECK_EQUAL(EncodeProxyBasicAuth("user", "pass"), "Basic dXNlcjpwYXNz");
	BOOST_CHECK_EQUAL(EncodeProxyBasicAuth("alice", ""), "Basic YWxpY2U6");
	BOOST_CHECK_EQUAL(EncodeProxyBasicAuth("", "secret"), "Basic OnNlY3JldA==");
}

BOOST_AUTO_TEST_CASE(HttpProxy_FormatConnectAuthorityAndRequestTarget)
{
	auto httpDefault = ParseUrl("http://example.test/nzb/1?a=b");
	BOOST_REQUIRE(httpDefault.has_value());
	BOOST_CHECK_EQUAL(FormatProxyRequestTarget(*httpDefault), "http://example.test/nzb/1?a=b");
	BOOST_CHECK_EQUAL(FormatConnectAuthority(*httpDefault), "example.test:80");

	auto httpCustom = ParseUrl("http://example.test:8081/feed");
	BOOST_REQUIRE(httpCustom.has_value());
	BOOST_CHECK_EQUAL(FormatProxyRequestTarget(*httpCustom), "http://example.test:8081/feed");

	auto httpsIpv6 = ParseUrl("https://[::1]/download");
	BOOST_REQUIRE(httpsIpv6.has_value());
	BOOST_CHECK_EQUAL(FormatConnectAuthority(*httpsIpv6), "[::1]:443");

	auto httpIpv6 = ParseUrl("http://[::1]:5076/getnzb");
	BOOST_REQUIRE(httpIpv6.has_value());
	BOOST_CHECK_EQUAL(FormatProxyRequestTarget(*httpIpv6), "http://[::1]:5076/getnzb");
}

BOOST_AUTO_TEST_CASE(HttpProxy_BuildConnectRequestWithAndWithoutAuth)
{
	auto url = ParseUrl("https://indexer.example/get");
	BOOST_REQUIRE(url.has_value());

	ProxyConfig noAuth;
	noAuth.host = "127.0.0.1";
	const std::string plainReq = BuildConnectRequest(*url, "nzbget/27.0.0", noAuth);
	BOOST_CHECK(plainReq.starts_with("CONNECT indexer.example:443 HTTP/1.1\r\n"));
	BOOST_CHECK(plainReq.find("Host: indexer.example:443\r\n") != std::string::npos);
	BOOST_CHECK(plainReq.find("User-Agent: nzbget/27.0.0\r\n") != std::string::npos);
	BOOST_CHECK(plainReq.find("Proxy-Authorization:") == std::string::npos);

	ProxyConfig withAuth = noAuth;
	withAuth.username = "user";
	withAuth.password = "pass";
	const std::string authReq = BuildConnectRequest(*url, "nzbget/27.0.0", withAuth);
	BOOST_CHECK(authReq.find("Proxy-Authorization: Basic dXNlcjpwYXNz\r\n") != std::string::npos);
}

BOOST_AUTO_TEST_CASE(HttpProxy_ParseConnectResponseStatus)
{
	auto ok11 = ParseConnectResponseStatus("HTTP/1.1 200 Connection established\r\n\r\n");
	BOOST_REQUIRE(ok11.has_value());
	BOOST_CHECK_EQUAL(*ok11, 200u);

	auto ok10 = ParseConnectResponseStatus("HTTP/1.0 200 OK\r\n\r\n");
	BOOST_REQUIRE(ok10.has_value());
	BOOST_CHECK_EQUAL(*ok10, 200u);

	auto auth = ParseConnectResponseStatus("HTTP/1.1 407 Proxy Authentication Required\r\n\r\n");
	BOOST_REQUIRE(auth.has_value());
	BOOST_CHECK_EQUAL(*auth, 407u);

	BOOST_CHECK(ParseConnectResponseStatus("HTTP/2 200 OK\r\n\r\n").has_error());
	BOOST_CHECK(ParseConnectResponseStatus("GARBAGE\r\n\r\n").has_error());
	BOOST_CHECK(ParseConnectResponseStatus("HTTP/1.1 2000 TooLong\r\n\r\n").has_error());
}

BOOST_AUTO_TEST_CASE(HttpProxy_BypassMatchingRules)
{
	// Empty host or bypass list
	BOOST_CHECK(!IsProxyBypassed("", "localhost"));
	BOOST_CHECK(!IsProxyBypassed("example.com", ""));

	// Exact hostnames (case-insensitive) and literal IPs
	BOOST_CHECK(IsProxyBypassed("LOCALHOST", "localhost"));
	BOOST_CHECK(IsProxyBypassed("192.168.0.50", "192.168.0.50"));
	BOOST_CHECK(!IsProxyBypassed("192.168.0.51", "192.168.0.50"));
	BOOST_CHECK(IsProxyBypassed("::1", "::1"));
	BOOST_CHECK(IsProxyBypassed("::1", "[::1]"));
	BOOST_CHECK(IsProxyBypassed("0:0:0:0:0:0:0:1", "::1"));

	// Leading-dot suffix matches domain itself and subdomains, not partial label suffixes
	BOOST_CHECK(IsProxyBypassed("example.com", ".example.com"));
	BOOST_CHECK(IsProxyBypassed("sub.example.com", ".example.com"));
	BOOST_CHECK(IsProxyBypassed("a.b.EXAMPLE.COM", ".example.com"));
	BOOST_CHECK(!IsProxyBypassed("notexample.com", ".example.com"));
	BOOST_CHECK(!IsProxyBypassed("example.com.evil.test", ".example.com"));

	// Wildcard suffix matches subdomains only, not bare domain
	BOOST_CHECK(!IsProxyBypassed("example.com", "*.example.com"));
	BOOST_CHECK(IsProxyBypassed("sub.example.com", "*.example.com"));
	BOOST_CHECK(IsProxyBypassed("a.b.example.com", "*.example.com"));
	BOOST_CHECK(!IsProxyBypassed("notexample.com", "*.example.com"));

	// IPv4 CIDR (literal IPv4 only; hostnames never trigger DNS or match CIDR)
	BOOST_CHECK(IsProxyBypassed("192.168.1.25", "192.168.0.0/16"));
	BOOST_CHECK(!IsProxyBypassed("192.169.1.25", "192.168.0.0/16"));
	BOOST_CHECK(IsProxyBypassed("10.0.0.1", "10.0.0.1/32"));
	BOOST_CHECK(!IsProxyBypassed("10.0.0.2", "10.0.0.1/32"));
	BOOST_CHECK(IsProxyBypassed("203.0.113.5", "0.0.0.0/0"));
	BOOST_CHECK(!IsProxyBypassed("localhost", "127.0.0.0/8"));
	BOOST_CHECK(!IsProxyBypassed("192.168.1.1", "192.168.0.0/33"));
	BOOST_CHECK(!IsProxyBypassed("192.168.1.1", "256.0.0.0/8"));

	// IPv6 CIDR (literal IPv6 only)
	BOOST_CHECK(IsProxyBypassed("fd12:3456::1", "fc00::/7"));
	BOOST_CHECK(!IsProxyBypassed("2001:db8::1", "fc00::/7"));
	BOOST_CHECK(IsProxyBypassed("::1", "::1/128"));
	BOOST_CHECK(!IsProxyBypassed("::2", "::1/128"));
	BOOST_CHECK(!IsProxyBypassed("127.0.0.1", "::/0"));

	// Comma/semicolon separators and surrounding whitespace
	const std::string list = "  localhost , \t192.168.0.0/16 ; ; .lan.internal\t, *.hydra.home ";
	BOOST_CHECK(IsProxyBypassed("localhost", list));
	BOOST_CHECK(IsProxyBypassed("192.168.4.10", list));
	BOOST_CHECK(IsProxyBypassed("lan.internal", list));
	BOOST_CHECK(IsProxyBypassed("nas.lan.internal", list));
	BOOST_CHECK(IsProxyBypassed("nzb.hydra.home", list));
	BOOST_CHECK(!IsProxyBypassed("hydra.home", list));
	BOOST_CHECK(!IsProxyBypassed("external-indexer.example", list));
}

BOOST_AUTO_TEST_CASE(HttpProxy_HttpGetThroughProxyUsesAbsoluteFormAndBasicAuth)
{
	asio::io_context ctx;
	tcp::acceptor proxyAcceptor{ctx, Loopback(0)};
	const uint16_t proxyPort = proxyAcceptor.local_endpoint().port();

	std::vector<std::string> proxyLog;
	const std::string reply = "HTTP/1.1 200 OK\r\nContent-Length: 11\r\n\r\nproxied-nzb";
	asio::co_spawn(ctx, RunPlainHttpServerOnce(proxyAcceptor, reply, proxyLog), asio::detached);

	HttpOptions options;
	options.connectTimeout = 5s;
	options.readTimeout = 5s;
	options.writeTimeout = 5s;
	options.proxy.host = "127.0.0.1";
	options.proxy.port = proxyPort;
	options.proxy.username = "proxyuser";
	options.proxy.password = "proxypass";

	auto dns = std::make_shared<DnsCache>(ctx.get_executor());
	auto tls = std::make_shared<StaticTlsProvider>("");
	auto client = std::make_shared<HttpClient>(ctx.get_executor(), tls, dns, options);

	// Unresolvable external host proves proxy-side DNS resolution (no local lookup for target).
	auto result = RunBlocking(ctx, client->Get("http://nonexistent.proxy-only.invalid:8088/get?id=1", 5s));

	BOOST_REQUIRE(result.has_value());
	BOOST_CHECK_EQUAL(result->head.status, 200u);
	BOOST_CHECK_EQUAL(result->body, "proxied-nzb");
	BOOST_REQUIRE_EQUAL(proxyLog.size(), 1u);
	BOOST_CHECK(proxyLog[0].starts_with("GET http://nonexistent.proxy-only.invalid:8088/get?id=1 HTTP/1.1\r\n"));
	BOOST_CHECK(proxyLog[0].find("Host: nonexistent.proxy-only.invalid:8088\r\n") != std::string::npos);
	BOOST_CHECK(proxyLog[0].find("Proxy-Authorization: Basic cHJveHl1c2VyOnByb3h5cGFzcw==\r\n") != std::string::npos);
}

BOOST_AUTO_TEST_CASE(HttpProxy_HttpsConnectTunnelVerifiesOriginSniAndStripsProxyAuth)
{
	const std::string originHost = "indexer.proxy-only.invalid";
	const GeneratedCert cert = MakeSelfSignedCert(originHost);

	asio::io_context ctx;
	tcp::acceptor originAcceptor{ctx, Loopback(0)};
	tcp::acceptor proxyAcceptor{ctx, Loopback(0)};
	const tcp::endpoint originEp = originAcceptor.local_endpoint();
	const uint16_t proxyPort = proxyAcceptor.local_endpoint().port();

	TlsOriginState originState;
	ProxyState proxyState;
	const std::string originReply = "HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\nsecret-nzb";

	asio::co_spawn(ctx, RunTlsOriginOnce(originAcceptor, cert, originReply, originState), asio::detached);
	asio::co_spawn(ctx, RunConnectProxyOnce(proxyAcceptor, originEp,
		"Proxy-Authorization: Basic dXNlcjpwYXNz\r\n",
		"HTTP/1.1 200 Connection established\r\n\r\n", proxyState), asio::detached);

	HttpOptions options;
	options.connectTimeout = 5s;
	options.readTimeout = 5s;
	options.writeTimeout = 5s;
	options.proxy.host = "127.0.0.1";
	options.proxy.port = proxyPort;
	options.proxy.username = "user";
	options.proxy.password = "pass";

	auto dns = std::make_shared<DnsCache>(ctx.get_executor());
	auto tls = std::make_shared<StaticTlsProvider>(cert.certPem);
	auto client = std::make_shared<HttpClient>(ctx.get_executor(), tls, dns, options);

	auto result = RunBlocking(ctx, client->Get("https://" + originHost + "/download.nzb", 5s));

	BOOST_REQUIRE(result.has_value());
	BOOST_CHECK_EQUAL(result->head.status, 200u);
	BOOST_CHECK_EQUAL(result->body, "secret-nzb");

	// Proxy saw CONNECT + Proxy-Authorization.
	BOOST_REQUIRE_EQUAL(proxyState.requests.size(), 1u);
	BOOST_CHECK(proxyState.requests[0].starts_with("CONNECT indexer.proxy-only.invalid:443 HTTP/1.1\r\n"));
	BOOST_CHECK(proxyState.requests[0].find("Proxy-Authorization: Basic dXNlcjpwYXNz\r\n") != std::string::npos);

	// Origin saw target SNI, origin-form request, and NO Proxy-Authorization.
	BOOST_CHECK_EQUAL(originState.connections, 1);
	BOOST_CHECK_EQUAL(originState.sni, originHost);
	BOOST_CHECK(originState.receivedRequest.starts_with("GET /download.nzb HTTP/1.1\r\n"));
	BOOST_CHECK(originState.receivedRequest.find("Host: indexer.proxy-only.invalid\r\n") != std::string::npos);
	BOOST_CHECK(originState.receivedRequest.find("Proxy-Authorization:") == std::string::npos);
}

BOOST_AUTO_TEST_CASE(HttpProxy_HttpsConnectRejectsMismatchedOriginCertificate)
{
	// Origin presents a cert valid only for "other-host.invalid", not the requested host.
	const GeneratedCert wrongCert = MakeSelfSignedCert("other-host.invalid");

	asio::io_context ctx;
	tcp::acceptor originAcceptor{ctx, Loopback(0)};
	tcp::acceptor proxyAcceptor{ctx, Loopback(0)};

	TlsOriginState originState;
	ProxyState proxyState;
	asio::co_spawn(ctx, RunTlsOriginOnce(originAcceptor, wrongCert,
		"HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok", originState), asio::detached);
	asio::co_spawn(ctx, RunConnectProxyOnce(proxyAcceptor, originAcceptor.local_endpoint(),
		"", "HTTP/1.1 200 Connection established\r\n\r\n", proxyState), asio::detached);

	HttpOptions options;
	options.connectTimeout = 5s;
	options.proxy.host = "127.0.0.1";
	options.proxy.port = proxyAcceptor.local_endpoint().port();

	auto dns = std::make_shared<DnsCache>(ctx.get_executor());
	auto tls = std::make_shared<StaticTlsProvider>(wrongCert.certPem);
	auto client = std::make_shared<HttpClient>(ctx.get_executor(), tls, dns, options);

	auto result = RunBlocking(ctx, client->Get("https://expected-indexer.invalid/file.nzb", 5s));

	BOOST_REQUIRE(result.has_error());
	BOOST_CHECK(result.error() == Error::TlsVerifyFailed);
}

BOOST_AUTO_TEST_CASE(HttpProxy_HttpsConnect407FailsWithProxyAuthError)
{
	asio::io_context ctx;
	tcp::acceptor proxyAcceptor{ctx, Loopback(0)};
	ProxyState proxyState;

	asio::co_spawn(ctx, RunConnectProxyOnce(proxyAcceptor, Loopback(1),
		"Proxy-Authorization: Basic d3Jvbmc6Y3JlZHM=\r\n",
		"HTTP/1.1 200 Connection established\r\n\r\n", proxyState), asio::detached);

	HttpOptions options;
	options.connectTimeout = 5s;
	options.proxy.host = "127.0.0.1";
	options.proxy.port = proxyAcceptor.local_endpoint().port();
	options.proxy.username = "bad";
	options.proxy.password = "creds";

	auto dns = std::make_shared<DnsCache>(ctx.get_executor());
	auto tls = std::make_shared<StaticTlsProvider>("");
	auto client = std::make_shared<HttpClient>(ctx.get_executor(), tls, dns, options);

	auto result = RunBlocking(ctx, client->Get("https://indexer.proxy-only.invalid/file.nzb", 5s));

	BOOST_REQUIRE(result.has_error());
	BOOST_CHECK(result.error() == Error::HttpProxyAuthentication);
}

BOOST_AUTO_TEST_CASE(HttpProxy_InvalidProxyPortAndUnreachableProxyFailClosed)
{
	asio::io_context ctx;
	tcp::acceptor originAcceptor{ctx, Loopback(0)};
	const uint16_t originPort = originAcceptor.local_endpoint().port();

	std::vector<std::string> originLog;
	asio::co_spawn(ctx, RunPlainHttpServerOnce(originAcceptor,
		"HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok", originLog), asio::detached);

	auto dns = std::make_shared<DnsCache>(ctx.get_executor());
	auto tls = std::make_shared<StaticTlsProvider>("");

	// Invalid port must fail closed with LocalFailure and never contact origin directly.
	{
		HttpOptions badPort;
		badPort.proxy.host = "127.0.0.1";
		badPort.proxy.port = 0;
		auto client = std::make_shared<HttpClient>(ctx.get_executor(), tls, dns, badPort);

		auto result = RunBlocking(ctx, client->Get("http://127.0.0.1:" + std::to_string(originPort) + "/direct", 5s));
		BOOST_REQUIRE(result.has_error());
		BOOST_CHECK(result.error() == Error::LocalFailure);
		BOOST_CHECK(originLog.empty());
	}

	// Unreachable proxy port must fail closed and never fall back to direct.
	{
		tcp::acceptor closedAcceptor{ctx, Loopback(0)};
		const uint16_t unusedPort = closedAcceptor.local_endpoint().port();
		closedAcceptor.close();

		HttpOptions unreachable;
		unreachable.connectTimeout = 5s;
		unreachable.proxy.host = "127.0.0.1";
		unreachable.proxy.port = unusedPort;
		auto client = std::make_shared<HttpClient>(ctx.get_executor(), tls, dns, unreachable);

		auto result = RunBlocking(ctx, client->Get("http://127.0.0.1:" + std::to_string(originPort) + "/direct", 5s));
		BOOST_REQUIRE(result.has_error());
		BOOST_CHECK(result.error() == Error::ConnectFailed);
		BOOST_CHECK(originLog.empty());
	}

	originAcceptor.close();
}

BOOST_AUTO_TEST_CASE(HttpProxy_RedirectFromBypassedLocalToProxiedExternal)
{
	// Reproduces the NZBHydra2 flow: local LAN URL bypassed -> 302 redirect -> external HTTPS indexer via proxy.
	const std::string externalHost = "external-indexer.proxy-only.invalid";
	const GeneratedCert externalCert = MakeSelfSignedCert(externalHost);

	asio::io_context ctx;
	tcp::acceptor localHydraAcceptor{ctx, Loopback(0)};
	tcp::acceptor externalOriginAcceptor{ctx, Loopback(0)};
	tcp::acceptor proxyAcceptor{ctx, Loopback(0)};

	const uint16_t hydraPort = localHydraAcceptor.local_endpoint().port();
	const uint16_t proxyPort = proxyAcceptor.local_endpoint().port();

	std::vector<std::string> hydraLog;
	TlsOriginState externalState;
	ProxyState proxyState;

	const std::string redirectReply =
		"HTTP/1.1 302 Found\r\n"
		"Location: https://" + externalHost + "/getnzb/42\r\n"
		"Content-Length: 0\r\n\r\n";
	const std::string nzbReply =
		"HTTP/1.1 200 OK\r\n"
		"Content-Length: 15\r\n\r\n"
		"<nzb>data</nzb>";

	asio::co_spawn(ctx, RunPlainHttpServerOnce(localHydraAcceptor, redirectReply, hydraLog), asio::detached);
	asio::co_spawn(ctx, RunTlsOriginOnce(externalOriginAcceptor, externalCert, nzbReply, externalState), asio::detached);
	asio::co_spawn(ctx, RunConnectProxyOnce(proxyAcceptor, externalOriginAcceptor.local_endpoint(),
		"Proxy-Authorization: Basic cHJveHk6c2VjcmV0\r\n",
		"HTTP/1.1 200 Connection established\r\n\r\n", proxyState), asio::detached);

	HttpOptions options;
	options.connectTimeout = 5s;
	options.readTimeout = 5s;
	options.writeTimeout = 5s;
	options.proxy.host = "127.0.0.1";
	options.proxy.port = proxyPort;
	options.proxy.username = "proxy";
	options.proxy.password = "secret";
	options.proxy.bypass = "127.0.0.0/8, localhost";

	auto dns = std::make_shared<DnsCache>(ctx.get_executor());
	auto tls = std::make_shared<StaticTlsProvider>(externalCert.certPem);
	auto client = std::make_shared<HttpClient>(ctx.get_executor(), tls, dns, options);

	auto result = RunBlocking(ctx, client->Get("http://127.0.0.1:" + std::to_string(hydraPort) + "/getnzb/local", 5s));

	BOOST_REQUIRE_MESSAGE(result.has_value(),
		"Expected success, got error: " << ToString(result.error()));
	BOOST_CHECK_EQUAL(result->head.status, 200u);
	BOOST_CHECK_EQUAL(result->body, "<nzb>data</nzb>");

	// Local Hydra hit directly and absent from proxy log.
	BOOST_REQUIRE_EQUAL(hydraLog.size(), 1u);
	BOOST_CHECK(hydraLog[0].starts_with("GET /getnzb/local HTTP/1.1\r\n"));

	// Proxy handled ONLY the redirected external HTTPS request.
	BOOST_REQUIRE_EQUAL(proxyState.requests.size(), 1u);
	BOOST_CHECK(proxyState.requests[0].starts_with("CONNECT external-indexer.proxy-only.invalid:443 HTTP/1.1\r\n"));

	// External origin verified SNI and never received Proxy-Authorization.
	BOOST_CHECK_EQUAL(externalState.sni, externalHost);
	BOOST_CHECK(externalState.receivedRequest.find("Proxy-Authorization:") == std::string::npos);
}

BOOST_AUTO_TEST_CASE(HttpProxy_WebDownloaderEndToEndWithBypassRedirectAndGzip)
{
	const std::string externalHost = "feed-indexer.proxy-only.invalid";
	const GeneratedCert externalCert = MakeSelfSignedCert(externalHost);

	async::ExecutorPool pool{1};
	auto executor = pool.Next();

	auto localHydraAcceptor = std::make_shared<tcp::acceptor>(executor, Loopback(0));
	auto externalOriginAcceptor = std::make_shared<tcp::acceptor>(executor, Loopback(0));
	auto proxyAcceptor = std::make_shared<tcp::acceptor>(executor, Loopback(0));

	const uint16_t hydraPort = localHydraAcceptor->local_endpoint().port();
	const uint16_t proxyPort = proxyAcceptor->local_endpoint().port();

	auto hydraLog = std::make_shared<std::vector<std::string>>();
	auto externalState = std::make_shared<TlsOriginState>();
	auto proxyState = std::make_shared<ProxyState>();

	const std::string plainNzb = "<nzb><file subject=\"demo\"/></nzb>";
	std::string bodyPayload = plainNzb;
	std::string encodingHeader;
#ifndef DISABLE_GZIP
	std::array<char, 512> gzBuf{};
	const uint32 gzLen = ZLib::GZip(plainNzb.data(), static_cast<int>(plainNzb.size()),
		gzBuf.data(), static_cast<int>(gzBuf.size()));
	BOOST_REQUIRE_GT(gzLen, 0u);
	bodyPayload.assign(gzBuf.data(), gzLen);
	encodingHeader = "Content-Encoding: gzip\r\n";
#endif

	const std::string redirectReply =
		"HTTP/1.1 302 Found\r\n"
		"Location: https://" + externalHost + "/api/download\r\n"
		"Content-Length: 0\r\n\r\n";
	const std::string originReply =
		"HTTP/1.1 200 OK\r\n"
		"Content-Disposition: attachment; filename=\"release.nzb\"\r\n" +
		encodingHeader +
		"Content-Length: " + std::to_string(bodyPayload.size()) + "\r\n\r\n" +
		bodyPayload;

	asio::co_spawn(executor, [localHydraAcceptor, redirectReply, hydraLog]() -> Awaitable<void>
	{
		co_await RunPlainHttpServerOnce(*localHydraAcceptor, redirectReply, *hydraLog);
	}, asio::detached);
	asio::co_spawn(executor, [externalOriginAcceptor, externalCert, originReply, externalState]() -> Awaitable<void>
	{
		co_await RunTlsOriginOnce(*externalOriginAcceptor, externalCert, originReply, *externalState);
	}, asio::detached);
	asio::co_spawn(executor, [proxyAcceptor, upstream = externalOriginAcceptor->local_endpoint(), proxyState]() -> Awaitable<void>
	{
		co_await RunConnectProxyOnce(*proxyAcceptor, upstream,
			"Proxy-Authorization: Basic dXNlcjpwYXNz\r\n",
			"HTTP/1.1 200 Connection established\r\n\r\n", *proxyState);
	}, asio::detached);

	HttpOptions options;
	options.connectTimeout = 5s;
	options.readTimeout = 5s;
	options.writeTimeout = 5s;
	options.proxy.host = "127.0.0.1";
	options.proxy.port = proxyPort;
	options.proxy.username = "user";
	options.proxy.password = "pass";
	options.proxy.bypass = "127.0.0.0/8";

	auto dns = std::make_shared<DnsCache>(executor);
	auto tls = std::make_shared<StaticTlsProvider>(externalCert.certPem);
	auto client = std::make_shared<HttpClient>(executor, tls, dns, options);

	TempDir dir;
	const fs::path outPath = dir.Path() / "downloaded.nzb";

	WebDownloader downloader;
	downloader.SetHttpClient(client);
	downloader.SetInfoName("test-nzb");
	downloader.SetUrl(("http://127.0.0.1:" + std::to_string(hydraPort) + "/hydra/get").c_str());
	downloader.SetOutputFilename(fs::u8string(outPath).c_str());
	downloader.SetCertVerifLevel(::Options::ECertVerifLevel::cvStrict);

	const WebDownloader::EStatus status = downloader.DownloadWithRedirects(5);

	BOOST_CHECK_EQUAL(status, WebDownloader::adFinished);
	BOOST_REQUIRE(downloader.GetOriginalFilename());
	BOOST_CHECK_EQUAL(std::string(downloader.GetOriginalFilename()), "release.nzb");

	std::ifstream in(outPath, std::ios::binary);
	BOOST_REQUIRE(in.is_open());
	const std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
	BOOST_CHECK_EQUAL(content, plainNzb);

	client->CancelAll();
	client->WaitIdle();
	pool.Stop();

	BOOST_REQUIRE_EQUAL(hydraLog->size(), 1u);
	BOOST_REQUIRE_EQUAL(proxyState->requests.size(), 1u);
	BOOST_CHECK(proxyState->requests[0].starts_with("CONNECT feed-indexer.proxy-only.invalid:443 HTTP/1.1\r\n"));
	BOOST_CHECK_EQUAL(externalState->sni, externalHost);
	BOOST_CHECK(externalState->receivedRequest.find("Proxy-Authorization:") == std::string::npos);
}

BOOST_AUTO_TEST_SUITE_END()
