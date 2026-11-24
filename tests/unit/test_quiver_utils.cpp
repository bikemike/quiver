#include <catch2/catch_test_macros.hpp>
#include "QuiverUtils.h"
#include "QuiverFileOps.h"
#include "Bookmarks.h"
#include "test_helpers.h"
#if HAVE_GDK_PIXBUF
#include <gdk-pixbuf/gdk-pixbuf.h>
#endif
#include <gtk/gtk.h>
#include <glib/gstdio.h>

static GdkTexture* CreateTestTex(int w, int h)
{
    gsize size = (gsize)w * h * 4;
    guint32* data = (guint32*)g_malloc0(size);
    GBytes* bytes = g_bytes_new_take(data, size);
    GdkTexture* tex = gdk_memory_texture_new(w, h, GDK_MEMORY_DEFAULT, bytes, (gsize)w * 4);
    g_bytes_unref(bytes);
    return tex;
}

TEST_CASE("QuiverUtils Texture EXIF Reorientation", "[unit][texture][fast]")
{
    GdkTexture* orig = CreateTestTex(100, 50);
    REQUIRE(orig != nullptr);

    SECTION("Orientation 1: No change")
    {
        GdkTexture* mod = QuiverUtils::TextureExifReorientate(orig, 1);
        REQUIRE(mod == orig);
        g_object_unref(mod);
    }

    SECTION("Orientation 2: Horizontal flip preserves dimensions")
    {
        GdkTexture* mod = QuiverUtils::TextureExifReorientate(orig, 2);
        REQUIRE(mod != nullptr);
        REQUIRE(gdk_texture_get_width(mod) == 100);
        REQUIRE(gdk_texture_get_height(mod) == 50);
        g_object_unref(mod);
    }

    SECTION("Orientation 3: 180 rotation preserves dimensions")
    {
        GdkTexture* mod = QuiverUtils::TextureExifReorientate(orig, 3);
        REQUIRE(mod != nullptr);
        REQUIRE(gdk_texture_get_width(mod) == 100);
        REQUIRE(gdk_texture_get_height(mod) == 50);
        g_object_unref(mod);
    }

    SECTION("Orientation 6: 90 CW rotation swaps width and height")
    {
        GdkTexture* mod = QuiverUtils::TextureExifReorientate(orig, 6);
        REQUIRE(mod != nullptr);
        REQUIRE(gdk_texture_get_width(mod) == 50);
        REQUIRE(gdk_texture_get_height(mod) == 100);
        g_object_unref(mod);
    }

    g_object_unref(orig);
}

#if HAVE_GDK_PIXBUF
TEST_CASE("QuiverUtils Legacy Pixbuf EXIF Reorientation", "[unit][pixbuf][fast]")
{
    // Create an asymmetric 100x50 pixbuf
    GdkPixbuf* orig = gdk_pixbuf_new(GDK_COLORSPACE_RGB, FALSE, 8, 100, 50);
    REQUIRE(orig != nullptr);

    SECTION("Orientation 1: No change")
    {
        GdkPixbuf* mod = QuiverUtils::GdkPixbufExifReorientate(orig, 1);
        // Returns NULL indicating original is untouched
        REQUIRE(mod == nullptr);
    }

    SECTION("Orientation 2: Horizontal flip preserves dimensions")
    {
        GdkPixbuf* mod = QuiverUtils::GdkPixbufExifReorientate(orig, 2);
        REQUIRE(mod != nullptr);
        REQUIRE(gdk_pixbuf_get_width(mod) == 100);
        REQUIRE(gdk_pixbuf_get_height(mod) == 50);
        g_object_unref(mod);
    }

    SECTION("Orientation 3: 180 rotation preserves dimensions")
    {
        GdkPixbuf* mod = QuiverUtils::GdkPixbufExifReorientate(orig, 3);
        REQUIRE(mod != nullptr);
        REQUIRE(gdk_pixbuf_get_width(mod) == 100);
        REQUIRE(gdk_pixbuf_get_height(mod) == 50);
        g_object_unref(mod);
    }

    SECTION("Orientation 4: Vertical flip preserves dimensions")
    {
        GdkPixbuf* mod = QuiverUtils::GdkPixbufExifReorientate(orig, 4);
        REQUIRE(mod != nullptr);
        REQUIRE(gdk_pixbuf_get_width(mod) == 100);
        REQUIRE(gdk_pixbuf_get_height(mod) == 50);
        g_object_unref(mod);
    }

    SECTION("Orientation 6: 90 CW rotation swaps width and height")
    {
        GdkPixbuf* mod = QuiverUtils::GdkPixbufExifReorientate(orig, 6);
        REQUIRE(mod != nullptr);
        REQUIRE(gdk_pixbuf_get_width(mod) == 50);
        REQUIRE(gdk_pixbuf_get_height(mod) == 100);
        g_object_unref(mod);
    }

    SECTION("Orientation 8: 270 CW rotation swaps width and height")
    {
        GdkPixbuf* mod = QuiverUtils::GdkPixbufExifReorientate(orig, 8);
        REQUIRE(mod != nullptr);
        REQUIRE(gdk_pixbuf_get_width(mod) == 50);
        REQUIRE(gdk_pixbuf_get_height(mod) == 100);
        g_object_unref(mod);
    }

    g_object_unref(orig);
}
#endif

