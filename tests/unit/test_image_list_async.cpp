#include <catch2/catch_test_macros.hpp>
#include <glib/gstdio.h>

#include <algorithm>
#include <cstring>
#include <functional>
#include <list>
#include <string>

#include "ImageList.h"
#include "IImageListEventHandler.h"
#include "Browser.h"
#include "FolderTree.h"
#include "Statusbar.h"
#include "Preferences.h"
#include "QuiverPrefs.h"
#include "test_helpers.h"
#include <utime.h>

// Fills a directory with a small set of sample image files so the async
// loader has something (and only something) to enumerate.
static void seed_dir(const std::string& dir, int count)
{
    std::string src = QuiverTest_GetImagesDir() + "/sample_4k.jpg";
    gchar* data = nullptr;
    gsize len = 0;
    REQUIRE(g_file_get_contents(src.c_str(), &data, &len, nullptr));
    for (int i = 0; i < count; i++)
    {
        std::string dest = dir + "/img" + std::to_string(i) + ".jpg";
        REQUIRE(g_file_set_contents(dest.c_str(), data, (gssize)len, nullptr));
    }
    g_free(data);
}

static void seed_sample_file(const std::string& dest)
{
    std::string src = QuiverTest_GetImagesDir() + "/sample_4k.jpg";
    gchar* data = nullptr;
    gsize len = 0;
    REQUIRE(g_file_get_contents(src.c_str(), &data, &len, nullptr));
    REQUIRE(g_file_set_contents(dest.c_str(), data, (gssize)len, nullptr));
    g_free(data);
}

static std::string make_temp_dir()
{
    char tpl[] = "/tmp/quiver_imlist_asynctest_XXXXXX";
    char* dir = g_mkdtemp(tpl);
    REQUIRE(dir != nullptr);
    return std::string(dir);
}

// A seeded subdirectory, so sibling folders can be given names that decide
// their sort order relative to each other.
static std::string make_sub_dir(const std::string& parent, const std::string& name)
{
    std::string dir = parent + "/" + name;
    REQUIRE(g_mkdir(dir.c_str(), 0755) == 0);
    return dir;
}

static std::string path_to_uri(const std::string& path)
{
    gchar* uri = g_filename_to_uri(path.c_str(), nullptr, nullptr);
    REQUIRE(uri != nullptr);
    std::string str(uri);
    g_free(uri);
    return str;
}

// Runs the main loop until the predicate becomes true (or a timeout passes),
// which lets the async load's worker thread finish and its g_idle commit run.
static void pump_until(std::function<bool()> done, guint timeout_ms = 10000)
{
    gint64 deadline = g_get_monotonic_time() + timeout_ms * G_TIME_SPAN_MILLISECOND;
    while (g_get_monotonic_time() < deadline && !done())
    {
        /* Blocking iteration can wait forever once the worker has finished
         * and no further GLib sources are pending, even though the deadline
         * has passed. */
        g_main_context_iteration(nullptr, FALSE);
        g_usleep(1000);
    }
}

TEST_CASE("ImageList async folder load: selectFirstItem lands on the first item",
          "[unit][imagelist][gui]")
{
    REQUIRE_DISPLAY();

    std::string dirA = make_temp_dir();
    std::string dirB = make_temp_dir();
    std::string dirC = make_temp_dir();
    seed_dir(dirA, 4);
    seed_dir(dirB, 4);
    seed_dir(dirC, 4);

    std::string uriA = path_to_uri(dirA);
    std::string uriB = path_to_uri(dirB);
    std::string uriC = path_to_uri(dirC);

    ImageListPtr list(new ImageList());

    std::list<std::string> foldersA = { uriA };
    std::list<std::string> foldersB = { uriB };
    std::list<std::string> foldersC = { uriC };

    auto loaded_folder = [&](const std::string& uri) {
        std::list<std::string> folders = list->GetFolderList();
        return std::find(folders.begin(), folders.end(), uri) != folders.end() &&
               list->GetSize() >= 4;
    };

    // Initial load; index lands somewhere in the middle.
    list->UpdateImageListAsync(&foldersA);
    pump_until([&] { return loaded_folder(uriA); });
    REQUIRE(list->GetSize() == 4);
    REQUIRE(list->SetCurrentIndex(2));
    REQUIRE(list->GetCurrentIndex() == 2);

    // Opening a different folder set whose files do not contain the previous
    // current URI resets the index to the first item (index 0).
    list->UpdateImageListAsync(&foldersB);
    pump_until([&] { return loaded_folder(uriB); });
    REQUIRE(list->GetSize() == 4);
    REQUIRE(list->GetCurrentIndex() == 0);

    // Opening yet another folder set with select-first (the bookmark-open
    // or folder-tree-click path) also lands on the first item.
    REQUIRE(list->SetCurrentIndex(2));
    REQUIRE(list->GetCurrentIndex() == 2);
    list->UpdateImageListAsync(&foldersC, false, true);
    pump_until([&] { return loaded_folder(uriC); });
    REQUIRE(list->GetSize() == 4);
    REQUIRE(list->GetCurrentIndex() == 0);
}

