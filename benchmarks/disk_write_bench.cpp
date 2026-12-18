// Disk write cost per article: reopen per article (current DirectWrite path), kept FILE*, kept fd with pwrite.
// Standalone POSIX/C stdio, no nzbget code, so the three write strategies are compared on equal terms.
#include <algorithm>
#include <chrono>
#include <iterator>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <fcntl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

namespace
{

constexpr size_t ArticleBytes = 716800; // typical decoded article, ~700 KiB
constexpr size_t ArticleCount = 384;    // 384 articles, file size ~275 MB
constexpr size_t Repeats = 3;

double CpuSeconds()
{
	rusage usage{};
	getrusage(RUSAGE_SELF, &usage);
	auto toSeconds = [](const timeval& tv) { return tv.tv_sec + tv.tv_usec / 1e6; };
	return toSeconds(usage.ru_utime) + toSeconds(usage.ru_stime);
}

// Articles arrive out of order; a stride coprime to the count visits every article once.
size_t ArticleAt(size_t step)
{
	return (step * 197) % ArticleCount;
}

struct Result
{
	double cpuSeconds = 0;
	double wallSeconds = 0;
};

// Current path: fopen + setvbuf (one article-sized buffer) + fseek + fwrite + fclose for every article.
Result ReopenPerArticle(const std::string& path, size_t chunk, const std::vector<char>& data)
{
	const double cpu0 = CpuSeconds();
	const auto wall0 = std::chrono::steady_clock::now();
	for (size_t step = 0; step < ArticleCount; ++step)
	{
		const size_t index = ArticleAt(step);
		FILE* file = fopen(path.c_str(), "r+b");
		setvbuf(file, nullptr, _IOFBF, ArticleBytes);
		fseeko(file, static_cast<off_t>(index * ArticleBytes), SEEK_SET);
		for (size_t done = 0; done < ArticleBytes; done += chunk)
		{
			fwrite(data.data() + done, 1, std::min(chunk, ArticleBytes - done), file);
		}
		fclose(file);
	}
	const auto wall1 = std::chrono::steady_clock::now();
	return {CpuSeconds() - cpu0, std::chrono::duration<double>(wall1 - wall0).count()};
}

// Kept FILE*: no open/close per article, still one fseek per article and buffered fwrite.
Result KeptFile(const std::string& path, size_t chunk, const std::vector<char>& data)
{
	FILE* file = fopen(path.c_str(), "r+b");
	const double cpu0 = CpuSeconds();
	const auto wall0 = std::chrono::steady_clock::now();
	for (size_t step = 0; step < ArticleCount; ++step)
	{
		const size_t index = ArticleAt(step);
		fseeko(file, static_cast<off_t>(index * ArticleBytes), SEEK_SET);
		for (size_t done = 0; done < ArticleBytes; done += chunk)
		{
			fwrite(data.data() + done, 1, std::min(chunk, ArticleBytes - done), file);
		}
	}
	const auto wall1 = std::chrono::steady_clock::now();
	const Result result{CpuSeconds() - cpu0, std::chrono::duration<double>(wall1 - wall0).count()};
	fclose(file);
	return result;
}

// Kept fd: one pwrite per chunk at an explicit offset, no stream state.
Result KeptDescriptor(const std::string& path, size_t chunk, const std::vector<char>& data)
{
	const int fd = open(path.c_str(), O_WRONLY);
	const double cpu0 = CpuSeconds();
	const auto wall0 = std::chrono::steady_clock::now();
	for (size_t step = 0; step < ArticleCount; ++step)
	{
		const size_t index = ArticleAt(step);
		const off_t base = static_cast<off_t>(index * ArticleBytes);
		for (size_t done = 0; done < ArticleBytes; done += chunk)
		{
			pwrite(fd, data.data() + done, std::min(chunk, ArticleBytes - done), base + static_cast<off_t>(done));
		}
	}
	const auto wall1 = std::chrono::steady_clock::now();
	const Result result{CpuSeconds() - cpu0, std::chrono::duration<double>(wall1 - wall0).count()};
	close(fd);
	return result;
}

double Median(std::vector<double> values)
{
	std::sort(values.begin(), values.end());
	return values[values.size() / 2];
}

}

int main(int argc, char** argv)
{
	const std::string dir = argc > 1 ? argv[1] : ".";
	const std::string path = dir + "/disk_write_bench.tmp";
	const size_t totalBytes = ArticleCount * ArticleBytes;
	const double gigabytes = totalBytes / 1e9;

	std::vector<char> data(ArticleBytes);
	for (size_t i = 0; i < data.size(); ++i)
	{
		data[i] = static_cast<char>('A' + i % 26);
	}

	const size_t chunks[] = {16384, 65536, 262144, 1048576, ArticleBytes};
	const char* chunkNames[] = {"16K", "64K", "256K", "1M", "article"};
	std::printf("%-16s %-8s %12s %10s %10s\n", "variant", "chunk", "cpu s/GB", "wall s", "MB/s");
	for (size_t c = 0; c < std::size(chunks); ++c)
	{
		struct Variant
		{
			const char* name;
			Result (*run)(const std::string&, size_t, const std::vector<char>&);
		};
		const Variant variants[] = {{"reopen", ReopenPerArticle}, {"kept-FILE", KeptFile}, {"kept-fd-pwrite", KeptDescriptor}};
		for (const Variant& variant : variants)
		{
			std::vector<double> cpu;
			std::vector<double> wall;
			for (size_t repeat = 0; repeat < Repeats; ++repeat)
			{
				// Same starting state every run: a fresh preallocated file, as CreateOutputFile does.
				unlink(path.c_str());
				FILE* create = fopen(path.c_str(), "wb");
				fclose(create);
				truncate(path.c_str(), static_cast<off_t>(totalBytes));
				const Result result = variant.run(path, chunks[c], data);
				cpu.push_back(result.cpuSeconds / gigabytes);
				wall.push_back(result.wallSeconds);
			}
			const double medianWall = Median(wall);
			std::printf("%-16s %-8s %12.3f %10.3f %10.1f\n", variant.name, chunkNames[c], Median(cpu), medianWall,
				totalBytes / 1e6 / medianWall);
		}
	}
	unlink(path.c_str());
	return 0;
}
