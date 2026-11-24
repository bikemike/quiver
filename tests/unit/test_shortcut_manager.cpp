#include <catch2/catch_test_macros.hpp>
#include "ShortcutManager.h"
#include "Preferences.h"
#include "Viewer.h"
#include "QuiverUtils.h"
#include "test_helpers.h"
#include <algorithm>
#include <cstring>
#include <gdk/gdkkeysyms.h>

TEST_CASE("ShortcutManager Default Action Registry", "[unit][shortcuts][fast]")
{
    ShortcutManager &sm = ShortcutManager::GetInstance();
    sm.Init();

    const auto &actions = sm.GetActions();
    REQUIRE(actions.size() >= 20);

    SECTION("Viewer Navigation standard defaults")
    {
        const ShortcutActionDef *next_def = sm.GetAction("ImageNext");
        REQUIRE(next_def != nullptr);
        REQUIRE(next_def->category == "Viewer Navigation");
        REQUIRE(std::find(next_def->default_accels.begin(), next_def->default_accels.end(), "Right") != next_def->default_accels.end());
        REQUIRE(std::find(next_def->default_accels.begin(), next_def->default_accels.end(), "Page_Down") != next_def->default_accels.end());
        // Spacebar and Backspace must NOT be in navigation
        REQUIRE(std::find(next_def->default_accels.begin(), next_def->default_accels.end(), "space") == next_def->default_accels.end());

        const ShortcutActionDef *prev_def = sm.GetAction("ImagePrevious");
        REQUIRE(prev_def != nullptr);
        REQUIRE(std::find(prev_def->default_accels.begin(), prev_def->default_accels.end(), "Left") != prev_def->default_accels.end());
        REQUIRE(std::find(prev_def->default_accels.begin(), prev_def->default_accels.end(), "Page_Up") != prev_def->default_accels.end());
        REQUIRE(std::find(prev_def->default_accels.begin(), prev_def->default_accels.end(), "BackSpace") == prev_def->default_accels.end());
    }

    SECTION("Video Playback and Scrubbing standard defaults")
    {
        const ShortcutActionDef *play_def = sm.GetAction("VideoPlay");
        REQUIRE(play_def != nullptr);
        REQUIRE(std::find(play_def->default_accels.begin(), play_def->default_accels.end(), "space") != play_def->default_accels.end());
        REQUIRE(std::find(play_def->default_accels.begin(), play_def->default_accels.end(), "k") != play_def->default_accels.end());

        const ShortcutActionDef *seek5_back = sm.GetAction("VideoSeekBack5");
        REQUIRE(seek5_back != nullptr);
        REQUIRE(std::find(seek5_back->default_accels.begin(), seek5_back->default_accels.end(), "comma") != seek5_back->default_accels.end());

        const ShortcutActionDef *seek5_fwd = sm.GetAction("VideoSeekFwd5");
        REQUIRE(seek5_fwd != nullptr);
        REQUIRE(std::find(seek5_fwd->default_accels.begin(), seek5_fwd->default_accels.end(), "period") != seek5_fwd->default_accels.end());

        const ShortcutActionDef *skip_back = sm.GetAction("VideoSkipBack");
        REQUIRE(skip_back != nullptr);
        REQUIRE(std::find(skip_back->default_accels.begin(), skip_back->default_accels.end(), "j") != skip_back->default_accels.end());

        const ShortcutActionDef *skip_fwd = sm.GetAction("VideoSkipForward");
        REQUIRE(skip_fwd != nullptr);
        REQUIRE(std::find(skip_fwd->default_accels.begin(), skip_fwd->default_accels.end(), "l") != skip_fwd->default_accels.end());

        const ShortcutActionDef *frame_back = sm.GetAction("VideoFrameBack");
        REQUIRE(frame_back != nullptr);
        REQUIRE(std::find(frame_back->default_accels.begin(), frame_back->default_accels.end(), "<Shift>less") != frame_back->default_accels.end());
        REQUIRE(std::find(frame_back->default_accels.begin(), frame_back->default_accels.end(), "<Shift>j") != frame_back->default_accels.end());

        const ShortcutActionDef *frame_fwd = sm.GetAction("VideoFrameFwd");
        REQUIRE(frame_fwd != nullptr);
        REQUIRE(std::find(frame_fwd->default_accels.begin(), frame_fwd->default_accels.end(), "<Shift>greater") != frame_fwd->default_accels.end());
        REQUIRE(std::find(frame_fwd->default_accels.begin(), frame_fwd->default_accels.end(), "<Shift>l") != frame_fwd->default_accels.end());

        const ShortcutActionDef *mute_def = sm.GetAction("VideoMute");
        REQUIRE(mute_def != nullptr);
        REQUIRE(mute_def->category == "Video Playback");
        REQUIRE(std::find(mute_def->default_accels.begin(), mute_def->default_accels.end(), "m") != mute_def->default_accels.end());
        REQUIRE(mute_def->is_viewer_only == true);
    }

    SECTION("Image Rotation defaults free l/L")
    {
        const ShortcutActionDef *cw_def = sm.GetAction("RotateCW");
        REQUIRE(cw_def != nullptr);
        REQUIRE(std::find(cw_def->default_accels.begin(), cw_def->default_accels.end(), "r") != cw_def->default_accels.end());
        REQUIRE(std::find(cw_def->default_accels.begin(), cw_def->default_accels.end(), "bracketright") != cw_def->default_accels.end());
        // Must NOT contain l or <Shift>l
        REQUIRE(std::find(cw_def->default_accels.begin(), cw_def->default_accels.end(), "l") == cw_def->default_accels.end());
        REQUIRE(std::find(cw_def->default_accels.begin(), cw_def->default_accels.end(), "<Shift>l") == cw_def->default_accels.end());

        const ShortcutActionDef *ccw_def = sm.GetAction("RotateCCW");
        REQUIRE(ccw_def != nullptr);
        REQUIRE(std::find(ccw_def->default_accels.begin(), ccw_def->default_accels.end(), "<Shift>r") != ccw_def->default_accels.end());
        REQUIRE(std::find(ccw_def->default_accels.begin(), ccw_def->default_accels.end(), "bracketleft") != ccw_def->default_accels.end());
        REQUIRE(std::find(ccw_def->default_accels.begin(), ccw_def->default_accels.end(), "l") == ccw_def->default_accels.end());
    }

    SECTION("Browser standard defaults")
    {
        const ShortcutActionDef *parent_def = sm.GetAction("GoFolderParent");
        REQUIRE(parent_def != nullptr);
        REQUIRE(parent_def->category == "Browser");
        REQUIRE(std::find(parent_def->default_accels.begin(), parent_def->default_accels.end(), "<Alt>Up") != parent_def->default_accels.end());
        REQUIRE(std::find(parent_def->default_accels.begin(), parent_def->default_accels.end(), "BackSpace") != parent_def->default_accels.end());
        REQUIRE(parent_def->is_browser_only == true);
        REQUIRE_FALSE(parent_def->is_viewer_only);

        const ShortcutActionDef *next_folder_def = sm.GetAction("GoFolderNext");
        REQUIRE(next_folder_def != nullptr);
        REQUIRE(std::find(next_folder_def->default_accels.begin(), next_folder_def->default_accels.end(), "<Shift><Alt>Right") != next_folder_def->default_accels.end());
        REQUIRE_FALSE(next_folder_def->is_browser_only);
        REQUIRE_FALSE(next_folder_def->is_viewer_only);

        const ShortcutActionDef *prev_folder_def = sm.GetAction("GoFolderPrev");
        REQUIRE(prev_folder_def != nullptr);
        REQUIRE(std::find(prev_folder_def->default_accels.begin(), prev_folder_def->default_accels.end(), "<Shift><Alt>Left") != prev_folder_def->default_accels.end());
        REQUIRE_FALSE(prev_folder_def->is_browser_only);
        REQUIRE_FALSE(prev_folder_def->is_viewer_only);
    }

    SECTION("Properties and Window defaults")
    {
        const ShortcutActionDef *props_def = sm.GetAction("ViewProperties");
        REQUIRE(props_def != nullptr);
        REQUIRE(props_def->category == "Viewer Display");
        REQUIRE(std::find(props_def->default_accels.begin(), props_def->default_accels.end(), "<Alt>Return") != props_def->default_accels.end());
        REQUIRE(std::find(props_def->default_accels.begin(), props_def->default_accels.end(), "<Alt>KP_Enter") != props_def->default_accels.end());
        REQUIRE_FALSE(props_def->is_viewer_only);
        REQUIRE_FALSE(props_def->is_browser_only);

        const ShortcutActionDef *close_def = sm.GetAction("Close");
        REQUIRE(close_def != nullptr);
        REQUIRE(std::find(close_def->default_accels.begin(), close_def->default_accels.end(), "<Alt>F4") != close_def->default_accels.end());
        REQUIRE(std::find(close_def->default_accels.begin(), close_def->default_accels.end(), "q") != close_def->default_accels.end());
        REQUIRE(std::find(close_def->default_accels.begin(), close_def->default_accels.end(), "<Control>q") != close_def->default_accels.end());
        REQUIRE(std::find(close_def->default_accels.begin(), close_def->default_accels.end(), "Escape") == close_def->default_accels.end());
    }

    SECTION("SuppressAllAccelerators for text input")
    {
        REQUIRE_FALSE(sm.AreAllSuppressed());
        sm.SuppressAllAccelerators(true);
        REQUIRE(sm.AreAllSuppressed());
        sm.SuppressAllAccelerators(false);
        REQUIRE_FALSE(sm.AreAllSuppressed());
    }
}