TEST_CASE("ImageList async recursive folder load keeps the requested folder as its definition",
          "[unit][imagelist][gui]")
{
    REQUIRE_DISPLAY();

    std::string root = make_temp_dir();
    seed_dir(make_sub_dir(root, "sub"), 2);
    std::string rootUri = path_to_uri(root);

    ImageListPtr list(new ImageList());
    std::list<std::string> folders = { rootUri };
    list->UpdateImageListAsync(&folders, true, true);
    pump_until([&] { return list->GetSize() == 2; });

    ImageListAttributesPtr attrs = list->GetAttributes();
    REQUIRE(attrs);
    CHECK(attrs->GetFolders() == folders);
    CHECK(attrs->GetRecursive());
    CHECK(attrs->GetRecursiveFolders().empty());
}

TEST_CASE("ImageList async folder load: preserveCurrentIndex holds the viewer's place",
          "[unit][imagelist][gui]")
{
    REQUIRE_DISPLAY();

    // Sibling folders named so the sort order is known: a < b, so adding "a"
    // to a list of "b" pushes every one of b's files along by four slots.
    std::string root = make_temp_dir();
    seed_dir(make_sub_dir(root, "a"), 4);
    seed_dir(make_sub_dir(root, "b"), 4);

    std::string uriA = path_to_uri(root + "/a");
    std::string uriB = path_to_uri(root + "/b");

    std::list<std::string> foldersB = { uriB };
    std::list<std::string> foldersAB = { uriB, uriA };

    // Wait until the list is built from exactly the given folder set (an
    // unchanged request is skipped by the loader, so "settled" is not "grew").
    auto loaded = [](const ImageListPtr& list, const std::list<std::string>& folders) {
        std::list<std::string> current = list->GetFolderList();
        for (const auto& uri : folders)
            if (std::find(current.begin(), current.end(), uri) == current.end())
                return false;
        return current.size() == folders.size();
    };

    auto list_of_b_at = [&](unsigned int index) {
        ImageListPtr list(new ImageList());
        list->UpdateImageListAsync(&foldersB);
        pump_until([&] { return loaded(list, foldersB); });
        REQUIRE(list->GetSize() == 4);
        REQUIRE(list->SetCurrentIndex(index));
        return list;
    };

    SECTION("on the first item")
    {
        // The position is what is being held: b/img0 is first before the load
        // and would be pushed to index 4 by it, but the viewer stays on 0.
        ImageListPtr list = list_of_b_at(0);
        std::string before = list->GetCurrent().GetURI();
        list->UpdateImageListAsync(&foldersAB, false, false, "", nullptr, true);
        pump_until([&] { return loaded(list, foldersAB); });
        REQUIRE(list->GetSize() == 8);
        CHECK(list->GetCurrentIndex() == 0);
        CHECK(list->GetCurrent().GetURI() != before);
        CHECK(list->GetCurrent().GetURI() == uriA + "/img0.jpg");
    }

    SECTION("off the first item")
    {
        // Any other index follows the current file: b/img2 moves 2 -> 6.
        ImageListPtr list = list_of_b_at(2);
        std::string before = list->GetCurrent().GetURI();
        list->UpdateImageListAsync(&foldersAB, false, false, "", nullptr, true);
        pump_until([&] { return loaded(list, foldersAB); });
        REQUIRE(list->GetSize() == 8);
        CHECK(list->GetCurrentIndex() == 6);
        CHECK(list->GetCurrent().GetURI() == before);
    }

    SECTION("current file is not in the rebuilt list")
    {
        // The folder holding the current file was unchecked: nothing to
        // follow, so the viewer falls back to the first item.
        ImageListPtr list = list_of_b_at(2);
        std::string before = list->GetCurrent().GetURI();
        REQUIRE(before == uriB + "/img2.jpg");
        std::list<std::string> foldersA = { uriA };
        list->UpdateImageListAsync(&foldersA, false, false, "", nullptr, true);
        pump_until([&] { return loaded(list, foldersA); });
        REQUIRE(list->GetSize() == 4);
        CHECK(list->GetCurrentIndex() == 0);
        CHECK(list->GetCurrent().GetURI() != before);
    }
}

