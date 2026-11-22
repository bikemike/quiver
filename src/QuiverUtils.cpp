#include <config.h>
#include "QuiverUtils.h"
#include "ShortcutManager.h"
#include "quiver-i18n.h"
#include "BookmarkAddEditDlg.h"
#include "Bookmarks.h"
#include "TaskManagerDlg.h"
#include "ImageList.h"

extern "C" {
#include <libswscale/swscale.h>
}
#include <vector>
#include <utility>
#include <cstdint>
#include <cstring>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>

extern GtkApplication *g_pApp;

#define N_LOOPS 10

namespace QuiverUtils
{
	/* What turn gets from one orientation to another, indexed
	 * [current][wanted].  Row 1 is the identity, which is why a request to
	 * leave the pixels alone costs nothing. */
	static const int reorientation_matrix[9][9] =
	{
		{1,1,2,3,4,5,6,7,8},
		{1,1,2,3,4,5,6,7,8},
		{2,2,1,4,3,8,7,6,5},
		{3,3,4,1,2,7,8,5,6},
		{4,4,3,2,1,6,5,8,7},
		{5,5,6,7,8,1,2,3,4},
		{8,8,7,6,5,2,1,4,3},
		{7,7,8,5,6,3,4,1,2},
		{6,6,5,8,7,4,3,2,1},
	};

	int ExifOrientationTurn(int current, int wanted)
	{
		if (current < 1 || 8 < current) current = 1;
		if (wanted < 1 || 8 < wanted)    wanted = 1;
		return reorientation_matrix[current][wanted];
	}

	int ExifOrientationApplied(int pixels_at, int wanted, int *turn)
	{
		if (wanted < 1 || 8 < wanted) wanted = 1;
		/* Asking for 1 is not asking for a turn: it means the pixels are
		 * wanted as they are. */
		const int t = wanted > 1 ? ExifOrientationTurn(pixels_at, wanted) : 1;
		if (turn) *turn = t;
		/* Only a turn that actually moves something changes where the pixels
		 * are. A no-op turn leaves them at pixels_at, so stamping wanted there
		 * would record an orientation the texture is not in - which is the
		 * other half of why a file opened upright turned on the next load. */
		return t > 1 ? wanted : pixels_at;
	}

	GdkTexture * TextureExifReorientate(GdkTexture * texture, int orientation)
	{
		if (!texture || orientation <= 1)
			return texture ? (GdkTexture*)g_object_ref(texture) : NULL;

		int src_w = gdk_texture_get_width(texture);
		int src_h = gdk_texture_get_height(texture);
		if (src_w <= 0 || src_h <= 0)
			return NULL;

		gsize src_stride = (gsize)src_w * 4;
		std::vector<guint32> src_buf((size_t)src_w * src_h);
		GdkTextureDownloader *dl = gdk_texture_downloader_new(texture);
		gdk_texture_downloader_set_format(dl, GDK_MEMORY_R8G8B8A8);
		gdk_texture_downloader_download_into(dl, (guchar*)src_buf.data(), src_stride);
		gdk_texture_downloader_free(dl);

		int dst_w = (orientation >= 5) ? src_h : src_w;
		int dst_h = (orientation >= 5) ? src_w : src_h;
		gsize dst_stride = (gsize)dst_w * 4;
		guint32 *dst_raw = (guint32*)g_malloc0((size_t)dst_w * dst_h * 4);

		for (int y = 0; y < dst_h; ++y)
		{
			for (int x = 0; x < dst_w; ++x)
			{
				int sx = 0, sy = 0;
				switch (orientation)
				{
					case 2: // Flip H
						sx = src_w - 1 - x;
						sy = y;
						break;
					case 3: // Rotate 180
						sx = src_w - 1 - x;
						sy = src_h - 1 - y;
						break;
					case 4: // Flip V
						sx = x;
						sy = src_h - 1 - y;
						break;
					case 5: // Transpose (Flip V + Rot 90)
						sx = y;
						sy = x;
						break;
					case 6: // Rotate 90 CW
						sx = y;
						sy = src_h - 1 - x;
						break;
					case 7: // Transverse (Flip V + Rot 270)
						sx = src_w - 1 - y;
						sy = src_h - 1 - x;
						break;
					case 8: // Rotate 270 CW (90 CCW)
						sx = src_w - 1 - y;
						sy = x;
						break;
					default:
						sx = x;
						sy = y;
						break;
				}
				if (sx >= 0 && sx < src_w && sy >= 0 && sy < src_h)
				{
					dst_raw[y * dst_w + x] = src_buf[sy * src_w + sx];
				}
			}
		}

		GBytes *bytes = g_bytes_new_take(dst_raw, (gsize)dst_w * dst_h * 4);
		GdkTexture *result = gdk_memory_texture_new(dst_w, dst_h, GDK_MEMORY_R8G8B8A8, bytes, dst_stride);
		g_bytes_unref(bytes);
		return result;
	}

	GdkTexture * ScaleTexture(GdkTexture * texture, int dest_w, int dest_h)
	{
		if (!texture || dest_w <= 0 || dest_h <= 0)
			return NULL;

		int src_w = gdk_texture_get_width(texture);
		int src_h = gdk_texture_get_height(texture);
		if (src_w == dest_w && src_h == dest_h)
			return (GdkTexture*)g_object_ref(texture);

		gsize src_stride = (gsize)src_w * 4;
		std::vector<uint8_t> src_buf((size_t)src_w * src_h * 4);
		GdkTextureDownloader *dl = gdk_texture_downloader_new(texture);
		gdk_texture_downloader_set_format(dl, GDK_MEMORY_R8G8B8A8);
		gdk_texture_downloader_download_into(dl, src_buf.data(), src_stride);
		gdk_texture_downloader_free(dl);

		struct SwsContext *sws = sws_getContext(
			src_w, src_h, AV_PIX_FMT_RGBA,
			dest_w, dest_h, AV_PIX_FMT_RGBA,
			SWS_BILINEAR, NULL, NULL, NULL);
		if (!sws)
			return NULL;

		gsize dst_stride = (gsize)dest_w * 4;
		uint8_t *dst_data = (uint8_t*)g_malloc((size_t)dest_w * dest_h * 4);

		const uint8_t *src_slice[1] = { src_buf.data() };
		int src_stride_arr[1] = { (int)src_stride };
		uint8_t *dst_slice[1] = { dst_data };
		int dst_stride_arr[1] = { (int)dst_stride };

		sws_scale(sws, src_slice, src_stride_arr, 0, src_h, dst_slice, dst_stride_arr);
		sws_freeContext(sws);

		GBytes *bytes = g_bytes_new_take(dst_data, (gsize)dest_w * dest_h * 4);
		GdkTexture *result = gdk_memory_texture_new(dest_w, dest_h, GDK_MEMORY_R8G8B8A8, bytes, dst_stride);
		g_bytes_unref(bytes);
		return result;
	}

#if HAVE_GDK_PIXBUF
	GdkTexture * PixbufToTexture(GdkPixbuf * pixbuf)
	{
		if (!pixbuf)
			return NULL;

		gint width = gdk_pixbuf_get_width(pixbuf);
		gint height = gdk_pixbuf_get_height(pixbuf);
		if (width <= 0 || height <= 0)
			return NULL;

		gsize rowstride = (gsize)gdk_pixbuf_get_rowstride(pixbuf);
		gsize n_bytes = (gsize)height * rowstride;

		/* Snapshot the pixels: a texture must not alias the pixbuf's backing
		 * store, which may be mutated (animation iterators reuse one pixbuf
		 * for every frame) or freed after this call returns. */
		guchar *buf = (guchar*)g_malloc(n_bytes);
		memcpy(buf, gdk_pixbuf_get_pixels(pixbuf), n_bytes);

		GBytes *bytes = g_bytes_new_take(buf, n_bytes);
		gboolean has_alpha = gdk_pixbuf_get_has_alpha(pixbuf);
		GdkMemoryFormat fmt = has_alpha ? GDK_MEMORY_R8G8B8A8 : GDK_MEMORY_R8G8B8;
		GdkTexture *tex = gdk_memory_texture_new(
			width,
			height,
			fmt,
			bytes,
			rowstride
		);
		g_bytes_unref(bytes);
		return tex;
	}
	
	GdkPixbuf * GdkPixbufExifReorientate(GdkPixbuf * pixbuf, int orientation)
	{
		GdkPixbuf * modified = NULL;

		switch (orientation)
		{
			case 1:
				break;
			case 2:
				modified = gdk_pixbuf_flip(pixbuf,TRUE);
				break;
			case 3:
				modified = gdk_pixbuf_rotate_simple(pixbuf,(GdkPixbufRotation)180);
				break;
			case 4:
				modified = gdk_pixbuf_flip(pixbuf,FALSE);
				break;
			case 5:
				{
					GdkPixbuf *tmp = gdk_pixbuf_flip(pixbuf,FALSE);
					modified = gdk_pixbuf_rotate_simple(tmp,GDK_PIXBUF_ROTATE_CLOCKWISE);
					g_object_unref(tmp);
				}
				break;
			case 6:
				modified = gdk_pixbuf_rotate_simple(pixbuf,GDK_PIXBUF_ROTATE_CLOCKWISE);
				break;
			case 7:
				{
					GdkPixbuf *tmp = gdk_pixbuf_flip(pixbuf,FALSE);
					modified = gdk_pixbuf_rotate_simple(tmp,GDK_PIXBUF_ROTATE_COUNTERCLOCKWISE);
					g_object_unref(tmp);
				}
				break;
			case 8:
				modified = gdk_pixbuf_rotate_simple(pixbuf,GDK_PIXBUF_ROTATE_COUNTERCLOCKWISE);
			default:
				break;
		}
		return modified;
	}
#endif
}

#include "QuiverUtils.h"

extern GtkApplication *g_pApp;
#include <gtk/gtk.h>
#include <gio/gio.h>

namespace QuiverUtils
{
	struct AccelEntry {
		char *action_name;
		guint keyval;
		GdkModifierType mods;
		gboolean connected;
		gboolean suppressed;
	};

	/* Several keys are claimed by both the browser and the viewer: Delete,
	 * Shift+Delete, Ctrl+C and Ctrl+X.  An app-wide accel belongs to one
	 * action, so whichever pane registered last wins it outright, and the
	 * loser still acts on its own selection - which is stale while it is
	 * hidden.  (F2 no longer appears here: quick rename is one global action
	 * now, see ACTION_QUIVER_QUICK_RENAME.)  Each of these is bound to a pane
	 * instead, and only the pane that is showing keeps the key.
	 * ShortcutManager applies the same rule to the actions it owns; these are
	 * the ones it does not, because they are not user-rebindable. */
	enum Pane { PANE_BROWSER, PANE_VIEWER };
	struct PaneAction {
		const char *action_name;
		Pane pane;
	};
	static const PaneAction g_paneActions[] = {
		{ "BrowserCopy", PANE_BROWSER },   { "ViewerCopy", PANE_VIEWER },
		{ "BrowserCut", PANE_BROWSER },    { "ViewerCut", PANE_VIEWER },
		{ "BrowserPaste", PANE_BROWSER },
		{ "BrowserTrash", PANE_BROWSER },  { "ViewerTrash", PANE_VIEWER },
		{ "BrowserTrashForce", PANE_BROWSER },
		{ "ViewerTrashForce", PANE_VIEWER },
	};
	static const guint g_nPaneActions = G_N_ELEMENTS(g_paneActions);