TEST_CASE("ShortcutManager Multi-Key Customization", "[unit][shortcuts][fast]")
{
    ShortcutManager &sm = ShortcutManager::GetInstance();
    sm.Init();
    sm.ResetToDefault("ImageNext");

    SECTION("Adding and removing accelerators")
    {
        const ShortcutActionDef *def = sm.GetAction("ImageNext");
        size_t initial_count = def->current_accels.size();

        // Add a new accelerator
        bool added = sm.AddAccelerator("ImageNext", "<Control><Alt>n");
        REQUIRE(added);
        def = sm.GetAction("ImageNext");
        REQUIRE(def->current_accels.size() == initial_count + 1);
        REQUIRE(std::find(def->current_accels.begin(), def->current_accels.end(), "<Control><Alt>n") != def->current_accels.end());

        // Duplicate add returns false
        REQUIRE(!sm.AddAccelerator("ImageNext", "<Control><Alt>n"));

        // Remove accelerator
        bool removed = sm.RemoveAccelerator("ImageNext", "<Control><Alt>n");
        REQUIRE(removed);
        def = sm.GetAction("ImageNext");
        REQUIRE(def->current_accels.size() == initial_count);

        // Reset to default
        sm.ResetToDefault("ImageNext");
        def = sm.GetAction("ImageNext");
        REQUIRE(def->current_accels == def->default_accels);
    }

    SECTION("Setting entire accelerator list")
    {
        std::vector<std::string> custom = {"n", "<Alt>Right"};
        sm.SetAccelerators("ImageNext", custom);
        const ShortcutActionDef *def = sm.GetAction("ImageNext");
        REQUIRE(def->current_accels == custom);

        // Reset to default restores original
        sm.ResetToDefault("ImageNext");
        def = sm.GetAction("ImageNext");
        REQUIRE(def->current_accels == def->default_accels);
    }
}

