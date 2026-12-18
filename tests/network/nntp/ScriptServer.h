/*
 *  This file is part of nzbget
 *
 *  Copyright (C) 2026 Andrei Prygounkov <hugbug@users.sourceforge.net>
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
 *  along with this program; if not, write to the Free Software
 *  Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA
 */

#ifndef TESTS_NETWORK_NNTP_SCRIPT_SERVER_H
#define TESTS_NETWORK_NNTP_SCRIPT_SERVER_H

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <initializer_list>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "daemon/network/NetworkComponent.h"

namespace nntptest
{

namespace asio = boost::asio;
using namespace std::chrono_literals;

// Serves one scripted session per entry of sessions: entry[0] is the greeting, then one reply per client line.
// Sessions are accepted in order and served concurrently, so a session can stay open while the next one dials.
// Blocking, runs on its own threads.
class ScriptServer
{
public:
	// pipelined: the article answers are written only after every article command has arrived, so a client that
	// waits for each answer before it sends the next command never gets the second one.
	// closeAfterAnswers: the stream ends after those answers; the script keeps reading until the client closes.
	// Both flags apply to every session.
	// initializer_list, not vector: a braced pair of strings must keep selecting the single-session overload.
	explicit ScriptServer(std::initializer_list<std::vector<std::string>> sessions, bool pipelined = false,
						  bool closeAfterAnswers = false)
		: m_acceptor(m_context, {asio::ip::make_address("127.0.0.1"), 0}), m_sessions(sessions), m_pipelined(pipelined),
		  m_closeAfterAnswers(closeAfterAnswers), m_thread([this] { Run(); })
	{
	}

	explicit ScriptServer(std::vector<std::string> replies, bool pipelined = false, bool closeAfterAnswers = false)
		: ScriptServer(std::initializer_list<std::vector<std::string>>{std::move(replies)}, pipelined,
					   closeAfterAnswers)
	{
	}

	// Commands the script has consumed so far; a test waits on it to know a batch is in flight.
	int Commands() const { return m_commands.load(); }

	// Sessions the client has opened so far; a test waits on it to know how many dials were made.
	int Accepts() const { return m_accepts.load(); }

	// Sessions with an index below count may send their greeting; the others hold it, so a test can keep a dial open.
	void AllowSessions(size_t count) { m_greetingsAllowed = count; }

	// Every reply, the greeting included, waits for this delay: one round trip. A pipelined batch of answers waits
	// once.
	void SetReplyDelay(std::chrono::milliseconds delay) { m_replyDelayMs = static_cast<int>(delay.count()); }

	~ScriptServer()
	{
		AllowSessions(m_sessions.size());
		// A session the client never dialed would keep accept() waiting forever: a throwaway connect wakes it, and
		// Run() returns because m_stopping is set first.
		m_stopping = true;
		asio::ip::tcp::socket wake(m_context);
		boost::system::error_code ignored;
		wake.connect({asio::ip::make_address("127.0.0.1"), Port()}, ignored);
		m_thread.join();
		for (std::thread& handler : m_handlers)
		{
			handler.join();
		}
	}

	ScriptServer(const ScriptServer&) = delete;
	ScriptServer& operator=(const ScriptServer&) = delete;

	uint16_t Port() const { return m_acceptor.local_endpoint().port(); }

	// True once the client has closed its end of the connection.
	bool ClientClosed() const { return m_clientClosed.load(); }

	// True once the client has connected: a test waits on it to know a dial is in flight.
	bool Accepted() const { return m_accepted.load(); }

private:
	void Run()
	{
		for (size_t index = 0; index < m_sessions.size(); ++index)
		{
			const std::vector<std::string>& replies = m_sessions[index];
			asio::ip::tcp::socket socket(m_context);
			boost::system::error_code ec;
			m_acceptor.accept(socket, ec);
			if (ec || m_stopping)
			{
				return;
			}
			m_accepted = true;
			m_accepts++;
			m_handlers.emplace_back(std::thread([this, index, &replies, socket = std::move(socket)]() mutable
												{ Serve(socket, replies, index); }));
		}
	}

	void Serve(asio::ip::tcp::socket& socket, const std::vector<std::string>& replies, size_t index)
	{
		asio::streambuf input;
		try
		{
			while (index >= m_greetingsAllowed.load())
			{
				std::this_thread::sleep_for(5ms);
			}
			Reply(socket, replies.front());
			if (m_pipelined)
			{
				assert(replies.size() >= 2);
				// Replies 1 (GROUP) and the article answers after it: the answers wait for all article commands.
				ReadCommand(socket, input);
				Reply(socket, replies[1]);
				for (size_t i = 2; i < replies.size(); ++i)
				{
					ReadCommand(socket, input);
				}
				Delay();
				for (size_t i = 2; i < replies.size(); ++i)
				{
					asio::write(socket, asio::buffer(replies[i]));
				}
				if (m_closeAfterAnswers)
				{
					// FIN, not RST: the client sees the end of the stream while every command it sent is still read.
					socket.shutdown(asio::ip::tcp::socket::shutdown_send);
				}
			}
			else
			{
				for (size_t i = 1; i < replies.size(); ++i)
				{
					ReadCommand(socket, input);
					Reply(socket, replies[i]);
				}
				if (m_closeAfterAnswers)
				{
					// FIN after the answers, as in the pipelined branch: a later command gets end of stream.
					socket.shutdown(asio::ip::tcp::socket::shutdown_send);
				}
			}
			// Keep the connection open until the client closes it, so an unanswered command stays unanswered.
			boost::system::error_code ec;
			while (ReadCommand(socket, input, ec))
			{
			}
			m_clientClosed = ec == asio::error::eof || ec == asio::error::connection_reset;
		}
		catch (const std::exception&)
		{
			// The client closed early; the test reports the client-side result.
		}
	}

	// Each session has its own thread, so sleeping here delays only this session's replies.
	void Delay() const { std::this_thread::sleep_for(std::chrono::milliseconds(m_replyDelayMs.load())); }

	void Reply(asio::ip::tcp::socket& socket, const std::string& text) const
	{
		Delay();
		asio::write(socket, asio::buffer(text));
	}

	// Only the command the script reads is consumed: a pipelined command behind it must stay readable.
	bool ReadCommand(asio::ip::tcp::socket& socket, asio::streambuf& input, boost::system::error_code& ec)
	{
		asio::read_until(socket, input, "\n", ec);
		if (ec)
		{
			return false;
		}
		const std::string buffered(asio::buffers_begin(input.data()), asio::buffers_end(input.data()));
		input.consume(buffered.find('\n') + 1);
		m_commands++;
		return true;
	}

	void ReadCommand(asio::ip::tcp::socket& socket, asio::streambuf& input)
	{
		boost::system::error_code ec;
		if (!ReadCommand(socket, input, ec))
		{
			throw boost::system::system_error(ec);
		}
	}

	asio::io_context m_context;
	asio::ip::tcp::acceptor m_acceptor;
	std::vector<std::vector<std::string>> m_sessions;
	bool m_pipelined;
	bool m_closeAfterAnswers;
	std::atomic<int> m_commands{0};
	std::atomic<int> m_accepts{0};
	std::atomic<size_t> m_greetingsAllowed{1};
	std::atomic<int> m_replyDelayMs{0};
	std::atomic<bool> m_clientClosed{false};
	std::atomic<bool> m_accepted{false};
	std::atomic<bool> m_stopping{false};
	std::vector<std::thread> m_handlers; // one per accepted session; written only by m_thread
	std::thread m_thread;				 // declared last: it starts Run() once every member above exists
};

} // namespace nntptest

#endif
