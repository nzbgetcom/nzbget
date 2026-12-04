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

#include "boost/test/unit_test.hpp"
#include "Scheduler.h"

BOOST_AUTO_TEST_SUITE(MainTest)

BOOST_AUTO_TEST_CASE(ExtensionTaskNotDuplicatedOnReAdd)
{
	Scheduler scheduler;
	scheduler.AddTask(std::make_unique<Scheduler::Task>(Scheduler::Task::EXTENSION_TASK, 1, 15, 0, Scheduler::scExtensions, "Completion"));
	const Scheduler::Task* first = scheduler.GetTasks().front().get();

	scheduler.AddTask(std::make_unique<Scheduler::Task>(Scheduler::Task::EXTENSION_TASK, 1, 15, 0, Scheduler::scExtensions, "Completion"));

	BOOST_REQUIRE_EQUAL(scheduler.GetTasks().size(), 1);
	BOOST_CHECK(scheduler.GetTasks().front().get() == first);
}

BOOST_AUTO_TEST_CASE(SettingsTaskNotDeduplicated)
{
	Scheduler scheduler;
	scheduler.AddTask(std::make_unique<Scheduler::Task>(1, 1, 15, 0, Scheduler::scExtensions, "Completion"));
	scheduler.AddTask(std::make_unique<Scheduler::Task>(1, 1, 15, 0, Scheduler::scExtensions, "Completion"));

	BOOST_CHECK_EQUAL(scheduler.GetTasks().size(), 2);
}

BOOST_AUTO_TEST_SUITE_END()