class TestProgressHandler : public IImageListEventHandler
{
public:
    int m_iProgressCount = 0;
    int m_iPositiveProgressBeforeContents = 0;
    bool m_bContentsSeen = false;
    double m_dLastFraction = -2.0;

    virtual void HandleContentsChanged(ImageListEventPtr event)
    {
        (void)event;
        m_bContentsSeen = true;
    }
    virtual void HandleCurrentIndexChanged(ImageListEventPtr event) { (void)event; }
    virtual void HandleItemAdded(ImageListEventPtr event) { (void)event; }
    virtual void HandleItemRemoved(ImageListEventPtr event) { (void)event; }
    virtual void HandleItemChanged(ImageListEventPtr event) { (void)event; }
    virtual void HandleLoadProgress(double fraction, int current, int total)
    {
        (void)current;
        (void)total;
        m_iProgressCount++;
        m_dLastFraction = fraction;
        if (!m_bContentsSeen && fraction > 0.0)
        {
            m_iPositiveProgressBeforeContents++;
        }
    }
};

TEST_CASE("ImageList async folder load: filename sort skips eager Exif parsing and emits progress",
          "[unit][imagelist][gui]")
{
    REQUIRE_DISPLAY();

    std::string dir = make_temp_dir();
    seed_dir(dir, 4);
    std::string uri = path_to_uri(dir);

    ImageListPtr list(new ImageList());
    boost::shared_ptr<TestProgressHandler> handler(new TestProgressHandler());
    list->AddEventHandler(handler);

    std::list<std::string> folders = { uri };
    list->UpdateImageListAsync(&folders);

    pump_until([&] { return list->GetSize() >= 4; });
    REQUIRE(list->GetSize() == 4);

    // Verify eager Exif parsing was skipped: HasCachedTimeT() is false before GetTimeT is called
    REQUIRE_FALSE((*list)[0].HasCachedTimeT());

    // Verify progress events were emitted and completed at 1.0
    REQUIRE(handler->m_iProgressCount > 0);
    REQUIRE(handler->m_dLastFraction == 1.0);

    // When sorting by date, it queries dates and caches them
    list->Sort(ImageList::SORT_BY_DATE, true, true);
    pump_until([&] { return (*list)[0].HasCachedTimeT(); });
    REQUIRE((*list)[0].HasCachedTimeT());

    list->RemoveEventHandler(handler);
}

TEST_CASE("ImageList: StopAsyncLoad and destruction safety",
          "[unit][imagelist][gui]")
{
    REQUIRE_DISPLAY();

    std::string dir = make_temp_dir();
    seed_dir(dir, 10);
    std::string uri = path_to_uri(dir);

    std::list<std::string> folders = { uri };

    // Test StopAsyncLoad cleans up running thread without issue
    {
        ImageListPtr list(new ImageList());
        list->UpdateImageListAsync(&folders);
        list->StopAsyncLoad();
        list->StopAsyncSort();
    }

    // Test destruction while load is queued or running
    {
        ImageListPtr list(new ImageList());
        list->UpdateImageListAsync(&folders);
        // List destructor runs immediately on scope exit
    }
}

TEST_CASE("Browser loading overlay and statusbar HUD integration",
          "[unit][browser][gui]")
{
    REQUIRE_DISPLAY();

    BrowserPtr browser(new Browser());
    StatusbarPtr statusbar(new Statusbar());
    browser->SetStatusbar(statusbar);

    // Show loading progress
    browser->ShowLoadingProgress("Loading test folder...", 0.5);

    // Hide loading progress
    browser->HideLoadingProgress();
}