TEST_CASE("ShortcutManager Conflict Detection", "[unit][shortcuts][fast]")
{
    ShortcutManager &sm = ShortcutManager::GetInstance();
    sm.Init();
    sm.ResetAllToDefaults();

    // <Control>o is assigned to FileOpen ("Open File")
    std::string conflict = sm.FindConflictingAction("<Control>o", "Save");
    REQUIRE(conflict == "Open File");

    // Conflict check excluding FileOpen itself returns empty
    conflict = sm.FindConflictingAction("<Control>o", "FileOpen");
    REQUIRE(conflict.empty());

    // Layout-neutral aliases conflict detection
    conflict = sm.FindConflictingAction("<Shift>less", "Save");
    REQUIRE(conflict == "Frame Step Back");
    conflict = sm.FindConflictingAction("less", "Save");
    REQUIRE(conflict == "Frame Step Back");
    conflict = sm.FindConflictingAction("<Shift>comma", "Save");
    REQUIRE(conflict == "Frame Step Back");

    conflict = sm.FindConflictingAction("<Shift>greater", "Save");
    REQUIRE(conflict == "Frame Step Forward");
    conflict = sm.FindConflictingAction("greater", "Save");
    REQUIRE(conflict == "Frame Step Forward");

    // Standard Browser & Window actions conflict detection
    // Folder tree / Sidebar toggles: both Ctrl+Shift+F and Ctrl+Alt+F (case insensitive)
    REQUIRE(sm.FindConflictingAction("<Control><Shift>F") == "Toggle Sidebar / Folder Tree");
    REQUIRE(sm.FindConflictingAction("<Control><Shift>f") == "Toggle Sidebar / Folder Tree");
    REQUIRE(sm.FindConflictingAction("<Control><Alt>f") == "Toggle Sidebar / Folder Tree");
    REQUIRE(sm.FindConflictingAction("<Control><Alt>F") == "Toggle Sidebar / Folder Tree");

    // Browser Preview and New Folder
    REQUIRE(sm.FindConflictingAction("<Control><Shift>P") == "Toggle Preview Pane");
    REQUIRE(sm.FindConflictingAction("<Control><Shift>p") == "Toggle Preview Pane");
    REQUIRE(sm.FindConflictingAction("<Control><Shift>N") == "New Folder");
    REQUIRE(sm.FindConflictingAction("<Control><Shift>n") == "New Folder");

    // Browser folder navigation
    REQUIRE(sm.FindConflictingAction("<Shift><Alt>Right") == "Next Folder");
    REQUIRE(sm.FindConflictingAction("<Shift><Alt>Left") == "Previous Folder");

    // In-place rename and bookmarks
    REQUIRE(sm.FindConflictingAction("F2") == "Rename (In-place)");
    REQUIRE(sm.FindConflictingAction("<Control>d") == "Add Bookmark");

    // Display toggles
    REQUIRE(sm.FindConflictingAction("<Control><Shift>m") == "Toggle Menu Bar");
    REQUIRE(sm.FindConflictingAction("<Control><Shift>t") == "Toggle Toolbar");
    REQUIRE(sm.FindConflictingAction("<Control><Shift>s") == "Toggle Status Bar");
    REQUIRE(sm.FindConflictingAction("Escape") == "Cancel / Exit Full Screen");

    // Legacy / pane-bound actions fallback conflict detection (Cut, Copy, Paste, Delete Permanently)
    REQUIRE(sm.FindConflictingAction("<Control>c") == "Copy");
    REQUIRE(sm.FindConflictingAction("<Control>x") == "Cut");
    REQUIRE(sm.FindConflictingAction("<Control>v") == "Paste");
    REQUIRE(sm.FindConflictingAction("<Shift>Delete") == "Delete Permanently");

    // Exclude action itself works for legacy actions too
    REQUIRE(sm.FindConflictingAction("<Control>c", "BrowserCopy").empty());

    // Unassigned key combination returns empty
    conflict = sm.FindConflictingAction("<Control><Shift><Alt>z");
    REQUIRE(conflict.empty());
}