	/* which pane is showing; the other one holds no pane-bound accel */
	static Pane g_activePane = PANE_BROWSER;

	/* the pane an action belongs to, or NULL when it is not pane-bound */
	static const Pane* pane_of(const char *action_name)
	{
		if (NULL == action_name)
			return NULL;
		for (guint i = 0; i < g_nPaneActions; i++)
		{
			if (0 == strcmp(g_paneActions[i].action_name, action_name))
				return &g_paneActions[i].pane;
		}
		return NULL;
	}

	struct RadioMember {
		char *name;
		gint value;
	};

	struct RadioGroup {
		GPtrArray *members;
		gint current;
	};

	struct ToggleCallbackData {
		QuiverActionCallback cb;
		gpointer user_data;
	};

	struct RadioCallbackData {
		QuiverActionCallback cb;
		gpointer user_data;
		RadioGroup *group;
		RadioMember *member;
	};

	static GSimpleActionGroup *g_pActionGroup = NULL;

	/* name -> the owner that registered it, so RemoveActionsFor() can tell
	 * its own actions from the ones a later component took over */
	struct ActionOwner
	{
		gchar*  name;
		gpointer owner;
	};

	static GPtrArray *g_actionOwners = NULL;

	static GPtrArray *g_accelEntries = NULL;
	static GPtrArray *g_radioGroups = NULL;

	static void free_action_owner(gpointer data) {
		ActionOwner *entry = (ActionOwner*)data;
		g_free(entry->name);
		g_free(entry);
	}

	static void free_accel_entry(gpointer data) {
		AccelEntry *entry = (AccelEntry*)data;
		g_free(entry->action_name);
		g_free(entry);
	}

	static void free_radio_group(gpointer data) {
		RadioGroup *group = (RadioGroup*)data;
		for (guint i = 0; i < group->members->len; i++) {
			RadioMember *member = (RadioMember*)g_ptr_array_index(group->members, i);
			g_free(member->name);
			g_free(member);
		}
		g_ptr_array_free(group->members, TRUE);
		g_free(group);
	}


	/* Install (or clear) one action's accel.  All the accel paths go through
	 * here, so the pane rule and the suppression rules cannot disagree. */
	static void apply_accel(const char *action_name, const gchar *accel_str) {
		if (NULL == g_pApp || NULL == action_name || NULL == accel_str)
			return;
		gchar *detailed_name = g_strdup_printf("quiver.%s", action_name);
		const gchar *accels[] = {accel_str, NULL};
		gtk_application_set_accels_for_action(g_pApp, detailed_name, accels);
		g_free(detailed_name);
	}

	static void clear_accel(const char *action_name) {
		if (NULL == g_pApp || NULL == action_name)
			return;
		gchar *detailed_name = g_strdup_printf("quiver.%s", action_name);
		const gchar *empty[] = {NULL};
		gtk_application_set_accels_for_action(g_pApp, detailed_name, empty);
		g_free(detailed_name);
	}

	/* An accel is live only if the pane it belongs to is the one on screen.
	 * ShortcutManager applies its own rule to the actions it owns; those never
	 * reach here, since register_accelerator() hands them straight to it. */
	static gboolean accel_is_live(const char *action_name) {
		const Pane *pane = pane_of(action_name);
		if (pane != NULL && *pane != g_activePane)
			return FALSE;
		return TRUE;
	}

	static void register_accelerator(const char *action_name, const gchar *accel) {
		guint keyval;
		GdkModifierType mods;
		gtk_accelerator_parse(accel, &keyval, &mods);
		if (keyval == 0) return;

		if (ShortcutManager::GetInstance().GetAction(action_name) != nullptr) {
			ShortcutManager::GetInstance().ApplyShortcutsForAction(action_name);
			return;
		}

		if (accel_is_live(action_name))
			apply_accel(action_name, accel);

		AccelEntry *entry = g_new0(AccelEntry, 1);
		entry->action_name = g_strdup(action_name);
		entry->keyval = keyval;
		entry->mods = mods;
		entry->connected = FALSE;
		entry->suppressed = FALSE;

		g_ptr_array_add(g_accelEntries, entry);
	}

	/* Re-decide every accel we own after the showing pane changed. */
	void SetActivePane(bool bViewer) {
		g_activePane = bViewer ? PANE_VIEWER : PANE_BROWSER;
		if (!g_pApp || !g_accelEntries) return;
		for (guint i = 0; i < g_accelEntries->len; i++) {
			AccelEntry *entry = (AccelEntry*)g_ptr_array_index(g_accelEntries, i);
			if (ShortcutManager::GetInstance().GetAction(entry->action_name) != nullptr)
				continue;
			if (accel_is_live(entry->action_name)) {
				gchar *accel_str = gtk_accelerator_name(entry->keyval, entry->mods);
				apply_accel(entry->action_name, accel_str);
				g_free(accel_str);
			} else {
				clear_accel(entry->action_name);
			}
		}
	}

	std::string FindLegacyConflictingAction(const std::string &accel, const std::string &exclude_action,
	                                       bool is_viewer_only, bool is_browser_only) {
		guint keyval = 0;
		GdkModifierType mods = (GdkModifierType)0;
		gtk_accelerator_parse(accel.c_str(), &keyval, &mods);
		if (keyval == 0) return "";
		guint mask = GDK_CONTROL_MASK | GDK_ALT_MASK | GDK_SHIFT_MASK | GDK_SUPER_MASK | GDK_META_MASK;
		if ((mods & mask) != 0) {
			keyval = gdk_keyval_to_lower(keyval);
		}
		gchar *target_name = gtk_accelerator_name(keyval, (GdkModifierType)(mods & mask));
		if (!target_name) return "";
		std::string target = target_name;
		g_free(target_name);

		struct LegacyDef {
			const char *action_name;
			const char *label;
			const char *accel;
			bool is_viewer_only;
			bool is_browser_only;
		};
		static const LegacyDef legacy_defs[] = {
			{ "BrowserCut", "Cut", "<Control>x", false, true },
			{ "ViewerCut", "Cut", "<Control>x", true, false },
			{ "BrowserCopy", "Copy", "<Control>c", false, true },
			{ "ViewerCopy", "Copy", "<Control>c", true, false },
			{ "BrowserPaste", "Paste", "<Control>v", false, true },
			{ "BrowserTrashForce", "Delete Permanently", "<Shift>Delete", false, true },
			{ "ViewerTrashForce", "Delete Permanently", "<Shift>Delete", true, false },
		};

		if (!exclude_action.empty() && !is_viewer_only && !is_browser_only) {
			for (const auto &def : legacy_defs) {
				if (def.action_name == exclude_action) {
					is_viewer_only = def.is_viewer_only;
					is_browser_only = def.is_browser_only;
					break;
				}
			}
		}

		for (const auto &def : legacy_defs) {
			if (def.action_name == exclude_action) continue;
			if (is_viewer_only && def.is_browser_only) continue;
			if (is_browser_only && def.is_viewer_only) continue;

			guint d_keyval = 0;
			GdkModifierType d_mods = (GdkModifierType)0;
			gtk_accelerator_parse(def.accel, &d_keyval, &d_mods);
			if (d_keyval == 0) continue;
			if ((d_mods & mask) != 0) {
				d_keyval = gdk_keyval_to_lower(d_keyval);
			}
			gchar *d_name = gtk_accelerator_name(d_keyval, (GdkModifierType)(d_mods & mask));
			if (d_name) {
				bool match = (target == d_name);
				g_free(d_name);
				if (match) return def.label;
			}
		}

		if (g_accelEntries) {
			for (guint i = 0; i < g_accelEntries->len; i++) {
				AccelEntry *entry = (AccelEntry*)g_ptr_array_index(g_accelEntries, i);
				if (!entry || !entry->action_name) continue;
				if (entry->action_name == exclude_action) continue;
				if (ShortcutManager::GetInstance().GetAction(entry->action_name) != nullptr)
					continue;
				const Pane *pane = pane_of(entry->action_name);
				if (pane) {
					if (is_viewer_only && *pane == PANE_BROWSER) continue;
					if (is_browser_only && *pane == PANE_VIEWER) continue;
				}
				guint e_keyval = entry->keyval;
				if ((entry->mods & mask) != 0) {
					e_keyval = gdk_keyval_to_lower(e_keyval);
				}
				gchar *e_name = gtk_accelerator_name(e_keyval, (GdkModifierType)(entry->mods & mask));
				if (e_name) {
					bool match = (target == e_name);
					g_free(e_name);
					if (match) {
						return entry->action_name;
					}
				}
			}
		}

		return "";
	}


	static void radio_activate_cb(GSimpleAction *action, GVariant *parameter, gpointer user_data) {
		RadioCallbackData *data = (RadioCallbackData*)user_data;
		RadioGroup *group = data->group;
		group->current = data->member->value;
		for (guint i = 0; i < group->members->len; i++) {
			RadioMember *member = (RadioMember*)g_ptr_array_index(group->members, i);
			GAction *member_action = QuiverUtils::GetAction(member->name);
			if (NULL != member_action) {
				gboolean active = (member == data->member);
				g_simple_action_set_state(G_SIMPLE_ACTION(member_action), g_variant_new_boolean(active));
			}
		}
		if (NULL != data->cb) {
			data->cb(action, parameter, data->user_data);
		}
	}

static void toggle_activate_cb(GSimpleAction *action, GVariant *parameter, gpointer user_data) {
		ToggleCallbackData *data = (ToggleCallbackData*)user_data;
		
		GVariant *state = g_action_get_state(G_ACTION(action));
		gboolean active = state ? g_variant_get_boolean(state) : FALSE;
		if (state) g_variant_unref(state);
		
		gboolean new_state = !active;
		if (parameter != NULL && g_variant_is_of_type(parameter, G_VARIANT_TYPE_BOOLEAN)) {
		    new_state = g_variant_get_boolean(parameter);
		}
		
		GVariant *new_state_var = g_variant_new_boolean(new_state);
		g_simple_action_set_state(action, new_state_var);

		if (NULL != data->cb) {
			data->cb(action, new_state_var, data->user_data);
		}
	}

	void InitActions() {
		if (NULL == g_pActionGroup) {
			g_pActionGroup = g_simple_action_group_new();
			g_object_ref_sink(g_pActionGroup);
			g_accelEntries = g_ptr_array_new_with_free_func(free_accel_entry);
			g_radioGroups = g_ptr_array_new_with_free_func(free_radio_group);
			g_actionOwners = g_ptr_array_new_with_free_func(free_action_owner);
		}
	}

	GSimpleActionGroup* GetActionGroup() {
		InitActions();
		return g_pActionGroup;
	}

	/* One action per name lives in the group: a name registered again belongs
	 * to the new owner, so the old entry goes - otherwise the previous owner
	 * would remove an action that is no longer its own. */
	static void note_action_owner(const char *name, gpointer owner) {
		if (NULL == name || NULL == g_actionOwners)
			return;
		for (guint i = g_actionOwners->len; i > 0; i--) {
			ActionOwner *entry = (ActionOwner*)g_ptr_array_index(g_actionOwners, i - 1);
			if (0 == strcmp(entry->name, name)) {
				g_ptr_array_remove_index(g_actionOwners, i - 1);
				break;
			}
		}
		ActionOwner *entry = g_new0(ActionOwner, 1);
		entry->name = g_strdup(name);
		entry->owner = owner;
		g_ptr_array_add(g_actionOwners, entry);
	}