TEST_CASE("ImageList: Sort by file size ascending and descending",
          "[unit][imagelist]")
{
    std::string dir = make_temp_dir();
    std::string smallFile = dir + "/small.jpg";
    std::string mediumFile = dir + "/medium.jpg";
    std::string largeFile = dir + "/large.jpg";

    std::string dataSmall(100, 'A');
    std::string dataMedium(1000, 'B');
    std::string dataLarge(10000, 'C');

    REQUIRE(g_file_set_contents(smallFile.c_str(), dataSmall.data(), (gssize)dataSmall.size(), nullptr));
    REQUIRE(g_file_set_contents(mediumFile.c_str(), dataMedium.data(), (gssize)dataMedium.size(), nullptr));
    REQUIRE(g_file_set_contents(largeFile.c_str(), dataLarge.data(), (gssize)dataLarge.size(), nullptr));

    std::string uri = path_to_uri(dir);
    ImageListPtr list(new ImageList());
    std::list<std::string> folders = { uri };
    list->UpdateImageListAsync(&folders);

    pump_until([&] { return list->GetSize() >= 3; });
    REQUIRE(list->GetSize() == 3);

    // Test SortByFileSize ascending (smallest first)
    list->Sort(ImageList::SORT_BY_FILE_SIZE, true, false);
    CHECK((*list)[0].GetFileSize() == 100);
    CHECK((*list)[1].GetFileSize() == 1000);
    CHECK((*list)[2].GetFileSize() == 10000);
    // Test SortByFileSize descending (largest first)
    list->Sort(ImageList::SORT_BY_FILE_SIZE, false, false);
    CHECK((*list)[0].GetFileSize() == 10000);
    CHECK((*list)[1].GetFileSize() == 1000);
    CHECK((*list)[2].GetFileSize() == 100);
}

TEST_CASE("ImageList: GetSortBy and GetSortAscending reflect sort state",
          "[unit][imagelist]")
{
    ImageListPtr list(new ImageList());
    CHECK(list->GetSortBy() == ImageList::SORT_BY_FILENAME_NATURAL);
    CHECK(list->GetSortAscending() == true);

    list->Sort(ImageList::SORT_BY_DATE, false, false);
    CHECK(list->GetSortBy() == ImageList::SORT_BY_DATE);
    CHECK(list->GetSortAscending() == false);

    // Reversing an empty list toggles direction safely without underflow
    list->Reverse();
    CHECK(list->GetSortAscending() == true);
    CHECK(list->GetCurrentIndex() == 0);
}

TEST_CASE("ImageList: Initial sort order (by date descending) applied on load",
          "[unit][imagelist]")
{
    std::string dir = make_temp_dir();
    std::string fileA = dir + "/a.jpg";
    std::string fileB = dir + "/b.jpg";
    std::string fileC = dir + "/c.jpg";

    std::string src = QuiverTest_GetImagesDir() + "/sample_4k.jpg";
    gchar* data = nullptr;
    gsize len = 0;
    REQUIRE(g_file_get_contents(src.c_str(), &data, &len, nullptr));
    REQUIRE(g_file_set_contents(fileA.c_str(), data, (gssize)len, nullptr));
    REQUIRE(g_file_set_contents(fileB.c_str(), data, (gssize)len, nullptr));
    REQUIRE(g_file_set_contents(fileC.c_str(), data, (gssize)len, nullptr));
    g_free(data);

    struct utimbuf tb;
    tb.actime = 1000000;
    tb.modtime = 1000000;
    utime(fileA.c_str(), &tb);

    tb.actime = 2000000;
    tb.modtime = 2000000;
    utime(fileB.c_str(), &tb);

    tb.actime = 3000000;
    tb.modtime = 3000000;
    utime(fileC.c_str(), &tb);

    std::string uri = path_to_uri(dir);
    ImageListPtr list(new ImageList());
    boost::shared_ptr<TestProgressHandler> handler(new TestProgressHandler());
    list->AddEventHandler(handler);

    // Configure sort order before loading files, matching app startup with saved prefs
    list->Sort(ImageList::SORT_BY_DATE, false, false);
    REQUIRE(list->GetSortBy() == ImageList::SORT_BY_DATE);
    REQUIRE(list->GetSortAscending() == false);

    std::list<std::string> folders = { uri };
    list->UpdateImageListAsync(&folders);

    pump_until([&] { return list->GetSize() >= 3; });
    REQUIRE(list->GetSize() == 3);

    // Filenames are committed before date/GPS progress starts, so the folder
    // is visible without waiting for metadata.
    REQUIRE(handler->m_bContentsSeen);
    CHECK(handler->m_iPositiveProgressBeforeContents == 0);

    // The date sort and metadata scan complete in the background.
    pump_until([&] { return !list->IsLoading(); });
    CHECK((*list)[0].HasCachedTimeT());
    CHECK((*list)[1].HasCachedTimeT());
    CHECK((*list)[2].HasCachedTimeT());

    // Verify descending date order (most recent first: C, then B, then A)
    CHECK((*list)[0].GetTimeT() >= (*list)[1].GetTimeT());
    CHECK((*list)[1].GetTimeT() >= (*list)[2].GetTimeT());
    CHECK((*list)[0].GetFilePath() == fileC);
    CHECK((*list)[2].GetFilePath() == fileA);

    list->RemoveEventHandler(handler);
}