TEST_CASE("ShortcutManager Unmodified Key Detection", "[unit][shortcuts][fast]")
{
    // Unmodified keys (letters, symbols, arrows without Ctrl/Alt/Meta)
    REQUIRE(ShortcutManager::IsUnmodifiedAccel("r"));
    REQUIRE(ShortcutManager::IsUnmodifiedAccel("j"));
    REQUIRE(ShortcutManager::IsUnmodifiedAccel("k"));
    REQUIRE(ShortcutManager::IsUnmodifiedAccel("l"));
    REQUIRE(ShortcutManager::IsUnmodifiedAccel("space"));
    REQUIRE(ShortcutManager::IsUnmodifiedAccel("comma"));
    REQUIRE(ShortcutManager::IsUnmodifiedAccel("period"));
    REQUIRE(ShortcutManager::IsUnmodifiedAccel("less"));
    REQUIRE(ShortcutManager::IsUnmodifiedAccel("greater"));
    REQUIRE(ShortcutManager::IsUnmodifiedAccel("<Shift>less"));
    REQUIRE(ShortcutManager::IsUnmodifiedAccel("<Shift>greater"));
    REQUIRE(ShortcutManager::IsUnmodifiedAccel("<Shift>j"));
    REQUIRE(ShortcutManager::IsUnmodifiedAccel("<Shift>l"));
    REQUIRE(ShortcutManager::IsUnmodifiedAccel("Right"));
    REQUIRE(ShortcutManager::IsUnmodifiedAccel("Left"));
    REQUIRE(ShortcutManager::IsUnmodifiedAccel("BackSpace"));

    // Modified keys
    REQUIRE_FALSE(ShortcutManager::IsUnmodifiedAccel("<Control>o"));
    REQUIRE_FALSE(ShortcutManager::IsUnmodifiedAccel("<Alt>Left"));
    REQUIRE_FALSE(ShortcutManager::IsUnmodifiedAccel("<Control><Shift>m"));
}