TEST_CASE("QuiverUtils Action Management", "[unit][actions][fast]")
{
    QuiverUtils::InitActions();

    SECTION("Toggle Action state operations")
    {
        QuiverUtils::AddToggleAction("test_toggle", nullptr, FALSE, nullptr, nullptr);
        REQUIRE(QuiverUtils::ToggleActionGetActive("test_toggle") == FALSE);

        QuiverUtils::ToggleActionSetActive("test_toggle", TRUE);
        REQUIRE(QuiverUtils::ToggleActionGetActive("test_toggle") == TRUE);

        QuiverUtils::ToggleActionSetActive("test_toggle", FALSE);
        REQUIRE(QuiverUtils::ToggleActionGetActive("test_toggle") == FALSE);
    }

    SECTION("Radio Action state operations")
    {
        const char* const radioNames[] = {"sort_name", "sort_date", "sort_size"};
        const gint values[] = {1, 2, 3};

        QuiverUtils::AddRadioActions(radioNames, values, 3, 1, nullptr, nullptr);
        REQUIRE(QuiverUtils::GetRadioActionCurrent("sort_name") == 1);

        QuiverUtils::SetRadioActionCurrent("sort_name", 2);
        REQUIRE(QuiverUtils::GetRadioActionCurrent("sort_name") == 2);

        QuiverUtils::SetRadioActionCurrent("sort_name", 3);
        REQUIRE(QuiverUtils::GetRadioActionCurrent("sort_name") == 3);
    }

    SECTION("The newest owner of a radio name is the one that answers for it")
    {
        /* Two owners of the same radio names is what the app does: the viewer
         * and the browser each have their own "Zoom" radio, and a viewer built
         * after a browser has to be the one a mode is read from and set on.
         * A group outlives the actions it was made for - the actions go when
         * their owner does, the group does not - so the list is full of the
         * groups of owners that are long gone, and the lookup has to skip them:
         * answering with one of those left the new owner's radio showing and
         * reporting the mode its predecessor was left on. */
        const char* const names[] = {"quiverTestZoomA", "quiverTestZoomB"};
        const gint values[] = {1, 2};
        int first_owner = 0;
        int second_owner = 0;

        QuiverUtils::AddRadioActions(names, values, 2, 1, nullptr, &first_owner);
        REQUIRE(QuiverUtils::GetRadioActionCurrent("quiverTestZoomA") == 1);
        REQUIRE(QuiverUtils::ToggleActionGetActive("quiverTestZoomA") == TRUE);

        /* the first owner goes: its actions go with it, its group stays */
        QuiverUtils::RemoveActionsFor(&first_owner);
        REQUIRE(QuiverUtils::GetAction("quiverTestZoomA") == nullptr);

        /* the second owner registers the same names on another value */
        QuiverUtils::AddRadioActions(names, values, 2, 2, nullptr, &second_owner);
        CHECK(QuiverUtils::GetRadioActionCurrent("quiverTestZoomA") == 2);
        CHECK(QuiverUtils::ToggleActionGetActive("quiverTestZoomA") == FALSE);
        CHECK(QuiverUtils::ToggleActionGetActive("quiverTestZoomB") == TRUE);

        /* and setting one moves the second owner's radio, not the leftover */
        QuiverUtils::SetRadioActionCurrent("quiverTestZoomA", 1);
        CHECK(QuiverUtils::GetRadioActionCurrent("quiverTestZoomA") == 1);
        CHECK(QuiverUtils::ToggleActionGetActive("quiverTestZoomA") == TRUE);
        CHECK(QuiverUtils::ToggleActionGetActive("quiverTestZoomB") == FALSE);

        QuiverUtils::RemoveActionsFor(&second_owner);
        CHECK(QuiverUtils::GetAction("quiverTestZoomA") == nullptr);
    }
}

TEST_CASE("QuiverUtils radio widgets keep exactly the active action selected", "[unit][gui][actions]")
{
    REQUIRE_DISPLAY();
    QuiverUtils::InitActions();

    int owner = 0;
    const char* const names[] = {"test_radio_widget_a", "test_radio_widget_b"};
    const gint values[] = {1, 2};
    QuiverUtils::AddRadioActions(names, values, 2, 1, nullptr, &owner);

    GtkWidget* window = gtk_window_new();
    GtkWidget* box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    GtkWidget* a = gtk_toggle_button_new();
    GtkWidget* b = gtk_toggle_button_new();
    gtk_box_append(GTK_BOX(box), a);
    gtk_box_append(GTK_BOX(box), b);
    gtk_window_set_child(GTK_WINDOW(window), box);

    QuiverUtils::BindRadioWidget(a, box, names[0]);
    QuiverUtils::BindRadioWidget(b, box, names[1]);
    REQUIRE(gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(a)));
    REQUIRE_FALSE(gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(b)));

    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(b), TRUE);
    CHECK(QuiverUtils::GetRadioActionCurrent(names[0]) == 2);
    CHECK_FALSE(gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(a)));
    CHECK(gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(b)));

    /* A radio member cannot be turned off by activating it again. */
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(b), FALSE);
    CHECK(QuiverUtils::GetRadioActionCurrent(names[0]) == 2);
    CHECK(gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(b)));

    /* State changes from outside the widget are reflected, without
     * re-activating the action and showing the same mode again. */
    QuiverUtils::SetRadioActionCurrent(names[0], 1);
    CHECK(gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(a)));
    CHECK_FALSE(gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(b)));

    gtk_window_destroy(GTK_WINDOW(window));
    QuiverUtils::RemoveActionsFor(&owner);
}

TEST_CASE("QuiverUtils SetWidgetBgColor", "[unit][gui][color]")
{
    REQUIRE_DISPLAY();

    // NULL widget should be a safe no-op
    GdkRGBA c1 = { 0.1f, 0.2f, 0.3f, 1.0f };
    QuiverUtils::SetWidgetBgColor(nullptr, &c1);
    QuiverUtils::SetWidgetBgColor(nullptr, nullptr);

    GtkWidget *widget = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    g_object_ref_sink(widget);

    // Initial color set
    QuiverUtils::SetWidgetBgColor(widget, &c1);

    // Change color (previously caused double free if old color existed)
    GdkRGBA c2 = { 0.4f, 0.5f, 0.6f, 1.0f };
    QuiverUtils::SetWidgetBgColor(widget, &c2);

    // Change color again
    GdkRGBA c3 = { 0.7f, 0.8f, 0.9f, 1.0f };
    QuiverUtils::SetWidgetBgColor(widget, &c3);

    // Reset to theme color (color == NULL) - was the crash trigger in user trace
    QuiverUtils::SetWidgetBgColor(widget, nullptr);

    // Reset again (redundant call should be safe)
    QuiverUtils::SetWidgetBgColor(widget, nullptr);

    // Set color again after reset
    QuiverUtils::SetWidgetBgColor(widget, &c1);

    // Destroy widget while custom color is still set (must clean up provider from display safely)
    g_object_unref(widget);
}