TEST_CASE("ImageList: Preferences sort order application",
          "[unit][imagelist]")
{
    PreferencesPtr prefs = Preferences::GetInstance();
    int savedSortBy = prefs->GetInteger(QUIVER_PREFS_APP, QUIVER_PREFS_APP_SORT_BY, ImageList::SORT_BY_FILENAME_NATURAL);
    bool savedReversed = prefs->GetBoolean(QUIVER_PREFS_APP, QUIVER_PREFS_APP_SORT_REVERSED, false);

    // Simulate saved sort-by-date reversed
    prefs->SetInteger(QUIVER_PREFS_APP, QUIVER_PREFS_APP_SORT_BY, ImageList::SORT_BY_DATE);
    prefs->SetBoolean(QUIVER_PREFS_APP, QUIVER_PREFS_APP_SORT_REVERSED, true);

    ImageListPtr list(new ImageList());
    int sortby = prefs->GetInteger(QUIVER_PREFS_APP, QUIVER_PREFS_APP_SORT_BY, ImageList::SORT_BY_FILENAME_NATURAL);
    bool bDec = prefs->GetBoolean(QUIVER_PREFS_APP, QUIVER_PREFS_APP_SORT_REVERSED, false);
    list->Sort((ImageList::SortBy)sortby, !bDec, false);

    CHECK(list->GetSortBy() == ImageList::SORT_BY_DATE);
    CHECK(list->GetSortAscending() == false);

    // Restore original prefs
    prefs->SetInteger(QUIVER_PREFS_APP, QUIVER_PREFS_APP_SORT_BY, savedSortBy);
    prefs->SetBoolean(QUIVER_PREFS_APP, QUIVER_PREFS_APP_SORT_REVERSED, savedReversed);
}

TEST_CASE("ImageList async folder load: reload attributes and select URI (RecentItems context restore)",
          "[unit][imagelist][gui]")
{
    REQUIRE_DISPLAY();

    std::string dirA = make_temp_dir();
    std::string dirB = make_temp_dir();
    seed_dir(dirA, 4);
    seed_dir(dirB, 4);

    std::string uriA = path_to_uri(dirA);
    std::string uriB = path_to_uri(dirB);

    ImageListPtr list(new ImageList());

    std::list<std::string> foldersA = { uriA };
    std::list<std::string> foldersB = { uriB };

    auto loaded_folder = [&](const std::string& uri) {
        std::list<std::string> folders = list->GetFolderList();
        return std::find(folders.begin(), folders.end(), uri) != folders.end() &&
               list->GetSize() >= 4;
    };

    list->UpdateImageListAsync(&foldersA);
    pump_until([&] { return loaded_folder(uriA); });
    REQUIRE(list->GetSize() == 4);

    ImageListAttributesPtr attrsA = list->GetAttributes();
    REQUIRE(attrsA != nullptr);

    // Now switch to folder B
    list->UpdateImageListAsync(&foldersB);
    pump_until([&] { return loaded_folder(uriB); });
    REQUIRE(list->GetSize() == 4);

    ImageListAttributesPtr attrsB = list->GetAttributes();
    REQUIRE(attrsB != nullptr);
    REQUIRE(attrsB != attrsA);

    // Now restore folder A with a target item
    std::string targetURI = uriA + "/img2.jpg";
    list->UpdateImageListAsync(attrsA, false, targetURI);
    pump_until([&] { return loaded_folder(uriA); });
    REQUIRE(list->GetSize() == 4);
    CHECK(list->GetCurrent().GetURI() == targetURI);
}

class TestDefinitionHandler : public IImageListEventHandler
{
public:
    explicit TestDefinitionHandler(ImageList* list) : m_pList(list) {}

    int m_iContentsChanged = 0;
    ImageListAttributesPtr m_Snapshot;

    virtual void HandleContentsChanged(ImageListEventPtr event)
    {
        (void)event;
        m_iContentsChanged++;
        ImageListAttributesPtr attrs = m_pList->GetAttributes();
        m_Snapshot.reset(attrs ? new ImageListAttributes(*attrs) : nullptr);
    }
    virtual void HandleCurrentIndexChanged(ImageListEventPtr event) { (void)event; }
    virtual void HandleItemAdded(ImageListEventPtr event) { (void)event; }
    virtual void HandleItemRemoved(ImageListEventPtr event) { (void)event; }
    virtual void HandleItemChanged(ImageListEventPtr event) { (void)event; }

private:
    ImageList* m_pList;
};