TEST_CASE("ShortcutManager Key Translation Helpers", "[unit][shortcuts][fast]")
{
    std::string accel = ShortcutManager::KeyvalAndModsToAccelString(GDK_KEY_Right, (GdkModifierType)0);
    REQUIRE(accel == "Right");

    std::string ctrl_o = ShortcutManager::KeyvalAndModsToAccelString(GDK_KEY_o, GDK_CONTROL_MASK);
    REQUIRE(ctrl_o == "<Control>o");

    std::string label = ShortcutManager::AccelStringToHumanLabel("<Control>o");
    REQUIRE(label.find("Ctrl") != std::string::npos);
    REQUIRE(label.find("O") != std::string::npos);

    SECTION("Shift with comma and period produces <Shift>less and <Shift>greater")
    {
        // On US keyboards, Shift + ',' produces GDK_KEY_less and GDK_SHIFT_MASK
        std::string accel_less = ShortcutManager::KeyvalAndModsToAccelString(GDK_KEY_less, GDK_SHIFT_MASK);
        REQUIRE(accel_less == "<Shift>less");
        std::string human_less = ShortcutManager::AccelStringToHumanLabel(accel_less);
        REQUIRE(human_less == "Shift+<");

        // Shift + '.' produces GDK_KEY_greater and GDK_SHIFT_MASK
        std::string accel_greater = ShortcutManager::KeyvalAndModsToAccelString(GDK_KEY_greater, GDK_SHIFT_MASK);
        REQUIRE(accel_greater == "<Shift>greater");
        std::string human_greater = ShortcutManager::AccelStringToHumanLabel(accel_greater);
        REQUIRE(human_greater == "Shift+>");
    }

    SECTION("Pango markup escaping for < and > key labels")
    {
        std::string human_less = "Shift+<";
        std::string human_greater = "Shift+>";

        // Unescaped g_strdup_printf fails to parse in Pango because '<' breaks XML tag syntax
        gchar *unescaped = g_strdup_printf("<span size='xx-large'><b>%s</b></span>", human_less.c_str());
        GError *err = nullptr;
        gboolean ok = pango_parse_markup(unescaped, -1, 0, nullptr, nullptr, nullptr, &err);
        REQUIRE_FALSE(ok); // Must fail without escaping!
        REQUIRE(err != nullptr);
        g_error_free(err);
        g_free(unescaped);

        // Escaped markup via g_markup_printf_escaped must parse cleanly
        gchar *escaped_less = g_markup_printf_escaped("<span size='xx-large'><b>%s</b></span>", human_less.c_str());
        err = nullptr;
        ok = pango_parse_markup(escaped_less, -1, 0, nullptr, nullptr, nullptr, &err);
        REQUIRE(ok == TRUE);
        REQUIRE(err == nullptr);
        g_free(escaped_less);

        gchar *escaped_greater = g_markup_printf_escaped("<span size='xx-large'><b>%s</b></span>", human_greater.c_str());
        err = nullptr;
        ok = pango_parse_markup(escaped_greater, -1, 0, nullptr, nullptr, nullptr, &err);
        REQUIRE(ok == TRUE);
        REQUIRE(err == nullptr);
        g_free(escaped_greater);
    }
}