TEST_CASE("QuiverUtils GetSpecialFolderIconName", "[unit][icons][folders]")
{
    const char* home = g_get_home_dir();
    REQUIRE(home != nullptr);

    SECTION("Home directory returns user-home")
    {
        const char* icon = QuiverUtils::GetSpecialFolderIconName(home);
        REQUIRE(icon != nullptr);
        REQUIRE(std::string(icon) == "user-home");

        // With trailing slash
        std::string home_slash = std::string(home) + "/";
        REQUIRE(std::string(QuiverUtils::GetSpecialFolderIconName(home_slash.c_str())) == "user-home");

        // As file:// URI
        gchar* home_uri = g_filename_to_uri(home, nullptr, nullptr);
        REQUIRE(home_uri != nullptr);
        REQUIRE(std::string(QuiverUtils::GetSpecialFolderIconName(home_uri)) == "user-home");
        g_free(home_uri);

        // GFile overload
        GFile* f_home = g_file_new_for_path(home);
        REQUIRE(std::string(QuiverUtils::GetSpecialFolderIconName(f_home)) == "user-home");
        g_object_unref(f_home);
    }

    SECTION("Special XDG user directories return standard themed icon names")
    {
        struct TestFolder {
            GUserDirectory dir_type;
            const char* fallback_name;
            const char* expected_icon;
        };

        const TestFolder test_folders[] = {
            { G_USER_DIRECTORY_DESKTOP, "Desktop", "user-desktop" },
            { G_USER_DIRECTORY_DOCUMENTS, "Documents", "folder-documents" },
            { G_USER_DIRECTORY_DOWNLOAD, "Downloads", "folder-download" },
            { G_USER_DIRECTORY_MUSIC, "Music", "folder-music" },
            { G_USER_DIRECTORY_PICTURES, "Pictures", "folder-pictures" },
            { G_USER_DIRECTORY_PUBLIC_SHARE, "Public", "folder-publicshare" },
            { G_USER_DIRECTORY_TEMPLATES, "Templates", "folder-templates" },
            { G_USER_DIRECTORY_VIDEOS, "Videos", "folder-videos" }
        };

        for (const auto& tf : test_folders)
        {
            const char* sdir = g_get_user_special_dir(tf.dir_type);
            std::string folder_path;
            if (sdir && sdir[0] && 0 != g_strcmp0(sdir, home))
            {
                folder_path = sdir;
            }
            else
            {
                folder_path = std::string(home) + "/" + tf.fallback_name;
            }

            const char* icon = QuiverUtils::GetSpecialFolderIconName(folder_path.c_str());
            REQUIRE(icon != nullptr);
            REQUIRE(std::string(icon) == tf.expected_icon);

            // As file:// URI
            gchar* uri = g_filename_to_uri(folder_path.c_str(), nullptr, nullptr);
            if (uri)
            {
                REQUIRE(std::string(QuiverUtils::GetSpecialFolderIconName(uri)) == tf.expected_icon);
                g_free(uri);
            }
        }
    }

    SECTION("Non-special directories and invalid paths return NULL")
    {
        REQUIRE(QuiverUtils::GetSpecialFolderIconName((const char*)nullptr) == nullptr);
        REQUIRE(QuiverUtils::GetSpecialFolderIconName((GFile*)nullptr) == nullptr);
        REQUIRE(QuiverUtils::GetSpecialFolderIconName("") == nullptr);
        REQUIRE(QuiverUtils::GetSpecialFolderIconName("/non/existent/random/path") == nullptr);
        std::string custom_folder = std::string(home) + "/my_custom_random_folder_xyz";
        REQUIRE(QuiverUtils::GetSpecialFolderIconName(custom_folder.c_str()) == nullptr);
    }

    SECTION("Symbolic icons returned correctly")
    {
        REQUIRE(std::string(QuiverUtils::GetSpecialFolderSymbolicIconName(home)) == "user-home-symbolic");
        std::string pic_path = std::string(home) + "/Pictures";
        REQUIRE(std::string(QuiverUtils::GetSpecialFolderSymbolicIconName(pic_path.c_str())) == "folder-pictures-symbolic");

        GFile* f_home = g_file_new_for_path(home);
        REQUIRE(std::string(QuiverUtils::GetSpecialFolderSymbolicIconName(f_home)) == "user-home-symbolic");
        g_object_unref(f_home);

        REQUIRE(QuiverUtils::GetSpecialFolderSymbolicIconName((const char*)nullptr) == nullptr);
        REQUIRE(QuiverUtils::GetSpecialFolderSymbolicIconName((GFile*)nullptr) == nullptr);
    }
}