	void AddAction(GAction *action) {
		InitActions();
		g_action_map_add_action(G_ACTION_MAP(g_pActionGroup), action);
	}

	void RemoveAction(const char *action_name) {
		if (NULL == g_pActionGroup) return;
		clear_accel(action_name);
		if (NULL != g_accelEntries) {
			for (guint i = 0; i < g_accelEntries->len; i++) {
				AccelEntry *entry = (AccelEntry*)g_ptr_array_index(g_accelEntries, i);
				if (0 == strcmp(entry->action_name, action_name)) {
					g_ptr_array_remove_index(g_accelEntries, i);
					break;
				}
			}
		}
		g_action_map_remove_action(G_ACTION_MAP(g_pActionGroup), action_name);
		if (NULL != g_actionOwners) {
			for (guint i = g_actionOwners->len; i > 0; i--) {
				ActionOwner *entry = (ActionOwner*)g_ptr_array_index(g_actionOwners, i - 1);
				if (0 == strcmp(entry->name, action_name)) {
					g_ptr_array_remove_index(g_actionOwners, i - 1);
					break;
				}
			}
		}
	}

	void RemoveActionsFor(gpointer owner)
	{
		if (NULL == g_actionOwners || NULL == owner)
			return;
		/* Walk backwards and let RemoveAction() do the removing - it drops the
		 * owner entry itself.  Taking the entry out a second time here either
		 * indexed past the end (a burst of criticals on exit) or, when the
		 * entry was not the last one, removed a *different* owner's entry:
		 * that owner's action then stayed in the group pointing at a
		 * destroyed object, which is the very thing this is here to prevent.
		 * RemoveAction() frees the entry, hence the copy of the name. */
		for (guint i = g_actionOwners->len; i > 0; i--)
		{
			ActionOwner *entry = (ActionOwner*)g_ptr_array_index(g_actionOwners, i - 1);
			if (entry->owner != owner)
				continue;
			gchar *name = g_strdup(entry->name);
			RemoveAction(name);
			g_free(name);
		}
	}

	GAction* GetAction(const char *action_name) {
		if (NULL == g_pActionGroup) return NULL;
		return g_action_map_lookup_action(G_ACTION_MAP(g_pActionGroup), action_name);
	}

	void SetActionsSensitive(const gchar **actions, gint n_actions, gboolean bSensitive) {
		for (gint i = 0; i < n_actions; i++) {
			GAction *action = GetAction(actions[i]);
			if (NULL != action && G_IS_SIMPLE_ACTION(action)) {
				g_simple_action_set_enabled(G_SIMPLE_ACTION(action), bSensitive);
			}
		}
	}

	GSimpleAction* AddSimpleAction(const char *name, const gchar *accel, QuiverActionCallback cb, gpointer user_data) {
		InitActions();
		GSimpleAction *action = g_simple_action_new(name, NULL);
		if (NULL != cb) {
			g_signal_connect(action, "activate", G_CALLBACK(cb), user_data);
		}
		AddAction(G_ACTION(action));
		note_action_owner(name, user_data);
		if (NULL != accel && 0 != accel[0]) {
			register_accelerator(name, accel);
		}
		return action;
	}

	GSimpleAction* AddToggleAction(const char *name, const gchar *accel, gboolean active, QuiverActionCallback cb, gpointer user_data) {
		InitActions();
		GSimpleAction *action = g_simple_action_new_stateful(name, NULL, g_variant_new_boolean(active));
		if (NULL != cb) {
			ToggleCallbackData *data = g_new0(ToggleCallbackData, 1);
			data->cb = cb;
			data->user_data = user_data;
			g_signal_connect(action, "activate", G_CALLBACK(toggle_activate_cb), data);
		}
		AddAction(G_ACTION(action));
		note_action_owner(name, user_data);
		if (NULL != accel && 0 != accel[0]) {
			register_accelerator(name, accel);
		}
		return action;
	}

	void AddRadioActions(const char *const names[], const gint values[], gint n, gint current_value, QuiverActionCallback cb, gpointer user_data) {
		InitActions();
		RadioGroup *group = g_new0(RadioGroup, 1);
		group->members = g_ptr_array_new();
		group->current = current_value;

		for (gint i = 0; i < n; i++) {
			RadioMember *member = g_new0(RadioMember, 1);
			member->name = g_strdup(names[i]);
			member->value = values[i];
			g_ptr_array_add(group->members, member);

			gboolean active = (values[i] == current_value);
			GSimpleAction *action = g_simple_action_new_stateful(names[i], NULL, g_variant_new_boolean(active));

			RadioCallbackData *data = g_new0(RadioCallbackData, 1);
			data->cb = cb;
			data->user_data = user_data;
			data->group = group;
			data->member = member;

			g_signal_connect(action, "activate", G_CALLBACK(radio_activate_cb), data);
			AddAction(G_ACTION(action));
			note_action_owner(names[i], user_data);
		}
		/* A new owner of one of these names makes the group that had it a
		 * leftover: the actions it was made for are gone, and leaving it in the
		 * list is what let a later lookup find one of those instead of this. */
		for (gint i = (gint)g_radioGroups->len - 1; i >= 0; i--) {
			RadioGroup *old = (RadioGroup*)g_ptr_array_index(g_radioGroups, i);
			gboolean shares = FALSE;
			for (guint j = 0; j < group->members->len; j++) {
				RadioMember *member = (RadioMember*)g_ptr_array_index(group->members, j);
				for (guint k = 0; k < old->members->len && !shares; k++) {
					RadioMember *other = (RadioMember*)g_ptr_array_index(old->members, k);
					if (0 == strcmp(member->name, other->name)) shares = TRUE;
				}
			}
			if (shares)
				g_ptr_array_remove_index(g_radioGroups, i);
		}
		g_ptr_array_add(g_radioGroups, group);
	}

	gboolean ToggleActionGetActive(const char *action_name) {
		GAction *action = GetAction(action_name);
		if (NULL == action) return FALSE;
		GVariant *state = g_action_get_state(action);
		if (NULL == state) return FALSE;
		gboolean active = g_variant_get_boolean(state);
		g_variant_unref(state);
		return active;
	}

	void ToggleActionSetActive(const char *action_name, gboolean active) {
		GAction *action = GetAction(action_name);
		if (NULL == action) return;
		GVariant *state = g_action_get_state(action);
		gboolean current = (NULL != state) ? g_variant_get_boolean(state) : FALSE;
		if (NULL != state) g_variant_unref(state);
		if (current == active) return;
	// mirrors the old gtk_toggle_action_set_active(): activate also runs
	// the action callback that actually shows/hides the associated widgets
	g_action_activate(action, NULL);
	}

	void ToggleActionSetState(const char *action_name, gboolean active) {
		// set the toggle state without running the activate callback
		GAction *action = GetAction(action_name);
		if (NULL == action) return;
		g_action_change_state(action, g_variant_new_boolean(active));
	}

	/* The group that owns an action is the newest one that has an entry of that
	 * name: a group outlives the actions it was made for, because the actions
	 * are removed by name when their owner goes and the group is not, so the
	 * list holds the groups of owners that are long gone.  Reading the oldest
	 * match instead answers with whatever mode one of those had, which is how a
	 * click on an entry ended up applying the mode a previous owner of that name
	 * was left on. */
	static RadioGroup* find_radio_group(const char *action_name) {
		if (NULL == g_radioGroups || NULL == action_name) return NULL;
		for (guint i = g_radioGroups->len; i > 0; i--) {
			RadioGroup *group = (RadioGroup*)g_ptr_array_index(g_radioGroups, i - 1);
			for (guint j = 0; j < group->members->len; j++) {
				RadioMember *member = (RadioMember*)g_ptr_array_index(group->members, j);
				if (0 == strcmp(member->name, action_name)) return group;
			}
		}
		return NULL;
	}

	gint GetRadioActionCurrent(const char *action_name) {
		RadioGroup *group = find_radio_group(action_name);
		return (NULL != group) ? group->current : 0;
	}

	void SetRadioActionCurrent(const char *action_name, gint value) {
		RadioGroup *group = find_radio_group(action_name);
		if (NULL == group) return;
		group->current = value;
		for (guint k = 0; k < group->members->len; k++) {
			RadioMember *other = (RadioMember*)g_ptr_array_index(group->members, k);
			GAction *other_action = GetAction(other->name);
			if (NULL != other_action) {
				g_simple_action_set_state(G_SIMPLE_ACTION(other_action), g_variant_new_boolean(other->value == value));
			}
		}
	}

void AddAccelGroup(GtkWindow* /*window*/) {
		// Handled by GtkApplication
	}

	void DisconnectUnmodifiedAccelerators() {
		ShortcutManager::GetInstance().SuppressUnmodifiedAccelerators(true);
		if (!g_pApp || !g_accelEntries) return;
		for (guint i = 0; i < g_accelEntries->len; i++) {
			AccelEntry *entry = (AccelEntry*)g_ptr_array_index(g_accelEntries, i);
			if (ShortcutManager::GetInstance().GetAction(entry->action_name) != nullptr)
				continue;
			guint mask = GDK_CONTROL_MASK | GDK_ALT_MASK | GDK_SUPER_MASK | GDK_META_MASK;
			if ((entry->mods & mask) == 0) {
				clear_accel(entry->action_name);
			}
		}
	}

	void ConnectUnmodifiedAccelerators() {
		ShortcutManager::GetInstance().SuppressUnmodifiedAccelerators(false);
		if (!g_pApp || !g_accelEntries) return;
		for (guint i = 0; i < g_accelEntries->len; i++) {
			AccelEntry *entry = (AccelEntry*)g_ptr_array_index(g_accelEntries, i);
			if (ShortcutManager::GetInstance().GetAction(entry->action_name) != nullptr)
				continue;
			guint mask = GDK_CONTROL_MASK | GDK_ALT_MASK | GDK_SUPER_MASK | GDK_META_MASK;
			if ((entry->mods & mask) == 0 && accel_is_live(entry->action_name)) {
				gchar *accel_str = gtk_accelerator_name(entry->keyval, entry->mods);
				apply_accel(entry->action_name, accel_str);
				g_free(accel_str);
			}
		}
	}

	void SuppressAllAccelerators(bool suppress) {
		ShortcutManager::GetInstance().SuppressAllAccelerators(suppress);
		if (!g_pApp || !g_accelEntries) return;
		for (guint i = 0; i < g_accelEntries->len; i++) {
			AccelEntry *entry = (AccelEntry*)g_ptr_array_index(g_accelEntries, i);
			if (ShortcutManager::GetInstance().GetAction(entry->action_name) != nullptr)
				continue;
			/* restoring still has to leave the hidden pane without its keys,
			 * or leaving the location bar would hand F2 back to the browser */
			if (suppress || !accel_is_live(entry->action_name)) {
				clear_accel(entry->action_name);
			} else {
				gchar *accel_str = gtk_accelerator_name(entry->keyval, entry->mods);
				apply_accel(entry->action_name, accel_str);
				g_free(accel_str);
			}
		}
	}


