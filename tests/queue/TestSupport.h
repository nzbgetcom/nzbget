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
 *  along with this program. If not, see <https://www.gnu.org/licenses/>.
 */

#ifndef TESTS_QUEUE_TEST_SUPPORT_H
#define TESTS_QUEUE_TEST_SUPPORT_H

#include "nzbget.h"

#include "DownloadInfo.h"
#include "Options.h"

namespace
{

// Options registers itself as g_Options and clears it on destruction; the guard restores the shared test instance.
struct OptionsGuard
{
	Options* oldOptions = g_Options;
	~OptionsGuard() { g_Options = oldOptions; }
};

class TestDownloadQueue final : public DownloadQueue
{
public:
	TestDownloadQueue()
	{
		Init(this);
		Loaded();
	}
	~TestDownloadQueue() { Final(); }
	bool EditEntry(int, EEditAction, const char*) override { return false; }
	bool EditList(IdList*, NameList*, EMatchMode, EEditAction, const char*) override { return false; }
	void HistoryChanged() override {}
	void Save() override {}
	void SaveChanged() override {}
};

} // namespace

#endif // TESTS_QUEUE_TEST_SUPPORT_H