TEST_CASE("QuiverUtils Rename Basename Selection and Extension Preservation", "[unit][rename][fast]")
{
    SECTION("GetBasenameCharLength computes correct offset")
    {
        REQUIRE(QuiverUtils::GetBasenameCharLength("photo.jpg") == 5);
        REQUIRE(QuiverUtils::GetBasenameCharLength("archive.tar.gz") == 11);
        REQUIRE(QuiverUtils::GetBasenameCharLength("Makefile") == -1);
        REQUIRE(QuiverUtils::GetBasenameCharLength(".bashrc") == -1);
        REQUIRE(QuiverUtils::GetBasenameCharLength(".profile.bak") == 8);
        REQUIRE(QuiverUtils::GetBasenameCharLength("") == -1);
        REQUIRE(QuiverUtils::GetBasenameCharLength(nullptr) == -1);
    }

    SECTION("ResolveRenameString appends original extension if omitted")
    {
        // Extension omitted -> append original extension
        REQUIRE(QuiverUtils::ResolveRenameString("photo.jpg", "vacation") == "vacation.jpg");
        // Trailing dot entered -> append original extension (without double dot)
        REQUIRE(QuiverUtils::ResolveRenameString("photo.jpg", "vacation.") == "vacation.jpg");
        // Explicit extension entered -> preserve entered extension
        REQUIRE(QuiverUtils::ResolveRenameString("photo.jpg", "vacation.png") == "vacation.png");
        REQUIRE(QuiverUtils::ResolveRenameString("photo.jpg", "vacation.jpeg") == "vacation.jpeg");
        // Multi-dot filename
        REQUIRE(QuiverUtils::ResolveRenameString("backup.tar.gz", "archive") == "archive.gz");
        REQUIRE(QuiverUtils::ResolveRenameString("backup.tar.gz", "archive.tar") == "archive.tar");
        // Original file had no extension -> keep entered name as is
        REQUIRE(QuiverUtils::ResolveRenameString("Makefile", "GNUmakefile") == "GNUmakefile");
        REQUIRE(QuiverUtils::ResolveRenameString("Makefile", "Makefile.old") == "Makefile.old");
        // Hidden file with no extension
        REQUIRE(QuiverUtils::ResolveRenameString(".bashrc", "my_bashrc") == "my_bashrc");
        // Hidden file with extension
        REQUIRE(QuiverUtils::ResolveRenameString(".profile.bak", "new_profile") == "new_profile.bak");
        REQUIRE(QuiverUtils::ResolveRenameString(".profile.bak", "new_profile.txt") == "new_profile.txt");
    }

    SECTION("PromptForString opens with base name selected and cancels on Escape")
    {
        // builds a dialog, which needs a display
        REQUIRE_DISPLAY();

        g_timeout_add(50, +[](gpointer) -> gboolean {
            GListModel *toplevels = gtk_window_get_toplevels();
            guint n = g_list_model_get_n_items(toplevels);
            for (guint i = 0; i < n; i++)
            {
                GtkWindow *win = GTK_WINDOW(g_list_model_get_item(toplevels, i));
                if (win != nullptr && g_strcmp0(gtk_window_get_title(win), "TestPromptEscape") == 0)
                {
                    // Find entry child in dlgBox
                    GtkWidget *child = gtk_window_get_child(win);
                    if (child != nullptr && GTK_IS_BOX(child))
                    {
                        GtkWidget *first = gtk_widget_get_first_child(child);
                        GtkWidget *entry_widget = first ? gtk_widget_get_next_sibling(first) : nullptr;
                        if (entry_widget && GTK_IS_ENTRY(entry_widget))
                        {
                            int start = -1, end = -1;
                            gboolean has_sel = gtk_editable_get_selection_bounds(
                                GTK_EDITABLE(entry_widget), &start, &end);
                            // "summer_vacation" has length 15
                            CHECK(has_sel == TRUE);
                            CHECK(start == 0);
                            CHECK(end == 15);
                        }
                    }

                    // Test Escape key via key controller
                    GListModel *controllers = gtk_widget_observe_controllers(GTK_WIDGET(win));
                    guint nc = g_list_model_get_n_items(controllers);
                    bool escape_emitted = false;
                    for (guint ci = 0; ci < nc; ci++)
                    {
                        GObject *ctrl = G_OBJECT(g_list_model_get_item(controllers, ci));
                        if (GTK_IS_EVENT_CONTROLLER_KEY(ctrl))
                        {
                            gboolean handled = FALSE;
                            g_signal_emit_by_name(ctrl, "key-pressed", GDK_KEY_Escape, 0, (GdkModifierType)0, &handled);
                            CHECK(handled == TRUE);
                            escape_emitted = true;
                            g_object_unref(ctrl);
                            break;
                        }
                        g_object_unref(ctrl);
                    }
                    g_object_unref(controllers);
                    CHECK(escape_emitted == true);
                    g_object_unref(win);
                    break;
                }
                g_object_unref(win);
            }
            return G_SOURCE_REMOVE;
        }, nullptr);

        char *result = QuiverUtils::PromptForString("TestPromptEscape", "Enter name:", "summer_vacation.jpg");
        REQUIRE(result == nullptr);
    }

    SECTION("PromptForString cancels on window close")
    {
        // builds a dialog, which needs a display
        REQUIRE_DISPLAY();

        g_timeout_add(50, +[](gpointer) -> gboolean {
            GListModel *toplevels = gtk_window_get_toplevels();
            guint n = g_list_model_get_n_items(toplevels);
            for (guint i = 0; i < n; i++)
            {
                GtkWindow *win = GTK_WINDOW(g_list_model_get_item(toplevels, i));
                if (win != nullptr && g_strcmp0(gtk_window_get_title(win), "TestPromptClose") == 0)
                {
                    gtk_window_close(win);
                    g_object_unref(win);
                    break;
                }
                g_object_unref(win);
            }
            return G_SOURCE_REMOVE;
        }, nullptr);

        char *result = QuiverUtils::PromptForString("TestPromptClose", "Enter name:", "photo.jpg");
        REQUIRE(result == nullptr);
    }

    SECTION("PromptForString accepts with custom button label")
    {
        // builds a dialog, which needs a display
        REQUIRE_DISPLAY();

        g_timeout_add(50, +[](gpointer) -> gboolean {
            GListModel *toplevels = gtk_window_get_toplevels();
            guint n = g_list_model_get_n_items(toplevels);
            for (guint i = 0; i < n; i++)
            {
                GtkWindow *win = GTK_WINDOW(g_list_model_get_item(toplevels, i));
                if (win != nullptr && g_strcmp0(gtk_window_get_title(win), "TestPromptCreate") == 0)
                {
                    GtkWidget *child = gtk_window_get_child(win);
                    if (child != nullptr && GTK_IS_BOX(child))
                    {
                        for (GtkWidget *b = gtk_widget_get_first_child(child); b != nullptr; b = gtk_widget_get_next_sibling(b))
                        {
                            if (GTK_IS_BOX(b))
                            {
                                for (GtkWidget *btn = gtk_widget_get_first_child(b); btn != nullptr; btn = gtk_widget_get_next_sibling(btn))
                                {
                                    if (GTK_IS_BUTTON(btn) && g_strcmp0(gtk_button_get_label(GTK_BUTTON(btn)), "Create") == 0)
                                    {
                                        g_signal_emit_by_name(btn, "clicked");
                                        g_object_unref(win);
                                        return G_SOURCE_REMOVE;
                                    }
                                }
                            }
                        }
                    }
                }
                g_object_unref(win);
            }
            return G_SOURCE_REMOVE;
        }, nullptr);

        char *result = QuiverUtils::PromptForString("TestPromptCreate", "Folder name:", "New Folder", "Create");
        REQUIRE(result != nullptr);
        CHECK(std::string(result) == "New Folder");
        g_free(result);
    }

    SECTION("a name from a URI reaches the entry decoded")
    {
        /* The rename prompt is seeded from QuiverFile::GetFileName() because
         * GetURI() percent-encodes: "my photo (1).jpg" is
         * ".../my%20photo%20%281%29.jpg". Splitting the URI as a path put the
         * escapes in the entry, and accepting it unchanged renamed the file to
         * a name holding a literal "%20". */
        const char *uri = "file:///tmp/my%20photo%20%281%29.jpg";

        gchar *split = g_path_get_basename(uri);
        CHECK(std::string(split) == "my%20photo%20%281%29.jpg");
        g_free(split);

        GFile *file = g_file_new_for_uri(uri);
        gchar *decoded = g_file_get_basename(file);
        CHECK(std::string(decoded) == "my photo (1).jpg");
        g_free(decoded);
        g_object_unref(file);

        /* And the decoded name is what has to be handed back to GIO to
         * rename it, which escapes again on the way out. */
        QuiverFile qf(uri);
        CHECK(qf.GetFileName() == "my photo (1).jpg");

        /* PromptForString is passed that decoded name verbatim, so the
         * extension-preserving resolve keeps a real extension. */
        CHECK(QuiverUtils::GetBasenameCharLength("my photo (1).jpg") == 12);
        CHECK(QuiverUtils::ResolveRenameString("my photo (1).jpg", "my photo (1)") == "my photo (1).jpg");
    }
}