	void BindBuilderAccelerators(GtkBuilder *builder) {
		GSList *objects = gtk_builder_get_objects(builder);
		for (GSList *l = objects; l != NULL; l = l->next) {
			if (GTK_IS_ACTIONABLE(l->data)) {
				const gchar *action_name = gtk_actionable_get_action_name(GTK_ACTIONABLE(l->data));
				if (action_name && g_str_has_prefix(action_name, "quiver.")) {
					const gchar *name = action_name + 7;
					for (guint i = 0; i < g_accelEntries->len; i++) {
						AccelEntry *entry = (AccelEntry*)g_ptr_array_index(g_accelEntries, i);
						if (g_strcmp0(entry->action_name, name) == 0) {
							break;
						}
					}
				}
			}
		}
		g_slist_free(objects);
	}

	void BindWidget(GtkWidget *widget, GtkWidget *ancestor, const char *action_name) {
		gchar *full_name = g_strdup_printf("quiver.%s", action_name);
		gtk_actionable_set_action_name(GTK_ACTIONABLE(widget), full_name);
		g_free(full_name);
		gtk_widget_insert_action_group(ancestor, "quiver", G_ACTION_GROUP(g_pActionGroup));
	}

	static void toggle_action_state_changed_cb(GObject *object, GParamSpec *pspec, gpointer user_data) { (void)pspec; 
		GtkWidget *widget = GTK_WIDGET(user_data);
		GAction *action = G_ACTION(object);
		GVariant *state = g_action_get_state(action);
		gboolean active = (NULL != state) ? g_variant_get_boolean(state) : FALSE;
		if (NULL != state) g_variant_unref(state);
		g_object_set(widget, "active", active, NULL);
	}

	static void toggle_widget_toggled_cb(GtkWidget *widget, gpointer user_data) {
		const gchar *action_name = (const gchar*)user_data;
		GAction *action = QuiverUtils::GetAction(action_name);
		if (NULL == action) return;
		gboolean active = FALSE;
		g_object_get(widget, "active", &active, NULL);
		GVariant *state = g_action_get_state(action);
		gboolean current = (NULL != state) ? g_variant_get_boolean(state) : FALSE;
		if (NULL != state) g_variant_unref(state);
		if (active == current) return;
		g_action_activate(action, NULL);
	}

	void BindToggleWidget(GtkWidget *widget, GtkWidget *ancestor, const char *action_name) {
		GAction *action = QuiverUtils::GetAction(action_name);
		if (NULL == action) return;
		gtk_widget_insert_action_group(ancestor, "quiver", G_ACTION_GROUP(g_pActionGroup));
		gchar *name = g_strdup(action_name);
		g_object_set_data_full(G_OBJECT(widget), "quiver-action-name", name, g_free);
		g_signal_connect(widget, "toggled", G_CALLBACK(toggle_widget_toggled_cb), name);
		g_signal_connect(action, "notify::state", G_CALLBACK(toggle_action_state_changed_cb), widget);
		toggle_action_state_changed_cb(G_OBJECT(action), NULL, widget);
	}

	static void radio_action_state_changed_cb(GObject *object, GParamSpec *pspec, gpointer user_data) { (void)pspec; 
		GtkWidget *widget = GTK_WIDGET(user_data);
		GAction *action = G_ACTION(object);
		GVariant *state = g_action_get_state(action);
		gboolean active = (NULL != state) ? g_variant_get_boolean(state) : FALSE;
		if (NULL != state) g_variant_unref(state);
		g_object_set(widget, "active", active, NULL);
	}

	static void radio_widget_toggled_cb(GtkWidget *widget, gpointer user_data) {
		static const char *const sync_key = "quiver-radio-state-sync";
		if (g_object_get_data(G_OBJECT(widget), sync_key))
			return;
		const gchar *action_name = (const gchar*)user_data;
		GAction *action = QuiverUtils::GetAction(action_name);
		if (NULL == action) return;
		gboolean active = FALSE;
		g_object_get(widget, "active", &active, NULL);
		GVariant *state = g_action_get_state(action);
		const gboolean action_active = (NULL != state) ? g_variant_get_boolean(state) : FALSE;
		if (NULL != state) g_variant_unref(state);
		if (!active) {
			if (action_active) {
				g_object_set_data(G_OBJECT(widget), sync_key, GINT_TO_POINTER(1));
				g_object_set(widget, "active", TRUE, NULL);
				g_object_set_data(G_OBJECT(widget), sync_key, NULL);
			}
			return;
		}
		if (action_active) return;
		g_action_activate(action, NULL);
	}

	void BindRadioWidget(GtkWidget *widget, GtkWidget *ancestor, const char *action_name) {
		if (widget == NULL) return;
		GAction *action = QuiverUtils::GetAction(action_name);
		if (NULL == action) return;
		gtk_widget_insert_action_group(ancestor, "quiver", G_ACTION_GROUP(g_pActionGroup));
		gchar *name = g_strdup(action_name);
		g_object_set_data_full(G_OBJECT(widget), "quiver-action-name", name, g_free);
		g_signal_connect(widget, "toggled", G_CALLBACK(radio_widget_toggled_cb), name);
		g_signal_connect(action, "notify::state", G_CALLBACK(radio_action_state_changed_cb), widget);
		radio_action_state_changed_cb(G_OBJECT(action), NULL, widget);
	}

	/* One-shot: grab focus on the widget once it becomes mapped, then drop the
	 * handler so it only runs a single time. */
	struct FocusOnMap { GtkWidget *widget; gulong handler_id; };
	static void grab_focus_on_map(GtkWidget *widget, gpointer user_data)
	{
		FocusOnMap *f = (FocusOnMap *)user_data;
		g_signal_handler_disconnect(widget, f->handler_id);
		g_free(f);
		if (gtk_widget_get_mapped(widget) && !gtk_widget_has_focus(widget))
			gtk_widget_grab_focus(widget);
	}

	gboolean GrabFocusForWidget(GtkWidget *widget)
	{
		if (widget == NULL)
			return FALSE;
		/* If the widget is already mapped (and focusable), grab focus now. */
		if (gtk_widget_get_mapped(widget) && gtk_widget_get_focusable(widget)
			&& gtk_widget_grab_focus(widget))
			return TRUE;
		/* Otherwise defer until it is mapped — gtk_widget_grab_focus fails
		 * silently on a not-yet-mapped widget, which is what happens when the
		 * browser/viewer UI is switched just before the first layout pass. */
		FocusOnMap *f = g_new0(FocusOnMap, 1);
		f->widget = widget;
		f->handler_id = g_signal_connect(widget, "map", G_CALLBACK(grab_focus_on_map), f);
		return FALSE;
	}

	bool ConfirmDialog(const char *title, const std::string& message,
		const char *accept_label, const char *cancel_label)
	{
		GtkWidget* dialog = gtk_window_new();
		gtk_window_set_title(GTK_WINDOW(dialog), title);
		gtk_window_set_modal(GTK_WINDOW(dialog), TRUE);
		gtk_window_set_resizable(GTK_WINDOW(dialog), FALSE);
		GtkWidget* dlgBox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
		GtkWidget* dlgLabel = gtk_label_new(message.c_str());
		gtk_label_set_wrap(GTK_LABEL(dlgLabel), TRUE);
		gtk_label_set_xalign(GTK_LABEL(dlgLabel), 0.0);
		gtk_widget_set_margin_start(dlgLabel, 12);
		gtk_widget_set_margin_end(dlgLabel, 12);
		gtk_widget_set_margin_top(dlgLabel, 12);
		gtk_widget_set_margin_bottom(dlgLabel, 4);
		GtkWidget* btnBox = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
		gtk_widget_set_halign(btnBox, GTK_ALIGN_END);
		gtk_widget_set_margin_start(btnBox, 12);
		gtk_widget_set_margin_end(btnBox, 12);
		gtk_widget_set_margin_bottom(btnBox, 12);
		gtk_box_append(GTK_BOX(dlgBox), dlgLabel);
		gtk_box_append(GTK_BOX(dlgBox), btnBox);
		gtk_window_set_child(GTK_WINDOW(dialog), dlgBox);
		GtkWidget* btnCancel = gtk_button_new_with_label(cancel_label);
		GtkWidget* btnAccept = gtk_button_new_with_label(accept_label);
		gtk_box_append(GTK_BOX(btnBox), btnCancel);
		gtk_box_append(GTK_BOX(btnBox), btnAccept);

		bool bConfirmed = false;
		GMainLoop *loop = g_main_loop_new(NULL, FALSE);
		struct { bool confirmed; GMainLoop *loop; } d = { false, loop };
		g_signal_connect(btnCancel, "clicked", G_CALLBACK(+[](GtkWidget*, gpointer user_data){
			auto *d2 = (decltype(&d))user_data;
			d2->confirmed = false;
			g_main_loop_quit(d2->loop);
		}), &d);
		g_signal_connect(btnAccept, "clicked", G_CALLBACK(+[](GtkWidget*, gpointer user_data){
			auto *d2 = (decltype(&d))user_data;
			d2->confirmed = true;
			g_main_loop_quit(d2->loop);
		}), &d);

		/* Escape in the dialog cancels. */
		GtkEventController *key_ctrl = gtk_event_controller_key_new();
		gtk_event_controller_set_propagation_phase(key_ctrl, GTK_PHASE_CAPTURE);
		gtk_widget_add_controller(dialog, key_ctrl);
		g_signal_connect(key_ctrl, "key-pressed",
			G_CALLBACK(+[](GtkEventController*, guint keyval, guint, GdkModifierType, gpointer user_data) -> gboolean {
				if (keyval == GDK_KEY_Escape)
				{
					auto *d2 = (decltype(&d))user_data;
					d2->confirmed = false;
					g_main_loop_quit(d2->loop);
					return TRUE;
				}
				return FALSE;
			}), &d);

		/* Window close (X) cancels. */
		g_signal_connect(dialog, "close-request",
			G_CALLBACK(+[](GtkWindow*, gpointer user_data) -> gboolean {
				auto *d2 = (decltype(&d))user_data;
				d2->confirmed = false;
				g_main_loop_quit(d2->loop);
				return TRUE;
			}), &d);

		gtk_window_present(GTK_WINDOW(dialog));
		g_main_loop_run(loop);
		bConfirmed = d.confirmed;
		g_main_loop_unref(loop);
		gtk_window_destroy(GTK_WINDOW(dialog));
		return bConfirmed;
	}

	glong GetBasenameCharLength(const char *filename)
	{
		if (filename == NULL || filename[0] == '\0')
			return -1;
		const char *last_dot = strrchr(filename, '.');
		if (last_dot != NULL && last_dot != filename)
		{
			return g_utf8_pointer_to_offset(filename, last_dot);
		}
		return -1;
	}

	std::string ResolveRenameString(const char *initial, const char *entered)
	{
		if (entered == NULL || entered[0] == '\0')
			return std::string();
		std::string final_name = entered;
		if (initial != NULL)
		{
			const char *orig_dot = strrchr(initial, '.');
			if (orig_dot != NULL && orig_dot != initial && orig_dot[1] != '\0')
			{
				const char *new_dot = strrchr(entered, '.');
				if (new_dot == NULL || new_dot == entered || new_dot[1] == '\0')
				{
					if (new_dot != NULL && new_dot[1] == '\0')
					{
						final_name += (orig_dot + 1);
					}
					else
					{
						final_name += orig_dot;
					}
				}
			}
		}
		return final_name;
	}

	GFile* FileFromURIOrPath(const char *uri_or_path)
	{
		if (NULL == uri_or_path || '\0' == uri_or_path[0])
			return NULL;
		if (g_str_has_prefix(uri_or_path, "file://") || strstr(uri_or_path, "://") != NULL)
			return g_file_new_for_uri(uri_or_path);
		return g_file_new_for_path(uri_or_path);
	}

