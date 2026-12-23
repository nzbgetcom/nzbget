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
 *  along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "nzbget.h"

#include <boost/test/unit_test.hpp>

#include <chrono>
#include <filesystem>
#include <fstream>

#include "DiskComponent.h"
#include "ExecutorPool.h"
#include "HistoryCoordinator.h"
#include "NetworkComponent.h"
#include "NntpComponent.h"
#include "Options.h"
#include "QueueCoordinator.h"
#include "SessionOpener.h"
#include "TestSupport.h"

BOOST_AUTO_TEST_SUITE(QueueTest)

namespace
{

// Returning an item from history goes through the queue coordinator.
struct CoordinatorGuard
{
	async::ExecutorPool control{1};
	async::ExecutorPool networkPool{1};
	network::NetworkComponent network{network::NetworkComponent::Config{.certCheck = false}, networkPool.Next()};
	network::nntp::NntpComponent nntp{
		networkPool, std::make_unique<network::nntp::DialConnectorFactory>(network.GetTlsContexts()), control.At(0)};
	async::ExecutorPool diskPool{1};
	disk::DiskComponent disk{diskPool, 1};
	QueueCoordinator queue{control.At(0), nntp, disk, disk.Files()};
	QueueCoordinator* previous = std::exchange(g_QueueCoordinator, &queue);
	~CoordinatorGuard() { g_QueueCoordinator = previous; }
};

// A history item with files in the given states, whose destination directory was never created.
class UnwrittenHistory
{
public:
	explicit UnwrittenHistory(std::initializer_list<CompletedFile::EStatus> files)
		: m_root(fs::temp_directory_path() /
				 ("nzbget-history-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())))
	{
		fs::create_directories(m_root);
		const fs::path config = m_root / "nzbget.conf";
		std::ofstream(config) << "MainDir=" << m_root.string() << "\nDupeCheck=no\n";
		m_options = std::make_unique<Options>("nzbget", config.string().c_str(), true, nullptr, nullptr);
		g_Options = m_options.get();

		auto nzbInfo = std::make_unique<NzbInfo>();
		m_id = nzbInfo->GetId();
		nzbInfo->SetName("parked");
		nzbInfo->SetDestDir((m_root / "inter" / "parked").string().c_str());
		for (CompletedFile::EStatus status : files)
		{
			nzbInfo->GetCompletedFiles()->emplace_back(1, "file.dat", "", status, 0, false, "", "");
		}
		m_queue.GetHistory()->Add(std::make_unique<HistoryInfo>(std::move(nzbInfo)), true);
	}

	~UnwrittenHistory()
	{
		std::error_code ec;
		fs::remove_all(m_root, ec);
	}

	// True when the item went back to the download queue.
	bool RetryFailed()
	{
		IdList ids{m_id};
		HistoryCoordinator().EditList(&m_queue, &ids, DownloadQueue::eaHistoryRetryFailed, nullptr);
		return m_queue.GetHistory()->empty() && m_queue.GetQueue()->size() == 1;
	}

private:
	fs::path m_root;
	OptionsGuard m_optionsGuard;
	std::unique_ptr<Options> m_options;
	TestDownloadQueue m_queue;
	CoordinatorGuard m_coordinator;
	int m_id = 0;
};

} // namespace

// A parked download has its parts in the temporary directory only; retrying creates the destination while downloading.
BOOST_AUTO_TEST_CASE(RetryParkedDownloadWithoutDirectoryReturnsItToQueue)
{
	BOOST_CHECK(UnwrittenHistory({CompletedFile::cfNone, CompletedFile::cfPartial}).RetryFailed());
}

// A fully downloaded file is not fetched again, so its missing directory means the file is lost.
BOOST_AUTO_TEST_CASE(RetryWithSuccessfulFileRemovedStaysInHistory)
{
	BOOST_CHECK(!UnwrittenHistory({CompletedFile::cfSuccess, CompletedFile::cfPartial}).RetryFailed());
}

// Cleaned-up history has no files left to download.
BOOST_AUTO_TEST_CASE(RetryWithoutFilesAndDirectoryStaysInHistory) { BOOST_CHECK(!UnwrittenHistory({}).RetryFailed()); }

BOOST_AUTO_TEST_SUITE_END()