TEST_CASE("ImageList contents change reports a new parent folder definition",
          "[unit][imagelist][gui]")
{
    REQUIRE_DISPLAY();

    std::string dirA = make_temp_dir();
    std::string dirB = make_temp_dir();
    seed_dir(dirA, 4);
    seed_dir(dirB, 4);

    std::string uriA = path_to_uri(dirA);
    std::string uriB = path_to_uri(dirB);

    ImageListPtr list(new ImageList());
    boost::shared_ptr<TestDefinitionHandler> handler(new TestDefinitionHandler(list.get()));
    list->AddEventHandler(handler);

    auto loaded_folder = [&](const std::string& uri) {
        std::list<std::string> folders = list->GetFolderList();
        return std::find(folders.begin(), folders.end(), uri) != folders.end() &&
               list->GetSize() >= 4;
    };

    std::list<std::string> foldersA = { uriA };
    list->UpdateImageListAsync(&foldersA);
    pump_until([&] { return loaded_folder(uriA); });
    REQUIRE(handler->m_iContentsChanged > 0);
    REQUIRE(handler->m_Snapshot != nullptr);
    ImageListAttributesPtr attrsA = handler->m_Snapshot;

    handler->m_iContentsChanged = 0;
    std::list<std::string> foldersB = { uriB };
    list->UpdateImageListAsync(&foldersB);
    pump_until([&] { return loaded_folder(uriB); });
    REQUIRE(handler->m_iContentsChanged > 0);
    REQUIRE(handler->m_Snapshot != nullptr);
    CHECK_FALSE(handler->m_Snapshot->Matches(*attrsA));

    handler->m_iContentsChanged = 0;
    list->UpdateImageListAsync(&foldersB);
    for (int i = 0; i < 5; ++i)
        while (g_main_context_iteration(nullptr, FALSE));
    CHECK(handler->m_iContentsChanged == 0);
    REQUIRE(handler->m_Snapshot != nullptr);
    REQUIRE(list->GetAttributes() != nullptr);
    CHECK(handler->m_Snapshot->Matches(*list->GetAttributes()));

    list->RemoveEventHandler(handler);
}

TEST_CASE("ImageList async recursive folder load: reopening the same bookmark is a no-op",
          "[unit][imagelist][gui]")
{
    REQUIRE_DISPLAY();

    std::string root = make_temp_dir();
    seed_dir(root, 1);
    seed_dir(make_sub_dir(root, "sub"), 2);
    std::string rootUri = path_to_uri(root);

    ImageListPtr list(new ImageList());
    std::list<std::string> folders = { rootUri };
    list->UpdateImageListAsync(&folders, true, true);
    pump_until([&] { return list->GetSize() == 3; });
    REQUIRE(list->GetSize() == 3);

    boost::shared_ptr<TestDefinitionHandler> handler(new TestDefinitionHandler(list.get()));
    list->AddEventHandler(handler);

    list->UpdateImageListAsync(&folders, true, true);
    CHECK_FALSE(list->IsLoading());
    for (int i = 0; i < 5; ++i)
        while (g_main_context_iteration(nullptr, FALSE));
    CHECK(handler->m_iContentsChanged == 0);
    CHECK(list->GetSize() == 3);

    list->RemoveEventHandler(handler);
}

TEST_CASE("ImageList async folder load: switching back to the loaded folder cancels the pending load",
          "[unit][imagelist][gui]")
{
    REQUIRE_DISPLAY();

    std::string dirA = make_temp_dir();
    std::string dirB = make_temp_dir();
    seed_dir(dirA, 2);
    seed_dir(dirB, 5);
    std::string uriA = path_to_uri(dirA);
    std::string uriB = path_to_uri(dirB);

    ImageListPtr list(new ImageList());
    std::list<std::string> foldersA = { uriA };
    std::list<std::string> foldersB = { uriB };

    list->UpdateImageListAsync(&foldersA);
    pump_until([&] { return list->GetSize() == 2; });
    REQUIRE(list->GetSize() == 2);

    boost::shared_ptr<TestDefinitionHandler> handler(new TestDefinitionHandler(list.get()));
    boost::shared_ptr<TestProgressHandler> progress(new TestProgressHandler());
    list->AddEventHandler(handler);
    list->AddEventHandler(progress);

    list->UpdateImageListAsync(&foldersB, false, true);
    list->UpdateImageListAsync(&foldersA, false, true);

    CHECK_FALSE(list->IsLoading());
    for (int i = 0; i < 5; ++i)
        while (g_main_context_iteration(nullptr, FALSE));
    CHECK(handler->m_iContentsChanged == 0);
    CHECK(progress->m_dLastFraction == 1.0);
    CHECK(list->GetSize() == 2);
    CHECK(list->GetFolderList() == foldersA);

    list->RemoveEventHandler(handler);
    list->RemoveEventHandler(progress);
}

