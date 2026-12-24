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

#ifndef NETWORK_TLS_CONTEXTS_H
#define NETWORK_TLS_CONTEXTS_H

#include <atomic>
#include <map>
#include <memory>
#include <string>
#include <utility>

#include <openssl/x509.h>

#include "Error.h"
#include "FileSystem.h"
#include "Network.h"
#include "TlsProvider.h"

namespace network
{

/** Attaches the trust store (if any) and sets peer verification on a client context. */
void ConfigureVerification(SSL_CTX* ctx, X509_STORE* store, bool verify);

/**
 * Owns the CA trust store and client TLS contexts, created lazily per (certificate check enabled, cipher).
 * Only the cache is touched on the executor given at construction; a returned context is immutable and may be used on any thread.
 */
class TlsContexts final : public TlsProvider
{
public:
	struct Config
	{
		fs::path certStore; // CA file or directory; required when certCheck is enabled
		bool certCheck{true};
	};

	/** The executor pool that owns @p executor must outlive this object: the executor's implementation lives in its io_context. */
	TlsContexts(Config config, Executor executor);

	TlsContexts(const TlsContexts&) = delete;
	TlsContexts& operator=(const TlsContexts&) = delete;

	/** Returns the cached context for the key, creating it on first use; Canceled after Close(). */
	Awaitable<Result<std::shared_ptr<ssl::context>>> Get(CertVerification verification, std::string cipher = {}) override;
	std::shared_ptr<X509_STORE> GetCertStore() const noexcept { return m_certStore; }

	/**
	 * After Close(), Get returns at once. A call that already passed the check is not cancelled:
	 * its owner must finish it before the executor stops.
	 */
	void Close() noexcept { m_closed.store(true, std::memory_order_release); }

private:
	using Key = std::pair<bool, std::string>;

	Awaitable<Result<std::shared_ptr<ssl::context>>> GetOnExecutor(CertVerification verification, std::string cipher);

	Executor m_executor;
	std::atomic<bool> m_closed{false};
	bool m_certCheck{true};
	std::shared_ptr<X509_STORE> m_certStore;
	std::map<Key, std::shared_ptr<ssl::context>> m_contexts;
};

}

#endif // NETWORK_TLS_CONTEXTS_H