	std::string NormalizeURI(const char *uri_or_path)
	{
		if (NULL == uri_or_path || '\0' == uri_or_path[0])
			return std::string();
		GFile *f = FileFromURIOrPath(uri_or_path);
		if (NULL == f)
			return std::string();
		char *uri = g_file_get_uri(f);
		std::string res = uri ? uri : "";
		g_free(uri);
		g_object_unref(f);
		return res;
	}

	std::string GetDisplayPath(const char *uri_or_path)
	{
		if (NULL == uri_or_path || '\0' == uri_or_path[0])
			return std::string();
		if (strstr(uri_or_path, "://") == NULL)
			return std::string(uri_or_path);
		if (g_str_has_prefix(uri_or_path, "file://"))
		{
			GFile *f = g_file_new_for_uri(uri_or_path);
			char *path = g_file_get_path(f);
			std::string res = path ? path : uri_or_path;
			g_free(path);
			g_object_unref(f);
			return res;
		}
		return std::string(uri_or_path);
	}

	std::string GetDisplayBasename(const char *uri)
	{
		if (NULL == uri || '\0' == uri[0])
			return std::string();

		if (strstr(uri, "://") != NULL)
		{
			GFile *f = g_file_new_for_uri(uri);
			if (f != NULL)
			{
				char *base = g_file_get_basename(f);
				g_object_unref(f);
				if (base != NULL)
				{
					std::string res = base;
					g_free(base);
					return res;
				}
			}
		}

		/* Plain path: g_path_get_basename is already correct, but decode it so
		 * a plain path that still holds escapes matches the URI case. */
		char *base = g_path_get_basename(uri);
		if (NULL == base)
			return std::string();
		char *decoded = g_uri_unescape_string(base, NULL);
		std::string res = (decoded != NULL) ? decoded : base;
		g_free(decoded);
		g_free(base);
		return res;
	}

	bool IsDirectoryURI(const char *uri)
	{
		if (NULL == uri)
			return false;
		if (QuiverFileOps::IsTrashURI(uri))
			return false;
		GFile *f = FileFromURIOrPath(uri);
		if (NULL == f)
			return false;
		gboolean is_dir = FALSE;
		char *path = g_file_get_path(f);
		if (path != NULL)
		{
			is_dir = g_file_test(path, G_FILE_TEST_IS_DIR);
			g_free(path);
		}
		else
		{
			GFileType type = g_file_query_file_type(f, G_FILE_QUERY_INFO_NONE, NULL);
			if (G_FILE_TYPE_DIRECTORY == type)
				is_dir = TRUE;
		}
		g_object_unref(f);
		return is_dir ? true : false;
	}

	std::string GetUniqueFolderName(GFile *parent, const char *base_name)
	{
		if (NULL == parent || NULL == base_name)
			return base_name ? base_name : "New Folder";

		GFile *c = g_file_get_child(parent, base_name);
		if (!g_file_query_exists(c, NULL))
		{
			g_object_unref(c);
			return base_name;
		}
		g_object_unref(c);

		for (int i = 2; i < 1000; i++)
		{
			gchar *candidate = g_strdup_printf("%s %d", base_name, i);
			c = g_file_get_child(parent, candidate);
			gboolean exists = g_file_query_exists(c, NULL);
			g_object_unref(c);
			if (!exists)
			{
				std::string res = candidate;
				g_free(candidate);
				return res;
			}
			g_free(candidate);
		}
		return base_name;
	}

	/* Modal single-line text prompt (for renaming files/folders or creating folders).  Returns a
	 * g_malloc'd string owned by the caller, or NULL when cancelled. */
	/* True for an EXIF row whose value is a blob rather than information a
	 * person can read, so the table should not show it.
	 *
	 * These are the standard-group keys that hold raw bytes.  Exiv2 renders an
	 * unknown byte array as space-separated decimal numbers, which looks like
	 * text - every character in it is printable - so a test for printability
	 * passes them straight through.  Measured on a Sony DSC file:
	 * Exif.Photo.MakerNote is 37,767 bytes of the camera's own settings,
	 * printed as 102,189 characters beginning "83 79 78 89 32 68 83 67 32",
	 * which is the ASCII "SONY DSC " header; Exif.Image.PrintImageMatching is a
	 * 28-byte print/matching profile printed as "80 114 105 110 116 73 77 0",
	 * which is "PrintIM".  Handing the first of those to a wrapping label is
	 * what made the EXIF tab take seconds to appear.
	 *
	 * Neither is a loss: Exiv2 already decodes a MakerNote into the named
	 * vendor tags (Sony1, Nikon3, ...) shown in the maker's own section, so
	 * the undecoded blob is the same data a second time, unreadable. */
	bool IsBinaryExifBlob(const std::string& key)
	{
		static const char* k_binary_blobs[] = {
			"Exif.Photo.MakerNote",
			"Exif.Image.PrintImageMatching",
			"Exif.Image.OtherImage",
			"Exif.Photo.SubIFDs",
		};
		for (size_t i = 0; i < G_N_ELEMENTS(k_binary_blobs); i++)
			if (key == k_binary_blobs[i])
				return true;
		return false;
	}

	bool IsStandardExifGroup(const std::string& group_name)
	{
		static const char* const k_standard_groups[] = {
			"Image", "Photo", "Iop", "Thumbnail", "GPSInfo", "BinaryData",
			"SubImage1", "SubImage2", "SubImage3", "SubImage4", "SubImage5",
			"SubImage6", "SubImage7", "SubImage8", "SubImage9",
		};
		for (size_t i = 0; i < G_N_ELEMENTS(k_standard_groups); i++)
		{
			if (group_name == k_standard_groups[i])
				return true;
		}
		return false;
	}

	bool IsMakernoteArtifact(const std::string& group_name, const std::string& key)
	{
		if (IsStandardExifGroup(group_name))
			return false;
		/* Exiv2 renders a tag it has no name for as "0x…" */
		return key.find("0x") != std::string::npos;
	}

	char* PromptAndRenameFile(const QuiverFile& file)
	{
		const char* uri = file.GetURI();
		if (NULL == uri)
			return NULL;

		/* The name has to be the decoded one.  GetURI() percent-encodes, so
		 * g_path_get_basename() on it would put "my%20photo.jpg" in the entry
		 * and, accepted unchanged, rename the file to a name holding a literal
		 * "%20".  GetFileName() goes through the GFile and decodes. */
		std::string old_name = file.GetFileName();

		char* new_name = PromptForString("Rename",
			"Enter the new name for this item:", old_name.c_str());
		if (NULL == new_name)
			return NULL;

		GFile* src = g_file_new_for_uri(uri);
		GError* error = NULL;
		GFile* dst = g_file_set_display_name(src, new_name, NULL, &error);
		g_free(new_name);

		if (NULL == dst)
		{
			ConfirmDialog("Rename failed",
				error && error->message ? error->message
					: "The item could not be renamed.",
				"OK", "Close");
			if (error)
				g_error_free(error);
			g_object_unref(src);
			return NULL;
		}

		gchar* new_uri = g_file_get_uri(dst);
		if (NULL != new_uri && 0 != g_strcmp0(uri, new_uri))
		{
			std::vector<std::pair<std::string, std::string>> renames;
			renames.emplace_back(uri, new_uri);
			ImageList::RegisterActiveRenames(renames);

			std::vector<std::pair<std::string, std::string>>* pending =
				new std::vector<std::pair<std::string, std::string>>(renames);
			g_timeout_add_seconds(2, [](gpointer data) -> gboolean {
				std::vector<std::pair<std::string, std::string>>* pending =
					static_cast<std::vector<std::pair<std::string, std::string>>*>(data);
				ImageList::UnregisterActiveRenames(*pending);
				delete pending;
				return G_SOURCE_REMOVE;
			}, pending);
		}
		g_object_unref(dst);
		g_object_unref(src);
		return new_uri;
	}