TEST_CASE("QuiverUtils IsDirectoryURI and GetUniqueFolderName", "[unit][fileops][fast]")
{
    gchar *tmp_dir = g_dir_make_tmp("quiver_test_dir_XXXXXX", NULL);
    REQUIRE(tmp_dir != nullptr);

    GFile *parent_file = g_file_new_for_path(tmp_dir);
    gchar *parent_uri = g_file_get_uri(parent_file);
    REQUIRE(parent_uri != nullptr);

    SECTION("IsDirectoryURI validates directories")
    {
        CHECK(QuiverUtils::IsDirectoryURI(parent_uri) == true);
        CHECK(QuiverUtils::IsDirectoryURI(tmp_dir) == true);
        CHECK(QuiverUtils::IsDirectoryURI("trash:///") == false);
        CHECK(QuiverUtils::IsDirectoryURI(nullptr) == false);

        gchar *nonexistent = g_build_filename(tmp_dir, "nonexistent_dir", NULL);
        gchar *nonexistent_uri = g_filename_to_uri(nonexistent, NULL, NULL);
        CHECK(QuiverUtils::IsDirectoryURI(nonexistent_uri) == false);
        g_free(nonexistent);
        g_free(nonexistent_uri);

        // Regular file is not a directory
        gchar *file_path = g_build_filename(tmp_dir, "test.txt", NULL);
        GError *err = NULL;
        g_file_set_contents(file_path, "hello", -1, &err);
        gchar *file_uri = g_filename_to_uri(file_path, NULL, NULL);
        CHECK(QuiverUtils::IsDirectoryURI(file_uri) == false);
        g_free(file_path);
        g_free(file_uri);
    }

    SECTION("FileFromURIOrPath supports both plain paths and file:// URIs")
    {
        GFile *f_path = QuiverUtils::FileFromURIOrPath(tmp_dir);
        REQUIRE(f_path != nullptr);
        char *uri_from_path = g_file_get_uri(f_path);
        CHECK(g_strcmp0(uri_from_path, parent_uri) == 0);
        g_free(uri_from_path);

        GFile *f_uri = QuiverUtils::FileFromURIOrPath(parent_uri);
        REQUIRE(f_uri != nullptr);
        char *uri_from_uri = g_file_get_uri(f_uri);
        CHECK(g_strcmp0(uri_from_uri, parent_uri) == 0);
        g_free(uri_from_uri);

        CHECK(QuiverUtils::NormalizeURI(tmp_dir) == parent_uri);
        CHECK(QuiverUtils::NormalizeURI(parent_uri) == parent_uri);

        // Making a directory with parent created from a plain path must succeed without "Operation not supported"
        GFile *sub = g_file_get_child(f_path, "sub_from_plain_path");
        GError *mk_err = nullptr;
        gboolean ok = g_file_make_directory(sub, NULL, &mk_err);
        CHECK(ok == TRUE);
        CHECK(mk_err == nullptr);
        g_file_delete(sub, NULL, NULL);
        g_object_unref(sub);

        g_object_unref(f_path);
        g_object_unref(f_uri);
    }

    SECTION("GetUniqueFolderName generates distinct names")
    {
        std::string name1 = QuiverUtils::GetUniqueFolderName(parent_file, "New Folder");
        CHECK(name1 == "New Folder");

        GFile *child1 = g_file_get_child(parent_file, "New Folder");
        g_file_make_directory(child1, NULL, NULL);

        std::string name2 = QuiverUtils::GetUniqueFolderName(parent_file, "New Folder");
        CHECK(name2 == "New Folder 2");

        GFile *child2 = g_file_get_child(parent_file, "New Folder 2");
        g_file_make_directory(child2, NULL, NULL);

        std::string name3 = QuiverUtils::GetUniqueFolderName(parent_file, "New Folder");
        CHECK(name3 == "New Folder 3");

        g_file_delete(child2, NULL, NULL);
        g_file_delete(child1, NULL, NULL);
        g_object_unref(child2);
        g_object_unref(child1);
    }

    g_object_unref(parent_file);
    g_free(parent_uri);
    g_rmdir(tmp_dir);
    g_free(tmp_dir);
}