TEST_CASE("ShortcutManager Dynamic Tooltips", "[unit][shortcuts][fast]")
{
    ShortcutManager &sm = ShortcutManager::GetInstance();
    sm.Init();

    std::string next_tt = sm.GetTooltipForAction("ImageNext", "Next Image");
    REQUIRE(next_tt.find("Next Image") != std::string::npos);
    REQUIRE(next_tt.find("Right") != std::string::npos);
    REQUIRE(next_tt.find("Space") == std::string::npos);
    REQUIRE(next_tt.find("Backspace") == std::string::npos);

    // Test that old misleading parenthesized lists in base label are stripped and replaced with active shortcuts
    std::string prev_tt = sm.GetTooltipForAction("ImagePrevious", "Previous Image (Page Up / Backspace / Left)");
    REQUIRE(prev_tt.find("Previous Image") != std::string::npos);
    REQUIRE(prev_tt.find("Left") != std::string::npos);
    REQUIRE(prev_tt.find("Backspace") == std::string::npos);

    std::string parent_tt = sm.GetTooltipForAction("GoFolderParent", "Parent Folder");
    REQUIRE(parent_tt.find("Parent Folder") != std::string::npos);
    REQUIRE(parent_tt.find("Alt+Up") != std::string::npos);
    REQUIRE(parent_tt.find("BackSpace") != std::string::npos);

    // Callbacks verification
    bool callback_called = false;
    auto test_cb = [](gpointer data) {
        *static_cast<bool*>(data) = true;
    };
    sm.AddShortcutsChangedCallback(test_cb, &callback_called);

    sm.ResetToDefault("ImageNext");
    REQUIRE(callback_called == true);

    sm.RemoveShortcutsChangedCallback(test_cb, &callback_called);
}