	char* PromptForString(const char *title, const char *prompt, const char *initial, const char *accept_label)
	{
		GtkWidget* dialog = gtk_window_new();
		gtk_window_set_title(GTK_WINDOW(dialog), title);
		gtk_window_set_modal(GTK_WINDOW(dialog), TRUE);
		gtk_window_set_resizable(GTK_WINDOW(dialog), FALSE);
		if (NULL != g_pApp)
		{
			GtkWindow *mainWin = gtk_application_get_active_window(g_pApp);
			if (mainWin != NULL)
				gtk_window_set_transient_for(GTK_WINDOW(dialog), mainWin);
		}
		GtkWidget* dlgBox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
		GtkWidget* dlgLabel = gtk_label_new(prompt);
		gtk_label_set_xalign(GTK_LABEL(dlgLabel), 0.0);
		gtk_widget_set_margin_start(dlgLabel, 12);
		gtk_widget_set_margin_end(dlgLabel, 12);
		gtk_widget_set_margin_top(dlgLabel, 12);
		gtk_widget_set_margin_bottom(dlgLabel, 4);
		GtkWidget* entry = gtk_entry_new();
		gtk_widget_set_hexpand(entry, TRUE);
		gtk_editable_set_text(GTK_EDITABLE(entry), initial ? initial : "");
		gtk_widget_set_margin_start(entry, 12);
		gtk_widget_set_margin_end(entry, 12);

		// Select basename without extension (or entire name if no extension) so user can type immediately
		if (initial != NULL && initial[0] != '\0')
		{
			glong base_len = GetBasenameCharLength(initial);
			glong sel_len = (base_len > 0) ? base_len : -1;

			struct InitialSelection {
				GtkWidget *entry;
				glong len;
				guint idle_id;
				guint focus_idle_id;
				gboolean focus_applied;
			};

			InitialSelection *sel_data = g_new0(InitialSelection, 1);
			sel_data->entry = entry;
			sel_data->len = sel_len;

			gtk_editable_select_region(GTK_EDITABLE(entry), 0, (int)sel_len);

			GtkEventController *focus_ctrl = gtk_event_controller_focus_new();
			g_signal_connect(focus_ctrl, "enter",
				G_CALLBACK(+[](GtkEventControllerFocus*, gpointer user_data) {
					InitialSelection *s = static_cast<InitialSelection*>(user_data);
					if (s && !s->focus_applied)
					{
						s->focus_applied = TRUE;
						gtk_editable_select_region(GTK_EDITABLE(s->entry), 0, (int)s->len);
						if (s->focus_idle_id == 0)
						{
							s->focus_idle_id = g_idle_add_full(G_PRIORITY_HIGH, +[](gpointer d) -> gboolean {
								InitialSelection *s2 = static_cast<InitialSelection*>(d);
								if (s2 != NULL)
								{
									s2->focus_idle_id = 0;
									gtk_editable_select_region(GTK_EDITABLE(s2->entry), 0, (int)s2->len);
								}
								return G_SOURCE_REMOVE;
							}, s, NULL);
						}
					}
				}), sel_data);
			gtk_widget_add_controller(entry, focus_ctrl);

			GtkEditable *delegate = gtk_editable_get_delegate(GTK_EDITABLE(entry));
			if (delegate != NULL)
			{
				g_signal_connect(delegate, "notify::has-focus",
					G_CALLBACK(+[](GObject *obj, GParamSpec *, gpointer user_data) {
						if (gtk_widget_has_focus(GTK_WIDGET(obj)))
						{
							InitialSelection *s = static_cast<InitialSelection*>(user_data);
							if (s && !s->focus_applied)
							{
								s->focus_applied = TRUE;
								gtk_editable_select_region(GTK_EDITABLE(s->entry), 0, (int)s->len);
								if (s->focus_idle_id == 0)
								{
									s->focus_idle_id = g_idle_add_full(G_PRIORITY_HIGH, +[](gpointer d) -> gboolean {
										InitialSelection *s2 = static_cast<InitialSelection*>(d);
										if (s2 != NULL)
										{
											s2->focus_idle_id = 0;
											gtk_editable_select_region(GTK_EDITABLE(s2->entry), 0, (int)s2->len);
										}
										return G_SOURCE_REMOVE;
									}, s, NULL);
								}
							}
						}
					}), sel_data);
			}

			sel_data->idle_id = g_idle_add_full(G_PRIORITY_HIGH, +[](gpointer user_data) -> gboolean {
				InitialSelection *s = static_cast<InitialSelection*>(user_data);
				if (s != NULL)
				{
					s->idle_id = 0;
					gtk_editable_select_region(GTK_EDITABLE(s->entry), 0, (int)s->len);
				}
				return G_SOURCE_REMOVE;
			}, sel_data, NULL);

			g_object_set_data_full(G_OBJECT(entry), "quiver-initial-selection", sel_data,
				+[](gpointer data) {
					InitialSelection *s = static_cast<InitialSelection*>(data);
					if (s != NULL)
					{
						if (s->idle_id != 0)
							g_source_remove(s->idle_id);
						if (s->focus_idle_id != 0)
							g_source_remove(s->focus_idle_id);
						g_free(s);
					}
				});
		}

		GtkWidget* btnBox = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
		gtk_widget_set_halign(btnBox, GTK_ALIGN_END);
		gtk_widget_set_margin_start(btnBox, 12);
		gtk_widget_set_margin_end(btnBox, 12);
		gtk_widget_set_margin_bottom(btnBox, 12);
		gtk_widget_set_margin_top(btnBox, 4);
		gtk_box_append(GTK_BOX(dlgBox), dlgLabel);
		gtk_box_append(GTK_BOX(dlgBox), entry);
		gtk_box_append(GTK_BOX(dlgBox), btnBox);
		gtk_window_set_child(GTK_WINDOW(dialog), dlgBox);
		GtkWidget* btnCancel = gtk_button_new_with_label("Cancel");
		const char *btn_text = accept_label ? accept_label : (title ? title : "OK");
		GtkWidget* btnAccept = gtk_button_new_with_label(btn_text);
		gtk_widget_add_css_class(btnAccept, "suggested-action");
		gtk_box_append(GTK_BOX(btnBox), btnCancel);
		gtk_box_append(GTK_BOX(btnBox), btnAccept);

		GMainLoop *loop = g_main_loop_new(NULL, FALSE);
		const int PROMPT_ACCEPTED = 1, PROMPT_CANCELLED = 2;
		int result = 0;

		struct { GMainLoop *loop; int *result; } d = { loop, &result };

		auto accept_clicked = +[](GtkWidget*, gpointer user_data) {
			auto *d2 = (decltype(&d))user_data;
			*d2->result = PROMPT_ACCEPTED;
			g_main_loop_quit(d2->loop);
		};
		auto cancel_clicked = +[](GtkWidget*, gpointer user_data) {
			auto *d2 = (decltype(&d))user_data;
			*d2->result = PROMPT_CANCELLED;
			g_main_loop_quit(d2->loop);
		};
		g_signal_connect(btnCancel, "clicked", G_CALLBACK(cancel_clicked), &d);
		g_signal_connect(btnAccept, "clicked", G_CALLBACK(accept_clicked), &d);
		/* Enter in the entry behaves like pressing the Rename button. */
		g_signal_connect(entry, "activate", G_CALLBACK(accept_clicked), &d);

		/* Escape in the dialog cancels. */
		GtkEventController *key_ctrl = gtk_event_controller_key_new();
		gtk_event_controller_set_propagation_phase(key_ctrl, GTK_PHASE_CAPTURE);
		gtk_widget_add_controller(dialog, key_ctrl);
		g_signal_connect(key_ctrl, "key-pressed",
			G_CALLBACK(+[](GtkEventController*, guint keyval, guint, GdkModifierType, gpointer user_data) -> gboolean {
				if (keyval == GDK_KEY_Escape)
				{
					auto *d2 = (decltype(&d))user_data;
					*d2->result = PROMPT_CANCELLED;
					g_main_loop_quit(d2->loop);
					return TRUE;
				}
				return FALSE;
			}), &d);

		/* Window close (X) cancels. */
		g_signal_connect(dialog, "close-request",
			G_CALLBACK(+[](GtkWindow*, gpointer user_data) -> gboolean {
				auto *d2 = (decltype(&d))user_data;
				*d2->result = PROMPT_CANCELLED;
				g_main_loop_quit(d2->loop);
				return TRUE;
			}), &d);

		gtk_window_present(GTK_WINDOW(dialog));
		g_main_loop_run(loop);
		gchar *answer = NULL;
		if (PROMPT_ACCEPTED == result)
		{
			const char *text = gtk_entry_buffer_get_text(gtk_entry_get_buffer(GTK_ENTRY(entry)));
			std::string resolved = ResolveRenameString(initial, text);
			if (!resolved.empty())
				answer = g_strdup(resolved.c_str());
		}
		g_main_loop_unref(loop);
		gtk_window_destroy(GTK_WINDOW(dialog));
		return answer;
	}

	QuiverFileOps::PasteConflictAction ResolvePasteConflict(const char *src_uri,
		const char *dest_uri, bool& apply_to_all)
	{
		std::string message;
		{
			char *name = g_path_get_basename(src_uri);
			char *dest_dir = g_path_get_dirname(dest_uri);
			char *dir_label = (NULL != dest_dir)
				? g_filename_to_utf8(dest_dir, -1, NULL, NULL, NULL) : NULL;
			message = "A file named \"";
			message += (name != NULL) ? name : "";
			message += "\" already exists";
			if (dir_label != NULL)
			{
				message += " in ";
				message += dir_label;
			}
			message += ".\nReplace the existing file, or skip this one?";
			g_free(dir_label);
			g_free(dest_dir);
			g_free(name);
		}

		GtkWidget* dialog = gtk_window_new();
		gtk_window_set_title(GTK_WINDOW(dialog), _("Replace File?"));
		gtk_window_set_modal(GTK_WINDOW(dialog), TRUE);
		gtk_window_set_resizable(GTK_WINDOW(dialog), FALSE);

		GtkWidget* dlgBox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
		GtkWidget* dlgLabel = gtk_label_new(message.empty() ? NULL : message.c_str());
		gtk_label_set_wrap(GTK_LABEL(dlgLabel), TRUE);
		gtk_label_set_xalign(GTK_LABEL(dlgLabel), 0.0);
		gtk_widget_set_margin_start(dlgLabel, 12);
		gtk_widget_set_margin_end(dlgLabel, 12);
		gtk_widget_set_margin_top(dlgLabel, 12);
		gtk_widget_set_margin_bottom(dlgLabel, 4);

		GtkWidget* chkApply = gtk_check_button_new_with_label(
			_("Do this for all remaining conflicts"));
		gtk_check_button_set_active(GTK_CHECK_BUTTON(chkApply), apply_to_all);
		gtk_widget_set_margin_start(chkApply, 12);
		gtk_widget_set_margin_end(chkApply, 12);

		GtkWidget* btnBox = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
		gtk_widget_set_halign(btnBox, GTK_ALIGN_END);
		gtk_widget_set_margin_start(btnBox, 12);
		gtk_widget_set_margin_end(btnBox, 12);
		gtk_widget_set_margin_bottom(btnBox, 12);
		gtk_widget_set_margin_top(btnBox, 4);
		gtk_box_append(GTK_BOX(dlgBox), dlgLabel);
		gtk_box_append(GTK_BOX(dlgBox), chkApply);
		gtk_box_append(GTK_BOX(dlgBox), btnBox);
		gtk_window_set_child(GTK_WINDOW(dialog), dlgBox);

		GtkWidget* btnSkip = gtk_button_new_with_label(_("Skip"));
		GtkWidget* btnReplace = gtk_button_new_with_label(_("Replace"));
		gtk_widget_add_css_class(btnReplace, "destructive-action");
		gtk_box_append(GTK_BOX(btnBox), btnSkip);
		gtk_box_append(GTK_BOX(btnBox), btnReplace);

		GMainLoop *loop = g_main_loop_new(NULL, FALSE);
		QuiverFileOps::PasteConflictAction result = QuiverFileOps::PASTE_SKIP;
		struct { GMainLoop *loop; QuiverFileOps::PasteConflictAction *result; } d = { loop, &result };

		auto skip_clicked = +[](GtkWidget*, gpointer user_data) {
			auto *d2 = (decltype(&d))user_data;
			*d2->result = QuiverFileOps::PASTE_SKIP;
			g_main_loop_quit(d2->loop);
		};
		auto replace_clicked = +[](GtkWidget*, gpointer user_data) {
			auto *d2 = (decltype(&d))user_data;
			*d2->result = QuiverFileOps::PASTE_OVERWRITE;
			g_main_loop_quit(d2->loop);
		};
		g_signal_connect(btnSkip, "clicked", G_CALLBACK(skip_clicked), &d);
		g_signal_connect(btnReplace, "clicked", G_CALLBACK(replace_clicked), &d);
		/* Closing the window (X) behaves like Skip. */
		g_signal_connect(dialog, "close-request", G_CALLBACK(skip_clicked), &d);
		/* Enter or Escape in the dialog behaves like Skip (the non-destructive default). */
		GtkEventController *key = gtk_event_controller_key_new();
		gtk_event_controller_set_propagation_phase(key, GTK_PHASE_CAPTURE);
		gtk_widget_add_controller(dialog, key);
		g_signal_connect(key, "key-pressed",
			G_CALLBACK(+[](GtkEventController*, guint keyval, guint, GdkModifierType, gpointer user_data) {
				if (keyval == GDK_KEY_Return || keyval == GDK_KEY_KP_Enter || keyval == GDK_KEY_Escape)
				{
					auto *d2 = (decltype(&d))user_data;
					*d2->result = QuiverFileOps::PASTE_SKIP;
					g_main_loop_quit(d2->loop);
					return (gboolean)TRUE;
				}
				return (gboolean)FALSE;
			}), &d);

		gtk_window_present(GTK_WINDOW(dialog));
		g_main_loop_run(loop);
		g_main_loop_unref(loop);
		apply_to_all = gtk_check_button_get_active(GTK_CHECK_BUTTON(chkApply));
		gtk_window_destroy(GTK_WINDOW(dialog));
		return result;
	}

	static void bg_provider_cleanup(gpointer data)
	{
		GtkCssProvider *provider = GTK_CSS_PROVIDER(data);
		GdkDisplay *display = gdk_display_get_default();
		if (display != NULL)
		{
			gtk_style_context_remove_provider_for_display(display, GTK_STYLE_PROVIDER(provider));
		}
		g_object_unref(provider);
	}