TEST_CASE("QuiverUtils EnablePopoverMenuIcons and Preferences UI", "[gui][unit][popover][fast]")
{
    REQUIRE_DISPLAY();
    gtk_init();

    const char *xml =
        "<interface>"
        "  <menu id='m'>"
        "    <item>"
        "      <attribute name='label'>Cut</attribute>"
        "      <attribute name='icon'>edit-cut-symbolic</attribute>"
        "    </item>"
        "  </menu>"
        "</interface>";
    GtkBuilder *b = gtk_builder_new_from_string(xml, -1);
    REQUIRE(b != NULL);
    GMenuModel *m = G_MENU_MODEL(gtk_builder_get_object(b, "m"));
    REQUIRE(m != NULL);
    GtkWidget *popover = gtk_popover_menu_new_from_model(m);
    REQUIRE(popover != NULL);
    QuiverUtils::EnablePopoverMenuIcons(popover);

    GtkWidget *sw = gtk_widget_get_first_child(gtk_widget_get_first_child(popover));
    GtkWidget *vp = gtk_widget_get_first_child(sw);
    GtkWidget *stk = gtk_widget_get_first_child(vp);
    GtkWidget *msb = gtk_widget_get_first_child(stk);
    GtkWidget *box = gtk_widget_get_first_child(msb);
    GtkWidget *mb = gtk_widget_get_first_child(box);
    GtkWidget *box_child = gtk_widget_get_first_child(mb);
    GtkWidget *img = gtk_widget_get_next_sibling(box_child);

    REQUIRE(GTK_IS_IMAGE(img));
    CHECK(gtk_widget_get_visible(img) == TRUE);
    CHECK(gtk_widget_get_margin_end(img) == 6);

    g_object_unref(b);

    // Verify that toggle items maintain indicator and do not have indicator suppression
    {
        GSimpleActionGroup *ag = g_simple_action_group_new();
        GSimpleAction *act_prop = g_simple_action_new_stateful("ViewProperties", NULL, g_variant_new_boolean(TRUE));
        GSimpleAction *act_desc = g_simple_action_new_stateful("SortDescending", NULL, g_variant_new_boolean(FALSE));
        g_action_map_add_action(G_ACTION_MAP(ag), G_ACTION(act_prop));
        g_action_map_add_action(G_ACTION_MAP(ag), G_ACTION(act_desc));

        GMenu *menu = g_menu_new();
        GMenuItem *item1 = g_menu_item_new("Properties", "quiver.ViewProperties");
        g_menu_item_set_attribute(item1, "icon", "s", "document-properties-symbolic");
        GMenuItem *item2 = g_menu_item_new("In Descending Order", "quiver.SortDescending");
        g_menu_item_set_attribute(item2, "icon", "s", "view-sort-descending-symbolic");
        g_menu_append_item(menu, item1);
        g_menu_append_item(menu, item2);
        g_object_unref(item1);
        g_object_unref(item2);

        GtkWidget *pop = gtk_popover_menu_new_from_model(G_MENU_MODEL(menu));
        gtk_widget_insert_action_group(pop, "quiver", G_ACTION_GROUP(ag));
        QuiverUtils::EnablePopoverMenuIcons(pop);

        GtkWidget *sw_test = gtk_widget_get_first_child(gtk_widget_get_first_child(pop));
        GtkWidget *vp_test = gtk_widget_get_first_child(sw_test);
        GtkWidget *stk_test = gtk_widget_get_first_child(vp_test);
        GtkWidget *msb_test = gtk_widget_get_first_child(stk_test);
        GtkWidget *box_test = gtk_widget_get_first_child(msb_test);
        GtkWidget *mb1 = gtk_widget_get_first_child(box_test);
        GtkWidget *mb2 = gtk_widget_get_next_sibling(mb1);

        GtkWidget *start1 = gtk_widget_get_first_child(mb1);
        GtkWidget *start2 = gtk_widget_get_first_child(mb2);
        REQUIRE(start1 != NULL);
        REQUIRE(start2 != NULL);
        CHECK(gtk_widget_get_visible(start1) == TRUE);
        CHECK(gtk_widget_get_visible(start2) == TRUE);
        CHECK(gtk_widget_get_first_child(start1) != NULL);
        CHECK(gtk_widget_get_first_child(start2) != NULL);

        g_object_unref(menu);
        g_object_unref(ag);
    }

    // Verify preferences dialog UI
    std::string uiPath = QuiverTest_GetDataDir() + "/quiver.ui";
    GtkBuilder *b_ui = gtk_builder_new_from_file(uiPath.c_str());
    REQUIRE(b_ui != NULL);

    GtkWidget *pref_dlg = GTK_WIDGET(gtk_builder_get_object(b_ui, "QuiverPreferencesDialog"));
    REQUIRE(pref_dlg != NULL);
    int def_w = 0, def_h = 0;
    gtk_window_get_default_size(GTK_WINDOW(pref_dlg), &def_w, &def_h);
    CHECK(def_w == 680);
    CHECK(def_h == 520);

    GtkImage *img_browser = GTK_IMAGE(gtk_builder_get_object(b_ui, "image5"));
    REQUIRE(img_browser != NULL);
    CHECK(std::string(gtk_image_get_icon_name(img_browser)) == "folder-symbolic");

    GtkImage *img_general = GTK_IMAGE(gtk_builder_get_object(b_ui, "image1"));
    REQUIRE(img_general != NULL);
    CHECK(std::string(gtk_image_get_icon_name(img_general)) == "preferences-system-symbolic");

    GtkImage *img_viewer = GTK_IMAGE(gtk_builder_get_object(b_ui, "image2"));
    REQUIRE(img_viewer != NULL);
    CHECK(std::string(gtk_image_get_icon_name(img_viewer)) == "image-x-generic-symbolic");

    GtkImage *img_shortcuts = GTK_IMAGE(gtk_builder_get_object(b_ui, "image_tab_shortcuts"));
    REQUIRE(img_shortcuts != NULL);
    CHECK(std::string(gtk_image_get_icon_name(img_shortcuts)) == "insert-link-symbolic");

    GtkImage *img_slideshow = GTK_IMAGE(gtk_builder_get_object(b_ui, "image3"));
    REQUIRE(img_slideshow != NULL);
    CHECK(std::string(gtk_image_get_icon_name(img_slideshow)) == "display-projector-symbolic");

    const char *tabs[] = {"alignment1", "alignment10", "alignment8", "alignment3"};
    for (int i = 0; i < 4; i++) {
        GtkWidget *w = GTK_WIDGET(gtk_builder_get_object(b_ui, tabs[i]));
        REQUIRE(w != NULL);
        CHECK(gtk_widget_get_margin_start(w) == 8);
        CHECK(gtk_widget_get_margin_end(w) == 8);
        CHECK(gtk_widget_get_margin_top(w) == 8);
        CHECK(gtk_widget_get_margin_bottom(w) == 8);
    }

    GtkScrolledWindow *sw_sc = GTK_SCROLLED_WINDOW(gtk_builder_get_object(b_ui, "scrolled_shortcuts"));
    REQUIRE(sw_sc != NULL);
    GtkPolicyType hp = GTK_POLICY_AUTOMATIC, vp_policy = GTK_POLICY_AUTOMATIC;
    gtk_scrolled_window_get_policy(sw_sc, &hp, &vp_policy);
    CHECK(hp == GTK_POLICY_NEVER);

    g_object_unref(b_ui);
}

TEST_CASE("QuiverUtils GetFilmstripPath Selection", "[unit][filmstrip][fast]")
{
    // For 128px or smaller thumbnails, use filmstrip.png
    CHECK(QuiverUtils::GetFilmstripPath(128).find("filmstrip.png") != std::string::npos);
    CHECK(QuiverUtils::GetFilmstripPath(96).find("filmstrip.png") != std::string::npos);
    CHECK(QuiverUtils::GetFilmstripPath(64).find("filmstrip.png") != std::string::npos);
    CHECK(QuiverUtils::GetFilmstripPath(32).find("filmstrip.png") != std::string::npos);

    // For larger thumbnails (> 128px, up to 256px), use filmstrip-big.png
    CHECK(QuiverUtils::GetFilmstripPath(129).find("filmstrip-big.png") != std::string::npos);
    CHECK(QuiverUtils::GetFilmstripPath(192).find("filmstrip-big.png") != std::string::npos);
    CHECK(QuiverUtils::GetFilmstripPath(256).find("filmstrip-big.png") != std::string::npos);
}

TEST_CASE("QuiverUtils PromptAddBookmark Empty URIs", "[unit][bookmarks][fast]")
{
    // Empty URIs returns false without prompting
    CHECK(QuiverUtils::PromptAddBookmark({}) == false);
}