TEST_CASE("ImageList async single-file load: reopening the same file is a no-op",
          "[unit][imagelist][gui]")
{
    REQUIRE_DISPLAY();

    std::string dir = make_temp_dir();
    seed_dir(dir, 4);
    std::string file0 = path_to_uri(dir + "/img0.jpg");

    ImageListPtr list(new ImageList());
    std::list<std::string> single = { file0 };
    list->UpdateImageListAsync(&single);
    pump_until([&] { return list->GetSize() == 4; });
    REQUIRE(list->GetSize() == 4);

    boost::shared_ptr<TestDefinitionHandler> handler(new TestDefinitionHandler(list.get()));
    list->AddEventHandler(handler);

    list->UpdateImageListAsync(&single);
    CHECK_FALSE(list->IsLoading());
    for (int i = 0; i < 5; ++i)
        while (g_main_context_iteration(nullptr, FALSE));
    CHECK(handler->m_iContentsChanged == 0);
    CHECK(list->GetSize() == 4);

    list->RemoveEventHandler(handler);
}

TEST_CASE("ImageList async single-file load: context restore with different selected URI",
          "[unit][imagelist][gui]")
{
    REQUIRE_DISPLAY();

    std::string dir = make_temp_dir();
    seed_dir(dir, 4);

    std::string file0 = path_to_uri(dir + "/img0.jpg");
    std::string file2 = path_to_uri(dir + "/img2.jpg");

    ImageListPtr list(new ImageList());
    std::list<std::string> single = { file0 };

    list->UpdateImageListAsync(&single);
    pump_until([&] { return list->GetSize() >= 4; });
    REQUIRE(list->GetSize() == 4);

    ImageListAttributesPtr attrs = list->GetAttributes();
    REQUIRE(attrs != nullptr);
    std::string dirURI = path_to_uri(dir);
    REQUIRE(attrs->GetFolders().size() == 1);
    CHECK(attrs->GetFolders().front() == dirURI);

    // Verify folder list only has the directory and not the individual file
    std::list<std::string> folderList = list->GetFolderList();
    REQUIRE(folderList.size() == 1);
    CHECK(folderList.front() == dirURI);

    // Now reload using attrs and ask to select file2 (mimicking OnOpenRecent for a file in this folder)
    list->UpdateImageListAsync(attrs, false, file2);
    pump_until([&] { return list->GetCurrent().GetURI() == file2; });
    REQUIRE(list->GetSize() == 4);
    CHECK(list->GetCurrent().GetURI() == file2);
}

TEST_CASE("ImageList synchronous single-file Add: sets parent folder attributes",
          "[unit][imagelist][gui]")
{
    REQUIRE_DISPLAY();

    std::string dir = make_temp_dir();
    seed_dir(dir, 3);

    std::string file1 = path_to_uri(dir + "/img1.jpg");
    std::string dirURI = path_to_uri(dir);

    ImageListPtr list(new ImageList());
    std::list<std::string> single = { file1 };

    list->Add(&single);
    REQUIRE(list->GetSize() == 3);

    ImageListAttributesPtr attrs = list->GetAttributes();
    REQUIRE(attrs != nullptr);
    REQUIRE(attrs->GetFolders().size() == 1);
    CHECK(attrs->GetFolders().front() == dirURI);

    std::list<std::string> folderList = list->GetFolderList();
    REQUIRE(folderList.size() == 1);
    CHECK(folderList.front() == dirURI);
}

TEST_CASE("ImageList async folder load: reselecting same folder emits completion and does not hang HUD",
          "[unit][imagelist][gui]")
{
    REQUIRE_DISPLAY();

    std::string dir = make_temp_dir();
    seed_dir(dir, 4);
    std::string uri = path_to_uri(dir);

    ImageListPtr list(new ImageList());
    boost::shared_ptr<TestProgressHandler> handler(new TestProgressHandler());
    list->AddEventHandler(handler);

    std::list<std::string> folders = { uri };
    list->UpdateImageListAsync(&folders);

    pump_until([&] { return list->GetSize() >= 4; });
    REQUIRE(list->GetSize() == 4);
    REQUIRE(handler->m_dLastFraction == 1.0);

    // Reset handler stats
    handler->m_iProgressCount = 0;
    handler->m_dLastFraction = -2.0;

    // Reselecting the same folder must emit completion progress without starting an async load thread
    list->UpdateImageListAsync(&folders);
    REQUIRE_FALSE(list->IsLoading());
    REQUIRE(handler->m_iProgressCount > 0);
    REQUIRE(handler->m_dLastFraction == 1.0);

    list->RemoveEventHandler(handler);
}