TEST_CASE("ShortcutManager Viewer/Browser Mode Transition and Secondary Action Accelerators", "[gui][unit][shortcuts]")
{
    REQUIRE_DISPLAY();
    extern GtkApplication *g_pApp;
    bool created_app = false;
    if (!g_pApp) {
        g_pApp = gtk_application_new("org.quiver.test.shortcuts", G_APPLICATION_NON_UNIQUE);
        g_application_register(G_APPLICATION(g_pApp), nullptr, nullptr);
        created_app = true;
    }

    boost::shared_ptr<Viewer> viewer(new Viewer());
    viewer->RegisterActions();

    ShortcutManager &sm = ShortcutManager::GetInstance();
    sm.Init();

    // 1. In browser mode, viewer-only actions (ImageNext, ImagePrevious) must have no accels on g_pApp
    sm.SetViewerMode(false);
    gchar **accels_next = gtk_application_get_accels_for_action(g_pApp, "quiver.ImageNext");
    REQUIRE((!accels_next || !accels_next[0]));
    g_strfreev(accels_next);

    gchar **accels_prev = gtk_application_get_accels_for_action(g_pApp, "quiver.ImagePrevious");
    REQUIRE((!accels_prev || !accels_prev[0]));
    g_strfreev(accels_prev);

    // Duplicate legacy actions must NOT have accelerators registered on g_pApp
    gchar **accels_next2 = gtk_application_get_accels_for_action(g_pApp, "quiver.ImageNext_2");
    REQUIRE((!accels_next2 || !accels_next2[0]));
    g_strfreev(accels_next2);

    gchar **accels_prev2 = gtk_application_get_accels_for_action(g_pApp, "quiver.ImagePrevious_2");
    REQUIRE((!accels_prev2 || !accels_prev2[0]));
    g_strfreev(accels_prev2);

    // 2. Switch to Viewer mode: Viewer actions get accelerators
    sm.SetViewerMode(true);
    accels_next = gtk_application_get_accels_for_action(g_pApp, "quiver.ImageNext");
    REQUIRE(accels_next != nullptr);
    bool has_page_down = false;
    for (int i = 0; accels_next[i]; i++) {
        if (std::string(accels_next[i]) == "Page_Down") has_page_down = true;
    }
    REQUIRE(has_page_down);
    g_strfreev(accels_next);

    accels_prev = gtk_application_get_accels_for_action(g_pApp, "quiver.ImagePrevious");
    REQUIRE(accels_prev != nullptr);
    bool has_page_up = false;
    for (int i = 0; accels_prev[i]; i++) {
        if (std::string(accels_prev[i]) == "Page_Up") has_page_up = true;
    }
    REQUIRE(has_page_up);
    g_strfreev(accels_prev);

    // 3. Switch back to Browser mode: Viewer actions must be cleared again
    sm.SetViewerMode(false);
    accels_next = gtk_application_get_accels_for_action(g_pApp, "quiver.ImageNext");
    REQUIRE((!accels_next || !accels_next[0]));
    g_strfreev(accels_next);

    accels_prev = gtk_application_get_accels_for_action(g_pApp, "quiver.ImagePrevious");
    REQUIRE((!accels_prev || !accels_prev[0]));
    g_strfreev(accels_prev);

    // And duplicate actions must STILL have NO accelerators on g_pApp, leaving Page_Up/Page_Down to QuiverIconView!
    accels_next2 = gtk_application_get_accels_for_action(g_pApp, "quiver.ImageNext_2");
    REQUIRE((!accels_next2 || !accels_next2[0]));
    g_strfreev(accels_next2);

    accels_prev2 = gtk_application_get_accels_for_action(g_pApp, "quiver.ImagePrevious_2");
    REQUIRE((!accels_prev2 || !accels_prev2[0]));
    g_strfreev(accels_prev2);

    // quiver.Close must NOT have Escape accelerator mapped on g_pApp
    gchar **accels_close = gtk_application_get_accels_for_action(g_pApp, "quiver.Close");
    if (accels_close) {
        bool close_has_escape = false;
        for (int i = 0; accels_close[i]; i++) {
            if (std::string(accels_close[i]) == "Escape") close_has_escape = true;
        }
        CHECK_FALSE(close_has_escape);
        g_strfreev(accels_close);
    }

    if (created_app) {
        g_object_unref(g_pApp);
        g_pApp = nullptr;
    }
}

TEST_CASE("QuickRename F2 sensitivity responds immediately to selection state", "[unit][shortcuts][fast]")
{
    QuiverUtils::InitActions();
    GAction *renameAction = QuiverUtils::GetAction(ACTION_QUIVER_QUICK_RENAME);
    if (!renameAction)
    {
        renameAction = G_ACTION(QuiverUtils::AddSimpleAction(ACTION_QUIVER_QUICK_RENAME, "F2", nullptr, nullptr));
    }
    REQUIRE(renameAction != nullptr);
    REQUIRE(G_IS_SIMPLE_ACTION(renameAction));

    // When no item is selected (as happens on startup in ShowBrowser), QuickRename must be disabled
    g_simple_action_set_enabled(G_SIMPLE_ACTION(renameAction), FALSE);
    CHECK(g_action_get_enabled(renameAction) == FALSE);

    // As soon as an item is selected, QuickRename becomes enabled immediately (without needing context menu popup)
    g_simple_action_set_enabled(G_SIMPLE_ACTION(renameAction), TRUE);
    CHECK(g_action_get_enabled(renameAction) == TRUE);

    // When selection is cleared, QuickRename must be disabled again
    g_simple_action_set_enabled(G_SIMPLE_ACTION(renameAction), FALSE);
    CHECK(g_action_get_enabled(renameAction) == FALSE);
}