// The action group is a process-wide singleton, but the components that
// register actions in it come and go (a viewer, a browser, a sidebar).  An
// action left behind keeps its callback and the pointer it was registered
// with, so activating it later runs code in a destroyed object: the viewer
// slideshow did exactly that, from UpdateUI() toggling a stale action, and
// crashed on a widget that no longer existed.
TEST_CASE("QuiverUtils actions are dropped with their owner", "[unit][actions][fast]")
{
    // two distinct owner identities, standing in for two component objects
    int first_owner = 0;
    int second_owner = 0;

    QuiverUtils::AddSimpleAction("quiverTestOwnedAction", NULL, NULL, &first_owner);
    REQUIRE(QuiverUtils::GetAction("quiverTestOwnedAction") != nullptr);

    // the owner is gone, but not its action yet
    QuiverUtils::RemoveActionsFor(&first_owner);
    CHECK(QuiverUtils::GetAction("quiverTestOwnedAction") == nullptr);

    // a name can only exist once in the group, so the second component's
    // registration replaces the first one's - and must survive the first
    // owner being dropped again
    QuiverUtils::AddSimpleAction("quiverTestOwnedAction", NULL, NULL, &second_owner);
    REQUIRE(QuiverUtils::GetAction("quiverTestOwnedAction") != nullptr);
    QuiverUtils::RemoveActionsFor(&first_owner);
    CHECK(QuiverUtils::GetAction("quiverTestOwnedAction") != nullptr);
    QuiverUtils::RemoveActionsFor(&second_owner);
    CHECK(QuiverUtils::GetAction("quiverTestOwnedAction") == nullptr);

    // actions of other owners are left alone
    QuiverUtils::AddSimpleAction("quiverTestKeptAction", NULL, NULL, &second_owner);
    QuiverUtils::RemoveActionsFor(&first_owner);
    CHECK(QuiverUtils::GetAction("quiverTestKeptAction") != nullptr);
    QuiverUtils::RemoveActionsFor(&second_owner);
}

// Dropping one owner has to leave the *other* owners registered.  Removing a
// matched entry twice (once directly, once through RemoveAction) took the
// following entry with it, so the owner after it could no longer drop its own
// action and it stayed behind pointing at freed memory; the last removal also
// indexed past the end of the array, which showed up as a burst of
// "ptr_array_remove_index" criticals on every exit.  Catch2 leaves GLib
// criticals non-fatal, so both are asserted here instead of being waited for
// in a log.
TEST_CASE("QuiverUtils drops one owner without disturbing the next", "[unit][actions][fast]")
{
    int first_owner = 0;
    int second_owner = 0;

    QuiverUtils::AddSimpleAction("quiverTestFirstOwnerAction", NULL, NULL, &first_owner);
    QuiverUtils::AddSimpleAction("quiverTestSecondOwnerAction", NULL, NULL, &second_owner);
    REQUIRE(QuiverUtils::GetAction("quiverTestSecondOwnerAction") != nullptr);

    int criticals = 0;
    /* g_log_set_default_handler() intercepts the log and can be put back,
     * unlike g_log_set_writer_func(), which GLib 2.88 only accepts once per
     * process.  Catch2 leaves criticals non-fatal, so nothing else would
     * notice them. */
    g_log_set_default_handler(
        [](const gchar*, GLogLevelFlags level, const gchar*, gpointer user_data)
        {
            if (level & (G_LOG_LEVEL_CRITICAL | G_LOG_LEVEL_WARNING))
                ++*static_cast<int*>(user_data);
        },
        &criticals);

    QuiverUtils::RemoveActionsFor(&first_owner);
    g_log_set_default_handler(g_log_default_handler, NULL);

    CHECK(criticals == 0);
    CHECK(QuiverUtils::GetAction("quiverTestFirstOwnerAction") == nullptr);
    // the second owner is still registered, so it can still drop its own
    REQUIRE(QuiverUtils::GetAction("quiverTestSecondOwnerAction") != nullptr);
    QuiverUtils::RemoveActionsFor(&second_owner);
    CHECK(QuiverUtils::GetAction("quiverTestSecondOwnerAction") == nullptr);
}

/* A Sony DSC-TX30 photo has a legitimate 60-odd EXIF entries, but its
 * MakerNote is encrypted, and Exiv2 0.28.8 walks the decrypted block as an
 * extra IFD.  That one mis-parse turns into 8296 rows, 8141 of them invented
 * "0x…" tags under the Sony2010e group.  They are noise, not information. */
TEST_CASE("QuiverUtils IsMakernoteArtifact filters decode noise only",
          "[unit][exif][fast]")
{
    // a Sony MakerNote row that Exiv2 could not name is an artifact
    CHECK(QuiverUtils::IsMakernoteArtifact("Sony2010e", "Exif.Sony2010e.0x12eb"));
    CHECK(QuiverUtils::IsMakernoteArtifact("Sony2010e", "Exif.Sony2010e.0x012ec"));
    CHECK(QuiverUtils::IsMakernoteArtifact("SonyMisc1",
                                          "Exif.SonyMisc1.0x0003"));

    // a vendor tag Exiv2 does have a name for is real information
    CHECK_FALSE(QuiverUtils::IsMakernoteArtifact(
        "Sony2010e", "Exif.Sony2010e.SequenceImageNumber"));
    CHECK_FALSE(QuiverUtils::IsMakernoteArtifact(
        "Sony2010e", "Exif.Sony2010e.ReleaseMode2"));

    // standard groups are never filtered, named or not
    CHECK_FALSE(QuiverUtils::IsMakernoteArtifact("Image", "Exif.Image.Orientation"));
    CHECK_FALSE(QuiverUtils::IsMakernoteArtifact("Photo", "Exif.Photo.PixelXDimension"));
    CHECK_FALSE(QuiverUtils::IsMakernoteArtifact("Iop", "Exif.Iop.RelatedImageWidth"));
    CHECK_FALSE(QuiverUtils::IsMakernoteArtifact("Thumbnail",
                                                 "Exif.Thumbnail.0x0201"));
    CHECK_FALSE(QuiverUtils::IsMakernoteArtifact("GPSInfo", "Exif.GPSInfo.GPSLatitude"));

    // the MakerNote container rows themselves survive
    CHECK_FALSE(QuiverUtils::IsMakernoteArtifact("MakerNote",
                                                 "Exif.MakerNote.Offset"));
}