TEST_CASE("Browser folder tree: clicking the same folder a second time does not show infinite loading HUD",
          "[unit][browser][gui]")
{
    REQUIRE_DISPLAY();

    std::string dir = make_temp_dir();
    seed_dir(dir, 4);
    std::string uri = path_to_uri(dir);

    BrowserPtr browser(new Browser());
    GtkWidget *win = gtk_window_new();
    gtk_window_set_child(GTK_WINDOW(win), browser->GetWidget());
    gtk_window_present(GTK_WINDOW(win));
    while (g_main_context_iteration(NULL, FALSE));

    auto find_widget_with_class = [](GtkWidget* root, const char* cls, auto& self) -> GtkWidget* {
        if (!root) return nullptr;
        if (gtk_widget_has_css_class(root, cls)) return root;
        for (GtkWidget* c = gtk_widget_get_first_child(root); c != nullptr; c = gtk_widget_get_next_sibling(c))
        {
            GtkWidget* res = self(c, cls, self);
            if (res) return res;
        }
        return nullptr;
    };

    GtkWidget* hud = find_widget_with_class(browser->GetWidget(), "browser-loading-hud", find_widget_with_class);
    REQUIRE(hud != nullptr);
    CHECK_FALSE(gtk_widget_get_visible(hud));

    ImageListPtr list(new ImageList());
    browser->SetImageList(list);

    FolderTreePtr folderTree = browser->GetFolderTree();
    REQUIRE(folderTree != nullptr);

    // Initial folder selection in the tree
    folderTree->SetSelectedFolders({ uri });
    folderTree->EmitSelectionChangedEvent(false);

    // Wait until loaded
    pump_until([&] { return list->GetSize() >= 4; });
    REQUIRE(list->GetSize() == 4);

    // Settle GTK events
    for (int i = 0; i < 10; ++i)
    {
        while (g_main_context_iteration(NULL, FALSE));
        g_usleep(10000);
    }
    CHECK_FALSE(gtk_widget_get_visible(hud));

    // Click the same folder a second time
    folderTree->EmitSelectionChangedEvent(false);

    // Settle GTK events
    for (int i = 0; i < 10; ++i)
    {
        while (g_main_context_iteration(NULL, FALSE));
        g_usleep(10000);
    }

    // Verify HUD does not pop up or stay stuck visible with infinite progress
    CHECK_FALSE(gtk_widget_get_visible(hud));

    gtk_window_set_child(GTK_WINDOW(win), NULL);
    gtk_window_destroy(GTK_WINDOW(win));
    while (g_main_context_iteration(NULL, FALSE));
}

TEST_CASE("ImageList sort: By Name uses natural basename order and path mode uses full URI",
          "[unit][imagelist][sort]")
{
    std::string parent = make_temp_dir();
    std::string dirA = make_sub_dir(parent, "a");
    std::string dirB = make_sub_dir(parent, "b");
    seed_sample_file(dirA + "/z10.jpg");
    seed_sample_file(dirB + "/a2.jpg");
    seed_sample_file(dirB + "/a10.jpg");

    ImageListPtr list(new ImageList());
    std::list<std::string> files = {
        path_to_uri(dirB + "/a10.jpg"),
        path_to_uri(dirA + "/z10.jpg"),
        path_to_uri(dirB + "/a2.jpg"),
    };
    list->Add(&files);
    REQUIRE(list->GetSize() == 3);

    list->Sort(ImageList::SORT_BY_FILENAME, true, true);
    REQUIRE(std::string((*list)[0].GetFileName()) == "a2.jpg");
    REQUIRE(std::string((*list)[1].GetFileName()) == "a10.jpg");
    REQUIRE(std::string((*list)[2].GetFileName()) == "z10.jpg");

    list->Sort(ImageList::SORT_BY_FILENAME_NATURAL, true, true);
    REQUIRE(std::string((*list)[0].GetFileName()) == "z10.jpg");
    REQUIRE(std::string((*list)[1].GetFileName()) == "a2.jpg");
    REQUIRE(std::string((*list)[2].GetFileName()) == "a10.jpg");
}
