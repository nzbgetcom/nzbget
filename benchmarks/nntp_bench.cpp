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

#include "ArticleDecoder.h"
#include "daemon/network/Connection.h"
#include "NntpClient.h"

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/use_future.hpp>

#include <sys/resource.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <new>
#include <string>
#include <vector>

using namespace network;
using namespace network::nntp;

namespace
{

thread_local size_t t_allocations = 0;

}

void* operator new(size_t size)
{
	++t_allocations;
	if (void* p = std::malloc(size ? size : 1))
	{
		return p;
	}
	throw std::bad_alloc();
}

void operator delete(void* p) noexcept
{
	std::free(p);
}

void operator delete(void* p, size_t) noexcept
{
	std::free(p);
}

namespace
{

struct Args
{
	std::string idsPath;
	unsigned short port = 0;
	size_t depth = 8;
	size_t articles = 0;
};

struct Report
{
	size_t articlesFailed = 0;
	size_t bytes = 0;
	double wallSeconds = 0;
	double cpuSeconds = 0;
	size_t allocsFirstBatch = 0;
	size_t allocsSteady = 0;
	std::vector<double> latenciesMs;
	std::string error;
};

// Flags come in pairs, so argc must be odd.
bool ParseArgs(int argc, char** argv, Args& args)
{
	if (argc % 2 == 0)
	{
		return false;
	}
	for (int i = 1; i < argc; i += 2)
	{
		const std::string_view flag = argv[i];
		const unsigned long value = std::strtoul(argv[i + 1], nullptr, 10);
		if (flag == "--ids")
		{
			args.idsPath = argv[i + 1];
		}
		else if (flag == "--port")
		{
			args.port = static_cast<unsigned short>(value);
		}
		else if (flag == "--depth")
		{
			args.depth = value;
		}
		else if (flag == "--articles")
		{
			args.articles = value;
		}
		else
		{
			return false;
		}
	}
	return !args.idsPath.empty() && args.port != 0 && args.depth > 0;
}

bool LoadIds(const std::string& path, std::vector<std::string>& ids)
{
	std::ifstream file(path);
	for (std::string line; std::getline(file, line);)
	{
		if (!line.empty() && line.back() == '\r')
		{
			line.pop_back();
		}
		if (!line.empty())
		{
			ids.push_back(std::move(line));
		}
	}
	return !ids.empty();
}

double CpuSeconds()
{
	rusage usage{};
	getrusage(RUSAGE_SELF, &usage);
	return usage.ru_utime.tv_sec + usage.ru_utime.tv_usec / 1e6 + usage.ru_stime.tv_sec + usage.ru_stime.tv_usec / 1e6;
}

long MaxRssKb()
{
	rusage usage{};
	getrusage(RUSAGE_SELF, &usage);
#ifdef __APPLE__
	return usage.ru_maxrss / 1024;
#else
	return usage.ru_maxrss;
#endif
}

double Percentile(const std::vector<double>& sorted, double p)
{
	if (sorted.empty())
	{
		return 0;
	}
	return sorted[std::min(sorted.size() - 1, static_cast<size_t>(p * sorted.size()))];
}

Awaitable<Result<void>> ReadBody(NntpClient& client, ArticleDecoder& decoder, size_t& produced)
{
	for (;;)
	{
		const std::span<char> pending = client.Buffer().Pending();
		if (pending.empty())
		{
			if (auto r = co_await client.Fill(); r.has_error())
			{
				co_return r.error();
			}
			continue;
		}
		const DecodeStep step = decoder.Decode(pending, pending);
		client.Buffer().Consume(step.consumed);
		produced += step.produced;
		if (step.complete)
		{
			client.FinishBody();
			co_return Result<void>{};
		}
		if (step.consumed == 0 && step.produced == 0)
		{
			if (auto r = co_await client.Fill(); r.has_error())
			{
				co_return r.error();
			}
		}
	}
}

Awaitable<Result<void>> RunBatch(NntpClient& client, ArticleDecoder& decoder, std::span<const std::string_view> batch, Report& report)
{
	const auto start = std::chrono::steady_clock::now();
	if (auto sent = co_await client.SendBodyBatch(batch); sent.has_error())
	{
		co_return sent.error();
	}
	for (std::string_view id : batch)
	{
		if (auto status = co_await client.ReadBodyStatus(id); status.has_error())
		{
			co_return status.error();
		}
		decoder.Create(ArticleFormat::Yenc, true);
		size_t produced = 0;
		if (auto body = co_await ReadBody(client, decoder, produced); body.has_error())
		{
			co_return body.error();
		}
		if (decoder.Finish() != DecodeStatus::Finished)
		{
			++report.articlesFailed;
		}
		report.bytes += produced;
		report.latenciesMs.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
	}
	co_return Result<void>{};
}

Awaitable<Report> RunSession(asio::io_context& ctx, tcp::endpoint endpoint, std::span<const std::string_view> ids, size_t depth)
{
	Report report;
	Options options;
	options.connectTimeout = std::chrono::seconds(10);
	options.readTimeout = std::chrono::seconds(30);
	options.writeTimeout = std::chrono::seconds(30);

	auto connection = std::make_shared<Connection>(ctx.get_executor(), options, nullptr);
	if (auto r = co_await connection->Connect(endpoint); r.has_error())
	{
		report.error = "connect";
		co_return report;
	}
	auto client = std::make_shared<NntpClient>(connection);
	if (auto r = co_await client->ReadReply(); r.has_error() || (r.value().code != 200 && r.value().code != 201))
	{
		report.error = "greeting";
		co_return report;
	}
	auto decoder = std::make_unique<ArticleDecoder>();
	report.latenciesMs.reserve(ids.size());

	const double cpu0 = CpuSeconds();
	const auto t0 = std::chrono::steady_clock::now();
	for (size_t first = 0; first < ids.size(); first += depth)
	{
		const auto batch = ids.subspan(first, std::min(depth, ids.size() - first));
		const size_t before = t_allocations;
		if (auto r = co_await RunBatch(*client, *decoder, batch, report); r.has_error())
		{
			report.error = "transfer:" + std::to_string(static_cast<int>(r.error()));
			co_return report;
		}
		const size_t used = t_allocations - before;
		if (first == 0)
		{
			report.allocsFirstBatch = used;
		}
		else
		{
			report.allocsSteady += used;
		}
	}
	report.wallSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
	report.cpuSeconds = CpuSeconds() - cpu0;
	co_return report;
}

}