TEST_CASE("QuiverUtils IsStandardExifGroup separates vendor groups",
          "[unit][exif][fast]")
{
    // the groups the standard defines
    CHECK(QuiverUtils::IsStandardExifGroup("Image"));
    CHECK(QuiverUtils::IsStandardExifGroup("Photo"));
    CHECK(QuiverUtils::IsStandardExifGroup("Iop"));
    CHECK(QuiverUtils::IsStandardExifGroup("Thumbnail"));
    CHECK(QuiverUtils::IsStandardExifGroup("GPSInfo"));
    CHECK(QuiverUtils::IsStandardExifGroup("SubImage1"));

    // a maker's own groups, which the EXIF view shows in their own section
    CHECK_FALSE(QuiverUtils::IsStandardExifGroup("Sony1"));
    CHECK_FALSE(QuiverUtils::IsStandardExifGroup("Sony2010e"));
    CHECK_FALSE(QuiverUtils::IsStandardExifGroup("SonyMisc1"));
    CHECK_FALSE(QuiverUtils::IsStandardExifGroup("MakerNote"));

    // the split is total: every group answers one way or the other, so the
    // two passes over the EXIF list cannot drop or double-count a row
    CHECK(QuiverUtils::IsStandardExifGroup("Image"));
    CHECK_FALSE(QuiverUtils::IsStandardExifGroup("Sony2010e"));
}

TEST_CASE("Raw byte blobs are kept out of the EXIF table")
{
	/* Exiv2 renders these as space-separated decimal numbers, so every
	 * character is printable and a printability test waves them through. */
	CHECK(QuiverUtils::IsBinaryExifBlob("Exif.Photo.MakerNote"));
	CHECK(QuiverUtils::IsBinaryExifBlob("Exif.Image.PrintImageMatching"));
	CHECK(QuiverUtils::IsBinaryExifBlob("Exif.Image.OtherImage"));
	CHECK(QuiverUtils::IsBinaryExifBlob("Exif.Photo.SubIFDs"));

	/* the readable tags stay, including the ones a maker does name */
	CHECK_FALSE(QuiverUtils::IsBinaryExifBlob("Exif.Image.Model"));
	CHECK_FALSE(QuiverUtils::IsBinaryExifBlob("Exif.Image.DateTime"));
	CHECK_FALSE(QuiverUtils::IsBinaryExifBlob("Exif.Photo.UserComment"));
	CHECK_FALSE(QuiverUtils::IsBinaryExifBlob("Exif.Photo.ExifVersion"));
	CHECK_FALSE(QuiverUtils::IsBinaryExifBlob("Exif.Sony1.ZoneMatching"));

	/* a key that merely mentions a blob must not match */
	CHECK_FALSE(QuiverUtils::IsBinaryExifBlob("Exif.Image.MakerNoteComment"));
	CHECK_FALSE(QuiverUtils::IsBinaryExifBlob("Exif.Photo.MakerNote.Artist"));
}

TEST_CASE("Display basenames work for URIs that have no local path")
{
	/* Folders in the trash are labelled from this.  g_filename_from_uri()
	 * returns NULL for trash:/// (it has no local path at all), which used to
	 * leave the label empty and so showed no name under a trashed folder. */
	CHECK(QuiverUtils::GetDisplayBasename("trash:///") != "");
	CHECK(QuiverUtils::GetDisplayBasename("trash:///My%20Folder") == "My Folder");
	CHECK(QuiverUtils::GetDisplayBasename("trash:///holiday%2F2023") == "holiday/2023");

	/* the ordinary cases keep working */
	CHECK(QuiverUtils::GetDisplayBasename("file:///tmp/somefile.jpg") == "somefile.jpg");
	CHECK(QuiverUtils::GetDisplayBasename("/tmp/plain.jpg") == "plain.jpg");
	CHECK(QuiverUtils::GetDisplayBasename("") == "");
	CHECK(QuiverUtils::GetDisplayBasename(NULL) == "");
}

TEST_CASE("CheckLocationExists and CheckBookmarkLocationAvailable", "[unit][quiverutils]")
{
    // Existing paths
    CHECK(QuiverUtils::CheckLocationExists("/tmp"));
    CHECK(QuiverUtils::CheckLocationExists("file:///tmp"));
    CHECK(QuiverUtils::CheckLocationExists("trash:///"));

    // Non-existent paths
    CHECK_FALSE(QuiverUtils::CheckLocationExists(NULL));
    CHECK_FALSE(QuiverUtils::CheckLocationExists(""));
    CHECK_FALSE(QuiverUtils::CheckLocationExists("/non_existent_path_42_xyz_abc"));
    CHECK_FALSE(QuiverUtils::CheckLocationExists("file:///non_existent_path_42_xyz_abc"));

    // Bookmark checking
    std::list<std::string> valid_uris = {"file:///tmp"};
    Bookmark valid_bm("Valid Bookmark", "", "", valid_uris, false);
    std::string unavail_name;
    CHECK(QuiverUtils::CheckBookmarkLocationAvailable(valid_bm, &unavail_name));

    std::list<std::string> invalid_uris = {"file:///non_existent_path_42_xyz_abc"};
    Bookmark invalid_bm("Missing Drive", "", "", invalid_uris, false);
    CHECK_FALSE(QuiverUtils::CheckBookmarkLocationAvailable(invalid_bm, &unavail_name));
    CHECK(unavail_name == "Missing Drive");

    // Bookmark without custom name falls back to basename
    Bookmark unnamed_bm("", "", "", invalid_uris, false);
    unavail_name.clear();
    CHECK_FALSE(QuiverUtils::CheckBookmarkLocationAvailable(unnamed_bm, &unavail_name));
    CHECK(unavail_name == "non_existent_path_42_xyz_abc");
}

TEST_CASE("HUD Toast notifications and callbacks", "[unit][quiverutils]")
{
    struct ToastData {
        std::string msg;
        std::string icon;
        int timeout = 0;
    } toast_data;

    QuiverUtils::SetHUDToastCallback(+[](const char* msg, const char* icon, int timeout, gpointer user_data) {
        ToastData* td = static_cast<ToastData*>(user_data);
        td->msg = msg ? msg : "";
        td->icon = icon ? icon : "";
        td->timeout = timeout;
    }, &toast_data);

    QuiverUtils::ShowHUDToast("Location unavailable: USB Drive", "dialog-warning-symbolic", 4000);
    CHECK(toast_data.msg == "Location unavailable: USB Drive");
    CHECK(toast_data.icon == "dialog-warning-symbolic");
    CHECK(toast_data.timeout == 4000);
    CHECK(QuiverUtils::GetLastHUDToast() == "Location unavailable: USB Drive");

    QuiverUtils::SetHUDToastCallback(NULL, NULL);
}