	void SetWidgetBgColor(GtkWidget *widget, const GdkRGBA *color)
	{
		if (widget == NULL)
			return;

		static guint class_counter = 0;

		GtkCssProvider *provider = (GtkCssProvider *)g_object_get_data(G_OBJECT(widget), "quiver-bg-provider");
		gchar *class_name = (gchar *)g_object_get_data(G_OBJECT(widget), "quiver-bg-class");

		if (color == NULL)
		{
			if (class_name != NULL)
			{
				gtk_widget_remove_css_class(widget, class_name);
				g_object_steal_data(G_OBJECT(widget), "quiver-bg-class");
				g_free(class_name);
			}
			if (provider != NULL)
			{
				g_object_set_data(G_OBJECT(widget), "quiver-bg-provider", NULL);
			}
			return;
		}

		gchar *color_str = gdk_rgba_to_string(color);

		if (provider == NULL)
		{
			provider = gtk_css_provider_new();
			class_name = g_strdup_printf("quiver-bg-%u", ++class_counter);

			gchar *css = g_strdup_printf(".%s { background-color: %s; }", class_name, color_str);
			gtk_css_provider_load_from_string(provider, css);
			g_free(css);

			GdkDisplay *display = gdk_display_get_default();
			if (display != NULL)
			{
				gtk_style_context_add_provider_for_display(
					display, GTK_STYLE_PROVIDER(provider), GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
			}

			gtk_widget_add_css_class(widget, class_name);
			g_object_set_data_full(G_OBJECT(widget), "quiver-bg-class", class_name, g_free);
			g_object_set_data_full(G_OBJECT(widget), "quiver-bg-provider", provider, bg_provider_cleanup);
		}
		else
		{
			gchar *css = g_strdup_printf(".%s { background-color: %s; }", class_name, color_str);
			gtk_css_provider_load_from_string(provider, css);
			g_free(css);
		}

		g_free(color_str);
	}

	const char* GetSpecialFolderIconName(const char* path_or_uri)
	{
		if (NULL == path_or_uri || '\0' == path_or_uri[0])
			return NULL;

		char* path = NULL;
		if (g_str_has_prefix(path_or_uri, "file://"))
		{
			path = g_filename_from_uri(path_or_uri, NULL, NULL);
		}
		else
		{
			path = g_strdup(path_or_uri);
		}

		if (NULL == path)
			return NULL;

		// Strip trailing slashes (unless path is "/")
		size_t len = strlen(path);
		while (len > 1 && (path[len - 1] == '/' || path[len - 1] == '\\'))
		{
			path[len - 1] = '\0';
			len--;
		}

		const char* home_dir = g_get_home_dir();
		if (NULL != home_dir && 0 == g_strcmp0(path, home_dir))
		{
			g_free(path);
			return "user-home";
		}

		struct SpecialDirMapping {
			GUserDirectory dir_type;
			const char* fallback_subdir;
			const char* icon_name;
		};

		static const SpecialDirMapping mappings[] = {
			{ G_USER_DIRECTORY_DESKTOP, "Desktop", "user-desktop" },
			{ G_USER_DIRECTORY_DOCUMENTS, "Documents", "folder-documents" },
			{ G_USER_DIRECTORY_DOWNLOAD, "Downloads", "folder-download" },
			{ G_USER_DIRECTORY_MUSIC, "Music", "folder-music" },
			{ G_USER_DIRECTORY_PICTURES, "Pictures", "folder-pictures" },
			{ G_USER_DIRECTORY_PUBLIC_SHARE, "Public", "folder-publicshare" },
			{ G_USER_DIRECTORY_TEMPLATES, "Templates", "folder-templates" },
			{ G_USER_DIRECTORY_VIDEOS, "Videos", "folder-videos" }
		};

		const char* matched_icon = NULL;

		for (const auto& m : mappings)
		{
			const char* special_dir = g_get_user_special_dir(m.dir_type);
			if (NULL != special_dir && 0 != g_strcmp0(special_dir, home_dir))
			{
				char* norm_special = g_strdup(special_dir);
				size_t slen = strlen(norm_special);
				while (slen > 1 && (norm_special[slen - 1] == '/' || norm_special[slen - 1] == '\\'))
				{
					norm_special[slen - 1] = '\0';
					slen--;
				}
				if (0 == g_strcmp0(path, norm_special))
				{
					matched_icon = m.icon_name;
					g_free(norm_special);
					break;
				}
				g_free(norm_special);
			}

			if (NULL != home_dir && NULL != m.fallback_subdir)
			{
				char* fallback_path = g_build_filename(home_dir, m.fallback_subdir, NULL);
				if (0 == g_strcmp0(path, fallback_path))
				{
					matched_icon = m.icon_name;
					g_free(fallback_path);
					break;
				}
				g_free(fallback_path);
			}
		}

		g_free(path);
		return matched_icon;
	}

	const char* GetSpecialFolderIconName(GFile* file)
	{
		if (NULL == file)
			return NULL;

		char* path = g_file_get_path(file);
		if (NULL != path)
		{
			const char* icon = GetSpecialFolderIconName(path);
			g_free(path);
			return icon;
		}

		char* uri = g_file_get_uri(file);
		if (NULL != uri)
		{
			const char* icon = GetSpecialFolderIconName(uri);
			g_free(uri);
			return icon;
		}

		return NULL;
	}

	const char* GetSpecialFolderSymbolicIconName(const char* path_or_uri)
	{
		const char* icon = GetSpecialFolderIconName(path_or_uri);
		if (NULL == icon)
			return NULL;

		if (0 == strcmp(icon, "user-home"))
			return "user-home-symbolic";
		if (0 == strcmp(icon, "user-desktop"))
			return "user-desktop-symbolic";
		if (0 == strcmp(icon, "folder-documents"))
			return "folder-documents-symbolic";
		if (0 == strcmp(icon, "folder-download"))
			return "folder-download-symbolic";
		if (0 == strcmp(icon, "folder-music"))
			return "folder-music-symbolic";
		if (0 == strcmp(icon, "folder-pictures"))
			return "folder-pictures-symbolic";
		if (0 == strcmp(icon, "folder-publicshare"))
			return "folder-publicshare-symbolic";
		if (0 == strcmp(icon, "folder-templates"))
			return "folder-templates-symbolic";
		if (0 == strcmp(icon, "folder-videos"))
			return "folder-videos-symbolic";

		return NULL;
	}

	const char* GetSpecialFolderSymbolicIconName(GFile* file)
	{
		if (NULL == file)
			return NULL;

		char* path = g_file_get_path(file);
		if (NULL != path)
		{
			const char* icon = GetSpecialFolderSymbolicIconName(path);
			g_free(path);
			return icon;
		}

		char* uri = g_file_get_uri(file);
		if (NULL != uri)
		{
			const char* icon = GetSpecialFolderSymbolicIconName(uri);
			g_free(uri);
			return icon;
		}

		return NULL;
	}

	/*---------------------------------------------------------------------
	 * context-menu helpers
	 *---------------------------------------------------------------------
	 *
	 * These replace hand-built popovers full of GtkButtons with real menus.
	 * A context menu must:
	 *  - open exactly at the pointer (any coordinate space -- coordinates are
	 *    translated into the popover's parent widget),
	 *  - move to the new spot when the user right-clicks somewhere else
	 *    (so press-to-dismiss grab mechanics are switched off and a capture
	 *    controller dismisses the menu instead),
	 *  - dismiss on any outside press / Escape.
	 */

	/* The single currently-open context menu (recreated on every show).  The
	 * root-level dismiss controller below closes whatever is active. */
	static GtkPopover *s_active_popover = NULL;

	static void menu_dismiss_popover(void)
	{
		if (s_active_popover && gtk_widget_get_visible(GTK_WIDGET(s_active_popover)))
		{
			gtk_popover_popdown(s_active_popover);
		}
	}

	static gboolean menu_dismiss_cb(GtkEventController *controller, GdkEvent *ev, gpointer user_data)
	{
		(void)controller;
		(void)user_data;
		GdkEventType t = gdk_event_get_event_type(ev);
		if (t == GDK_BUTTON_PRESS)
		{
			/* A right-click is handled by the widget under the cursor (it may
			 * move or dismiss the menu itself); the capture controller only
			 * dismisses on other buttons and on Escape. */
			if (gdk_button_event_get_button(ev) != 3)
				menu_dismiss_popover();
		}
		else if (t == GDK_TOUCH_BEGIN)
		{
			menu_dismiss_popover();
		}
		else if (t == GDK_KEY_PRESS)
		{
			guint keyval = gdk_key_event_get_keyval(ev);
			if (GDK_KEY_Escape == keyval)
			{
				menu_dismiss_popover();
			}
		}
		return GDK_EVENT_PROPAGATE;
	}

	static void wire_menu_dismissal(GtkPopover *popover)
	{
		(void)popover;
		GtkRoot *root = gtk_widget_get_root(GTK_WIDGET(popover));
		if (root == NULL || !GTK_IS_WINDOW(root))
			return;
		if (g_object_get_data(G_OBJECT(root), "quiver-menu-dismiss-wired"))
			return;
		g_object_set_data(G_OBJECT(root), "quiver-menu-dismiss-wired", GINT_TO_POINTER(1));

		GtkEventController *legacy = gtk_event_controller_legacy_new();
		gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(legacy), GTK_PHASE_CAPTURE);
		g_signal_connect(legacy, "event", G_CALLBACK(menu_dismiss_cb), NULL);
		gtk_widget_add_controller(GTK_WIDGET(root), GTK_EVENT_CONTROLLER(legacy));
	}

	static void popover_enable_icons_recursive(GtkWidget *widget)
	{
		if (widget == NULL)
			return;

		if (g_str_has_prefix(G_OBJECT_TYPE_NAME(widget), "GtkModelButton"))
		{
			GtkWidget *start_box = gtk_widget_get_first_child(widget);
			GtkWidget *image = NULL;
			GtkWidget *label = NULL;
			for (GtkWidget *c = gtk_widget_get_first_child(widget); c; c = gtk_widget_get_next_sibling(c))
			{
				if (GTK_IS_IMAGE(c))
					image = c;
				if (GTK_IS_LABEL(c))
					label = c;
			}
			if (image)
			{
				GIcon *icon = NULL;
				const char *icon_name = NULL;
				g_object_get(image, "gicon", &icon, "icon-name", &icon_name, NULL);
				if (icon != NULL || (icon_name != NULL && icon_name[0] != '\0'))
				{
					gtk_widget_set_visible(image, TRUE);
					gtk_widget_set_margin_end(image, 6);
					if (start_box && GTK_IS_BOX(start_box) && NULL == gtk_widget_get_first_child(start_box))
					{
						gtk_widget_set_visible(start_box, FALSE);
					}
				}
				if (icon)
					g_object_unref(icon);
			}
			if (label)
			{
				gtk_widget_set_hexpand(label, TRUE);
				gtk_widget_set_halign(label, GTK_ALIGN_START);
			}
		}
		else if (GTK_IS_IMAGE(widget))
		{
			GIcon *icon = NULL;
			const char *icon_name = NULL;
			g_object_get(widget, "gicon", &icon, "icon-name", &icon_name, NULL);
			if (icon != NULL || (icon_name != NULL && icon_name[0] != '\0'))
			{
				gtk_widget_set_visible(widget, TRUE);
				gtk_widget_set_margin_end(widget, 6);
			}
			if (icon)
				g_object_unref(icon);
		}
		else if (GTK_IS_STACK(widget))
		{
			if (!g_object_get_data(G_OBJECT(widget), "quiver-stack-icons-wired"))
			{
				g_object_set_data(G_OBJECT(widget), "quiver-stack-icons-wired", GINT_TO_POINTER(1));
				g_signal_connect(widget, "notify::visible-child",
					G_CALLBACK(+[](GObject *stack, GParamSpec*, gpointer) {
						popover_enable_icons_recursive(GTK_WIDGET(stack));
					}), NULL);
			}
		}

		for (GtkWidget *child = gtk_widget_get_first_child(widget);
		     child != NULL;
		     child = gtk_widget_get_next_sibling(child))
		{
			popover_enable_icons_recursive(child);
		}
	}

