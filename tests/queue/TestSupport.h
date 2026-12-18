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