int main(int argc, char** argv)
{
	rapidyenc_decode_init();
	rapidyenc_crc_init();

	Args args;
	std::vector<std::string> ids;
	if (!ParseArgs(argc, argv, args) || !LoadIds(args.idsPath, ids))
	{
		std::fprintf(stderr, "usage: nntp_bench --ids FILE --port PORT [--depth N] [--articles N]\n");
		return 2;
	}
	if (args.articles > 0 && args.articles < ids.size())
	{
		ids.resize(args.articles);
	}
	const std::vector<std::string_view> views(ids.begin(), ids.end());

	asio::io_context ctx;
	const tcp::endpoint endpoint(asio::ip::make_address("127.0.0.1"), args.port);
	auto future = asio::co_spawn(ctx, RunSession(ctx, endpoint, views, args.depth), asio::use_future);
	ctx.run();
	Report report = future.get();

	std::sort(report.latenciesMs.begin(), report.latenciesMs.end());
	const double throughput = report.wallSeconds > 0 ? report.bytes / report.wallSeconds / 1e6 : 0;
	const double cpuPerGb = report.bytes > 0 ? report.cpuSeconds / (report.bytes / 1e9) : 0;
	std::printf("{\"depth\":%zu,\"articles\":%zu,\"articles_failed\":%zu,\"bytes\":%zu,\"wall_s\":%.6f,\"cpu_s\":%.6f,"
		"\"throughput_mb_s\":%.3f,\"cpu_s_per_gb\":%.6f,\"p50_ms\":%.3f,\"p95_ms\":%.3f,\"p99_ms\":%.3f,"
		"\"allocs_first_batch\":%zu,\"allocs_steady\":%zu,\"max_rss_kb\":%ld,\"error\":\"%s\"}\n",
		args.depth, report.latenciesMs.size(), report.articlesFailed, report.bytes, report.wallSeconds, report.cpuSeconds,
		throughput, cpuPerGb, Percentile(report.latenciesMs, 0.50), Percentile(report.latenciesMs, 0.95),
		Percentile(report.latenciesMs, 0.99), report.allocsFirstBatch, report.allocsSteady, MaxRssKb(), report.error.c_str());

	return report.error.empty() && report.articlesFailed == 0 ? 0 : 1;
}