	void EnablePopoverMenuIcons(GtkWidget *popover)
	{
		if (NULL == popover)
			return;

		popover_enable_icons_recursive(popover);

		if (!g_object_get_data(G_OBJECT(popover), "quiver-enable-icons-wired"))
		{
			g_object_set_data(G_OBJECT(popover), "quiver-enable-icons-wired", GINT_TO_POINTER(1));
			g_signal_connect(popover, "map",
				G_CALLBACK(+[](GtkWidget *widget, gpointer) {
					popover_enable_icons_recursive(widget);
				}), NULL);
		}
	}

	void ShowContextMenuAt(GtkPopover *popover, GtkWidget *anchor_widget, gdouble x, gdouble y)
	{
		if (NULL == popover)
			return;

		EnablePopoverMenuIcons(GTK_WIDGET(popover));

		GtkWidget *parent_widget = gtk_widget_get_parent(GTK_WIDGET(popover));

		wire_menu_dismissal(popover);

		if (x >= 0 && y >= 0)
		{
			GdkRectangle rect;
			rect.width = 1;
			rect.height = 1;
			rect.x = (int)x;
			rect.y = (int)y;

			/* The pointing-to rect uses the popover parent's coordinate space;
			 * the press reports coordinates in the anchor widget's space. */
			if (anchor_widget != NULL && parent_widget != NULL && anchor_widget != parent_widget)
			{
				graphene_point_t in = GRAPHENE_POINT_INIT((float)x, (float)y);
				graphene_point_t out;
				if (gtk_widget_compute_point(anchor_widget, parent_widget, &in, &out))
				{
					rect.x = (int)out.x;
					rect.y = (int)out.y;
				}
			}
			gtk_popover_set_pointing_to(popover, &rect);
		}

		gtk_popover_popup(popover);

		/* A GtkPopoverMenu inserts its section separators from an idle
		 * callback, so the very first present sizes the surface slightly
		 * smaller than the finished menu; the menu then ends up with a
		 * spurious vertical scrollbar.  Re-present once on an idle that runs
		 * after GTK's own separator sync so the surface is resized to the
		 * menu's full natural height. */
		g_idle_add_full(G_PRIORITY_DEFAULT_IDLE,
			+[](gpointer d) -> gboolean {
			GtkPopover *p = GTK_POPOVER(d);
			if (gtk_widget_get_visible(GTK_WIDGET(p)) &&
			    gtk_widget_get_parent(GTK_WIDGET(p)) != NULL)
			{
				gtk_widget_queue_resize(GTK_WIDGET(p));
				gtk_popover_present(p);
			}
			g_object_unref(p);
			return G_SOURCE_REMOVE;
		}, g_object_ref(popover), NULL);
	}

	void MenuAppendAction(GMenu *menu, const char *label, const char *action_name, const char *accel)
	{
		GMenuItem *item = g_menu_item_new(label, action_name);
		if (accel != NULL && accel[0] != '\0')
		{
			g_menu_item_set_attribute(item, "accel", "s", accel);
		}
		g_menu_append_item(menu, item);
		g_object_unref(item);
	}

	void MenuAppendItem(GMenu *menu, GMenuItem *item)
	{
		g_menu_append_item(menu, item);
	}

	/* Title row for the top of a context menu: the file name on the first
	 * line (bold) and its folder on the second (dimmed, wrapped). */
	GtkWidget* MakeMenuTitleLabel(const char *name, const char *location)
	{
		gchar *esc_name = g_markup_escape_text(name ? name : "", -1);
		gchar *esc_loc  = g_markup_escape_text(location ? location : "", -1);
		gchar *markup = g_strdup_printf("<b>%s</b>\n%s", esc_name, esc_loc);
		GtkWidget *label = gtk_label_new(NULL);
		gtk_label_set_markup(GTK_LABEL(label), markup);
		gtk_label_set_wrap(GTK_LABEL(label), TRUE);
		gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
		gtk_widget_set_halign(label, GTK_ALIGN_FILL);
		gtk_widget_set_margin_top(label, 6);
		gtk_widget_set_margin_bottom(label, 2);
		gtk_widget_set_margin_start(label, 10);
		gtk_widget_set_margin_end(label, 10);
		gtk_widget_add_css_class(label, "dim-label");
		g_free(markup);
		g_free(esc_loc);
		g_free(esc_name);
		return label;
	}

	/* Filmstrip (sprocket-hole) decoration assets (see QuiverUtils.h).  Normal
	 * 128px thumbnails use the small filmstrip.png pattern on both edges like
	 * real film sprocket rows; 256px thumbnails use the dedicated
	 * filmstrip-big.png pattern.  No per-side asset is involved: the same
	 * pattern is used on both the left and right edges of the thumbnail, and
	 * the strip is scaled by the same ratio as the thumbnail when drawn. */
	std::string GetFilmstripPath(gint thumb_dim)
	{
		const char *name = (thumb_dim > 128)
			? "filmstrip-big.png"
			: "filmstrip.png";
		return quiver_get_resource_path(name);
	}

	bool PromptAddBookmark(const std::list<std::string>& uris)
	{
		if (uris.empty())
			return false;

		std::string strBaseName;
		gchar* filename = g_filename_from_uri(uris.front().c_str(), NULL, NULL);
		if (filename != NULL)
		{
			gchar* basename = g_path_get_basename(filename);
			if (basename != NULL)
			{
				strBaseName = basename;
				g_free(basename);
			}
			g_free(filename);
		}
		if (strBaseName.empty())
		{
			strBaseName = uris.front();
		}

		gchar *bookmark_name = NULL;
		if (1 == uris.size())
		{
			bookmark_name = g_strdup(strBaseName.c_str());
		}
		else if (2 == uris.size())
		{
			bookmark_name = g_strdup_printf("%s (and 1 other folder)", strBaseName.c_str());
		}
		else
		{
			bookmark_name = g_strdup_printf("%s (and %d other folders)", strBaseName.c_str(), (int)(uris.size() - 1));
		}

		bool added = false;
		if (NULL != bookmark_name)
		{
			Bookmark b(bookmark_name, "", "", uris, false);
			BookmarkAddEditDlg dlg(b);
			dlg.Run();
			if (!dlg.Cancelled())
			{
				Bookmark newbm = dlg.GetBookmark();
				if (!newbm.GetName().empty())
				{
					BookmarksPtr bmPtr = Bookmarks::GetInstance();
					if (bmPtr)
					{
						bmPtr->AddBookmark(newbm);
						added = true;
					}
				}
			}
			g_free(bookmark_name);
		}
		return added;
	}

	static bool is_quiver_dialog(GtkWindow* win, GtkWindow* mainWindow)
	{
		if (!win)
			return false;

		if (mainWindow != NULL)
		{
			GtkWindow* trans = gtk_window_get_transient_for(win);
			while (trans)
			{
				if (trans == mainWindow)
					return true;
				trans = gtk_window_get_transient_for(trans);
			}
		}

		if (gtk_window_get_modal(win))
			return true;

		const char* title = gtk_window_get_title(win);
		if (title != NULL)
		{
			if (strcmp(title, "Rename") == 0 ||
			    strcmp(title, "Organize") == 0 ||
			    strcmp(title, "Quiver Preferences") == 0 ||
			    strcmp(title, "Manage Bookmarks") == 0 ||
			    strcmp(title, "External Tools") == 0 ||
			    strcmp(title, "Adjust Date") == 0 ||
			    strcmp(title, "Add/Edit Bookmark") == 0)
			{
				return true;
			}
		}

		return false;
	}

	bool CanCloseWindow(GtkWidget* mainWindow)
	{
		/* Do not allow closing the main window while any dialog is displayed. */
		GList* tops = gtk_window_list_toplevels();
		GtkWindow* mainGtkWin = mainWindow ? GTK_WINDOW(mainWindow) : NULL;
		for (GList* l = tops; l != NULL; l = l->next)
		{
			GtkWindow* win = GTK_WINDOW(l->data);
			if (GTK_WIDGET(win) != mainWindow && gtk_widget_get_visible(GTK_WIDGET(win)))
			{
				/* TaskManagerDlg is an informational task monitor, not a blocking dialog. */
				if (TaskManagerDlg::GetInstance() &&
				    GTK_WIDGET(win) == TaskManagerDlg::GetInstance()->GetWidget())
				{
					continue;
				}

				if (is_quiver_dialog(win, mainGtkWin))
				{
					gtk_window_present(win);
					g_list_free(tops);
					return false;
				}
			}
		}
		g_list_free(tops);
		return true;
	}

	static HUDToastCallback s_hud_toast_cb = NULL;
	static gpointer s_hud_toast_user_data = NULL;
	static std::string s_last_hud_toast;

	void SetHUDToastCallback(HUDToastCallback cb, gpointer user_data)
	{
		s_hud_toast_cb = cb;
		s_hud_toast_user_data = user_data;
	}

	void ShowHUDToast(const char* message, const char* icon_name, int timeout_ms)
	{
		s_last_hud_toast = message ? message : "";
		if (s_hud_toast_cb && message)
		{
			s_hud_toast_cb(message, icon_name ? icon_name : "dialog-warning-symbolic", timeout_ms, s_hud_toast_user_data);
		}
	}

	const std::string& GetLastHUDToast()
	{
		return s_last_hud_toast;
	}

	bool CheckLocationExists(const char* uri_or_path)
	{
		if (!uri_or_path || !uri_or_path[0])
			return false;

		if (g_str_has_prefix(uri_or_path, "trash://"))
			return true;

		GFile* file = NULL;
		if (g_str_has_prefix(uri_or_path, "file://") || strstr(uri_or_path, "://") != NULL)
		{
			file = g_file_new_for_uri(uri_or_path);
		}
		else
		{
			file = g_file_new_for_path(uri_or_path);
		}

		if (!file)
			return false;

		gboolean exists = g_file_query_exists(file, NULL);
		g_object_unref(file);
		return exists ? true : false;
	}

	bool CheckBookmarkLocationAvailable(const Bookmark& bm, std::string* out_unavailable_name)
	{
		std::list<std::string> uris = bm.GetURIs();
		if (uris.empty())
		{
			if (out_unavailable_name)
				*out_unavailable_name = bm.GetName();
			return false;
		}

		for (const auto& uri : uris)
		{
			if (!CheckLocationExists(uri.c_str()))
			{
				if (out_unavailable_name)
				{
					if (!bm.GetName().empty())
					{
						*out_unavailable_name = bm.GetName();
					}
					else
					{
						char* path = g_filename_from_uri(uri.c_str(), NULL, NULL);
						if (path)
						{
							char* bname = g_path_get_basename(path);
							*out_unavailable_name = (bname && bname[0] && strcmp(bname, "/") != 0) ? bname : path;
							g_free(bname);
							g_free(path);
						}
						else
						{
							*out_unavailable_name = uri;
						}
					}
				}
				return false;
			}
		}
		return true;
	}

}

