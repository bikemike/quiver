#include <config.h>

#include <gst/gst.h>

#include "QuiverMetrics.h"
#include "Quiver.h"

GtkApplication *g_pApp = NULL;

#if HAVE_GDK_PIXBUF
#include <gdk-pixbuf/gdk-pixbuf-animation.h>
#endif

#include <glib.h>
#include <glib/gstdio.h>

#include <errno.h>
#include <exiv2/error.hpp>

extern "C" {
#include <libavutil/log.h>
}

#include "QuiverStockIcons.h"

#include "IBrowserEventHandler.h"
#include "IViewerEventHandler.h"
#include "IPreferencesEventHandler.h"
#include "IImageListEventHandler.h"
#include "IBookmarksEventHandler.h"


#include "QuiverUtils.h"
#include "ShortcutManager.h"
#include "ImageDecoder.h"

#include "QuiverPrefs.h"
#include "PreferencesDlg.h"

#include "QuiverFileOps.h"
#include "FolderTree.h"

#include "SaveImageTask.h"
#include "AdjustDateDlg.h"
#include "AdjustDateTask.h"
#include "QuiverMetadata.h"
#include "PasteMetadataDlg.h"
#include "PasteMetadataTask.h"

#include "ImageListFilter.h"
#include "FilteredImageList.h"
#include "ImageFilterState.h"
#include "QuiverMapView.h"
#include "OrganizeDlg.h"
#include "OrganizeTask.h"

#include "RecentItems.h"

#include "RenameDlg.h"
#include "RenameTask.h"

#include "Bookmarks.h"
#include "BookmarksDlg.h"
#include "BookmarkAddEditDlg.h"

#include "TaskManager.h"
#include "TaskManagerDlg.h"

#include "ThreadUtil.h"

#include "ExternalTools.h"
#include "ExternalToolsDlg.h"
#include "ExternalToolTask.h"
#include "IExternalToolsEventHandler.h"

#include "ImageSaveManager.h"

#include <boost/algorithm/string.hpp>
#include "quiver-i18n.h"
extern "C"
{
#include "strnatcmp.h"
}

#include <set>
#include <limits>
#include <ctime>


// globals needed for preferences

gchar g_szConfigDir[256]      = "";
gchar g_szConfigFilePath[256] = "";

using namespace std;

namespace
{
bool MapDebugEnabled()
{
	static const bool enabled = g_getenv("QUIVER_DEBUG_MAP") != NULL;
	return enabled;
}

bool MapDebugVerbose()
{
	static const bool enabled = g_getenv("QUIVER_DEBUG_MAP_VERBOSE") != NULL;
	return enabled;
}
}

#define MAP_DEBUG(...) \
	do { if (MapDebugEnabled()) g_print("[map-debug] " __VA_ARGS__); } while (0)

// GTK4 compat: GdkWindowState removed in GTK4; track fullscreen via a bool.
typedef guint GdkWindowState;
#define GDK_WINDOW_STATE_FULLSCREEN  ((GdkWindowState)1u)
#define GDK_WINDOW_STATE_WITHDRAWN   ((GdkWindowState)2u)

// helper functions


static void quiver_new_action_handler_cb(GSimpleAction *action, GVariant *parameter, gpointer data);
static void quiver_escape_action(QuiverImpl *pQuiverImpl);

static gboolean timeout_event_motion_notify (gpointer data);

struct ShowBrowserFrameProbe
{
	gint64 start_us;
};

struct ShowBrowserPaintProbe
{
	gint64 start_us;
	gulong handler;
};

static gint64 g_last_escape_key_us = 0;

static gboolean quiver_key_capture_cb(GtkEventControllerKey*, guint keyval,
	guint, GdkModifierType, gpointer)
{
	if (keyval == GDK_KEY_Escape && quiver_metrics_enabled())
	{
		g_last_escape_key_us = quiver_metrics_now_us();
		quiver_metric_mark("input", "escape key");
	}
	return FALSE;
}

static gboolean showbrowser_first_frame_cb(GtkWidget*, GdkFrameClock*, gpointer data)
{
	ShowBrowserFrameProbe* probe = static_cast<ShowBrowserFrameProbe*>(data);
	quiver_metric_emit("showbrowser", "first frame",
		(gdouble)(quiver_metrics_now_us() - probe->start_us) / 1000.0, "ms");
	return G_SOURCE_REMOVE;
}

static void showbrowser_frame_probe_free(gpointer data)
{
	delete static_cast<ShowBrowserFrameProbe*>(data);
}

static void showbrowser_after_paint_cb(GdkFrameClock* clock, gpointer data)
{
	ShowBrowserPaintProbe* probe = static_cast<ShowBrowserPaintProbe*>(data);
	quiver_metric_emit("showbrowser", "after paint",
		(gdouble)(quiver_metrics_now_us() - probe->start_us) / 1000.0, "ms");
	g_signal_handler_disconnect(clock, probe->handler);
	delete probe;
}


class QuiverImpl
{
public:
// methods
	QuiverImpl(Quiver *parent);
	~QuiverImpl();

	void LoadBookmarks();
	void LoadExternalTools();
	
	void Save();
	bool SaveAs();
	/* Save the current (modified) file, either silently or via a prompt,
	 * depending on the "ask"/"always" preference.  When bAllowCancel is true
	 * (called from the close path) a Cancel button is included and returns
	 * false to abort the close.  On navigation bAllowCancel is false. */
	bool MaybeSaveModified(bool bAllowCancel = false);
	
	bool CanClose();

	void UpdateUI();
	
	/* Increment/decrement the shared "keep the screen awake" refcount and
	 * call g_application_inhibit()/uninhibit() around idle/suspend while
	 * anything (slideshow, video playback) needs the display on. */
	void SetScreenAwake(bool bKeepAwake);
	
	void ApplyRegionFilter(double latTop, double lonLeft, double latBottom, double lonRight);
	void ClearRegionFilter();
	void ApplyViewerRegionFilter();
	void ApplyFilters();
	void UpdateSpatialFilters();
	void OnFilterControlsChanged();
	void ClearAllFilters();
	void UpdateFilterButtonState();
	void CreateFilterPopover();
	static void SetViewerNavigationAccelerators(bool bEnable);
	static void CreateToolbarButtons(QuiverImpl *pQuiverImpl);
	void RebuildMenubar();
	/* Recursively clone a GMenuModel keeping only the items whose "location"
	 * attribute matches one of the active contexts (plus the always-on
	 * bookmark/tools placeholders).  Returns a new GMenu owned by the caller. */
	GMenu* FilterMenuModel(GMenuModel *model, const std::set<std::string> &contexts);

	/* Undo-delete support.  The toast and the "Recent Deletions" hamburger
	 * submenu both mirror QuiverFileOps's trash undo stack; a callback wired
	 * in CreateUI() keeps them in sync whenever the stack changes. */
	void RebuildRecentDeletionsMenu();
	void ShowTrashToast(QuiverFileOps::TrashUndoChangedReason reason, unsigned int count,
		const char *restored_uri = NULL);
	void ShowHUDToast(const char *message, const char *icon_name = "dialog-warning-symbolic", int timeout_ms = 4000);
	void HideTrashToast();
	void OnUndoDelete();                 // Ctrl+Z / undo button: restore newest batch
	void OnUndoDeleteAt(unsigned int pos); // menu: restore a specific batch
	void TakeMeToRestored();             // "take me there": open the restore target in the browser

	/* Recently-viewed items: recorded on every displayed item (except folders
	 * and slideshow machine advances), exposed as a header-bar menu button,
	 * and pruned when an item is deleted.  Clicking an entry re-opens the item
	 * inside the image list it was originally viewed in. */
	void RecordRecentView(const QuiverFile& f);
	/* Cheap: rebuilds the GMenu model from strings alone, no filesystem
	 * access.  The popover's thumbnails are populated separately and only
	 * when the popover is actually shown. */
	void RebuildRecentMenu();
	void RebuildRecentMenuDeferred();
	void PopulateRecentPopover();
	void PopulateRecentPopoverIfVisible();
	static gboolean recent_menu_idle_cb(gpointer user_data);
	static void recent_popover_show_cb(GtkPopover *popover, gpointer user_data);
	void OnOpenRecent(const std::string& uri);
	/* Parent the toast into whichever overlay is active for the current mode
	 * (browser icon view vs. viewer image view). */
	void ParentUndoToast();
	static gboolean TrashToastTimeout(gpointer user_data);
	void UpdateExternalToolsSensitivity(
		const list<unsigned int>* pBrowserSelection = nullptr);
	IImageListViewPtr GetActiveImageListView() const;

// member variables
	Quiver *m_pQuiver;

	BrowserPtr m_BrowserPtr;
	ViewerPtr m_ViewerPtr;
	PropertyView m_PropertyView;
	
	StatusbarPtr m_StatusbarPtr;

	BookmarksPtr m_BookmarksPtr;
	ExternalToolsPtr m_ExternalToolsPtr;

	GtkWidget *m_pQuiverWindow;

	GtkWidget *m_pHeaderBar;
	GtkWidget *m_pMenuButton;
	GtkWidget *m_pPrefButton;
	GtkWidget *m_pMenubar;
	/* Persistent GtkPopoverMenu backing the hamburger button.  It is created
	 * once; RebuildMenubar() swaps the filtered menu model on it and the
	 * zoom/rotate rows are registered once as custom children ("zoom-row" /
	 * "rotate-row", referenced by <item custom="..."> in quiver-menus.ui). */
	GtkWidget *m_pMenuPopover;
	GtkWidget *m_pMenuZoomRow;
	GtkWidget *m_pMenuRotateRow;
	/* Pristine, never-mutated GtkBuilder of data/quiver-menus.ui.  The visible
	 * menu model is a filtered clone produced on every mode switch. */
	GtkBuilder *m_pMenubarBuilder;
	GMenuModel *m_pAppMenuModel;
	/* Live "Recent Deletions" menu (see RebuildRecentDeletionsMenu()). */
	GMenu *m_pRecentDeletionsMenu;
	/* Undo-delete toast: a floating pill that sits at the top-right of the
	 * browser icon view (browser mode) or the viewer image view (viewer
	 * mode).  It is reparented between the two mode overlays. */
	GtkWidget *m_pUndoToast;
	GtkWidget *m_pUndoPopupAnchorBrowser; /* Browser::GetIconViewOverlay() */
	GtkWidget *m_pUndoPopupAnchorViewer;  /* Viewer::GetOverlay() */
	GtkWidget *m_pUndoIcon;
	GtkWidget *m_pUndoLabel;
	GtkWidget *m_pUndoButton;
	/* "Take me there" button shown on a restore toast; jumps the browser to
	 * the restored item's folder and selects it. */
	GtkWidget *m_pUndoShowButton;
	/* RESTORED-toast target: the file:/// URI of the last restored item. */
	std::string m_strRestoredURI;
	guint m_iUndoToastTimer;
	/* Pointer is hovering over the toast: the auto-dismiss timer pauses. */
	bool m_bUndoToastHover;
	bool m_bToastCentered;
	GtkWidget *m_pToolbar;
	GtkWidget *m_pToolbarSharedBox;
	GtkWidget *m_pToolbarFilterBox;
	GtkWidget *m_pNBProperties;
	GtkWidget* m_pHPanedMainArea;
	
	bool m_bSlideShowRestoreFromFS;
	bool m_bWasViewerModeBeforeSlideShow;
	bool m_bFilmStripVisibleBeforeFS;
			
	ImageListPtr m_ImageListPtr;
	/* Non-spatial filter + display filters.  The base filter is shared by the
	 * map index, so spatial changes must not rebuild it. */
	ImageFilterState m_FilterState;
	ImageListAttributesPtr m_LastImageListAttributes;
	boost::shared_ptr<ImageListFilter> m_BaseListFilter;
	boost::shared_ptr<ImageListFilter> m_BrowserListFilter;
	boost::shared_ptr<FilteredImageList> m_BrowserListView;
	bool m_bMetadataReady;
	bool m_bMetadataFiltersDirty;
	bool m_bImageListLoadInProgress;
	bool m_bPendingImageListDefinitionChanged;
	bool m_bUpdatingFilterControls;
	std::size_t m_MetadataDone;
	std::size_t m_MetadataTotal;
	/* Viewer's live folder-filtered view; its predicate is swapped while a
	 * map region filter is active. */
	boost::shared_ptr<ImageListFilter> m_ViewerListFilter;
	/* Geographic bounds currently in force for the viewer filter. */
	bool m_bRegionFilterActive;
	double m_dFilterLatTop;
	double m_dFilterLatBottom;
	double m_dFilterLonLeft;
	double m_dFilterLonRight;
	/* The viewer is hidden while the map is panned, so defer its expensive
	 * predicate swap until the viewer is actually opened. */
	bool m_bViewerFilterNeedsUpdate;

	GtkWidget* m_pFilterButton;
	GtkWidget* m_pFilterClearButton;
	GtkWidget* m_pFilterPopover;
	GtkWidget* m_pFilterTextEntry;
	GtkWidget* m_pFilterDateCheck;
	GtkWidget* m_pFilterDateStart;
	GtkWidget* m_pFilterDateEnd;
	GtkWidget* m_pFilterSizeCheck;
	GtkWidget* m_pFilterSizeMin;
	GtkWidget* m_pFilterSizeMax;
	GtkWidget* m_pFilterMediaDropdown;
	GtkWidget* m_pFilterGpsDropdown;
	GtkWidget* m_pFilterIndexLabel;

	std::unique_ptr<QuiverMapView> m_MapViewPtr;

	int m_iAppX;
	int m_iAppY;
	int m_iAppWidth;
	int m_iAppHeight;
	
	bool m_bInitialized;
	/* True when the current viewer item is a video.  RebuildMenubar() uses this
	 * (together with m_bViewerMode) to pick the active menu contexts; it is
	 * updated in ImageChanged() so switching still <-> video re-filters the
	 * hamburger menu. */
	bool m_bCurrentIsVideo;
	bool m_bOpeningRecent;
	
	bool m_bTimeoutEventMotionNotifyRunning;
	bool m_bTimeoutEventMotionNotifyMouseMoved;
	
	guint m_iTimeoutMouseMotionNotify;

	/* g_application_inhibit() cookie while the display must stay awake
	 * (slideshow running and/or a video is playing).  0 = not inhibited. */
	guint m_uiScreenInhibitCookie;
	/* nested reasons (slideshow, video playback) that want the screen on */
	uint m_uiScreenAwakeRefCount;
	
	QuiverFile m_CurrentQuiverFile;

	GdkWindowState m_WindowState;

	// drag/drop targets – removed in GTK4; keep enum for reference
	enum {
    	QUIVER_TARGET_STRING,
		QUIVER_TARGET_URI
  	};

	bool m_bListImagesRecursive;
	std::list<std::string> m_listImages;

	GtkBuilder *m_pBuilder;
	bool m_bViewerMode;
	bool m_bMapMode;

// nested classes

	//class BrowserEventHandler;
	class BrowserEventHandler : public IBrowserEventHandler
	{
	public:
		BrowserEventHandler(QuiverImpl *parent){this->parent = parent;};
		virtual void HandleSelectionChanged(BrowserEventPtr event_ptr);
		virtual void HandleItemActivated(BrowserEventPtr event_ptr);
		virtual void HandleCursorChanged(BrowserEventPtr event_ptr);
	private:
		QuiverImpl *parent;
	};
	
	//class ViewerEventHandler;
	class ViewerEventHandler : public IViewerEventHandler
	{
	public:
		ViewerEventHandler(QuiverImpl *parent){this->parent = parent;};
		virtual void HandleItemClicked(ViewerEventPtr event_ptr);
		virtual void HandleItemActivated(ViewerEventPtr event_ptr);
		virtual void HandleCursorChanged(ViewerEventPtr event_ptr);
		virtual void HandleSlideShowStarted(ViewerEventPtr event_ptr);
		virtual void HandleSlideShowStopped(ViewerEventPtr event_ptr);
		virtual void HandleVideoPlaybackStarted(ViewerEventPtr event_ptr);
		virtual void HandleVideoPlaybackStopped(ViewerEventPtr event_ptr);
	private:
		QuiverImpl *parent;
	};
	
	class ImageListEventHandler : public IImageListEventHandler
	{
	public:
		ImageListEventHandler(QuiverImpl *parent){this->parent = parent;};
		virtual void HandleContentsChanged(ImageListEventPtr event);
		virtual void HandleCurrentIndexChanged(ImageListEventPtr event) ;
		virtual void HandleItemAdded(ImageListEventPtr event);
		virtual void HandleItemRemoved(ImageListEventPtr event);
		virtual void HandleItemChanged(ImageListEventPtr event);
		virtual void HandleLoadProgress(double fraction, int current, int total);
	private:
		QuiverImpl *parent;
	};

	class PreferencesEventHandler : public IPreferencesEventHandler
	{
	public:
		PreferencesEventHandler(QuiverImpl* parent) {this->parent = parent;};
		virtual void HandlePreferenceChanged(PreferencesEventPtr event);
	private:
		QuiverImpl* parent;
	};

	class BookmarksEventHandler : public IBookmarksEventHandler
	{
	public:
		BookmarksEventHandler(QuiverImpl* parent) {this->parent = parent;};
		virtual void HandleBookmarkChanged(BookmarksEventPtr event);
	private:
		QuiverImpl* parent;
	};
	
	class ExternalToolsEventHandler : public IExternalToolsEventHandler
	{
	public:
		ExternalToolsEventHandler(QuiverImpl* parent) {this->parent = parent;};
		virtual void HandleExternalToolChanged(ExternalToolsEventPtr event);
	private:
		QuiverImpl* parent;
	};

	IBrowserEventHandlerPtr m_BrowserEventHandler;
	IViewerEventHandlerPtr m_ViewerEventHandler;
	IPreferencesEventHandlerPtr m_PreferencesEventHandler;
	IImageListEventHandlerPtr m_ImageListEventHandler;
	IBookmarksEventHandlerPtr m_BookmarksEventHandler;
	IExternalToolsEventHandlerPtr m_ExternalToolsEventHandler;
	
	GMenu *m_pBookmarkMenu;
	GMenu *m_pExternalToolsMenu;
	/* Live "Recently Viewed" menu behind the header-bar recent button (see
	 * RebuildRecentMenu()). */
	GMenu *m_pRecentMenu;
	GtkWidget *m_pRecentPopover;
	GtkWidget *m_pToolbarRecentBtn;
	RecentItems m_RecentItems;
	/* Pending idle handler coalescing recent-menu rebuilds.  See
	 * RebuildRecentMenuDeferred(). */
	guint m_recentMenuIdleId;
	std::shared_ptr<bool> m_aliveToken;
};


QuiverImpl::QuiverImpl (Quiver *parent) :
          m_BrowserPtr(new Browser()),
          m_ViewerPtr(new Viewer()),
          m_StatusbarPtr(new Statusbar()),
          m_ImageListPtr(new ImageList(true)),
		  m_BrowserEventHandler(new BrowserEventHandler(this)),
		  m_ViewerEventHandler(new ViewerEventHandler(this)),
		  m_PreferencesEventHandler( new PreferencesEventHandler(this) ),
		  m_ImageListEventHandler ( new ImageListEventHandler(this) ),
		  m_BookmarksEventHandler ( new BookmarksEventHandler(this) ),
		  m_ExternalToolsEventHandler ( new ExternalToolsEventHandler(this) ),
		  m_aliveToken(std::make_shared<bool>(true))
{
	m_pQuiver = parent;
	m_pBuilder = NULL;
	m_bViewerMode = false;
	m_bMapMode = false;
	m_bMetadataReady = false;
	m_bMetadataFiltersDirty = false;
	m_bImageListLoadInProgress = false;
	m_bPendingImageListDefinitionChanged = false;
	m_bUpdatingFilterControls = false;
	m_MetadataDone = 0;
	m_MetadataTotal = 0;
	m_bRegionFilterActive = false;
	m_dFilterLatTop = 0.0;
	m_dFilterLatBottom = 0.0;
	m_dFilterLonLeft = 0.0;
	m_dFilterLonRight = 0.0;
	m_bViewerFilterNeedsUpdate = false;
	m_bCurrentIsVideo = false;
	m_bOpeningRecent = false;
	m_pHeaderBar = NULL;
	m_pMenuButton = NULL;
	m_pPrefButton = NULL;
	m_pMenubar = NULL;
	m_pMenuPopover = NULL;
	m_pMenuZoomRow = NULL;
	m_pRecentDeletionsMenu = NULL;
	m_pUndoToast = NULL;
	m_pUndoPopupAnchorBrowser = NULL;
	m_pUndoPopupAnchorViewer = NULL;
	m_pUndoIcon = NULL;
	m_pUndoLabel = NULL;
	m_pUndoButton = NULL;
	m_pUndoShowButton = NULL;
	m_iUndoToastTimer = 0;
	m_bUndoToastHover = false;
	m_bToastCentered = false;
	m_pMenuRotateRow = NULL;
	m_pMenubarBuilder = NULL;
	m_pAppMenuModel = NULL;
	m_pToolbar = NULL;
	m_pToolbarSharedBox = NULL;
	m_pToolbarFilterBox = NULL;
	m_pFilterButton = NULL;
	m_pFilterClearButton = NULL;
	m_pFilterPopover = NULL;
	m_pFilterTextEntry = NULL;
	m_pFilterDateCheck = NULL;
	m_pFilterDateStart = NULL;
	m_pFilterDateEnd = NULL;
	m_pFilterSizeCheck = NULL;
	m_pFilterSizeMin = NULL;
	m_pFilterSizeMax = NULL;
	m_pFilterMediaDropdown = NULL;
	m_pFilterGpsDropdown = NULL;
	m_pFilterIndexLabel = NULL;
	
	m_BookmarksPtr = Bookmarks::GetInstance();
	m_BookmarksPtr->AddEventHandler(m_BookmarksEventHandler);

	m_ExternalToolsPtr = ExternalTools::GetInstance();
	m_ExternalToolsPtr->AddEventHandler(m_ExternalToolsEventHandler);

	m_ImageListPtr->AddEventHandler(m_ImageListEventHandler);	

	m_pBookmarkMenu = NULL;
	m_pExternalToolsMenu = NULL;
	m_pRecentMenu = g_menu_new();
	m_pRecentPopover = NULL;
	m_recentMenuIdleId = 0;
	m_pToolbarRecentBtn = NULL;

	// add ignored extensions
	PreferencesPtr prefsPtr = Preferences::GetInstance();
	std::list<std::string> exts = prefsPtr->GetStringList(QUIVER_PREFS_APP, QUIVER_PREFS_APP_IGNORED_EXTENSIONS);
	for (std::list<std::string>::iterator itr = exts.begin();
			exts.end() != itr; ++itr)
	{
		m_ImageListPtr->AddIgnoredExtension(*itr);
	}
}
QuiverImpl::~QuiverImpl()
{
	if (m_aliveToken)
	{
		*m_aliveToken = false;
	}
	QuiverUtils::SetHUDToastCallback(NULL, NULL);
	if (0 != m_iTimeoutMouseMotionNotify)
	{
		g_source_remove(m_iTimeoutMouseMotionNotify);
		m_iTimeoutMouseMotionNotify = 0;
	}
	if (0 != m_uiScreenInhibitCookie)
	{
		gtk_application_uninhibit(GTK_APPLICATION(g_pApp), m_uiScreenInhibitCookie);
		m_uiScreenInhibitCookie = 0;
	}
	if (0 != m_iUndoToastTimer)
	{
		g_source_remove(m_iUndoToastTimer);
		m_iUndoToastTimer = 0;
	}
	QuiverFileOps::SetTrashUndoChangedCallback(NULL, NULL);
	QuiverFileOps::SetTrashRestoredChangedCallback(NULL, NULL);
	QuiverFileOps::UndoStackClear();

	/* Release the toast while its anchor overlays (browser / viewer) are still
	 * alive: it holds an owned reference (see its creation) that balances the
	 * g_object_ref_sink() there. */
	if (NULL != m_pUndoToast)
	{
		if (gtk_widget_get_parent(m_pUndoToast) != NULL)
		{
			gtk_widget_unparent(m_pUndoToast);
		}
		g_object_unref(m_pUndoToast);
		m_pUndoToast = NULL;
	}

	m_BookmarksPtr->RemoveEventHandler(m_BookmarksEventHandler);
	m_ImageListPtr->RemoveEventHandler(m_ImageListEventHandler);	
	if (m_ExternalToolsPtr)
	{
		m_ExternalToolsPtr->RemoveEventHandler(m_ExternalToolsEventHandler);
	}	

	/* Sub-object destructors must run while the widget tree is still alive
	 * (some of them, e.g. the browser thumb-sizer, unparent widgets before
	 * releasing their own reference, and the tree would double-free those).
	 * The manual unrefs of tree-owned widgets have been removed from those
	 * destructors, so tearing the sub-objects down first is now safe; the
	 * window destroy at the end frees whatever is still parented. */
	if (m_ImageListPtr)
	{
		m_ImageListPtr->StopAsyncLoad();
		m_ImageListPtr->StopAsyncSort();
	}
	m_ImageListPtr.reset();
	m_MapViewPtr.reset();
	m_BrowserPtr.reset();
	m_ViewerPtr.reset();
	m_StatusbarPtr.reset();

	gtk_window_destroy(GTK_WINDOW(m_pQuiverWindow));
}

void QuiverImpl::SetScreenAwake(bool bKeepAwake)
{
	if (bKeepAwake)
	{
		if (0 == m_uiScreenAwakeRefCount &&
			0 == m_uiScreenInhibitCookie &&
			NULL != g_pApp)
		{
			/* inhibit idle (screen blanker, lock) + suspend so a slideshow
			 * or an actively-played video keeps the display lit */
			GtkApplicationInhibitFlags inhibit_flags = static_cast<GtkApplicationInhibitFlags>(
				GTK_APPLICATION_INHIBIT_IDLE | GTK_APPLICATION_INHIBIT_SUSPEND);
			m_uiScreenInhibitCookie = gtk_application_inhibit(
				GTK_APPLICATION(g_pApp),
				GTK_WINDOW(m_pQuiverWindow),
				inhibit_flags,
				"Slideshow or video playback");
		}
		++m_uiScreenAwakeRefCount;
	}
	else
	{
		if (0 < m_uiScreenAwakeRefCount)
			--m_uiScreenAwakeRefCount;
		if (0 == m_uiScreenAwakeRefCount &&
			0 != m_uiScreenInhibitCookie)
		{
			gtk_application_uninhibit(GTK_APPLICATION(g_pApp), m_uiScreenInhibitCookie);
			m_uiScreenInhibitCookie = 0;
		}
	}
}

static void append_menu_item_with_icon(GMenu *menu, const char *label, const char *action, const char *icon_name = NULL)
{
	GMenuItem *item = g_menu_item_new(label, action);
	if (icon_name != NULL && icon_name[0] != '\0')
	{
		g_menu_item_set_attribute(item, "icon", "s", icon_name);
	}
	g_menu_append_item(menu, item);
	g_object_unref(item);
}

void QuiverImpl::LoadBookmarks()
{
	if (NULL == m_pBookmarkMenu)
	{
		return;
	}

	/* Rebuild the whole menu so it always has the static section followed by a
	 * dynamic section of bookmarks.  GTK draws a separator between the two
	 * non-empty adjacent sections, replacing the old blank separator item. */
	while (g_menu_model_get_n_items(G_MENU_MODEL(m_pBookmarkMenu)) > 0)
	{
		g_menu_remove(m_pBookmarkMenu, 0);
	}

	GMenu *staticSection = g_menu_new();
	append_menu_item_with_icon(staticSection, "_Add Bookmark", "quiver.BookmarksAdd", "bookmark-new-symbolic");
	append_menu_item_with_icon(staticSection, "_Edit Bookmarks...", "quiver.BookmarksEdit", "user-bookmarks-symbolic");
	g_menu_append_section(m_pBookmarkMenu, NULL, G_MENU_MODEL(staticSection));
	g_object_unref(staticSection);

	vector<Bookmark> bookmarks = m_BookmarksPtr->GetBookmarks();
	if (!bookmarks.empty())
	{
		GMenu *dynSection = g_menu_new();
		for (unsigned int i = 0; i < bookmarks.size(); ++i)
		{
			stringstream ss;
			ss << "Bookmark_" << bookmarks[i].GetID();
			string name = ss.str();

			QuiverUtils::RemoveAction(name.c_str());
			QuiverUtils::AddSimpleAction(name.c_str(), "", quiver_new_action_handler_cb, this);

			string full_name = "quiver." + name;
			GMenuItem *item = g_menu_item_new(bookmarks[i].GetName().c_str(), full_name.c_str());
			g_menu_append_item(dynSection, item);
			g_object_unref(item);
		}
		g_menu_append_section(m_pBookmarkMenu, NULL, G_MENU_MODEL(dynSection));
		g_object_unref(dynSection);
	}
}

void QuiverImpl::LoadExternalTools()
{
	if (NULL == m_pExternalToolsMenu)
	{
		return;
	}

	/* Rebuild the whole menu so it always has the static section followed by a
	 * dynamic section of external tools.  GTK draws a separator between the two
	 * non-empty adjacent sections, replacing the old blank separator item. */
	while (g_menu_model_get_n_items(G_MENU_MODEL(m_pExternalToolsMenu)) > 0)
	{
		g_menu_remove(m_pExternalToolsMenu, 0);
	}

	GMenu *staticSection = g_menu_new();
	append_menu_item_with_icon(staticSection, "Task Manager...", "quiver.TaskManager", "system-run-symbolic");
	append_menu_item_with_icon(staticSection, "Adjust Date...", "quiver.AdjustDate", "x-office-calendar-symbolic");
	append_menu_item_with_icon(staticSection, "Rename...", "quiver.Rename", "document-edit-symbolic");
	append_menu_item_with_icon(staticSection, "Organize...", "quiver.Organize", "folder-saved-search-symbolic");
	append_menu_item_with_icon(staticSection, "External Tools...", "quiver.ExternalTools", "applications-system-symbolic");
	g_menu_append_section(m_pExternalToolsMenu, NULL, G_MENU_MODEL(staticSection));
	g_object_unref(staticSection);

	vector<ExternalTool> externaltools = m_ExternalToolsPtr->GetExternalTools();
	ShortcutManager::GetInstance().UpdateExternalToolActions(externaltools);
	if (!externaltools.empty())
	{
		GMenu *dynSection = g_menu_new();
		for (unsigned int i = 0; i < externaltools.size(); ++i)
		{
			stringstream ss;
			ss << "ExternalTool_" << externaltools[i].GetID();
			string name = ss.str();

			QuiverUtils::RemoveAction(name.c_str());
			QuiverUtils::AddSimpleAction(name.c_str(), externaltools[i].GetShortcut().c_str(), quiver_new_action_handler_cb, this);

			string full_name = "quiver." + name;
			GMenuItem *item = g_menu_item_new(externaltools[i].GetName().c_str(), full_name.c_str());
			g_menu_append_item(dynSection, item);
			g_object_unref(item);
		}
		g_menu_append_section(m_pExternalToolsMenu, NULL, G_MENU_MODEL(dynSection));
		g_object_unref(dynSection);
	}
	UpdateExternalToolsSensitivity();
}

IImageListViewPtr QuiverImpl::GetActiveImageListView() const
{
	if (m_bViewerMode && m_ViewerPtr)
	{
		IImageListViewPtr vList = m_ViewerPtr->GetImageList();
		if (vList)
		{
			return vList;
		}
	}
	if (m_BrowserListFilter)
		return m_BrowserListFilter;
	return m_ImageListPtr;
}

void QuiverImpl::UpdateExternalToolsSensitivity(
	const list<unsigned int>* pBrowserSelection)
{
	if (!m_ExternalToolsPtr) return;

	bool bInViewer = m_bViewerMode;
	vector<ExternalTool> externaltools = m_ExternalToolsPtr->GetExternalTools();

	/* Fetch the browser selection once rather than once per tool.  Mode
	 * switches already have it, so they pass it in instead of querying the
	 * icon view (and its master-index map) a second time. */
	list<unsigned int> selection;
	if (!bInViewer)
	{
		if (pBrowserSelection)
			selection = *pBrowserSelection;
		else if (m_BrowserPtr && m_ImageListPtr)
			selection = m_BrowserPtr->GetSelection();
	}

	for (const auto &tool : externaltools)
	{
		stringstream ss;
		ss << "ExternalTool_" << tool.GetID();
		string act_name = ss.str();

		GAction *action = QuiverUtils::GetAction(act_name.c_str());
		if (action && G_IS_SIMPLE_ACTION(action))
		{
			bool enabled = false;
			if (bInViewer)
			{
				IImageListViewPtr activeList = GetActiveImageListView();
				if (activeList && 0 != activeList->GetSize())
				{
					QuiverFile f = activeList->GetCurrent();
					enabled = tool.MatchesFile(f.GetFilePath(), f.IsVideo());
				}
			}
			else
			{
				if (m_ImageListPtr)
				{
					size_t match_count = 0;
					for (auto idx : selection)
					{
						if (idx < m_ImageListPtr->GetSize())
						{
							QuiverFile f = (*m_ImageListPtr)[idx];
							if (tool.MatchesFile(f.GetFilePath(), f.IsVideo()))
							{
								match_count++;
							}
						}
					}
					if (match_count == 1)
					{
						enabled = true;
					}
					else if (match_count > 1)
					{
						enabled = tool.GetAllowMultiple();
					}
				}
			}
			g_simple_action_set_enabled(G_SIMPLE_ACTION(action), enabled ? TRUE : FALSE);
		}
	}
}

/* Undo delete: restores the most recent trashed batch (Ctrl+Z); the menu
 * variant carries a uint32 target selecting which batch to restore. */
#define ACTION_QUIVER_UNDO_DELETE                            "UndoDelete"
#define ACTION_QUIVER_UNDO_DELETE_N                          "UndoDeleteN"

//---------------------------------------------------------------------------
// undo-delete: toast + "Recent Deletions" hamburger submenu
//---------------------------------------------------------------------------

void QuiverImpl::RebuildRecentDeletionsMenu()
{
	if (NULL == m_pRecentDeletionsMenu)
		return;

	while (g_menu_model_get_n_items(G_MENU_MODEL(m_pRecentDeletionsMenu)) > 0)
	{
		g_menu_remove(m_pRecentDeletionsMenu, 0);
	}

	if (!QuiverFileOps::UndoStackHasItems())
	{
		/* Inert placeholder (no action) so the submenu is non-empty. */
		GMenu *emptySection = g_menu_new();
		g_menu_append(emptySection, "Nothing to undo", NULL);
		g_menu_append_section(m_pRecentDeletionsMenu, NULL, G_MENU_MODEL(emptySection));
		g_object_unref(emptySection);
		return;
	}

	QuiverFileOps::UndoType topType = QuiverFileOps::UndoStackTopType();
	const char* undoLabel = "_Undo";
	if (topType == QuiverFileOps::UNDO_TYPE_DELETE) undoLabel = "_Undo Delete";
	else if (topType == QuiverFileOps::UNDO_TYPE_MOVE) undoLabel = "_Undo Move";
	else if (topType == QuiverFileOps::UNDO_TYPE_COPY) undoLabel = "_Undo Copy";
	else if (topType == QuiverFileOps::UNDO_TYPE_ROTATE) undoLabel = "_Undo Rotate";
	else if (topType == QuiverFileOps::UNDO_TYPE_NEW_FOLDER) undoLabel = "_Undo New Folder";

	GMenu *staticSection = g_menu_new();
	append_menu_item_with_icon(staticSection, undoLabel, "quiver." ACTION_QUIVER_UNDO_DELETE, "edit-undo-symbolic");
	g_menu_append_section(m_pRecentDeletionsMenu, NULL, G_MENU_MODEL(staticSection));
	g_object_unref(staticSection);

	/* One section per batch, newest first; every entry restores its batch. */
	const size_t batches = QuiverFileOps::UndoStackSize();
	const size_t maxShownNames = 3;
	for (size_t pos = 0; pos < batches; ++pos)
	{
		const QuiverFileOps::UndoEntry* entry = QuiverFileOps::UndoStackEntryAt(pos);
		if (NULL == entry)
			continue;

		GMenu *dynSection = g_menu_new();
		if (entry->type == QuiverFileOps::UNDO_TYPE_DELETE)
		{
			const std::list<QuiverFile>& files = entry->trashed_files;
			size_t n = 0;
			for (std::list<QuiverFile>::const_iterator itr = files.begin();
				files.end() != itr && n < maxShownNames; ++itr, ++n)
			{
				std::string label = "Delete: " + itr->GetFileName();
				GMenuItem* item = g_menu_item_new(label.c_str(),
					"quiver." ACTION_QUIVER_UNDO_DELETE_N);
				g_menu_item_set_action_and_target_value(item,
					"quiver." ACTION_QUIVER_UNDO_DELETE_N,
					g_variant_new_uint32(pos));
				g_menu_append_item(dynSection, item);
				g_object_unref(item);
			}
			if (files.size() > maxShownNames)
			{
				char szMore[64] = "";
				g_snprintf(szMore, sizeof(szMore), "… and %zu more file(s)",
					files.size() - maxShownNames);
				GMenuItem* more = g_menu_item_new(szMore, "quiver." ACTION_QUIVER_UNDO_DELETE_N);
				g_menu_item_set_action_and_target_value(more,
					"quiver." ACTION_QUIVER_UNDO_DELETE_N,
					g_variant_new_uint32(pos));
				g_menu_append_item(dynSection, more);
				g_object_unref(more);
			}
		}
		else if (entry->type == QuiverFileOps::UNDO_TYPE_MOVE)
		{
			size_t n = 0;
			for (size_t i = 0; i < entry->file_pairs.size() && n < maxShownNames; ++i, ++n)
			{
				gchar *name = g_path_get_basename(entry->file_pairs[i].dst_uri.c_str());
				std::string label = "Move: ";
				label += name ? name : "file";
				g_free(name);
				GMenuItem* item = g_menu_item_new(label.c_str(),
					"quiver." ACTION_QUIVER_UNDO_DELETE_N);
				g_menu_item_set_action_and_target_value(item,
					"quiver." ACTION_QUIVER_UNDO_DELETE_N,
					g_variant_new_uint32(pos));
				g_menu_append_item(dynSection, item);
				g_object_unref(item);
			}
			if (entry->file_pairs.size() > maxShownNames)
			{
				char szMore[64] = "";
				g_snprintf(szMore, sizeof(szMore), "… and %zu more file(s)",
					entry->file_pairs.size() - maxShownNames);
				GMenuItem* more = g_menu_item_new(szMore, "quiver." ACTION_QUIVER_UNDO_DELETE_N);
				g_menu_item_set_action_and_target_value(more,
					"quiver." ACTION_QUIVER_UNDO_DELETE_N,
					g_variant_new_uint32(pos));
				g_menu_append_item(dynSection, more);
				g_object_unref(more);
			}
		}
		else if (entry->type == QuiverFileOps::UNDO_TYPE_COPY)
		{
			size_t n = 0;
			for (size_t i = 0; i < entry->copied_dsts.size() && n < maxShownNames; ++i, ++n)
			{
				gchar *name = g_path_get_basename(entry->copied_dsts[i].c_str());
				std::string label = "Copy: ";
				label += name ? name : "file";
				g_free(name);
				GMenuItem* item = g_menu_item_new(label.c_str(),
					"quiver." ACTION_QUIVER_UNDO_DELETE_N);
				g_menu_item_set_action_and_target_value(item,
					"quiver." ACTION_QUIVER_UNDO_DELETE_N,
					g_variant_new_uint32(pos));
				g_menu_append_item(dynSection, item);
				g_object_unref(item);
			}
			if (entry->copied_dsts.size() > maxShownNames)
			{
				char szMore[64] = "";
				g_snprintf(szMore, sizeof(szMore), "… and %zu more file(s)",
					entry->copied_dsts.size() - maxShownNames);
				GMenuItem* more = g_menu_item_new(szMore, "quiver." ACTION_QUIVER_UNDO_DELETE_N);
				g_menu_item_set_action_and_target_value(more,
					"quiver." ACTION_QUIVER_UNDO_DELETE_N,
					g_variant_new_uint32(pos));
				g_menu_append_item(dynSection, more);
				g_object_unref(more);
			}
		}
		else if (entry->type == QuiverFileOps::UNDO_TYPE_ROTATE)
		{
			gchar *name = g_path_get_basename(entry->rotate_uri.c_str());
			std::string label = "Rotate: ";
			label += name ? name : "image";
			g_free(name);
			GMenuItem* item = g_menu_item_new(label.c_str(),
				"quiver." ACTION_QUIVER_UNDO_DELETE_N);
			g_menu_item_set_action_and_target_value(item,
				"quiver." ACTION_QUIVER_UNDO_DELETE_N,
				g_variant_new_uint32(pos));
			g_menu_append_item(dynSection, item);
			g_object_unref(item);
		}
		else if (entry->type == QuiverFileOps::UNDO_TYPE_NEW_FOLDER)
		{
			gchar *name = g_path_get_basename(entry->new_folder_uri.c_str());
			std::string label = "New Folder: ";
			label += name ? name : "folder";
			g_free(name);
			GMenuItem* item = g_menu_item_new(label.c_str(),
				"quiver." ACTION_QUIVER_UNDO_DELETE_N);
			g_menu_item_set_action_and_target_value(item,
				"quiver." ACTION_QUIVER_UNDO_DELETE_N,
				g_variant_new_uint32(pos));
			g_menu_append_item(dynSection, item);
			g_object_unref(item);
		}

		g_menu_append_section(m_pRecentDeletionsMenu, NULL, G_MENU_MODEL(dynSection));
		g_object_unref(dynSection);
	}
}

gboolean QuiverImpl::TrashToastTimeout(gpointer user_data)
{
	QuiverImpl* pQuiverImpl = (QuiverImpl*)user_data;
	pQuiverImpl->m_iUndoToastTimer = 0;
	pQuiverImpl->HideTrashToast();
	return FALSE;
}

void QuiverImpl::ShowTrashToast(QuiverFileOps::TrashUndoChangedReason reason, unsigned int count,
	const char *restored_uri)
{
	if (NULL == m_pUndoToast)
		return;

	/* A zero count means the batch was dropped without an actual restore;
	 * nothing to announce, just keep the menu/undo state consistent. */
	if (0 == count)
	{
		if (0 != m_iUndoToastTimer)
		{
			g_source_remove(m_iUndoToastTimer);
			m_iUndoToastTimer = 0;
		}
		m_bUndoToastHover = false;
		gtk_widget_set_visible(m_pUndoToast, FALSE);
		return;
	}

	m_bToastCentered = false;
	if (NULL != m_pUndoIcon)
	{
		gtk_widget_set_visible(m_pUndoIcon, FALSE);
	}

	/* Float over whichever view the user is looking at. */
	ParentUndoToast();

	m_strRestoredURI.clear();
	gchar szText[384] = "";
	if (QuiverFileOps::TRASH_UNDO_DELETED == reason)
	{
		g_snprintf(szText, sizeof(szText),
			ngettext("Moved one item to trash", "Moved %u items to trash", count), count);
	}
	else if (QuiverFileOps::UNDO_RECORDED_MOVE == reason)
	{
		g_snprintf(szText, sizeof(szText),
			ngettext("Moved one file", "Moved %u files", count), count);
	}
	else if (QuiverFileOps::UNDO_RECORDED_COPY == reason)
	{
		g_snprintf(szText, sizeof(szText),
			ngettext("Copied one file", "Copied %u files", count), count);
	}
	else if (QuiverFileOps::UNDO_RECORDED_ROTATE == reason)
	{
		g_snprintf(szText, sizeof(szText), "%s", _("Rotated image"));
	}
	else if (QuiverFileOps::UNDO_RECORDED_NEW_FOLDER == reason)
	{
		g_snprintf(szText, sizeof(szText), "%s", _("Created new folder"));
	}
	else if (NULL != restored_uri && 0 != restored_uri[0])
	{
		/* "Restored to <folder>" with a shortcut that jumps there. */
		m_strRestoredURI = restored_uri;

		char *dest_path = g_filename_from_uri(restored_uri, NULL, NULL);
		char *dir_label = NULL;
		if (NULL != dest_path)
		{
			char *dir = g_path_get_dirname(dest_path);
			dir_label = dir ? g_filename_to_utf8(dir, -1, NULL, NULL, NULL) : NULL;
			g_free(dir);
			g_free(dest_path);
		}
		g_snprintf(szText, sizeof(szText), _("Restored to %s"),
			dir_label ? dir_label : restored_uri);
		g_free(dir_label);
	}
	else
	{
		g_snprintf(szText, sizeof(szText), "%s", _("Restored"));
	}
	gtk_label_set_text(GTK_LABEL(m_pUndoLabel), szText);

	/* The undo button belongs to newly recorded actions */
	bool is_recorded = (QuiverFileOps::TRASH_UNDO_DELETED == reason ||
		QuiverFileOps::UNDO_RECORDED_MOVE == reason ||
		QuiverFileOps::UNDO_RECORDED_COPY == reason ||
		QuiverFileOps::UNDO_RECORDED_ROTATE == reason ||
		QuiverFileOps::UNDO_RECORDED_NEW_FOLDER == reason);
	gtk_widget_set_visible(m_pUndoButton, is_recorded);
	gtk_widget_set_visible(m_pUndoShowButton,
		(!is_recorded && !m_strRestoredURI.empty()));

	if (0 != m_iUndoToastTimer)
	{
		g_source_remove(m_iUndoToastTimer);
		m_iUndoToastTimer = 0;
	}
	gtk_widget_set_visible(m_pUndoToast, TRUE);
	/* The pointer may already be resting on the toast when it (re)appears;
	 * keep it paused in that case. */
	if (m_bUndoToastHover)
		return;
	m_iUndoToastTimer = g_timeout_add(6000, TrashToastTimeout, this);
}

void QuiverImpl::ShowHUDToast(const char* message, const char* icon_name, int timeout_ms)
{
	if (NULL == m_pUndoToast || NULL == message)
		return;

	m_bToastCentered = true;
	ParentUndoToast();

	m_strRestoredURI.clear();
	gtk_label_set_text(GTK_LABEL(m_pUndoLabel), message);

	if (NULL != m_pUndoIcon)
	{
		if (NULL != icon_name && icon_name[0] != '\0')
		{
			gtk_image_set_from_icon_name(GTK_IMAGE(m_pUndoIcon), icon_name);
			gtk_widget_set_visible(m_pUndoIcon, TRUE);
		}
		else
		{
			gtk_widget_set_visible(m_pUndoIcon, FALSE);
		}
	}

	gtk_widget_set_visible(m_pUndoButton, FALSE);
	gtk_widget_set_visible(m_pUndoShowButton, FALSE);

	if (0 != m_iUndoToastTimer)
	{
		g_source_remove(m_iUndoToastTimer);
		m_iUndoToastTimer = 0;
	}
	gtk_widget_set_visible(m_pUndoToast, TRUE);
	if (m_bUndoToastHover)
		return;
	m_iUndoToastTimer = g_timeout_add(timeout_ms > 0 ? timeout_ms : 4000, TrashToastTimeout, this);
}

void QuiverImpl::TakeMeToRestored()
{
	if (m_strRestoredURI.empty())
		return;

	std::string target = m_strRestoredURI;
	HideTrashToast();

	/* Land on the restored file in the browser: the single-file form of
	 * UpdateImageListAsync loads the parent folder and selects the file. */
	if (NULL != m_pQuiver)
	{
		m_pQuiver->ShowBrowser();
	}
	std::list<std::string> files;
	files.push_back(target);
	if (m_ImageListPtr)
	{
		m_ImageListPtr->UpdateImageListAsync(&files, false, false);
	}
}

void QuiverImpl::HideTrashToast()
{
	m_bUndoToastHover = false;
	if (0 != m_iUndoToastTimer)
	{
		g_source_remove(m_iUndoToastTimer);
		m_iUndoToastTimer = 0;
	}
	if (NULL != m_pUndoToast)
	{
		gtk_widget_set_visible(m_pUndoToast, FALSE);
	}
}

void QuiverImpl::ParentUndoToast()
{
	if (NULL == m_pUndoToast)
		return;

	GtkWidget *anchored = m_bViewerMode ? m_pUndoPopupAnchorViewer
		: m_pUndoPopupAnchorBrowser;
	if (NULL == anchored)
		return;

	if (gtk_widget_get_parent(m_pUndoToast) != anchored)
	{
		if (gtk_widget_get_parent(m_pUndoToast) != NULL)
		{
			gtk_widget_unparent(m_pUndoToast);
		}
		gtk_overlay_add_overlay(GTK_OVERLAY(anchored), m_pUndoToast);
	}
	/* Center for HUD toasts, top-right for undo/trash toasts */
	gtk_widget_set_halign(m_pUndoToast, m_bToastCentered ? GTK_ALIGN_CENTER : GTK_ALIGN_END);
	gtk_widget_set_valign(m_pUndoToast, GTK_ALIGN_START);
}

void QuiverImpl::OnUndoDelete()
{
	if (QuiverFileOps::UndoStackHasItems())
	{
		QuiverFileOps::UndoStackPop(); // restore toast via the stack callback
	}
}

void QuiverImpl::OnUndoDeleteAt(unsigned int pos)
{
	QuiverFileOps::UndoStackRestoreAt(pos);
}

static void quiver_trash_undo_changed_cb(
	QuiverFileOps::TrashUndoChangedReason reason,
	unsigned int count,
	gpointer user_data)
{
	QuiverImpl *pQuiverImpl = (QuiverImpl*)user_data;

	/* Items that were just trashed are no longer viewable: prune them from
	 * the recently-viewed list (the top undo batch is the fresh delete). */
	if (QuiverFileOps::TRASH_UNDO_DELETED == reason && 0 != count)
	{
		if (QuiverFileOps::UndoStackHasItems())
		{
			const QuiverFileOps::UndoEntry* entry = QuiverFileOps::UndoStackEntryAt(0);
			if (NULL != entry)
			{
				std::list<std::string> deletedURIs;
				for (std::list<QuiverFile>::const_iterator itr = entry->trashed_files.begin();
						entry->trashed_files.end() != itr; ++itr)
				{
					if (itr->GetURI())
					{
						deletedURIs.push_back(itr->GetURI());
					}
				}
				if (0 < deletedURIs.size() && 0 < pQuiverImpl->m_RecentItems.RemoveAllByURIs(deletedURIs))
				{
					pQuiverImpl->RebuildRecentMenuDeferred();
				}
			}
		}
	}

	pQuiverImpl->RebuildRecentDeletionsMenu();
	pQuiverImpl->ShowTrashToast(reason, count);
}

static void quiver_trash_restored_changed_cb(const char *restored_uri, gpointer user_data)
{
	QuiverImpl *pQuiverImpl = (QuiverImpl*)user_data;
	pQuiverImpl->RebuildRecentDeletionsMenu();
	pQuiverImpl->ShowTrashToast(QuiverFileOps::TRASH_UNDO_RESTORED, 1, restored_uri);
}

static void quiver_new_folder_undo_cb(const char *folder_uri, gpointer user_data)
{
	QuiverImpl *pQuiverImpl = (QuiverImpl*)user_data;
	if (pQuiverImpl && folder_uri)
	{
		if (pQuiverImpl->m_BrowserPtr)
		{
			FolderTreePtr tree = pQuiverImpl->m_BrowserPtr->GetFolderTree();
			if (tree)
				tree->RemoveFolder(folder_uri);
		}
		if (pQuiverImpl->m_ImageListPtr)
		{
			/* If the browser is currently viewing the folder that was just undone/removed,
			 * navigate up to its parent folder. */
			std::list<std::string> dirs = pQuiverImpl->m_ImageListPtr->GetFolderList();
			if (!dirs.empty())
			{
				std::string norm_target = QuiverUtils::NormalizeURI(folder_uri);
				std::string norm_current = QuiverUtils::NormalizeURI(dirs.front().c_str());
				if (norm_target == norm_current)
				{
					GFile *cur = QuiverUtils::FileFromURIOrPath(dirs.front().c_str());
					if (cur)
					{
						GFile *parent = g_file_get_parent(cur);
						if (parent)
						{
							char *parent_uri = g_file_get_uri(parent);
							if (parent_uri)
							{
								std::list<std::string> list;
								list.push_back(parent_uri);
								pQuiverImpl->m_ImageListPtr->SetImageList(&list);
								g_free(parent_uri);
							}
							g_object_unref(parent);
						}
						g_object_unref(cur);
					}
				}
			}
		}
	}
}

void QuiverImpl::Save()
{
	if ((m_CurrentQuiverFile.Modified() || m_CurrentQuiverFile.IsSaving()) && m_CurrentQuiverFile.IsWriteable())
	{
		if (m_CurrentQuiverFile.IsSaving())
		{
			return;
		}

		QuiverFile fileToSave = m_CurrentQuiverFile;
		IImageListViewPtr activeList = GetActiveImageListView();
		std::weak_ptr<bool> aliveToken = m_aliveToken;

		SaveImageTaskPtr saveImageTaskPtr(new SaveImageTask(fileToSave, [this, fileToSave, activeList, aliveToken](QuiverFile /* file */, bool success) {
			auto alive = aliveToken.lock();
			if (!alive || !*alive)
			{
				return;
			}

			if (success)
			{
				if (activeList)
				{
					for (unsigned int i = 0; i < activeList->GetSize(); ++i)
					{
						if (activeList->Get(i) == fileToSave)
						{
							activeList->EmitItemChangedEvent(i);
							break;
						}
					}
				}
			}
			else
			{
				ShowHUDToast("Failed to save changes", "dialog-warning-symbolic");
			}
		}));
		TaskManager::GetInstance()->AddTask(saveImageTaskPtr);
	}
}

bool QuiverImpl::MaybeSaveModified(bool bAllowCancel)
{
	if (m_CurrentQuiverFile.IsSaving())
	{
		return true;
	}

	/* Only offer to save a modified file we can write back to. */
	if (!m_CurrentQuiverFile.Modified() || !m_CurrentQuiverFile.IsWriteable())
	{
		return true;
	}

	PreferencesPtr prefsPtr = Preferences::GetInstance();
	const std::string mode = prefsPtr->GetString(QUIVER_PREFS_APP, QUIVER_PREFS_SAVE_ON_NAVIGATE, "ask");
	const bool bSaveSupported = ImageSaveManager::GetInstance()->IsFormatSupported(
		m_CurrentQuiverFile.GetMimeType());
	if (mode == "always" && bSaveSupported)
	{
		Save();
		return true;
	}

	/* Build a custom prompt window with a "don't ask again" check box,
	 * because GtkAlertDialog in this GTK version lacks extra_child. */

	struct PromptData {
		gint response; /* -1 = waiting, 0 = save, 1 = discard, 2 = cancel, 3 = save as */
		gboolean neverAsk;
		gboolean bAllowCancel;
		gboolean bSaveSupported;
		GMainLoop *loop;
		QuiverImpl *impl;
	};

	PromptData data = { -1, FALSE, bAllowCancel ? TRUE : FALSE,
		bSaveSupported ? TRUE : FALSE, g_main_loop_new(NULL, FALSE), this };

	/* Make sure the mouse cursor is visible and not idle-hidden, even in fullscreen. */
	if (m_ViewerPtr)
	{
		m_ViewerPtr->ResetIdleCursor();
	}
	if (m_pQuiverWindow)
	{
		gtk_widget_set_cursor(m_pQuiverWindow, NULL);
	}

	GtkWidget *dlg = gtk_window_new();
	gtk_window_set_title(GTK_WINDOW(dlg), _("Save changes?"));
	gtk_window_set_transient_for(GTK_WINDOW(dlg), GTK_WINDOW(m_pQuiverWindow));
	gtk_window_set_modal(GTK_WINDOW(dlg), TRUE);
	gtk_window_set_resizable(GTK_WINDOW(dlg), FALSE);
	gtk_widget_set_cursor_from_name(dlg, "default");

	GtkWidget *vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
	gtk_widget_set_margin_start(vbox, 18);
	gtk_widget_set_margin_end(vbox, 18);
	gtk_widget_set_margin_top(vbox, 18);
	gtk_widget_set_margin_bottom(vbox, 18);
	gtk_window_set_child(GTK_WINDOW(dlg), vbox);

	GtkWidget *label = gtk_label_new(bSaveSupported ?
		_("This image has unsaved changes.\nDo you want to save your changes?") :
		_("This image format cannot be saved in place.\nSave a JPEG copy instead?"));
	gtk_label_set_wrap(GTK_LABEL(label), TRUE);
	gtk_box_append(GTK_BOX(vbox), label);

	if (bSaveSupported)
	{
		GtkWidget *check = gtk_check_button_new_with_label(
			_("Always save automatically - don't ask again"));
		g_signal_connect(check, "toggled",
			G_CALLBACK(+[](GtkCheckButton *btn, gpointer ud) {
				auto *d = static_cast<PromptData*>(ud);
				d->neverAsk = gtk_check_button_get_active(btn) ? TRUE : FALSE;
			}), &data);
		gtk_box_append(GTK_BOX(vbox), check);
	}

	GtkWidget *hbox = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	gtk_widget_set_halign(hbox, GTK_ALIGN_END);
	gtk_box_append(GTK_BOX(vbox), hbox);

	/* Pack Cancel on the left, Discard, Save on the right. */
	if (bAllowCancel)
	{
		GtkWidget *btnCancel = gtk_button_new_with_label(_("Cancel"));
		g_signal_connect(btnCancel, "clicked",
			G_CALLBACK(+[](GtkButton *, gpointer ud) {
				auto *d = static_cast<PromptData*>(ud);
				d->response = 2;
				g_main_loop_quit(d->loop);
			}), &data);
		gtk_box_append(GTK_BOX(hbox), btnCancel);
	}

	GtkWidget *btnDiscard = gtk_button_new_with_label(_("Discard Changes"));
	g_signal_connect(btnDiscard, "clicked",
		G_CALLBACK(+[](GtkButton *, gpointer ud) {
			auto *d = static_cast<PromptData*>(ud);
			d->response = 1;
			g_main_loop_quit(d->loop);
		}), &data);
	gtk_box_append(GTK_BOX(hbox), btnDiscard);

	GtkWidget *btnSave = gtk_button_new_with_label(bSaveSupported ? _("Save") : _("Save As JPEG..."));
	gtk_widget_add_css_class(btnSave, "suggested-action");
		g_signal_connect(btnSave, "clicked",
		G_CALLBACK(+[](GtkButton *, gpointer ud) {
			auto *d = static_cast<PromptData*>(ud);
			if (d->bSaveSupported)
			{
				d->response = 0;
				g_main_loop_quit(d->loop);
				return;
			}
			if (d->impl->SaveAs())
			{
				d->response = 3;
				g_main_loop_quit(d->loop);
			}
		}), &data);
	gtk_box_append(GTK_BOX(hbox), btnSave);

	gtk_window_set_default_widget(GTK_WINDOW(dlg), btnSave);
	QuiverUtils::GrabFocusForWidget(btnSave);

	/* Escape cancels (or discards if cancel is not allowed). */
	GtkEventController *key_ctrl = gtk_event_controller_key_new();
	gtk_event_controller_set_propagation_phase(key_ctrl, GTK_PHASE_CAPTURE);
	gtk_widget_add_controller(dlg, key_ctrl);
	g_signal_connect(key_ctrl, "key-pressed",
		G_CALLBACK(+[](GtkEventController*, guint keyval, guint, GdkModifierType, gpointer user_data) -> gboolean {
			if (keyval == GDK_KEY_Escape)
			{
				auto *d = static_cast<PromptData*>(user_data);
				d->response = d->bAllowCancel ? 2 : 1;
				g_main_loop_quit(d->loop);
				return TRUE;
			}
			return FALSE;
		}), &data);

	/* Treat the close button as Cancel / Discard. */
	g_signal_connect(dlg, "close-request",
		G_CALLBACK(+[](GtkWidget *, gpointer ud) -> gboolean {
			auto *d = static_cast<PromptData*>(ud);
			d->response = 1;
			g_main_loop_quit(d->loop);
			return TRUE;
		}), &data);

	gtk_window_present(GTK_WINDOW(dlg));
	g_main_loop_run(data.loop);
	g_main_loop_unref(data.loop);

	/* Read checkbox before destroying the window. */
	const gboolean bNeverAsk = data.neverAsk;
	const gint response = data.response;

	gtk_window_destroy(GTK_WINDOW(dlg));

	if (m_ViewerPtr)
	{
		m_ViewerPtr->RefreshAutoHideTimer();
	}

	if (bNeverAsk)
	{
		prefsPtr->SetString(QUIVER_PREFS_APP, QUIVER_PREFS_SAVE_ON_NAVIGATE, "always");
	}

	if (response == 0)
	{
		Save();
	}
	else if (response == 3)
	{
		return true;
	}
	else if (response == 1)
	{
		/* Discard: revert modifications by reloading original file info from disk. */
		if (m_CurrentQuiverFile.GetURI())
		{
			QuiverFileOps::UndoStackDropRotate(m_CurrentQuiverFile.GetURI());
		}
		m_CurrentQuiverFile.Reload();
	}
	else
	{
		/* Cancel: abort the operation that led here. */
		return false;
	}

	return true;
}

bool QuiverImpl::SaveAs()
{
	const gchar* currentUriPtr = m_CurrentQuiverFile.GetURI();
	if (NULL == currentUriPtr)
	{
		return false;
	}
	const std::string currentUri = currentUriPtr;

	GtkFileDialog* dialog = gtk_file_dialog_new();
	gtk_file_dialog_set_title(dialog, "Save As JPEG");
	GFile* currentFile = g_file_new_for_uri(currentUri.c_str());
	GFile* parentFolder = g_file_get_parent(currentFile);
	if (NULL != parentFolder)
	{
		gtk_file_dialog_set_initial_folder(dialog, parentFolder);
		g_object_unref(parentFolder);
	}
	g_object_unref(currentFile);
	std::string initialName = m_CurrentQuiverFile.GetFileName();
	const size_t dot = initialName.rfind('.');
	if (std::string::npos != dot && 0 != dot)
	{
		initialName.erase(dot);
	}
	initialName += ".jpg";
	gtk_file_dialog_set_initial_name(dialog, initialName.c_str());

	GMainLoop *loop = g_main_loop_new(NULL, FALSE);
	GFile *result_file = NULL;
	g_object_ref(dialog);
	g_object_set_data(G_OBJECT(dialog), "loop", loop);
	g_object_set_data(G_OBJECT(dialog), "result", &result_file);

	gtk_file_dialog_save(dialog, GTK_WINDOW(m_pQuiverWindow), NULL,
		GAsyncReadyCallback(+[](GObject *source, GAsyncResult *res, gpointer data) {
			GFile **out = (GFile**)data;
			*out = gtk_file_dialog_save_finish(GTK_FILE_DIALOG(source), res, NULL);
			GMainLoop *l = (GMainLoop*)g_object_get_data(source, "loop");
			g_main_loop_quit(l);
		}), &result_file);

	g_main_loop_run(loop);
	g_main_loop_unref(loop);

	bool bSuccess = false;
	if (result_file)
	{
		char* filename = g_file_get_path(result_file);
		if (NULL != filename)
		{
			GdkTexture* texture = NULL;
			if (0 != g_strcmp0(m_CurrentQuiverFile.GetMimeType(), "image/jpeg"))
			{
				GFile* sourceFile = g_file_new_for_uri(currentUri.c_str());
				GError* error = NULL;
				texture = ImageDecoder::DecodeFileTexture(sourceFile,
					m_CurrentQuiverFile.GetMimeType(), NULL, &error);
				g_object_unref(sourceFile);
				if (NULL != error)
				{
					g_error_free(error);
				}
			}

			bSuccess = ImageSaveManager::GetInstance()->SaveImageAs(
				m_CurrentQuiverFile, filename, texture);
			if (NULL != texture)
			{
				g_object_unref(texture);
			}
			if (bSuccess)
			{
				QuiverFileOps::UndoStackDropRotate(currentUri.c_str());
				m_CurrentQuiverFile.Reload();
				IImageListViewPtr activeList = GetActiveImageListView();
				if (activeList)
				{
					for (unsigned int i = 0; i < activeList->GetSize(); ++i)
					{
						if (activeList->Get(i) == m_CurrentQuiverFile)
						{
							activeList->EmitItemChangedEvent(i);
							break;
						}
					}
				}
			}
			else
			{
				ShowHUDToast("Failed to save JPEG copy", "dialog-warning-symbolic");
			}
			g_free(filename);
		}
		g_object_unref(result_file);
	}

	g_object_unref(dialog);
	return bSuccess;
}

bool QuiverImpl::CanClose()
{
	/* Do not allow closing the main window while any dialog is displayed. */
	if (!QuiverUtils::CanCloseWindow(m_pQuiverWindow))
	{
		return false;
	}

	if (m_ImageListPtr)
	{
		m_ImageListPtr->StopAsyncLoad();
		m_ImageListPtr->StopAsyncSort();
	}
	if (!gtk_window_is_fullscreen(GTK_WINDOW(m_pQuiverWindow)))
	{
		gtk_window_get_default_size(GTK_WINDOW(m_pQuiverWindow), &m_iAppWidth, &m_iAppHeight);
	}
	return true;
}

#define ACTION_QUIVER_OPEN                                   "FileOpen"
#define ACTION_QUIVER_OPEN_FOLDER                            "FileOpenFolder"
#define ACTION_QUIVER_SAVE                                   "Save"
#define ACTION_QUIVER_SAVE_AS                                "SaveAs"
#define ACTION_QUIVER_CLOSE                                  "Close"
#define ACTION_QUIVER_PREFERENCES                            "Preferences"
#define ACTION_QUIVER_VIEW_MENUBAR                           "ViewMenubar"
#define ACTION_QUIVER_VIEW_TOOLBAR_MAIN                      "ViewToolbarMain"
#define ACTION_QUIVER_VIEW_PROPERTIES                        "ViewProperties"
#define ACTION_QUIVER_VIEW_STATUSBAR                         "ViewStatusbar"
#define ACTION_QUIVER_GO_FOLDER_PARENT                       "GoFolderParent"
#define ACTION_QUIVER_GO_FOLDER_NEXT                         "GoFolderNext"
#define ACTION_QUIVER_GO_FOLDER_PREV                         "GoFolderPrev"
#define ACTION_QUIVER_SORT_BY_NAME                           "SortByName"
#define ACTION_QUIVER_SORT_BY_NAME_NATURAL                   "SortByNameNatural"
#define ACTION_QUIVER_SORT_BY_DATE                           "SortByDate"
#define ACTION_QUIVER_SORT_BY_DATE_MODIFIED                  "SortByDateModified"
#define ACTION_QUIVER_SORT_BY_FILE_SIZE                      "SortByFileSize"
#define ACTION_QUIVER_SORT_BY_RANDOM                         "SortByRandom"
#define ACTION_QUIVER_SORT_DESCENDING                        "SortDescending"
#define ACTION_QUIVER_FULLSCREEN                             "FullScreen"
#define ACTION_QUIVER_SLIDESHOW                              "SlideShow"
#define ACTION_QUIVER_BOOKMARKS_ADD                          "BookmarksAdd"
#define ACTION_QUIVER_BOOKMARKS_EDIT                         "BookmarksEdit"
#define ACTION_QUIVER_EXTERNAL_TOOLS                         "ExternalTools"
#define ACTION_QUIVER_TASK_MANAGER                           "TaskManager"
#define ACTION_QUIVER_ADJUST_DATE                            "AdjustDate"
#define ACTION_QUIVER_ORGANIZE                               "Organize"
#define ACTION_QUIVER_RENAME                                 "Rename"
#define ACTION_QUIVER_ABOUT                                  "About"
#define ACTION_QUIVER_UI_MODE_BROWSER                        "UIModeBrowser"
#define ACTION_QUIVER_UI_MODE_VIEWER                         "UIModeViewer"
#define ACTION_QUIVER_UI_MODE_MAP                            "UIModeMap"
#define ACTION_QUIVER_ESCAPE                                 "QuiverEscape"
#define ACTION_QUIVER_OPEN_RECENT                            "OpenRecent"
#define ACTION_VIEWER_VIEW_FILM_STRIP                        "ViewFilmStrip"
#define ACTION_QUIVER_CLOSE_2                                ACTION_QUIVER_CLOSE"_2"
#define ACTION_QUIVER_CLOSE_3                                ACTION_QUIVER_CLOSE"_3"
#define ACTION_QUIVER_CLOSE_4                                ACTION_QUIVER_CLOSE"_4"

/* Recently-viewed items. */

void QuiverImpl::RecordRecentView(const QuiverFile& f)
{
	/* Files only: folders are navigated to, not "viewed". */
	if (f.IsFolder())
	{
		return;
	}
	if (NULL == f.GetURI())
	{
		return;
	}
	/* The slideshow's machine advances must not flood the list; it is active
	 * for the whole show, so nothing records while a slideshow runs. */
	if (QuiverUtils::ToggleActionGetActive(ACTION_QUIVER_SLIDESHOW))
	{
		return;
	}
	/* Avoid recording temporary intermediate single-file state while loading
	 * a recent item's original context. */
	if (m_bOpeningRecent)
	{
		return;
	}

	ImageListAttributesPtr attrs = m_ImageListPtr ? m_ImageListPtr->GetAttributes()
		: ImageListAttributesPtr();
	if (!attrs || attrs->IsEmpty())
	{
		return;
	}

	m_RecentItems.Record(f.GetURI(), attrs);
	/* Deferred, not immediate.  Every selection change - which includes every
	 * scroll step - used to rebuild the whole recent menu synchronously here,
	 * and building the popover meant a QuiverFile (and so a synchronous
	 * g_file_query_info) plus a thumbnail decode for each of ~15 entries.  On
	 * trash:// that is 15 blocking GVFS round-trips per scroll tick on the main
	 * thread, which starved the frame clock until a deep GVFS call ran into
	 * the stack guard.  The menu model is now rebuilt once the main loop goes
	 * idle, so a burst of scroll events collapses into one rebuild. */
	RebuildRecentMenuDeferred();
}

void QuiverImpl::RebuildRecentMenu()
{
	if (NULL != m_pRecentMenu)
	{
		while (g_menu_model_get_n_items(G_MENU_MODEL(m_pRecentMenu)) > 0)
		{
			g_menu_remove(m_pRecentMenu, 0);
		}

		if (0 == m_RecentItems.GetSize())
		{
			/* Inert placeholder (no action) so the submenu is non-empty. */
			GMenu *emptySection = g_menu_new();
			g_menu_append(emptySection, "No recently viewed items", NULL);
			g_menu_append_section(m_pRecentMenu, NULL, G_MENU_MODEL(emptySection));
			g_object_unref(emptySection);
		}
		else
		{
			const std::deque<RecentItems::Entry>& entries = m_RecentItems.GetEntries();
			GMenu *section = g_menu_new();
			for (std::deque<RecentItems::Entry>::const_iterator itr = entries.begin();
					entries.end() != itr; ++itr)
			{
				const RecentItems::Entry& entry = *itr;
				/* Decoded: GetURI() percent-encodes, so g_path_get_basename()
				 * would label the row "my%20photo.jpg".  Static helper - building
				 * a QuiverFile just for its name would cost a g_file_query_info. */
				std::string name = QuiverUtils::GetDisplayBasename(entry.uri.c_str());
				/* The action takes a string parameter, so the item must carry the
				 * matching "target" attribute ("action-target" is not a GMenuModel
				 * attribute); without it GTK renders the row insensitive. */
				GMenuItem *item = g_menu_item_new(name.c_str(), NULL);
				g_menu_item_set_action_and_target_value(item,
					"quiver." ACTION_QUIVER_OPEN_RECENT,
					g_variant_new_string(entry.uri.c_str()));
				g_menu_append_item(section, item);
				g_object_unref(item);
			}
			g_menu_append_section(m_pRecentMenu, NULL, G_MENU_MODEL(section));
			g_object_unref(section);
		}
	}

	/* The popover thumbnail grid costs a QuiverFile (a synchronous
	 * g_file_query_info) plus a decode per entry, so it is not rebuilt here.
	 * RebuildRecentMenuDeferred() coalesces bursts of selection changes into
	 * a single idle-time rebuild, and the grid is filled in on demand by
	 * PopulateRecentPopoverIfVisible(). */
	PopulateRecentPopoverIfVisible();
}

gboolean QuiverImpl::recent_menu_idle_cb(gpointer user_data)
{
	QuiverImpl *pQuiverImpl = static_cast<QuiverImpl*>(user_data);
	if (NULL == pQuiverImpl)
	{
		return G_SOURCE_REMOVE;
	}
	pQuiverImpl->m_recentMenuIdleId = 0;
	pQuiverImpl->RebuildRecentMenu();
	return G_SOURCE_REMOVE;
}

void QuiverImpl::RebuildRecentMenuDeferred()
{
	if (NULL == m_pRecentMenu)
	{
		return;
	}
	if (0 != m_recentMenuIdleId)
	{
		/* Already scheduled: leave the single pending idle handler in place so
		 * a burst of selection/scroll events results in one rebuild. */
		return;
	}
	m_recentMenuIdleId = g_idle_add(recent_menu_idle_cb, this);
}

void QuiverImpl::PopulateRecentPopoverIfVisible()
{
	/* Only pay for thumbnails when the popover is actually on screen. */
	if (NULL == m_pRecentPopover)
	{
		return;
	}
	if (!gtk_widget_get_visible(GTK_WIDGET(m_pRecentPopover)))
	{
		return;
	}
	PopulateRecentPopover();
}

void QuiverImpl::PopulateRecentPopover()
{
	if (NULL == m_pRecentPopover)
	{
		return;
	}
		{
			GtkWidget *content_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
			gtk_widget_set_margin_start(content_box, 10);
			gtk_widget_set_margin_end(content_box, 10);
			gtk_widget_set_margin_top(content_box, 10);
			gtk_widget_set_margin_bottom(content_box, 10);

			GtkWidget *header_lbl = gtk_label_new(NULL);
			gtk_label_set_markup(GTK_LABEL(header_lbl), "<b>Recently Viewed</b>");
			gtk_widget_set_halign(header_lbl, GTK_ALIGN_START);
			gtk_box_append(GTK_BOX(content_box), header_lbl);

			if (0 == m_RecentItems.GetSize())
			{
				GtkWidget *empty_lbl = gtk_label_new("No recently viewed items");
				gtk_widget_add_css_class(empty_lbl, "dim-label");
				gtk_widget_set_margin_top(empty_lbl, 16);
				gtk_widget_set_margin_bottom(empty_lbl, 16);
				gtk_widget_set_margin_start(empty_lbl, 24);
				gtk_widget_set_margin_end(empty_lbl, 24);
				gtk_box_append(GTK_BOX(content_box), empty_lbl);
			}
			else
			{
				GtkWidget *sw = gtk_scrolled_window_new();
				gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(sw),
					GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
				gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(sw), TRUE);
				gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(sw), 420);

				GtkWidget *flowbox = gtk_flow_box_new();
				gtk_flow_box_set_selection_mode(GTK_FLOW_BOX(flowbox), GTK_SELECTION_NONE);
				gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(flowbox), 4);
				gtk_flow_box_set_min_children_per_line(GTK_FLOW_BOX(flowbox), 3);
				gtk_flow_box_set_column_spacing(GTK_FLOW_BOX(flowbox), 6);
				gtk_flow_box_set_row_spacing(GTK_FLOW_BOX(flowbox), 6);

				const std::deque<RecentItems::Entry>& entries = m_RecentItems.GetEntries();
				for (std::deque<RecentItems::Entry>::const_iterator itr = entries.begin();
						entries.end() != itr; ++itr)
				{
					const RecentItems::Entry& entry = *itr;
					GtkWidget *item_btn = gtk_button_new();
					gtk_widget_add_css_class(item_btn, "flat");
					gtk_widget_set_can_focus(item_btn, TRUE);

					GtkWidget *item_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
					gtk_widget_set_size_request(item_box, 88, 108);

					QuiverFile qf(entry.uri.c_str());
					GdkTexture *tex = qf.GetThumbnailTexture(128);
					GtkWidget *thumb_w = NULL;
					if (tex)
					{
						thumb_w = gtk_picture_new_for_paintable(GDK_PAINTABLE(tex));
						gtk_picture_set_can_shrink(GTK_PICTURE(thumb_w), TRUE);
	#if GTK_CHECK_VERSION(4, 8, 0)
						gtk_picture_set_content_fit(GTK_PICTURE(thumb_w), GTK_CONTENT_FIT_CONTAIN);
	#else
						gtk_picture_set_keep_aspect_ratio(GTK_PICTURE(thumb_w), TRUE);
	#endif
						g_object_unref(tex);
					}
					else
					{
						thumb_w = gtk_image_new_from_icon_name(qf.IsVideo() ? "video-x-generic" : "image-x-generic");
						gtk_image_set_pixel_size(GTK_IMAGE(thumb_w), 64);
					}
					gtk_widget_set_size_request(thumb_w, 80, 80);
					gtk_widget_set_halign(thumb_w, GTK_ALIGN_CENTER);
					gtk_widget_set_valign(thumb_w, GTK_ALIGN_CENTER);
					gtk_box_append(GTK_BOX(item_box), thumb_w);

					std::string name = QuiverUtils::GetDisplayBasename(entry.uri.c_str());
					GtkWidget *name_lbl = gtk_label_new(name.c_str());
					gtk_label_set_ellipsize(GTK_LABEL(name_lbl), PANGO_ELLIPSIZE_MIDDLE);
					gtk_label_set_max_width_chars(GTK_LABEL(name_lbl), 11);
					gtk_label_set_lines(GTK_LABEL(name_lbl), 1);
					gtk_widget_set_size_request(name_lbl, 80, -1);
					gtk_widget_set_halign(name_lbl, GTK_ALIGN_CENTER);
					gtk_box_append(GTK_BOX(item_box), name_lbl);

					gtk_button_set_child(GTK_BUTTON(item_btn), item_box);
					gtk_widget_set_tooltip_text(item_btn, name.c_str());

					struct RecentClickData {
						QuiverImpl* pQuiver;
						std::string uri;
					};
					RecentClickData* clickData = new RecentClickData{this, entry.uri};
					g_signal_connect_data(item_btn, "clicked",
						G_CALLBACK(+[](GtkButton*, gpointer ud) {
							RecentClickData* d = static_cast<RecentClickData*>(ud);
							if (d && d->pQuiver)
							{
								d->pQuiver->OnOpenRecent(d->uri);
								if (d->pQuiver->m_pRecentPopover)
								{
									gtk_popover_popdown(GTK_POPOVER(d->pQuiver->m_pRecentPopover));
								}
							}
						}),
						clickData,
						+[](gpointer ud, GClosure*) {
							delete static_cast<RecentClickData*>(ud);
						},
						(GConnectFlags)0);

					gtk_flow_box_append(GTK_FLOW_BOX(flowbox), item_btn);
				}

				gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(sw), flowbox);
				gtk_box_append(GTK_BOX(content_box), sw);
			}

			gtk_popover_set_child(GTK_POPOVER(m_pRecentPopover), content_box);
		}
}

void QuiverImpl::OnOpenRecent(const std::string& uri)
{
	if (uri.empty())
	{
		return;
	}

	const RecentItems::Entry* pEntry = m_RecentItems.Find(uri);
	if (NULL == pEntry || !pEntry->pAttributes)
	{
		m_RecentItems.RemoveByURI(uri);
		RebuildRecentMenuDeferred();
		return;
	}

	/* Copy URI and ImageListAttributes by value up front.
	 * Subsequent operations (such as SetToSingleFile or tree updates) can fire events
	 * or mutate m_Entries, which would invalidate any raw pointer into the deque. */
	std::string targetURI = pEntry->uri;
	ImageListAttributesPtr targetAttrs = pEntry->pAttributes;

	ImageListAttributesPtr current = m_ImageListPtr ? m_ImageListPtr->GetAttributes()
		: ImageListAttributesPtr();

	/* Same list as the item was viewed in: jump the selection in place.
	 * Identity match first, then a content-equality fallback for a re-created
	 * list with the same definition. */
	bool bSameList = (current == targetAttrs)
		|| (current && targetAttrs->Matches(*current));
	if (bSameList && 0 < m_ImageListPtr->GetSize())
	{
		const char* pszCurrentURI = m_ImageListPtr->GetCurrent().GetURI();
		if (pszCurrentURI && targetURI == pszCurrentURI)
		{
			if (NULL != m_pQuiver)
			{
				m_pQuiver->ShowViewer();
			}
			return; // already on this item
		}
		if (m_ImageListPtr->SetCurrentFile(targetURI))
		{
			if (NULL != m_pQuiver)
			{
				m_pQuiver->ShowViewer();
			}
			return;
		}
		/* The item no longer exists in the current list (e.g. deleted out from
		 * under the app); fall through to reload its original context. */
	}

	/* Different list context (or item no longer in current list): restore the item inside the
	 * image list it was originally viewed in — re-load that folder set and select the item.
	 * Land in the viewer, since the point is to view the item again. */
	m_bOpeningRecent = true;

	if (m_BrowserPtr && m_BrowserPtr->GetFolderTree() && targetAttrs)
	{
		m_BrowserPtr->GetFolderTree()->SetSelectedFolders(
			targetAttrs->GetFolders(),
			targetAttrs->GetRecursive(),
			targetAttrs->GetRecursiveFolders());
	}
	if (m_ImageListPtr)
	{
		m_ImageListPtr->SetToSingleFile(targetURI, targetAttrs);
	}
	if (NULL != m_pQuiver)
	{
		m_pQuiver->ShowViewer();
	}
	if (m_ImageListPtr)
	{
		m_ImageListPtr->UpdateImageListAsync(targetAttrs, false, targetURI);
	}

	m_bOpeningRecent = false;
}

/* GMenu-based menu handling for GtkPopoverMenuBar.

 * The shared menu skeleton (including both states' items) is defined in
 * data/quiver-menus.ui and loaded once into a pristine GMenuModel.  Every
 * mode-specific item / column carries a custom "location" attribute naming the
 * state it belongs to ("browser" or "viewer"), or a live placeholder
 * ("bookmarks"/"tools").  RebuildMenubar() clones that pristine model on every
 * mode switch via FilterMenuModel(), keeping shared items plus the items whose
 * "location" matches the currently-active state.
 *
 * Because each context's items are tagged and the visible model is always a fresh
 * clone of the pristine source, merge/unmerge never moves items across contexts
 * and never corrupts the other context's layout: unmerging the no-longer-active
 * context simply means the clone omits that context's tagged items.
 */
GMenu* QuiverImpl::FilterMenuModel(GMenuModel *model, const std::set<std::string> &contexts)
{
	GMenu *dst = g_menu_new();
	const int count = g_menu_model_get_n_items(model);

	for (int i = 0; i < count; ++i)
	{
		g_autoptr(GMenuModel) section = g_menu_model_get_item_link(model, i, G_MENU_LINK_SECTION);
		g_autoptr(GMenuModel) submenu = g_menu_model_get_item_link(model, i, G_MENU_LINK_SUBMENU);

		g_autofree gchar *location = NULL;
		g_menu_model_get_item_attribute(model, i, "location", "s", &location);

		gboolean bKeep = TRUE;
		/* Which explicit submenu model to substitute (live placeholders). */
		GMenu *replacement = NULL;

		if (location != NULL)
		{
			if (strcmp(location, "bookmarks") == 0)
				replacement = m_pBookmarkMenu;
			else if (strcmp(location, "tools") == 0)
				replacement = m_pExternalToolsMenu;
			else if (strcmp(location, "recent_deletions") == 0)
				replacement = m_pRecentDeletionsMenu;
			else if (contexts.find(location) == contexts.end())
				bKeep = FALSE;
		}

		if (!bKeep)
			continue;

		/* Section: filter its contents, keep only if non-empty. */
		if (section)
		{
			GMenu *newSection = FilterMenuModel(section, contexts);
			if (g_menu_model_get_n_items(G_MENU_MODEL(newSection)) > 0)
				g_menu_append_section(dst, NULL, G_MENU_MODEL(newSection));
			g_object_unref(newSection);
			continue;
		}

		GMenuItem *item = g_menu_item_new_from_model(model, i);

		/* Live placeholders are referenced directly, never cloned, so the
		 * bookmarks / external-tools submenus stay editable by
		 * LoadBookmarks()/LoadExternalTools() across mode switches. */
		if (replacement != NULL)
		{
			g_menu_item_set_submenu(item, G_MENU_MODEL(replacement));
			g_menu_append_item(dst, item);
			g_object_unref(item);
			continue;
		}

		/* Regular submenu item: clone it, recursively filtering its contents,
		 * and drop the item entirely if its (filtered) submenu is empty. */
		if (submenu)
		{
			GMenu *newSub = FilterMenuModel(submenu, contexts);
			if (g_menu_model_get_n_items(G_MENU_MODEL(newSub)) == 0)
			{
				g_object_unref(item);
				g_object_unref(newSub);
				continue;
			}
			g_menu_item_set_submenu(item, G_MENU_MODEL(newSub));
			g_object_unref(newSub);
		}

		g_menu_append_item(dst, item);
		g_object_unref(item);
	}

	return dst;
}

/* Build a horizontal row for the hamburger popover: a caption label on the
 * left (e.g. "Zoom" / "Rotate") followed by one icon button per entry.
 * icons/actions/tips are parallel arrays of length n.  Clicking a button only
 * activates its action — the popover stays open so zoom/rotate can be applied
 * repeatedly without reopening the menu. */
static GtkWidget *BuildPopoverButtonRow(const gchar *pszIconName,
                                        const gchar *pszCaption,
                                        const gchar *const icons[],
                                        const gchar *const actions[],
                                        const gchar *const tips[],
                                        gint n)
{
	GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 2);
	gtk_widget_set_margin_top(row, 4);
	gtk_widget_set_margin_bottom(row, 4);
	gtk_widget_set_margin_start(row, 12);
	gtk_widget_set_margin_end(row, 6);
	gtk_widget_add_css_class(row, "wide");

	if (pszIconName != NULL && pszIconName[0] != '\0')
	{
		GtkWidget *icon = gtk_image_new_from_icon_name(pszIconName);
		gtk_widget_set_margin_end(icon, 6);
		gtk_box_append(GTK_BOX(row), icon);
	}

	GtkWidget *label = gtk_label_new(pszCaption);
	/* Left-align the caption with the menu labels above/below it and keep it
	 * vertically centered against the icon buttons.  Give it a fixed character
	 * width so the "Zoom" and "Rotate" rows start their button groups at the
	 * same column, keeping the rows tidily aligned with each other. */
	gtk_widget_set_halign(label, GTK_ALIGN_START);
	gtk_label_set_width_chars(GTK_LABEL(label), 6);
	gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
	gtk_widget_set_margin_end(label, 8);
	gtk_box_append(GTK_BOX(row), label);

	for (gint i = 0; i < n; ++i)
	{
		GtkWidget *button = gtk_button_new_from_icon_name(icons[i]);
		gtk_widget_add_css_class(button, "image-button");
		gtk_widget_set_focus_on_click(button, FALSE);
		gtk_actionable_set_action_name(GTK_ACTIONABLE(button), actions[i]);
		std::string tip = ShortcutManager::GetInstance().GetTooltipForAction(actions[i], tips[i] ? tips[i] : "");
		if (!tip.empty())
			gtk_widget_set_tooltip_text(button, tip.c_str());
		gtk_box_append(GTK_BOX(row), button);
	}

	return row;
}

void QuiverImpl::RebuildMenubar()
{
	/* Load the pristine menu skeleton (with per-state "location" tags) once.
	 * It is never mutated; every build is a fresh filtered clone so the two
	 * states never collide in a shared placeholder. */
	if (NULL == m_pMenubarBuilder)
	{
		m_pMenubarBuilder = gtk_builder_new_from_file(quiver_get_resource_path("quiver-menus.ui").c_str());
		if (NULL == m_pMenubarBuilder)
		{
			g_warning("Failed to load menu UI file quiver-menus.ui");
			return;
		}
		m_pAppMenuModel = G_MENU_MODEL(gtk_builder_get_object(m_pMenubarBuilder, "app_menu"));

		/* The bookmarks / external-tools menus are persistent live placeholders
		 * defined in the same file and populated by LoadBookmarks()/
		 * LoadExternalTools(). */
		m_pBookmarkMenu = G_MENU(gtk_builder_get_object(m_pMenubarBuilder, "bookmark_menu"));
		m_pExternalToolsMenu = G_MENU(gtk_builder_get_object(m_pMenubarBuilder, "external_tools_menu"));

		/* Live "Recent Deletions" menu (undo stack mirror). */
		m_pRecentDeletionsMenu = G_MENU(gtk_builder_get_object(m_pMenubarBuilder, "recent_deletions_menu"));
		RebuildRecentDeletionsMenu();
	}

	/* Active menu contexts for the current state: "browser", or "viewer" plus
	 * either "viewer-image" or "viewer-video" depending on the current item.
	 * FilterMenuModel() drops everything not in this set, so the "_Browser"
	 * switch entry (location="viewer") and the zoom/rotate rows only appear in
	 * the modes where they belong. */
	std::set<std::string> contexts;
	if (m_bMapMode)
	{
		contexts.insert("map");
	}
	else if (m_bViewerMode)
	{
		contexts.insert("viewer");
		contexts.insert(m_bCurrentIsVideo ? "viewer-video" : "viewer-image");
	}
	else
	{
		contexts.insert("browser");
	}
	GMenu *appMenu = FilterMenuModel(m_pAppMenuModel, contexts);

	if (NULL == m_pMenuButton)
	{
		m_pMenuButton = gtk_menu_button_new();
		gtk_widget_set_name(m_pMenuButton, "QuiverMenuButton");
		gtk_menu_button_set_icon_name(GTK_MENU_BUTTON(m_pMenuButton), "open-menu-symbolic");
		gtk_widget_set_tooltip_text(m_pMenuButton, "Main Menu");
		/* Don't let the menu button steal focus on click, otherwise arrow-key
		 * navigation in the browser/icon view and viewer is lost until the
		 * user clicks back into the content area.  Also make it completely
		 * non-focusable so Tab skips it. */
		gtk_widget_set_focus_on_click(m_pMenuButton, FALSE);
		gtk_widget_set_focusable(m_pMenuButton, FALSE);

		/* Use an explicit GtkPopoverMenu so the zoom/rotate rows can be
		 * attached as custom children (Nautilus-style inline rows) and only
		 * the filtered GMenu is swapped on context changes.  The rows are
		 * registered against the model below via add_child() (which only
		 * resolves ids present in the model at call time), so the model is
		 * re-set and the rows re-added on every rebuild. */
		m_pMenuPopover = gtk_popover_menu_new_from_model(G_MENU_MODEL(appMenu));

		/* Zoom row: fit-stretch, 1:1, zoom in, zoom out. */
		static const gchar *const zoomIcons[] = {
			"zoom-fit-best-symbolic",
			"zoom-original-symbolic",
			"zoom-in-symbolic",
			"zoom-out-symbolic"
		};
		static const gchar *const zoomActions[] = {
			"quiver.ZoomFitStretch",
			"quiver.Zoom100",
			"quiver.ZoomIn",
			"quiver.ZoomOut"
		};
		static const gchar *const zoomTips[] = {
			"Zoom to Fit Window (Stretch)",
			"Actual Size (100%)",
			"Zoom In",
			"Zoom Out"
		};
		m_pMenuZoomRow = BuildPopoverButtonRow("zoom-in-symbolic", "Zoom",
			zoomIcons, zoomActions, zoomTips, G_N_ELEMENTS(zoomIcons));
		/* Take a strong reference on each row so it survives the content
		 * rebuild that gtk_popover_menu_set_menu_model() performs.  Every
		 * rebuild below destroys the old slots (which would otherwise drain the
		 * rows' only reference and leave the members dangling, crashing
		 * add_child() on the next rebuild — brackets re-parent warnings).
		 * with our own ref the row is merely unparented; add_child() can then
		 * attach it to the freshly-created slot. */

		/* Rotate row: clockwise, counterclockwise, flip horizontal, flip
		 * vertical.  Still images only (location="viewer-image"). */
		static const gchar *const rotateIcons[] = {
			"object-rotate-right-symbolic",
			"object-rotate-left-symbolic",
			"object-flip-horizontal-symbolic",
			"object-flip-vertical-symbolic"
		};
		static const gchar *const rotateActions[] = {
			"quiver.RotateCW",
			"quiver.RotateCCW",
			"quiver.FlipH",
			"quiver.FlipV"
		};
		static const gchar *const rotateTips[] = {
			"Rotate Clockwise",
			"Rotate Counterclockwise",
			"Flip Horizontally",
			"Flip Vertically"
		};
		m_pMenuRotateRow = BuildPopoverButtonRow("object-rotate-right-symbolic", "Rotate",
			rotateIcons, rotateActions, rotateTips, G_N_ELEMENTS(rotateIcons));

		/* Own both rows (see note above) so menu-model rebuilds can never free
		 * them underneath us. */
		g_object_ref_sink(m_pMenuZoomRow);
		g_object_ref_sink(m_pMenuRotateRow);

		gtk_menu_button_set_popover(GTK_MENU_BUTTON(m_pMenuButton), m_pMenuPopover);
	}

	/* Set the filtered model, then (re-)register the custom rows.  These two
	 * must go together: gtk_popover_menu_add_child() only resolves ids that are
	 * present in the popover's *current* model, so starting up in browser mode
	 * (whose model has no zoom/rotate rows) would otherwise leave the rows
	 * unregistered forever.  add_child() returns FALSE harmlessly whenever the
	 * current model lacks the row's slot, and — because we own the rows via
	 * g_object_ref_sink() above — each rebuild finds them still alive and simply
	 * re-attaches them to the freshly-created slots. */
	gtk_popover_menu_set_menu_model(GTK_POPOVER_MENU(m_pMenuPopover), G_MENU_MODEL(appMenu));
	gtk_widget_insert_action_group(m_pMenuPopover, "quiver",
		G_ACTION_GROUP(QuiverUtils::GetActionGroup()));
	gtk_popover_menu_add_child(GTK_POPOVER_MENU(m_pMenuPopover), m_pMenuZoomRow, "zoom-row");
	gtk_popover_menu_add_child(GTK_POPOVER_MENU(m_pMenuPopover), m_pMenuRotateRow, "rotate-row");
	QuiverUtils::EnablePopoverMenuIcons(m_pMenuPopover);
	m_pMenubar = m_pMenuButton;
	g_object_unref(appMenu);
}

/* drag-and-drop target table removed – GTK4 uses GtkDropTarget */

/*
void Quiver::SignalDragDataReceived (GtkWidget *widget,GdkDragContext *drag_context, gint x,gint y,
                                            GtkSelectionData *data, guint info, guint time,gpointer user_data)
{
	gboolean retval = FALSE;
  GDK_ACTION_DEFAULT = 1 << 0,
  GDK_ACTION_COPY    = 1 << 1,
  GDK_ACTION_MOVE    = 1 << 2,
  GDK_ACTION_LINK    = 1 << 3,
  GDK_ACTION_PRIVATE = 1 << 4,
  GDK_ACTION_ASK     = 1 << 5
  	// we dont want to drag/drop in same widget
	//printf ("%d = %d?\n",drag_context->source_window,drag_context->dest_window);
	//printf ("%d = %d?\n",gdk_window_get_parent(drag_context->source_window),gdk_window_get_parent(drag_context->dest_window));
	//printf ("%d = %d?\n",gdk_window_get_toplevel(drag_context->source_window),gdk_window_get_toplevel(drag_context->dest_window));
  	if ( (data->length >= 0) && (data->format == 8) )
	{
		//cout << "data->length" << data->length << endl;
		//printf ("%s", (gchar *)data->data);
		string files = (gchar*)data->data;
		string separators = "\r\n";
		
		list<string> file_list;
		int n = files.length();
		int start, stop;

		start = files.find_first_not_of(separators);
		while ((start >= 0) && (start < n))
		{
			stop = files.find_first_of(separators, start);
			if ((stop < 0) || (stop > n)) stop = n;
			string item = files.substr(start, stop - start);

			file_list.push_back(item);
			
			start = files.find_first_not_of(separators, stop+1);
		}
		
		if (0 < file_list.size())
		{
			retval = TRUE;
			// if copy, we will add to the list
			if (GDK_ACTION_MOVE & drag_context->suggested_action)
			{
				// if move, we will add to the list
				m_QuiverImplPtr->m_ImageListPtr->Add(&file_list);
			}
			else
			{
				//create a new list
				//cout << "suggested action : GDK_ACTION_COPY! " << endl;
				m_QuiverImplPtr->m_ImageListPtr->SetImageList(&file_list);
			}
		}
	}
	
	gtk_drag_finish (drag_context, retval, FALSE, time);
	
}
*/
/*
void Quiver::signal_drag_begin (GtkWidget *widget,GdkDragContext *drag_context,gpointer user_data)
{
	((Quiver*)user_data)->SignalDragBegin(widget,drag_context,user_data);
}
void  Quiver::signal_drag_end(GtkWidget *widget,GdkDragContext *drag_context,gpointer user_data)
{
	((Quiver*)user_data)->SignalDragEnd(widget,drag_context,user_data);
}
*/
/*
void  Quiver::SignalDragEnd(GtkWidget *widget,GdkDragContext *drag_context,gpointer user_data)
{
	//re-enable drop
	gtk_drag_dest_set(m_QuiverImplPtr->m_pQuiverWindow,GTK_DEST_DEFAULT_ALL,
		quiver_drag_target_table, 3, (GdkDragAction)(GDK_ACTION_COPY|GDK_ACTION_MOVE));
}
*/
/*
void  Quiver::SignalDragBegin (GtkWidget *widget,GdkDragContext *drag_context,gpointer user_data)
{
	(void)widget; (void)drag_context; (void)user_data;
	// disable drop 
	gtk_drag_dest_unset(m_QuiverImplPtr->m_pQuiverWindow);
	
#if HAVE_GDK_PIXBUF
	// set icon
	GdkPixbuf *thumb = m_QuiverImplPtr->m_ImageListPtr->GetCurrent().GetThumbnail();

	if (NULL != thumb)
	{
		gtk_drag_set_icon_pixbuf(drag_context,thumb,-2,-2);
		g_object_unref(thumb);
	}
#endif
}

void Quiver::signal_drag_data_received(GtkWidget *widget,GdkDragContext *drag_context, gint x,gint y,
                                            GtkSelectionData *data, guint info, guint time,gpointer user_data)
{
	((Quiver*)user_data)->SignalDragDataReceived(widget,drag_context,x,y,data,info,time,user_data);
}

void  Quiver::SignalDragDataDelete  (GtkWidget *widget,GdkDragContext *context,gpointer data)
{
  (void)widget; (void)context; (void)data;
}
void Quiver::SignalDragDataGet (GtkWidget *widget, GdkDragContext *context, 
	GtkSelectionData *selection_data, guint info, guint time,gpointer data)
{
	if (info == QUIVER_TARGET_STRING)
    {
		if (m_QuiverImplPtr->m_ImageListPtr->GetSize())
		{
    		gtk_selection_data_set (selection_data,
			    selection_data->target,
			    8, (const guchar*)m_QuiverImplPtr->m_ImageListPtr->GetCurrent().GetURI(),strlen(m_QuiverImplPtr->m_ImageListPtr->GetCurrent().GetURI()));
		}
	}
	else if (info == QUIVER_TARGET_URI)
	{
		if (m_QuiverImplPtr->m_ImageListPtr->GetSize())
		{
			//selection data set
			//context->suggested_action = GDK_ACTION_LINK;
    		gtk_selection_data_set (selection_data,
			    selection_data->target,
			    8, (const guchar*)m_QuiverImplPtr->m_ImageListPtr->GetCurrent().GetURI(),strlen(m_QuiverImplPtr->m_ImageListPtr->GetCurrent().GetURI()));
		}
	}
  	else
	{
		gtk_selection_data_set (selection_data,
				selection_data->target,
				8, (const guchar*)"I'm Data!", 9);
	}
}


void Quiver::signal_drag_data_get  (GtkWidget *widget, GdkDragContext *context, 
		GtkSelectionData *selection_data, guint info, guint time,gpointer user_data)
{
	((Quiver*)user_data)-> SignalDragDataGet  (widget,context,
		selection_data,info,time,user_data);
}

void  Quiver::signal_drag_data_delete  (GtkWidget *widget,GdkDragContext *context,gpointer user_data)
{
	((Quiver*)user_data)-> SignalDragDataDelete  (widget,context,user_data);
}
*/

void Quiver::SetWindowTitle(string s)
{
	string title = s.empty() ? "quiver" : "quiver - " + s;
	gtk_window_set_title (GTK_WINDOW(m_QuiverImplPtr->m_pQuiverWindow), title.c_str());
}

void Quiver::ImageChanged()
{
	if (!m_QuiverImplPtr || !m_QuiverImplPtr->m_bInitialized)
	{
		return;
	}

	IImageListViewPtr activeList = m_QuiverImplPtr->GetActiveImageListView();
	if (MapDebugVerbose())
	{
		MAP_DEBUG("ImageChanged viewer=%d map=%d active=%p size=%u current=%d "
			"base=%u browser=%u areaActive=%d ready=%d\n",
			m_QuiverImplPtr->m_bViewerMode ? 1 : 0,
			m_QuiverImplPtr->m_bMapMode ? 1 : 0,
			(void*)activeList.get(), activeList ? activeList->GetSize() : 0u,
			activeList && activeList->GetSize() > 0
				? (int)activeList->GetCurrentIndex() : -1,
			m_QuiverImplPtr->m_BaseListFilter
				? m_QuiverImplPtr->m_BaseListFilter->GetSize() : 0u,
			m_QuiverImplPtr->m_BrowserListFilter
				? m_QuiverImplPtr->m_BrowserListFilter->GetSize() : 0u,
			m_QuiverImplPtr->m_FilterState.area.active ? 1 : 0,
			m_QuiverImplPtr->m_bMetadataReady ? 1 : 0);
	}

	if ( activeList && activeList->GetSize() )
	{
		QuiverFile f = activeList->GetCurrent();
		if (f == m_QuiverImplPtr->m_CurrentQuiverFile)
		{
			/* The predicate may have changed around an unchanged current item;
			 * the position/count still need to reflect the new filtered list. */
			if (MapDebugVerbose())
			{
				MAP_DEBUG("ImageChanged unchanged current -> status %u of %u\n",
					activeList->GetCurrentIndex() + 1, activeList->GetSize());
			}
			m_QuiverImplPtr->m_CurrentQuiverFile = f;
			SetWindowTitle(f.GetFilePath());
			m_QuiverImplPtr->m_StatusbarPtr->SetPosition(
				activeList->GetCurrentIndex() + 1, activeList->GetSize());
			m_QuiverImplPtr->m_StatusbarPtr->SetQuiverFile(f);
			m_QuiverImplPtr->m_PropertyView.SetQuiverFile(f);
			return;
		}

		{
			/* Save the outgoing file: per-preference, either silently or with a
			 * confirmation prompt.  Dialog is a message box because the File menu
			 * was removed. */
			m_QuiverImplPtr->MaybeSaveModified();
		}

		m_QuiverImplPtr->m_CurrentQuiverFile = f;
		
		{
			/* Track the item as "recently viewed" (before the slideshow gate
			 * silently drops machine-advance passes). */
			m_QuiverImplPtr->RecordRecentView(f);
		}
		
		{
			/* Rebuild the hamburger menu when the still <-> video context flips
			 * so its Image / Video submenus match the current file. */
			bool bIsVideo = f.IsVideo();
			if (bIsVideo != m_QuiverImplPtr->m_bCurrentIsVideo)
			{
				m_QuiverImplPtr->m_bCurrentIsVideo = bIsVideo;
				m_QuiverImplPtr->RebuildMenubar();
			}
		}
		
		{
			/* For a trash:/// item this resolves a local path, which can mean
			 * streaming the whole file out of the trash. */
			std::string titlePath = f.GetFilePath();
			SetWindowTitle( titlePath );
		}
		
		{
			if (MapDebugVerbose())
			{
				MAP_DEBUG("ImageChanged new current -> status %u of %u\n",
					activeList->GetCurrentIndex() + 1, activeList->GetSize());
			}
			m_QuiverImplPtr->m_StatusbarPtr->SetPosition(activeList->GetCurrentIndex()+1,activeList->GetSize());
			m_QuiverImplPtr->m_StatusbarPtr->SetQuiverFile(f);
		}
		{
			/* Only schedules the tab load; the work happens later on the main
			 * loop. */
			m_QuiverImplPtr->m_PropertyView.SetQuiverFile(f);
		}
	}
	else
	{
		MAP_DEBUG("ImageChanged empty active list -> status 0 of 0\n");
		m_QuiverImplPtr->m_StatusbarPtr->SetPosition(0,0);
		QuiverFile f;
		m_QuiverImplPtr->m_StatusbarPtr->SetQuiverFile(f);
		m_QuiverImplPtr->m_CurrentQuiverFile = f;
		m_QuiverImplPtr->m_PropertyView.SetQuiverFile(f);

		std::string folderURI;
		if (m_QuiverImplPtr->m_ImageListPtr)
		{
			std::list<std::string> folders = m_QuiverImplPtr->m_ImageListPtr->GetFolderList();
			if (!folders.empty())
			{
				folderURI = folders.back();
			}
		}
		if (folderURI.empty() && m_QuiverImplPtr->m_BrowserPtr && m_QuiverImplPtr->m_BrowserPtr->GetFolderTree())
		{
			std::list<std::string> treeFolders = m_QuiverImplPtr->m_BrowserPtr->GetFolderTree()->GetSelectedFolders();
			if (!treeFolders.empty())
			{
				folderURI = treeFolders.back();
			}
		}

		if (!folderURI.empty())
		{
			std::string folderPath = QuiverFile(folderURI.c_str()).GetFilePath();
			SetWindowTitle(folderPath);
		}
		else
		{
			SetWindowTitle("");
		}
	}
	m_QuiverImplPtr->UpdateExternalToolsSensitivity();
}

static gboolean event_window_state( GObject *obj, GParamSpec *pspec, gpointer data )
{ (void)obj; (void)pspec;
	QuiverImpl *pQuiverImpl = (QuiverImpl*)data;
	GtkWindow *window = GTK_WINDOW(pQuiverImpl->m_pQuiverWindow);
	PreferencesPtr prefsPtr = Preferences::GetInstance();

	gboolean bFullscreen = FALSE;
	pQuiverImpl->m_WindowState = gtk_window_is_fullscreen(window)
		? GDK_WINDOW_STATE_FULLSCREEN : 0;

	pQuiverImpl->UpdateUI();

	if (GDK_WINDOW_STATE_FULLSCREEN & pQuiverImpl->m_WindowState)
	{
		if (!pQuiverImpl->m_bSlideShowRestoreFromFS)
		{
			prefsPtr->SetBoolean(QUIVER_PREFS_APP,QUIVER_PREFS_APP_WINDOW_FULLSCREEN, true);
		}

		/* Now that the preference is written, the browser can act on it: its
		 * UpdateUI() above only ran the app-wide part, and the browser's own
		 * one is only reached on the next navigation, which left the sidebar
		 * up until the user happened to click a file. */
		if (pQuiverImpl->m_BrowserPtr)
		{
			pQuiverImpl->m_BrowserPtr->UpdateFullscreenSidebar();
		}

		pQuiverImpl->m_bTimeoutEventMotionNotifyRunning = true;
		if (0 != pQuiverImpl->m_iTimeoutMouseMotionNotify)
		{
			g_source_remove(pQuiverImpl->m_iTimeoutMouseMotionNotify);
		}
		pQuiverImpl->m_iTimeoutMouseMotionNotify = g_timeout_add(1500, timeout_event_motion_notify, pQuiverImpl);

		/* hide the filmstrip on fullscreen (if preference says so) */
		if (pQuiverImpl->m_ViewerPtr)
		{
			bool bHideFS = pQuiverImpl->m_ViewerPtr->IsHideFilmstripFS();
			bool bFilmstripActive =
				QuiverUtils::ToggleActionGetActive(ACTION_VIEWER_VIEW_FILM_STRIP);
			pQuiverImpl->m_bFilmStripVisibleBeforeFS = bFilmstripActive;
			if (bFilmstripActive && bHideFS)
			{
				pQuiverImpl->m_ViewerPtr->SetFilmstripHiddenByFS(true);
			}
		}
		
		bFullscreen = TRUE;
	}
	else
	{
		prefsPtr->SetBoolean(QUIVER_PREFS_APP,QUIVER_PREFS_APP_WINDOW_FULLSCREEN, false);

		/* Puts the sidebar column back the way the user left it, if fullscreen
		 * was what took it away. */
		if (pQuiverImpl->m_BrowserPtr)
		{
			pQuiverImpl->m_BrowserPtr->UpdateFullscreenSidebar();
		}

		/* If unfullscreen occurs while slideshow is running, abort slideshow and restore previous view */
		bool bInSlideShow = pQuiverImpl->m_ViewerPtr->IsSlideShowRunning();
		if (bInSlideShow)
		{
			pQuiverImpl->m_pQuiver->AbortSlideShow();
		}

		pQuiverImpl->m_bSlideShowRestoreFromFS = false;

		/* restore the filmstrip if we hid it for fullscreen */
		if (pQuiverImpl->m_ViewerPtr && pQuiverImpl->m_bFilmStripVisibleBeforeFS)
		{
			pQuiverImpl->m_ViewerPtr->SetFilmstripHiddenByFS(false);
			pQuiverImpl->m_bFilmStripVisibleBeforeFS = false;
		}

		/* Leaving fullscreen via the keyboard produces no motion event, so
		 * restore the pointer and controls that were auto-hidden while
		 * fullscreen exactly as a motion event would. */
		if (pQuiverImpl->m_bViewerMode)
		{
			pQuiverImpl->m_ViewerPtr->OnExitFullscreen();
		}
	}
	
	// update the fullscreen toggle state without running the activate
	// callback (OnFullScreen would re-toggle the window state)
	QuiverUtils::ToggleActionSetState(ACTION_QUIVER_FULLSCREEN, bFullscreen);

	return FALSE;
}

gboolean Quiver::event_close_request( GtkWindow *window, gpointer data )
{
	return ((Quiver*)data)->EventCloseRequest(window, data);
}


void Quiver::Close()
{
	if (m_bClosing)
	{
		return;
	}

	if (m_QuiverImplPtr && !m_QuiverImplPtr->CanClose())
	{
		return;
	}

	/* Ask to save unsaved changes before closing (File menu is gone). */
	if (m_QuiverImplPtr && !m_QuiverImplPtr->MaybeSaveModified(true))
	{
		/* Cancel - keep the window open. */
		return;
	}
	m_bClosing = true;

	if (0 != m_iIdleInitID)
	{
		g_source_remove(m_iIdleInitID);
		m_iIdleInitID = 0;
	}

	// Defer the teardown to an idle callback: Close() is often reached from a
	// keyboard accelerator (e.g. "q" via gtk_accel_groups_activate), and
	// destroying the window inside the accel-group dispatch would leave GTK
	// walking freed accel-group state (SIGSEGV in gtk_accel_groups_activate).
	if (0 == m_iCloseIdleID)
	{
		m_iCloseIdleID = g_idle_add(close_idle_cb, this);
	}
}

gboolean Quiver::close_idle_cb(gpointer data)
{
	Quiver *pQuiver = (Quiver*)data;
	pQuiver->m_iCloseIdleID = 0;
	pQuiver->CloseReal();
	return FALSE;
}

void Quiver::CloseReal()
{
	if (0 != m_iCloseIdleID)
	{
		g_source_remove(m_iCloseIdleID);
		m_iCloseIdleID = 0;
	}
	if (0 != m_iIdleInitID)
	{
		g_source_remove(m_iIdleInitID);
		m_iIdleInitID = 0;
	}

	SaveSettings();
	// force reference count to 0 for the quiverimplptr
	m_QuiverImplPtr->m_BrowserPtr->RemoveEventHandler(m_QuiverImplPtr->m_BrowserEventHandler);
	m_QuiverImplPtr->m_ViewerPtr->RemoveEventHandler(m_QuiverImplPtr->m_ViewerEventHandler);
	
	PreferencesPtr prefs = Preferences::GetInstance();
	prefs->RemoveEventHandler(m_QuiverImplPtr->m_PreferencesEventHandler);
	prefs.reset();
	
	m_QuiverImplPtr.reset();

	// reset global smart pointers
	Bookmarks::Reset();
	ExternalTools::Reset();
	ImageSaveManager::Reset();
	TaskManagerDlg::Reset();
	TaskManager::Reset();
	Preferences::Reset();
	QuiverFile::ClearThumbnailCache();
	quiver_metrics_flush();
	
	g_application_quit(G_APPLICATION(g_pApp));
	delete this;	
}

gboolean Quiver::EventCloseRequest( GtkWindow *window, gpointer data )
{ (void)data;  (void)window; 
	if (m_QuiverImplPtr->CanClose())
	{
		if (!m_QuiverImplPtr->MaybeSaveModified(true))
		{
			/* Cancel - keep the window open. */
			return TRUE;
		}
		Close();
	}
	
	// don't send destroy signal
    return TRUE;
}
 


/*
gboolean Quiver::quiver_event_callback( GtkWidget *widget, GdkEvent *event, gpointer data )
{
	printf("got an event %d\n", event->type);	
	return TRUE;
}
*/
/**
 * constructor
 * 
 */
Quiver::Quiver(std::list<std::string> &images, bool bRecursive/* = false*/)
	: 	m_QuiverImplPtr(new QuiverImpl(this) ),
		m_bClosing(false),
		m_iIdleInitID(0),
		m_iCloseIdleID(0)
{
	m_QuiverImplPtr->m_bListImagesRecursive = bRecursive;
	m_QuiverImplPtr->m_listImages = images;
	Init();

}

void Quiver::Init()
{
	m_QuiverImplPtr->m_pBookmarkMenu = NULL;
	m_QuiverImplPtr->m_pExternalToolsMenu = NULL;

	m_QuiverImplPtr->m_bViewerMode = false;

	m_QuiverImplPtr->m_bSlideShowRestoreFromFS = false;
	m_QuiverImplPtr->m_bWasViewerModeBeforeSlideShow = false;
	m_QuiverImplPtr->m_bFilmStripVisibleBeforeFS = false;
	
	m_QuiverImplPtr->m_bInitialized = false;
	m_QuiverImplPtr->m_bTimeoutEventMotionNotifyRunning = false;
	m_QuiverImplPtr->m_bTimeoutEventMotionNotifyMouseMoved = false;
	
	m_QuiverImplPtr->m_iTimeoutMouseMotionNotify = 0;
	m_QuiverImplPtr->m_uiScreenInhibitCookie = 0;
	m_QuiverImplPtr->m_uiScreenAwakeRefCount = 0;

	m_QuiverImplPtr->m_WindowState = GDK_WINDOW_STATE_WITHDRAWN;

	//initialize
	PreferencesPtr prefsPtr = Preferences::GetInstance();
	prefsPtr->AddEventHandler(m_QuiverImplPtr->m_PreferencesEventHandler);
	
	m_QuiverImplPtr->m_BrowserPtr->AddEventHandler(m_QuiverImplPtr->m_BrowserEventHandler);
	m_QuiverImplPtr->m_ViewerPtr->AddEventHandler(m_QuiverImplPtr->m_ViewerEventHandler);

	/* Create the main window */
	m_QuiverImplPtr->m_pQuiverWindow = gtk_application_window_new (g_pApp);
	gtk_widget_set_name(m_QuiverImplPtr->m_pQuiverWindow,"Quiver Window");

	if (quiver_metrics_enabled())
	{
		GtkEventController* metric_keys = gtk_event_controller_key_new();
		gtk_event_controller_set_propagation_phase(metric_keys, GTK_PHASE_CAPTURE);
		gtk_widget_add_controller(m_QuiverImplPtr->m_pQuiverWindow, metric_keys);
		g_signal_connect(metric_keys, "key-pressed", G_CALLBACK(quiver_key_capture_cb), NULL);
	}

	m_QuiverImplPtr->m_pHeaderBar = gtk_header_bar_new();
	gtk_widget_set_name(m_QuiverImplPtr->m_pHeaderBar, "Quiver HeaderBar");
	gtk_header_bar_set_show_title_buttons(GTK_HEADER_BAR(m_QuiverImplPtr->m_pHeaderBar), TRUE);
	gtk_window_set_titlebar(GTK_WINDOW(m_QuiverImplPtr->m_pQuiverWindow), m_QuiverImplPtr->m_pHeaderBar);


	if (LoadSettings())
	{	
		//set the size and position of the window
		gtk_window_set_default_size (GTK_WINDOW(m_QuiverImplPtr->m_pQuiverWindow),m_QuiverImplPtr->m_iAppWidth,m_QuiverImplPtr->m_iAppHeight);

	}

	ApplyForceDarkTheme();
	
	std::string icon_file = quiver_get_resource_path("icons/48x48/quiver-icon-app.png");
	gchar *icon_path = g_strdup(icon_file.c_str());
	(void)icon_path;
	gtk_window_set_default_icon_name("quiver-icon-app");
	g_free(icon_path);	

	/* Set up GUI elements */

	/* Build GMenu-based menubar (GTK4 replacement for GtkMenuBar).  The menu
	 * skeleton and the live bookmark / external-tools placeholder menus are
	 * loaded from data/quiver-menus.ui inside RebuildMenubar(). */
	m_QuiverImplPtr->RebuildMenubar();

	/* GSimpleAction based action system (replaces GtkUIManager/GtkAction).
	 * Actions are registered here and their widgets bound with
	 * QuiverUtils::BindWidget() / BindToggleWidget() / BindRadioWidget(). */
	QuiverUtils::InitActions();
	ShortcutManager::GetInstance().Init();
	gtk_widget_insert_action_group(m_QuiverImplPtr->m_pQuiverWindow, "quiver",
		G_ACTION_GROUP(QuiverUtils::GetActionGroup()));
	QuiverUtils::AddAccelGroup(GTK_WINDOW(m_QuiverImplPtr->m_pQuiverWindow));

	/* Global simple actions */
	QuiverUtils::AddSimpleAction(ACTION_QUIVER_OPEN, "<Control>o", quiver_new_action_handler_cb, m_QuiverImplPtr.get());
	QuiverUtils::AddSimpleAction(ACTION_QUIVER_OPEN_FOLDER, "<Control>f", quiver_new_action_handler_cb, m_QuiverImplPtr.get());
	QuiverUtils::AddSimpleAction(ACTION_QUIVER_SAVE, "<Control>s", quiver_new_action_handler_cb, m_QuiverImplPtr.get());
	QuiverUtils::AddSimpleAction(ACTION_QUIVER_SAVE_AS, "", quiver_new_action_handler_cb, m_QuiverImplPtr.get());
	QuiverUtils::AddSimpleAction(ACTION_QUIVER_CLOSE, "<Control>q", quiver_new_action_handler_cb, m_QuiverImplPtr.get());
	QuiverUtils::AddSimpleAction(ACTION_QUIVER_ESCAPE, "Escape", quiver_new_action_handler_cb, m_QuiverImplPtr.get());
	QuiverUtils::AddSimpleAction(ACTION_QUIVER_PREFERENCES, "<Control>p", quiver_new_action_handler_cb, m_QuiverImplPtr.get());
	static const char *const uiModeActions[] = {
		ACTION_QUIVER_UI_MODE_BROWSER,
		ACTION_QUIVER_UI_MODE_VIEWER,
		ACTION_QUIVER_UI_MODE_MAP
	};
	static const gint uiModeValues[] = { 0, 1, 2 };
	QuiverUtils::AddRadioActions(uiModeActions, uiModeValues, 3, 0,
		quiver_new_action_handler_cb, m_QuiverImplPtr.get());
	QuiverUtils::AddSimpleAction(ACTION_QUIVER_GO_FOLDER_PARENT, "<Alt>Up", quiver_new_action_handler_cb, m_QuiverImplPtr.get());
	QuiverUtils::AddSimpleAction(ACTION_QUIVER_GO_FOLDER_NEXT, "<Shift><Alt>Right", quiver_new_action_handler_cb, m_QuiverImplPtr.get());
	QuiverUtils::AddSimpleAction(ACTION_QUIVER_GO_FOLDER_PREV, "<Shift><Alt>Left", quiver_new_action_handler_cb, m_QuiverImplPtr.get());
	QuiverUtils::AddSimpleAction(ACTION_QUIVER_BOOKMARKS_ADD, "<Control>d", quiver_new_action_handler_cb, m_QuiverImplPtr.get());
	QuiverUtils::AddSimpleAction(ACTION_QUIVER_BOOKMARKS_EDIT, "", quiver_new_action_handler_cb, m_QuiverImplPtr.get());
	QuiverUtils::AddSimpleAction(ACTION_QUIVER_ADJUST_DATE, "", quiver_new_action_handler_cb, m_QuiverImplPtr.get());
	QuiverUtils::AddSimpleAction(ACTION_QUIVER_COPY_METADATA, "<Shift><Control>c", quiver_new_action_handler_cb, m_QuiverImplPtr.get());
	QuiverUtils::AddSimpleAction(ACTION_QUIVER_PASTE_METADATA, "<Shift><Control>v", quiver_new_action_handler_cb, m_QuiverImplPtr.get());
	QuiverUtils::AddSimpleAction(ACTION_QUIVER_ORGANIZE, "", quiver_new_action_handler_cb, m_QuiverImplPtr.get());
	QuiverUtils::AddSimpleAction(ACTION_QUIVER_RENAME, "", quiver_new_action_handler_cb, m_QuiverImplPtr.get());
	QuiverUtils::AddSimpleAction(ACTION_QUIVER_QUICK_RENAME, "F2", quiver_new_action_handler_cb, m_QuiverImplPtr.get());
	QuiverUtils::AddSimpleAction(ACTION_QUIVER_EXTERNAL_TOOLS, "", quiver_new_action_handler_cb, m_QuiverImplPtr.get());
	QuiverUtils::AddSimpleAction(ACTION_QUIVER_TASK_MANAGER, "", quiver_new_action_handler_cb, m_QuiverImplPtr.get());
	QuiverUtils::AddSimpleAction(ACTION_QUIVER_ABOUT, "", quiver_new_action_handler_cb, m_QuiverImplPtr.get());

	/* Undo delete (Ctrl+Z): restores the most recent trashed batch. */
	QuiverUtils::AddSimpleAction(ACTION_QUIVER_UNDO_DELETE, "<Control>z", quiver_new_action_handler_cb, m_QuiverImplPtr.get());
	/* Parameterised variant for the "Recent Deletions" menu: uint32 target =
	 * undo-stack position (0 = newest) of the batch to restore. */
	{
		GSimpleAction *undoN = g_simple_action_new(ACTION_QUIVER_UNDO_DELETE_N, G_VARIANT_TYPE_UINT32);
		g_signal_connect(undoN, "activate",
			G_CALLBACK(+[](GSimpleAction*, GVariant *parameter, gpointer user_data) {
				if (NULL != parameter)
				{
					QuiverImpl *p = (QuiverImpl*)user_data;
					p->OnUndoDeleteAt(g_variant_get_uint32(parameter));
				}
			}), m_QuiverImplPtr.get());
		QuiverUtils::AddAction(G_ACTION(undoN));
	}

	/* Keep the undo toast + "Recent Deletions" menu in sync with the stack. */
	QuiverFileOps::SetTrashUndoChangedCallback(quiver_trash_undo_changed_cb, m_QuiverImplPtr.get());

	/* Track single-item restores so the toast can offer "take me there". */
	QuiverFileOps::SetTrashRestoredChangedCallback(quiver_trash_restored_changed_cb, m_QuiverImplPtr.get());

	/* Open a recently-viewed item: parameterised by the item's URI. */
	{
		GSimpleAction *recentAct = g_simple_action_new(ACTION_QUIVER_OPEN_RECENT, G_VARIANT_TYPE_STRING);
		g_signal_connect(recentAct, "activate",
			G_CALLBACK(+[](GSimpleAction*, GVariant *parameter, gpointer user_data) {
				if (NULL != parameter)
				{
					QuiverImpl *p = (QuiverImpl*)user_data;
					p->OnOpenRecent(g_variant_get_string(parameter, NULL));
				}
			}), m_QuiverImplPtr.get());
		QuiverUtils::AddAction(G_ACTION(recentAct));
	}

	/* Track new folder undo */
	QuiverFileOps::SetNewFolderUndoCallback(quiver_new_folder_undo_cb, m_QuiverImplPtr.get());

	/* Global toggle actions */
	QuiverUtils::AddToggleAction(ACTION_QUIVER_FULLSCREEN, "f", FALSE, quiver_new_action_handler_cb, m_QuiverImplPtr.get());
	QuiverUtils::AddToggleAction(ACTION_QUIVER_SLIDESHOW, "s", FALSE, quiver_new_action_handler_cb, m_QuiverImplPtr.get());
	QuiverUtils::AddToggleAction(ACTION_QUIVER_VIEW_MENUBAR, "<Control><Shift>M",
		prefsPtr->GetBoolean(QUIVER_PREFS_APP, QUIVER_PREFS_APP_MENUBAR_SHOW, true), quiver_new_action_handler_cb, m_QuiverImplPtr.get());
	QuiverUtils::AddToggleAction(ACTION_QUIVER_VIEW_TOOLBAR_MAIN, "<Control><Shift>T",
		prefsPtr->GetBoolean(QUIVER_PREFS_APP, QUIVER_PREFS_APP_TOOLBAR_SHOW, true), quiver_new_action_handler_cb, m_QuiverImplPtr.get());
	QuiverUtils::AddToggleAction(ACTION_QUIVER_VIEW_STATUSBAR, "<Control><Shift>S",
		prefsPtr->GetBoolean(QUIVER_PREFS_APP, QUIVER_PREFS_APP_STATUSBAR_SHOW, true), quiver_new_action_handler_cb, m_QuiverImplPtr.get());
	QuiverUtils::AddToggleAction(ACTION_QUIVER_VIEW_PROPERTIES, "<Alt>Return", FALSE, quiver_new_action_handler_cb, m_QuiverImplPtr.get());
	QuiverUtils::AddToggleAction(ACTION_QUIVER_SORT_DESCENDING, "",
		prefsPtr->GetBoolean(QUIVER_PREFS_APP, QUIVER_PREFS_APP_SORT_REVERSED, false), quiver_new_action_handler_cb, m_QuiverImplPtr.get());

	/* Sort order radio actions */
	const gchar *sort_names[] = {
		ACTION_QUIVER_SORT_BY_NAME,
		ACTION_QUIVER_SORT_BY_NAME_NATURAL,
		ACTION_QUIVER_SORT_BY_DATE,
		ACTION_QUIVER_SORT_BY_DATE_MODIFIED,
		ACTION_QUIVER_SORT_BY_FILE_SIZE,
		ACTION_QUIVER_SORT_BY_RANDOM };
	gint sort_values[] = {
		ImageList::SORT_BY_FILENAME,
		ImageList::SORT_BY_FILENAME_NATURAL,
		ImageList::SORT_BY_DATE,
		ImageList::SORT_BY_DATE_MODIFIED,
		ImageList::SORT_BY_FILE_SIZE,
		ImageList::SORT_BY_RANDOM };
	QuiverUtils::AddRadioActions(sort_names, sort_values, G_N_ELEMENTS(sort_names),
		prefsPtr->GetInteger(QUIVER_PREFS_APP, QUIVER_PREFS_APP_SORT_BY, ImageList::SORT_BY_FILENAME_NATURAL),
		quiver_new_action_handler_cb, m_QuiverImplPtr.get());

	/* Register the browser and viewer actions */
	m_QuiverImplPtr->m_BrowserPtr->RegisterActions();
	m_QuiverImplPtr->m_ViewerPtr->RegisterActions();

	/* Build the toolbar from data/quiver-toolbar.ui (JSON/XML UI file).  It is
	 * a plain GtkBox whose widgets bind to GSimpleActions via action-name, and
	 * is grouped into shared / browser-only / viewer-only boxes so the boxes
	 * can be shown or hidden when the UI mode changes. */
	QuiverImpl::CreateToolbarButtons(m_QuiverImplPtr.get());

	/* Move toolbar items to the headerbar (start side) */
	gtk_header_bar_pack_start(GTK_HEADER_BAR(m_QuiverImplPtr->m_pHeaderBar), m_QuiverImplPtr->m_pToolbar);

	/* Create preferences button with gear icon */
	m_QuiverImplPtr->m_pPrefButton = gtk_button_new_from_icon_name("preferences-system-symbolic");
	gtk_widget_set_name(m_QuiverImplPtr->m_pPrefButton, "Quiver Preferences Button");
	gtk_actionable_set_action_name(GTK_ACTIONABLE(m_QuiverImplPtr->m_pPrefButton), "quiver.Preferences");
	std::string pref_tip = ShortcutManager::GetInstance().GetTooltipForAction("Preferences", "Preferences");
	gtk_widget_set_tooltip_text(m_QuiverImplPtr->m_pPrefButton, pref_tip.c_str());
	gtk_widget_set_focus_on_click(m_QuiverImplPtr->m_pPrefButton, FALSE);
	gtk_widget_set_focusable(m_QuiverImplPtr->m_pPrefButton, FALSE);

	/* Pack headerbar end items: hamburger menu button at far right, preferences
	 * gear to its left, and the "Recently Viewed" button to the left of the
	 * preferences button (pack_end inserts each new widget further inward). */
	gtk_header_bar_pack_end(GTK_HEADER_BAR(m_QuiverImplPtr->m_pHeaderBar), m_QuiverImplPtr->m_pMenuButton);
	gtk_header_bar_pack_end(GTK_HEADER_BAR(m_QuiverImplPtr->m_pHeaderBar), m_QuiverImplPtr->m_pPrefButton);
	if (m_QuiverImplPtr->m_pToolbarRecentBtn)
	{
		gtk_header_bar_pack_end(GTK_HEADER_BAR(m_QuiverImplPtr->m_pHeaderBar),
			m_QuiverImplPtr->m_pToolbarRecentBtn);
	}

	/* Give the browser the headerbar so it can insert its thumb-size widget at the end */
	m_QuiverImplPtr->m_BrowserPtr->SetToolbar(m_QuiverImplPtr->m_pHeaderBar);

	m_QuiverImplPtr->m_BrowserPtr->SetStatusbar(m_QuiverImplPtr->m_StatusbarPtr);
	m_QuiverImplPtr->m_ViewerPtr->SetStatusbar(m_QuiverImplPtr->m_StatusbarPtr);

	m_QuiverImplPtr->m_pBuilder = NULL;

    g_signal_connect (G_OBJECT (m_QuiverImplPtr->m_pQuiverWindow), "close-request",
    			G_CALLBACK (Quiver::event_close_request), this);

	/* Track fullscreen state via the notify signal on the 'fullscreened' property */
	g_signal_connect (G_OBJECT (m_QuiverImplPtr->m_pQuiverWindow), "notify::fullscreened",
				G_CALLBACK (event_window_state), m_QuiverImplPtr.get());
				
			


	/* the layout for the gui is as follows:
	 * 
	 * gtkwinodw
	 * -> vbox
	 *   -> menubar
	 *   -> toolbar
	 *   -> hpaned (main gui area)
	 *     -> hbox
	 *       -> browser  ( browser xor viewer visible at any given time)
	 *       -> viewer 
	 *     -> notebook  for image properties (file,exif,db)
	 *   -> status bar
	 */
	GtkWidget* statusbar;
	GtkWidget* vbox;

	GtkWidget* hbox_browser_viewer_container;
	
	vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL,0);
	m_QuiverImplPtr->m_pHPanedMainArea = gtk_paned_new(GTK_ORIENTATION_HORIZONTAL);
	gtk_widget_set_name(m_QuiverImplPtr->m_pHPanedMainArea,"Quiver hpaned");
	// let the main (browser + viewer) area fill the window vertically instead of
	// leaving empty space that the status bar appears to absorb.
	gtk_widget_set_hexpand(m_QuiverImplPtr->m_pHPanedMainArea, TRUE);
	gtk_widget_set_vexpand(m_QuiverImplPtr->m_pHPanedMainArea, TRUE);
	
	hbox_browser_viewer_container = gtk_box_new(GTK_ORIENTATION_HORIZONTAL,0);
	gtk_widget_set_name(hbox_browser_viewer_container,"Quiver hbox 1");
	// let the browser+viewer container fill the paned's start child area, and
	// pass the extra space through to its (already expanding) children.
	gtk_widget_set_hexpand(hbox_browser_viewer_container, TRUE);
	gtk_widget_set_vexpand(hbox_browser_viewer_container, TRUE);
	
	/* The property view is already a notebook (Summary/EXIF/XMP/IPTC/Video),
	 * so use it directly as the side pane instead of wrapping it in a
	 * single "Properties" tab.  This has to happen before
	 * ToggleActionSetActive() below, which activates the action and
	 * synchronously runs OnShowProperties() on the pane widget. */
	m_QuiverImplPtr->m_pNBProperties = m_QuiverImplPtr->m_PropertyView.GetWidget();
	gtk_widget_set_hexpand(m_QuiverImplPtr->m_pNBProperties, TRUE);
	gtk_widget_set_vexpand(m_QuiverImplPtr->m_pNBProperties, TRUE);
	gtk_notebook_popup_enable(GTK_NOTEBOOK(m_QuiverImplPtr->m_pNBProperties));
	gtk_notebook_set_scrollable(GTK_NOTEBOOK(m_QuiverImplPtr->m_pNBProperties), TRUE);

	bool prefs_show = prefsPtr->GetBoolean(QUIVER_PREFS_APP,QUIVER_PREFS_APP_PROPS_SHOW);

	QuiverUtils::ToggleActionSetActive(ACTION_QUIVER_VIEW_PROPERTIES, prefs_show);

	{
		int sortby = prefsPtr->GetInteger(QUIVER_PREFS_APP,QUIVER_PREFS_APP_SORT_BY,ImageList::SORT_BY_FILENAME_NATURAL);
		if (sortby < ImageList::SORT_BY_FILENAME || sortby > ImageList::SORT_BY_RANDOM)
		{
			sortby = ImageList::SORT_BY_FILENAME_NATURAL;
		}
		QuiverUtils::SetRadioActionCurrent(ACTION_QUIVER_SORT_BY_NAME_NATURAL, sortby);

		bool bDec = prefsPtr->GetBoolean(QUIVER_PREFS_APP,QUIVER_PREFS_APP_SORT_REVERSED,false);
		QuiverUtils::ToggleActionSetActive(ACTION_QUIVER_SORT_DESCENDING, bDec);

		m_QuiverImplPtr->m_ImageListPtr->Sort((ImageList::SortBy)sortby, !bDec, false);
	}

	/* ToggleActionSetActive() only acts when the state actually changes, so
	 * re-apply the preference to cover a stored value matching the current
	 * state. */
	gtk_widget_set_visible(m_QuiverImplPtr->m_pNBProperties, prefs_show);
	
	// statusbar
	statusbar =  m_QuiverImplPtr->m_StatusbarPtr->GetWidget();
	gtk_widget_set_visible(statusbar, FALSE);

	prefs_show = prefsPtr->GetBoolean(QUIVER_PREFS_APP,QUIVER_PREFS_APP_STATUSBAR_SHOW, true);
	if (prefs_show)
	{
		gtk_widget_set_visible(statusbar, TRUE);
	}
	QuiverUtils::ToggleActionSetActive(ACTION_QUIVER_VIEW_STATUSBAR, prefs_show);

	// undo-delete toast: a floating pill pinned to the top-right of the
	// browser icon view (browser mode) or the viewer image view (viewer
	// mode).  It is reparented between the two mode overlays on show / mode
	// switch (see ParentUndoToast()).
	{
		static GtkCssProvider *sCssProvider = NULL;
		if (NULL == sCssProvider)
		{
			sCssProvider = gtk_css_provider_new();
			gtk_css_provider_load_from_string(sCssProvider,
				".quiver-undo-toast {"
				"  background-color: rgba(25, 25, 25, 0.94);"
				"  border-radius: 9999px;"
				"  padding: 4px 14px;"
				"  box-shadow: 0 4px 16px rgba(0, 0, 0, 0.4);"
				"}"
				".quiver-undo-toast label { color: #ffffff; }"
				".quiver-undo-toast image { color: #f5c211; margin-right: 2px; }"
				".quiver-undo-toast button { border-radius: 9999px; }"
				"popover.menu separator {"
				"  min-height: 1px;"
				"  background-color: alpha(currentColor, 0.15);"
				"  margin-top: 6px;"
				"  margin-bottom: 6px;"
				"}"
				".browser-loading-hud {"
				"  background-color: rgba(30, 30, 30, 0.85);"
				"  border-radius: 10px;"
				"  padding: 8px 16px;"
				"  box-shadow: 0 4px 16px rgba(0, 0, 0, 0.4);"
				"}"
				".browser-loading-hud label {"
				"  color: #ffffff;"
				"  font-size: 12px;"
				"  font-weight: 500;"
				"}"
				".browser-loading-hud progressbar trough {"
				"  min-height: 6px;"
				"  border-radius: 3px;"
				"  background-color: rgba(255, 255, 255, 0.2);"
				"}"
				".browser-loading-hud progressbar progress {"
				"  min-height: 6px;"
				"  border-radius: 3px;"
				"}"
				/* Thumbnail slider HUD overlay bubble */
				".thumb-sizer-popover contents {"
				"  background-color: rgba(25, 25, 25, 0.95);"
				"  color: #ffffff;"
				"  border-radius: 10px;"
				"  padding: 3px 10px;"
				"  box-shadow: 0 2px 6px rgba(0, 0, 0, 0.4);"
				"}"
				".thumb-sizer-popover arrow {"
				"  background: rgba(25, 25, 25, 0.95);"
				"}"
				".thumb-sizer-readout {"
				"  color: #ffffff;"
				"  font-weight: 500;"
				"}"
				/* Video seek progress HUD overlay bubble */
				".play-progress-popover contents {"
				"  background-color: rgba(25, 25, 25, 0.95);"
				"  color: #ffffff;"
				"  border-radius: 10px;"
				"  padding: 3px 10px;"
				"  box-shadow: 0 2px 6px rgba(0, 0, 0, 0.4);"
				"}"
				".play-progress-popover arrow {"
				"  background: rgba(25, 25, 25, 0.95);"
				"}"
				".play-progress-readout {"
				"  color: #ffffff;"
				"  font-weight: 500;"
				"}");
			gtk_style_context_add_provider_for_display(
				gdk_display_get_default(), GTK_STYLE_PROVIDER(sCssProvider),
				GTK_STYLE_PROVIDER_PRIORITY_USER);
			/* sCssProvider stays alive for the process lifetime. */
		}
	}

	m_QuiverImplPtr->m_pUndoPopupAnchorBrowser = m_QuiverImplPtr->m_BrowserPtr->GetIconViewOverlay();
	m_QuiverImplPtr->m_pUndoPopupAnchorViewer = m_QuiverImplPtr->m_ViewerPtr->GetOverlay();

	m_QuiverImplPtr->m_pUndoToast = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	/* The toast is reparented between the browser and viewer overlays
	 * (ParentUndoToast()); gtk_widget_unparent() drops the parent's reference,
	 * so hold an application-owned reference to keep the widget alive across
	 * mode switches and release it in the destructor. */
	g_object_ref_sink(m_QuiverImplPtr->m_pUndoToast);
	gtk_widget_add_css_class(m_QuiverImplPtr->m_pUndoToast, "quiver-undo-toast");
	gtk_widget_set_margin_top(m_QuiverImplPtr->m_pUndoToast, 12);
	gtk_widget_set_margin_end(m_QuiverImplPtr->m_pUndoToast, 16);
	gtk_widget_set_margin_start(m_QuiverImplPtr->m_pUndoToast, 12);
	gtk_widget_set_visible(m_QuiverImplPtr->m_pUndoToast, FALSE);

	m_QuiverImplPtr->m_pUndoIcon = gtk_image_new();
	gtk_widget_set_margin_start(m_QuiverImplPtr->m_pUndoIcon, 6);
	gtk_widget_set_visible(m_QuiverImplPtr->m_pUndoIcon, FALSE);
	gtk_box_append(GTK_BOX(m_QuiverImplPtr->m_pUndoToast), m_QuiverImplPtr->m_pUndoIcon);

	m_QuiverImplPtr->m_pUndoLabel = gtk_label_new("");
	gtk_label_set_ellipsize(GTK_LABEL(m_QuiverImplPtr->m_pUndoLabel), PANGO_ELLIPSIZE_END);
	gtk_label_set_max_width_chars(GTK_LABEL(m_QuiverImplPtr->m_pUndoLabel), 48);
	gtk_widget_set_margin_top(m_QuiverImplPtr->m_pUndoLabel, 6);
	gtk_widget_set_margin_bottom(m_QuiverImplPtr->m_pUndoLabel, 6);
	gtk_widget_set_margin_start(m_QuiverImplPtr->m_pUndoLabel, 6);
	gtk_widget_set_margin_end(m_QuiverImplPtr->m_pUndoLabel, 8);
	gtk_box_append(GTK_BOX(m_QuiverImplPtr->m_pUndoToast), m_QuiverImplPtr->m_pUndoLabel);

	m_QuiverImplPtr->m_pUndoButton = gtk_button_new_with_label("Undo");
	/* GTK4 dropped GtkWidget button action hooks; forward the click manually. */
	g_signal_connect(m_QuiverImplPtr->m_pUndoButton, "clicked",
		G_CALLBACK(+[](GtkButton*, gpointer) {
			g_action_group_activate_action(
				G_ACTION_GROUP(QuiverUtils::GetActionGroup()), ACTION_QUIVER_UNDO_DELETE, NULL);
		}), NULL);
	gtk_widget_set_margin_top(m_QuiverImplPtr->m_pUndoButton, 4);
	gtk_widget_set_margin_bottom(m_QuiverImplPtr->m_pUndoButton, 4);
	gtk_widget_set_margin_end(m_QuiverImplPtr->m_pUndoButton, 6);
	gtk_box_append(GTK_BOX(m_QuiverImplPtr->m_pUndoToast), m_QuiverImplPtr->m_pUndoButton);

	/* "Take me there": jump to the restored item's folder in the browser. */
	m_QuiverImplPtr->m_pUndoShowButton = gtk_button_new_with_label("Take Me There");
	g_signal_connect(m_QuiverImplPtr->m_pUndoShowButton, "clicked",
		G_CALLBACK(+[](GtkButton*, gpointer user_data) {
			((QuiverImpl*)user_data)->TakeMeToRestored();
		}), m_QuiverImplPtr.get());
	gtk_widget_set_margin_top(m_QuiverImplPtr->m_pUndoShowButton, 4);
	gtk_widget_set_margin_bottom(m_QuiverImplPtr->m_pUndoShowButton, 4);
	gtk_widget_set_margin_end(m_QuiverImplPtr->m_pUndoShowButton, 6);
	gtk_widget_set_visible(m_QuiverImplPtr->m_pUndoShowButton, FALSE);
	gtk_box_append(GTK_BOX(m_QuiverImplPtr->m_pUndoToast), m_QuiverImplPtr->m_pUndoShowButton);

	/* Hovering the toast pauses its auto-dismiss so the message (and the
	 * Undo / Take Me There button) stays visible until the pointer leaves. */
	{
		GtkEventController *toast_hover = gtk_event_controller_motion_new();
		g_signal_connect(toast_hover, "enter",
			G_CALLBACK(+[](GtkEventController*, double, double, gpointer d) {
				QuiverImpl *p = (QuiverImpl*)d;
				p->m_bUndoToastHover = true;
				if (0 != p->m_iUndoToastTimer)
				{
					g_source_remove(p->m_iUndoToastTimer);
					p->m_iUndoToastTimer = 0;
				}
			}), m_QuiverImplPtr.get());
		g_signal_connect(toast_hover, "leave",
			G_CALLBACK(+[](GtkEventController*, gpointer d) {
				QuiverImpl *p = (QuiverImpl*)d;
				p->m_bUndoToastHover = false;
				/* Only re-arm while the toast is still up. */
				if (0 == p->m_iUndoToastTimer &&
					gtk_widget_get_visible(p->m_pUndoToast))
				{
					p->m_iUndoToastTimer =
						g_timeout_add(p->m_bToastCentered ? 4000 : 6000, QuiverImpl::TrashToastTimeout, p);
				}
			}), m_QuiverImplPtr.get());
		gtk_widget_add_controller(m_QuiverImplPtr->m_pUndoToast, toast_hover);
	}

	/* Start anchored over the browser icon view (the initial mode). */
	m_QuiverImplPtr->ParentUndoToast();
	QuiverUtils::SetHUDToastCallback(+[](const char* message, const char* icon_name, int timeout_ms, gpointer user_data) {
		QuiverImpl* p = (QuiverImpl*)user_data;
		if (p)
		{
			p->ShowHUDToast(message, icon_name, timeout_ms);
		}
	}, m_QuiverImplPtr.get());

	// menubar / hamburger menu button
	prefs_show = prefsPtr->GetBoolean(QUIVER_PREFS_APP,QUIVER_PREFS_APP_MENUBAR_SHOW, true);
	if (prefs_show)
	{
		gtk_widget_set_visible(m_QuiverImplPtr->m_pMenuButton, TRUE);
	}
	else
	{
		gtk_widget_set_visible(m_QuiverImplPtr->m_pMenuButton, FALSE);
	}
	QuiverUtils::ToggleActionSetActive(ACTION_QUIVER_VIEW_MENUBAR, prefs_show);
	
	// toolbar
	prefs_show = prefsPtr->GetBoolean(QUIVER_PREFS_APP,QUIVER_PREFS_APP_TOOLBAR_SHOW, true);
	if (prefs_show)
	{
		gtk_widget_set_visible(m_QuiverImplPtr->m_pToolbar, TRUE);
	}
	else
	{
		gtk_widget_set_visible(m_QuiverImplPtr->m_pToolbar, FALSE);
	}
	QuiverUtils::ToggleActionSetActive(ACTION_QUIVER_VIEW_TOOLBAR_MAIN, prefs_show);

	// FIXME: context menu
	// GtkWidget *context_menu = ... 

	// pack the browser and viewer area
	GtkWidget* browser_widget = m_QuiverImplPtr->m_BrowserPtr->GetWidget();
	GtkWidget* viewer_widget = m_QuiverImplPtr->m_ViewerPtr->GetWidget();
	gtk_widget_set_hexpand(browser_widget, TRUE);
	gtk_widget_set_vexpand(browser_widget, TRUE);
	gtk_widget_set_hexpand(viewer_widget, TRUE);
	gtk_widget_set_vexpand(viewer_widget, TRUE);
	gtk_box_append (GTK_BOX (hbox_browser_viewer_container), browser_widget);
	gtk_box_append (GTK_BOX (hbox_browser_viewer_container), viewer_widget);

	/* Map mode replaces the browser's icon-grid area.  Created here (after
	 * GTK/Shumate are up) and wired to this QuiverImpl. */
	m_QuiverImplPtr->m_MapViewPtr.reset(new QuiverMapView());
	GtkWidget* map_widget = m_QuiverImplPtr->m_MapViewPtr->GetWidget();
	gtk_widget_set_hexpand(map_widget, TRUE);
	gtk_widget_set_vexpand(map_widget, TRUE);
	m_QuiverImplPtr->m_MapViewPtr->SetSelectCallback(
		[m_QuiverImplPtr = m_QuiverImplPtr.get()](const std::string& uri) {
			if (m_QuiverImplPtr->m_ImageListPtr &&
				m_QuiverImplPtr->m_ImageListPtr->SetCurrentFile(uri))
			{
				m_QuiverImplPtr->m_pQuiver->ImageChanged();
			}
		});
	m_QuiverImplPtr->m_MapViewPtr->SetActivateCallback(
		[m_QuiverImplPtr = m_QuiverImplPtr.get()](const std::string& uri) {
			if (!uri.empty() && m_QuiverImplPtr->m_ImageListPtr)
				m_QuiverImplPtr->m_ImageListPtr->SetCurrentFile(uri);
			m_QuiverImplPtr->m_pQuiver->ShowViewer();
		});
	m_QuiverImplPtr->m_MapViewPtr->SetRegionFilterCallback(
		[m_QuiverImplPtr = m_QuiverImplPtr.get()](double latTop, double lonLeft,
			double latBottom, double lonRight) {
			m_QuiverImplPtr->ApplyRegionFilter(latTop, lonLeft, latBottom, lonRight);
		});
	m_QuiverImplPtr->m_MapViewPtr->SetMetadataProgressCallback(
		[m_QuiverImplPtr = m_QuiverImplPtr.get()](std::size_t done,
			std::size_t total) {
			m_QuiverImplPtr->m_MetadataDone = done;
			m_QuiverImplPtr->m_MetadataTotal = total;
			if (0 == total)
			{
				/* A new scan replaces the previous one.  Hide its progress
				 * instead of leaving the old list's fraction on screen until
				 * the replacement reports its first batch. */
				if (m_QuiverImplPtr->m_BrowserPtr)
					m_QuiverImplPtr->m_BrowserPtr->HideMetadataProgress();
				m_QuiverImplPtr->UpdateFilterButtonState();
				return;
			}
			const bool metadataFilters = m_QuiverImplPtr->m_FilterState.dateActive ||
				m_QuiverImplPtr->m_FilterState.gps !=
					ImageFilterState::GpsFilter::Any;
			if (m_QuiverImplPtr->m_BrowserPtr &&
				(!m_QuiverImplPtr->m_bMetadataReady || metadataFilters))
			{
				char text[128];
				g_snprintf(text, sizeof(text),
					"Indexing dates and GPS… %zu/%zu", done, total);
				const double fraction = total > 0
					? (double)done / (double)total : -1.0;
				m_QuiverImplPtr->m_BrowserPtr->ShowMetadataProgress(text,
					fraction);
			}
			m_QuiverImplPtr->UpdateFilterButtonState();
		});
	m_QuiverImplPtr->m_MapViewPtr->SetMetadataReadyCallback(
		[m_QuiverImplPtr = m_QuiverImplPtr.get()](bool ready) {
			if (ready && m_QuiverImplPtr->m_bImageListLoadInProgress)
			{
				MAP_DEBUG("MetadataReady deferred while image list load is in progress\n");
				return;
			}
			if (ready)
			{
				const bool wasReady = m_QuiverImplPtr->m_bMetadataReady;
				m_QuiverImplPtr->m_bMetadataReady = true;
				const bool metadataFilters = m_QuiverImplPtr->m_FilterState.dateActive ||
					m_QuiverImplPtr->m_FilterState.gps !=
						ImageFilterState::GpsFilter::Any;
				MAP_DEBUG("MetadataReady wasReady=%d metadataFilters=%d "
					"dirty=%d area=%d base=%u browser=%u\n",
					wasReady ? 1 : 0, metadataFilters ? 1 : 0,
					m_QuiverImplPtr->m_bMetadataFiltersDirty ? 1 : 0,
					m_QuiverImplPtr->m_FilterState.area.active ? 1 : 0,
					m_QuiverImplPtr->m_BaseListFilter
						? m_QuiverImplPtr->m_BaseListFilter->GetSize() : 0u,
					m_QuiverImplPtr->m_BrowserListFilter
						? m_QuiverImplPtr->m_BrowserListFilter->GetSize() : 0u);
				if (metadataFilters &&
					(!wasReady || m_QuiverImplPtr->m_bMetadataFiltersDirty))
				{
					m_QuiverImplPtr->ApplyFilters();
				}
				else if (!wasReady &&
					m_QuiverImplPtr->m_FilterState.area.active)
				{
					/* The metadata pass has just finished resolving GPS for
					 * this list.  Re-evaluate the region predicate now: when
					 * the viewport filter was applied while metadata was
					 * still loading, the cached-GPS-only predicate matched
					 * nothing and the statusbar stuck at "0 of 0" until the
					 * map was moved again.  Do not repeat this for later map
					 * index refreshes: rebuilding the predicates resets the
					 * filtered selection. */
					m_QuiverImplPtr->UpdateSpatialFilters();
				}
				m_QuiverImplPtr->m_bMetadataFiltersDirty = false;
				MAP_DEBUG("MetadataReady done base=%u browser=%u active=%u\n",
					m_QuiverImplPtr->m_BaseListFilter
						? m_QuiverImplPtr->m_BaseListFilter->GetSize() : 0u,
					m_QuiverImplPtr->m_BrowserListFilter
						? m_QuiverImplPtr->m_BrowserListFilter->GetSize() : 0u,
					m_QuiverImplPtr->GetActiveImageListView()
						? m_QuiverImplPtr->GetActiveImageListView()->GetSize() : 0u);
				if (m_QuiverImplPtr->m_BrowserPtr)
					m_QuiverImplPtr->m_BrowserPtr->HideMetadataProgress();
			}
			m_QuiverImplPtr->UpdateFilterButtonState();
		});
	/* The map is a browsing mode, so it shares the browser's icon-grid area
	 * and leaves the folder tree/bookmarks visible for navigation. */
	m_QuiverImplPtr->m_BrowserPtr->SetMapWidget(map_widget);

	// pack the hpaned (main gui area)
	gtk_paned_set_start_child(GTK_PANED(m_QuiverImplPtr->m_pHPanedMainArea), hbox_browser_viewer_container);
	gtk_paned_set_end_child(GTK_PANED(m_QuiverImplPtr->m_pHPanedMainArea), m_QuiverImplPtr->m_pNBProperties);
	gtk_paned_set_resize_start_child(GTK_PANED(m_QuiverImplPtr->m_pHPanedMainArea), TRUE);
	gtk_paned_set_resize_end_child(GTK_PANED(m_QuiverImplPtr->m_pHPanedMainArea), FALSE);
	gtk_paned_set_shrink_start_child(GTK_PANED(m_QuiverImplPtr->m_pHPanedMainArea), TRUE);
	gtk_paned_set_shrink_end_child(GTK_PANED(m_QuiverImplPtr->m_pHPanedMainArea), FALSE);

	gtk_widget_set_size_request(m_QuiverImplPtr->m_pNBProperties, 180, -1);

	int hpaned_pos = prefsPtr->GetInteger(QUIVER_PREFS_APP,QUIVER_PREFS_APP_HPANE_POS, 0);
	if (hpaned_pos <= 50 || hpaned_pos >= m_QuiverImplPtr->m_iAppWidth - 50)
	{
		hpaned_pos = m_QuiverImplPtr->m_iAppWidth > 400 ? m_QuiverImplPtr->m_iAppWidth - 300 : m_QuiverImplPtr->m_iAppWidth / 2;
	}
	gtk_paned_set_position(GTK_PANED(m_QuiverImplPtr->m_pHPanedMainArea),hpaned_pos);

	// pack the main gui area with the rest of the gui components
	gtk_box_append (GTK_BOX (vbox), m_QuiverImplPtr->m_pHPanedMainArea);
	gtk_box_append (GTK_BOX (vbox), statusbar);

	// add the gui elements to the main window
	gtk_window_set_child (GTK_WINDOW (m_QuiverImplPtr->m_pQuiverWindow), vbox);

	m_iIdleInitID = g_idle_add(idle_quiver_init,this);
	
	gtk_widget_set_visible (GTK_WIDGET(m_QuiverImplPtr->m_pQuiverWindow), TRUE);

	quiver_metrics_start_stall_watchdog(10, 50);

	//test adding a custom item to the menu
	m_QuiverImplPtr->LoadExternalTools();

	m_QuiverImplPtr->LoadBookmarks();

	bool bStartFS =
	   prefsPtr->GetBoolean(QUIVER_PREFS_APP,QUIVER_PREFS_APP_START_FULLSCREEN, false);

	if (bStartFS)
	{
		OnFullScreen();
	}


}


Quiver::~Quiver()
{
	if (0 != m_iIdleInitID)
	{
		g_source_remove(m_iIdleInitID);
		m_iIdleInitID = 0;
	}
	if (0 != m_iCloseIdleID)
	{
		g_source_remove(m_iCloseIdleID);
		m_iCloseIdleID = 0;
	}

	/* drop the temp copies staged for non-local URIs (trash:///) */
}

bool Quiver::LoadSettings()
{
	string gtk_rc = g_szConfigDir + string("/gtkrc");
	
	// load the user's theme overrides (gtk_rc_parse is deprecated, so use a CSS provider)
	if (g_file_test (gtk_rc.c_str(), G_FILE_TEST_EXISTS))
	{
		GtkCssProvider* cssProvider = gtk_css_provider_new();
		gtk_css_provider_load_from_path (cssProvider, gtk_rc.c_str());
		gtk_style_context_add_provider_for_display (gdk_display_get_default (),
			GTK_STYLE_PROVIDER (cssProvider), GTK_STYLE_PROVIDER_PRIORITY_USER);
		g_object_unref (cssProvider);
	}

	string strAccelMap = g_szConfigDir + string("/quiver_keys.map");	
	(void)strAccelMap;

	PreferencesPtr prefsPtr = Preferences::GetInstance();

	GdkMonitor *monitor = NULL;
	{
		GdkDisplay *display = gdk_display_get_default();
		GListModel *monitors = gdk_display_get_monitors(display);
		if (g_list_model_get_n_items(monitors) > 0)
		{
			monitor = GDK_MONITOR(g_list_model_get_item(monitors, 0));
		}
	}
	GdkRectangle screen_geom = {0, 0, 800, 600};
	if (monitor) {
		gdk_monitor_get_geometry(monitor, &screen_geom);
	}

	m_QuiverImplPtr->m_iAppX      = prefsPtr->GetInteger(QUIVER_PREFS_APP,QUIVER_PREFS_APP_LEFT, screen_geom.width/4);
	m_QuiverImplPtr->m_iAppY      = prefsPtr->GetInteger(QUIVER_PREFS_APP,QUIVER_PREFS_APP_TOP, screen_geom.height/4);
	m_QuiverImplPtr->m_iAppWidth  = prefsPtr->GetInteger(QUIVER_PREFS_APP,QUIVER_PREFS_APP_WIDTH, screen_geom.width/2);
	m_QuiverImplPtr->m_iAppHeight = prefsPtr->GetInteger(QUIVER_PREFS_APP,QUIVER_PREFS_APP_HEIGHT, screen_geom.height/2);
	
	return (m_QuiverImplPtr->m_iAppWidth && m_QuiverImplPtr->m_iAppHeight);
}

void Quiver::ApplyForceDarkTheme()
{
	GdkDisplay *display = gdk_display_get_default();
	if (display == NULL)
		return;

	GtkSettings *settings = gtk_settings_get_for_display(display);
	if (settings == NULL)
		return;

	PreferencesPtr prefsPtr = Preferences::GetInstance();
	bool bForceDark = prefsPtr->GetBoolean(QUIVER_PREFS_APP, QUIVER_PREFS_APP_FORCE_DARK_THEME, false);

	if (g_object_class_find_property(G_OBJECT_GET_CLASS(settings), "gtk-interface-color-scheme"))
	{
		gtk_settings_reset_property(settings, "gtk-application-prefer-dark-theme");
		if (bForceDark)
		{
#if GTK_CHECK_VERSION(4, 20, 0)
			g_object_set(settings, "gtk-interface-color-scheme", GTK_INTERFACE_COLOR_SCHEME_DARK, NULL);
#else
			g_object_set(settings, "gtk-interface-color-scheme", 2, NULL);
#endif
		}
		else
		{
			gtk_settings_reset_property(settings, "gtk-interface-color-scheme");
		}
	}
	else
	{
		g_object_set(settings, "gtk-application-prefer-dark-theme", bForceDark, NULL);
	}
}

void Quiver::SaveSettings()
{
	//Timer t("Quiver::SaveSettings()");
	
	string directory = g_szConfigDir;
	
	string strAccelMap = directory + string("/quiver_keys.map");
	(void)strAccelMap;


	if (GDK_WINDOW_STATE_FULLSCREEN & m_QuiverImplPtr->m_WindowState)
	{
		PreferencesPtr prefsPtr = Preferences::GetInstance();
		prefsPtr->SetBoolean(QUIVER_PREFS_APP,QUIVER_PREFS_APP_WINDOW_FULLSCREEN, false);
		return;
	}
	
	PreferencesPtr prefsPtr = Preferences::GetInstance();
	prefsPtr->SetInteger(QUIVER_PREFS_APP,QUIVER_PREFS_APP_LEFT,m_QuiverImplPtr->m_iAppX);
	prefsPtr->SetInteger(QUIVER_PREFS_APP,QUIVER_PREFS_APP_TOP,m_QuiverImplPtr->m_iAppY);
	prefsPtr->SetInteger(QUIVER_PREFS_APP,QUIVER_PREFS_APP_WIDTH,m_QuiverImplPtr->m_iAppWidth);
	prefsPtr->SetInteger(QUIVER_PREFS_APP,QUIVER_PREFS_APP_HEIGHT,m_QuiverImplPtr->m_iAppHeight);
	if (gtk_widget_get_visible(m_QuiverImplPtr->m_pNBProperties))
	{
		int pos = gtk_paned_get_position(GTK_PANED(m_QuiverImplPtr->m_pHPanedMainArea));
		int total_w = gtk_widget_get_width(m_QuiverImplPtr->m_pHPanedMainArea);
		if (total_w <= 0)
			total_w = m_QuiverImplPtr->m_iAppWidth;
		if (total_w > 0 && pos > 50 && pos < total_w - 50)
		{
			prefsPtr->SetInteger(QUIVER_PREFS_APP,QUIVER_PREFS_APP_HPANE_POS, pos);
		}
	}
}


void Quiver::SetViewerOrBrowser(std::list<std::string> &files)
{
	bool bShowViewer = false;
	if (1 == files.size())
	{
		bShowViewer = true;
		struct stat stat_struct = {};
		if (0 == g_stat(files.front().c_str(),&stat_struct))
		{
			if (stat_struct.st_mode & S_IFDIR)
			{
				//browser
				bShowViewer = false;
			}
		}
		else
		{
			bShowViewer = false;
		}
	}
	
	if (bShowViewer)
	{
		ShowViewer();
	}
	else
	{
		// must do the following to hide the widget on initial
		// display of app
		ShowBrowser();

		m_QuiverImplPtr->m_BrowserPtr->GrabFocus();
	}
}

void Quiver::SetImageList(list<string> &files, bool bRecursive /* = false */)
{
	SetViewerOrBrowser(files);

	m_QuiverImplPtr->m_ImageListPtr->SetImageList(&files, bRecursive);
}



typedef struct _CreateQuiverData
{
	list<string> *pFiles;
	bool bRecursive;
} CreateQuiverData;

static gboolean CreateQuiver (gpointer data)
{
	CreateQuiverData* cqd = (CreateQuiverData*)data;
	QuiverStockIcons::Load();
	
	Quiver *pQuiver = new Quiver(*(cqd->pFiles), cqd->bRecursive);
 (void)pQuiver;
	if (g_getenv("QUIVER_AUTOCLOSE_MS"))
	{
		g_timeout_add(atoi(g_getenv("QUIVER_AUTOCLOSE_MS")), Quiver::close_idle_cb, pQuiver);
	}
	return FALSE; // run once
}

static CreateQuiverData* g_pCreateData = NULL;

static void on_app_activate(GApplication* app, gpointer data)
{
	(void)app;
	(void)data;
	if (NULL != g_pCreateData)
	{
		CreateQuiver(g_pCreateData);
		delete g_pCreateData;
		g_pCreateData = NULL;
	}
}

static void FilterBenignGdkFrameTimingWarnings(const gchar* log_domain,
	GLogLevelFlags log_level, const gchar* message, gpointer user_data)
{
	if (!(log_level & G_LOG_FLAG_FATAL) && NULL != message &&
		(g_str_has_prefix(message,
			"gdk_frame_timings_presented() called on discarded frame.") ||
		g_str_has_prefix(message,
			"Duplicate call to gdk_frame_timings_presented() with different values:")))
	{
		return;
	}
	g_log_default_handler(log_domain, log_level, message, user_data);
}

int main (int argc, char **argv)
{
	for (int i = 1; i < argc; ++i)
	{
		if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0)
		{
			g_print("Usage: quiver [OPTIONS] [FILES or DIRECTORIES...]\n\n"
			        "Options:\n"
			        "  --decoder=glycin|pixbuf|auto   Select image decoding backend (default: auto)\n"
			        "  -h, --help                     Show this help message\n\n"
			        "Environment Variables:\n"
			        "  QUIVER_DECODER=glycin|pixbuf|auto\n");
			return 0;
		}
	}

	(void)bindtextdomain (GETTEXT_PACKAGE, PACKAGE_LOCALE_DIR);
	(void)bind_textdomain_codeset (GETTEXT_PACKAGE, "UTF-8");
	(void)textdomain (GETTEXT_PACKAGE);

	/* Suppress Exiv2 stderr spam for corrupt/truncated metadata */
	Exiv2::LogMsg::setLevel(Exiv2::LogMsg::mute);

	/* Suppress FFmpeg stderr chatter (demuxer stream warnings, swscaler pixel formats) */
	av_log_set_level(AV_LOG_ERROR);

	g_set_prgname("quiver");
	g_set_application_name(_("quiver"));

 	/* init threads */
	//g_type_init ();

	g_log_set_handler("Gdk",
		(GLogLevelFlags)(G_LOG_LEVEL_WARNING | G_LOG_FLAG_FATAL | G_LOG_FLAG_RECURSION),
		FilterBenignGdkFrameTimingWarnings, NULL);

	/* Initialize the widget set */
	gtk_init ();

	g_pApp = gtk_application_new(NULL, G_APPLICATION_NON_UNIQUE);
	g_signal_connect(g_pApp, "activate", G_CALLBACK(on_app_activate), NULL);

	gst_init(&argc, &argv);

	ThreadUtil::Init();

	// set up global variables
	// config directory
	gchar* szConfDir = g_build_filename(g_get_user_config_dir(),g_get_prgname(),NULL);
	strncpy(g_szConfigDir,szConfDir,255);
	g_free(szConfDir);

	// config file path
	gchar *szConfigFileName = g_strconcat(g_get_prgname(), ".ini", NULL);
	gchar *szConfigFilePath = g_build_filename(g_szConfigDir,szConfigFileName,NULL);
	strncpy(g_szConfigFilePath,szConfigFilePath,255);
	g_free(szConfigFileName);
	g_free(szConfigFilePath);
	
	// create config directory
	g_mkdir_with_parents(g_szConfigDir,S_IRUSR|S_IWUSR|S_IXUSR);

	PreferencesPtr prefsPtr = Preferences::GetInstance();

	// 1. Decoder backend from preferences
	if (prefsPtr->HasKey(QUIVER_PREFS_APP, QUIVER_PREFS_APP_IMAGE_DECODER))
	{
		string dec = prefsPtr->GetString(QUIVER_PREFS_APP, QUIVER_PREFS_APP_IMAGE_DECODER, "auto");
		if (g_ascii_strcasecmp(dec.c_str(), "glycin") == 0)
			ImageDecoder::SetBackend(ImageDecoder::Backend::GLYCIN);
		else if (g_ascii_strcasecmp(dec.c_str(), "pixbuf") == 0)
			ImageDecoder::SetBackend(ImageDecoder::Backend::PIXBUF);
		else if (g_ascii_strcasecmp(dec.c_str(), "auto") == 0)
			ImageDecoder::SetBackend(ImageDecoder::Backend::AUTO);
	}

	// 2. Decoder backend from environment variable QUIVER_DECODER
	const char *env_decoder = g_getenv("QUIVER_DECODER");
	if (env_decoder != NULL)
	{
		if (g_ascii_strcasecmp(env_decoder, "glycin") == 0)
			ImageDecoder::SetBackend(ImageDecoder::Backend::GLYCIN);
		else if (g_ascii_strcasecmp(env_decoder, "pixbuf") == 0)
			ImageDecoder::SetBackend(ImageDecoder::Backend::PIXBUF);
		else if (g_ascii_strcasecmp(env_decoder, "auto") == 0)
			ImageDecoder::SetBackend(ImageDecoder::Backend::AUTO);
	}

	list<string> files;
	for (int i = 1; i < argc; i++)
	{
		if (g_str_has_prefix(argv[i], "--decoder="))
		{
			const char *dec = argv[i] + 10;
			if (g_ascii_strcasecmp(dec, "glycin") == 0)
				ImageDecoder::SetBackend(ImageDecoder::Backend::GLYCIN);
			else if (g_ascii_strcasecmp(dec, "pixbuf") == 0)
				ImageDecoder::SetBackend(ImageDecoder::Backend::PIXBUF);
			else if (g_ascii_strcasecmp(dec, "auto") == 0)
				ImageDecoder::SetBackend(ImageDecoder::Backend::AUTO);
			continue;
		}

		gchar* filename = g_filename_from_uri(argv[i],NULL,NULL);
		if (NULL != filename)
		{
			files.push_back(filename);
			g_free(filename);
		}
		else
		{
			files.push_back(argv[i]);
		}
	}

	CreateQuiverData cqd = {};
	cqd.bRecursive = false;
	
	if (files.empty())
	{	
		const gchar* dir;
		// default to a directory
		// specified in preferences
		dir = g_get_home_dir();
		if (prefsPtr->HasKey(QUIVER_PREFS_APP, QUIVER_PREFS_APP_PHOTO_LIBRARY))
		{	
			string photo_library = prefsPtr->GetString(QUIVER_PREFS_APP,QUIVER_PREFS_APP_PHOTO_LIBRARY,dir);
			if (!photo_library.empty())
				files.push_back(photo_library);
			GFile* file = g_file_new_for_path("/");
			GFile* homedir = g_file_new_for_path(dir);
			GFile* photoLib = g_file_new_for_uri(photo_library.c_str());

			if (!g_file_equal(file, photoLib) && !g_file_equal(photoLib, homedir))
			{
				// just in case the users sets the root
				// as the photo library
				cqd.bRecursive = true;
			}
			g_object_unref(photoLib);
			g_object_unref(homedir);
			g_object_unref(file);
		}
		else
		{
			files.push_back(dir);
		}

	}

	//pthread_setconcurrency(4);

	cqd.pFiles = &files;
	g_pCreateData = new CreateQuiverData(cqd);
	
#if HAVE_GDK_PIXBUF
	// FIX FOR BUG: http://bugzilla.gnome.org/show_bug.cgi?id=65041
	// race condition when registering types
	// we have many threads that create pixbuf loaders
	// so must do the following:
	
	//GdkPixbufNonAnim
	// ensure the GdkPixbufAnimation type is registered to avoid races with pixbuf loaders
	g_type_ensure (gdk_pixbuf_animation_get_type ());
	
	GdkPixbufLoader* loader = gdk_pixbuf_loader_new();
	gdk_pixbuf_loader_close(loader, NULL);
	g_object_unref(loader);
	// END BUG FIX items
#endif
                                             
	g_application_run (G_APPLICATION (g_pApp), 0, NULL);


	gst_deinit();
	
	if (g_pApp) g_object_unref(g_pApp);

	

	return 0;
}

gboolean Quiver::idle_quiver_init (gpointer data)
{
	return ((Quiver*)data)->IdleQuiverInit(data);
}
gboolean Quiver::IdleQuiverInit(gpointer data)
{ (void)data; 
	m_iIdleInitID = 0;
	if (m_bClosing || !m_QuiverImplPtr)
	{
		return FALSE;
	}

	// put process intenstive startup code in here 
	// (loading image list, setting first image)

	// set up the stock icons

	SetViewerOrBrowser(m_QuiverImplPtr->m_listImages);
	m_QuiverImplPtr->m_ImageListPtr->UpdateImageListAsync(&m_QuiverImplPtr->m_listImages,
		m_QuiverImplPtr->m_bListImagesRecursive);

	/* Build the filter stack once.  The browser facade keeps structural
	 * operations on the master list while reads/navigation use the display
	 * subset; the map indexes the non-spatial base subset. */
	auto basePredicate = [state = m_QuiverImplPtr->m_FilterState,
		ready = m_QuiverImplPtr->m_bMetadataReady](const QuiverFile& f) {
		return state.MatchesBase(f, ready);
	};
	m_QuiverImplPtr->m_BaseListFilter.reset(
		new ImageListFilter(m_QuiverImplPtr->m_ImageListPtr, basePredicate));
	m_QuiverImplPtr->m_BrowserListFilter.reset(
		new ImageListFilter(m_QuiverImplPtr->m_BaseListFilter,
			[](const QuiverFile&) { return true; }));
	m_QuiverImplPtr->m_BrowserListView.reset(
		new FilteredImageList(m_QuiverImplPtr->m_ImageListPtr,
			m_QuiverImplPtr->m_BrowserListFilter));
	m_QuiverImplPtr->m_BrowserPtr->SetImageList(
		m_QuiverImplPtr->m_BrowserListView);

	m_QuiverImplPtr->m_ViewerListFilter.reset(
		new ImageListFilter(m_QuiverImplPtr->m_BaseListFilter,
			[](const QuiverFile& f) { return !f.IsFolder(); }));
	IImageListViewPtr pViewerList(m_QuiverImplPtr->m_ViewerListFilter);
	m_QuiverImplPtr->m_ViewerPtr->SetImageList(pViewerList);

	if (m_QuiverImplPtr->m_MapViewPtr)
	{
		m_QuiverImplPtr->m_MapViewPtr->SetImageList(
			m_QuiverImplPtr->m_BaseListFilter);
	}

	// call this a second time to make sure the list is updated
	if (m_QuiverImplPtr->m_bViewerMode)
	{
		ShowViewer();
	}
	else
	{
		ShowBrowser();
	}

	TaskManagerDlg::Create(GTK_WINDOW(m_QuiverImplPtr->m_pQuiverWindow));

	m_QuiverImplPtr->m_bInitialized = true;

	/* ── TEMPORARY DEBUG HOOK: automatic close for testing the quit/teardown
	 * path.  Activate with QUIVER_TEST_CLOSE_MS=<milliseconds>.  Remove once
	 * the graceful-exit teardown is verified. ───────────────────────────── */
	const char *pTestCloseMs = g_getenv("QUIVER_TEST_CLOSE_MS");
	if (pTestCloseMs != NULL && atoi(pTestCloseMs) > 0)
	{
		struct QuiverTestCloseCtx { Quiver *pQuiver; guint timeoutId; };
		QuiverTestCloseCtx *ctx = g_new0(QuiverTestCloseCtx, 1);
		ctx->pQuiver = this;
		ctx->timeoutId = g_timeout_add(
			(guint)atoi(pTestCloseMs),
			[](gpointer data) {
				QuiverTestCloseCtx *c = (QuiverTestCloseCtx*)data;
				printf("QUIVER_TEST: auto-close after %u ms, scheduling CloseReal\n", c->timeoutId);
				fflush(stdout);
				((Quiver*)c->pQuiver)->CloseReal();
				g_free(c);
				return FALSE;
			},
			ctx);
	}
	/* ── END TEMPORARY DEBUG HOOK ─────────────────────────────────────── */

	return FALSE; // return false so it is never called again
}


static gboolean timeout_event_motion_notify (gpointer data)
{
	QuiverImpl *pQuiverImpl = (QuiverImpl*)data;
	if (GDK_WINDOW_STATE_FULLSCREEN & pQuiverImpl->m_WindowState)
	{
		// FIXME:
		/*
		gdk_threads_enter();
		
		GdkCursor *empty_cursor;
		GdkBitmap * empty_bitmap;
		char zero[] = { 0x0 };	
		GdkColor blank = { 0, 0, 0, 0 };	
	
		empty_bitmap = gdk_bitmap_create_from_data (NULL,zero,1,1);
		empty_cursor = gdk_cursor_new_from_pixmap (empty_bitmap,empty_bitmap,&blank,&blank,0,0);

		gdk_window_set_cursor (pQuiverImpl->m_pQuiverWindow->window, empty_cursor);
		
		g_object_unref(empty_bitmap);
		gdk_cursor_unref (empty_cursor);
		
		//remove the mouse cursor		
		gdk_threads_leave();
		*/
	}
	pQuiverImpl->m_iTimeoutMouseMotionNotify = 0;
	return FALSE;
}






//==============================================================================
//== ShowViewer / ShowBrowser ===================================================
//==============================================================================

/* Recursively disable keyboard focus for every widget in a control bar
 * (menubar / toolbar) so that:
 *  - clicking a control never steals keyboard focus from the content area
 *    (which would break arrow-key navigation in the browser/icon view and
 *    viewer), and
 *  - Tab skips the whole bar (no tab stop), keeping Tab focus in the content.
 * The content grabs focus again explicitly, so removing the tab stop here does
 * not strand keyboard input. */
static void quiver_toolbar_set_focus_on_click(GtkWidget *widget, gboolean focus)
{
	if (NULL == widget)
		return;
	gtk_widget_set_focus_on_click(widget, focus);
	gtk_widget_set_focusable(widget, FALSE);
	for (GtkWidget *child = gtk_widget_get_first_child(widget);
	     child != NULL;
	     child = gtk_widget_get_next_sibling(child))
	{
		quiver_toolbar_set_focus_on_click(child, focus);
	}
}

static void update_actionable_tooltips(GtkWidget *widget)
{
	for (GtkWidget *child = gtk_widget_get_first_child(widget); child != NULL; child = gtk_widget_get_next_sibling(child))
	{
		if (GTK_IS_ACTIONABLE(child))
		{
			const gchar *act = gtk_actionable_get_action_name(GTK_ACTIONABLE(child));
			if (act != NULL)
			{
				const gchar *curr_tip = gtk_widget_get_tooltip_text(child);
				std::string new_tip = ShortcutManager::GetInstance().GetTooltipForAction(act, curr_tip ? curr_tip : "");
				if (!new_tip.empty())
				{
					gtk_widget_set_tooltip_text(child, new_tip.c_str());
				}
			}
		}
		update_actionable_tooltips(child);
	}
}

void QuiverImpl::CreateToolbarButtons(QuiverImpl *pQuiverImpl)
{
	/* The toolbar (mode + filter control groups) is defined as
	 * data/quiver-toolbar.ui, so its structure lives in markup.  All three
	 * mode buttons share a radio action group and stay visible in every
	 * mode; the active member is bound to a checked GtkToggleButton. */
	GtkBuilder *builder = gtk_builder_new_from_file(quiver_get_resource_path("quiver-toolbar.ui").c_str());
	if (NULL == builder)
	{
		g_error("Failed to load toolbar UI file");
		return;
	}

	GtkWidget *toolbar = GTK_WIDGET(gtk_builder_get_object(builder, "QuiverToolbar"));
	pQuiverImpl->m_pToolbarSharedBox   = GTK_WIDGET(gtk_builder_get_object(builder, "shared_box"));
	pQuiverImpl->m_pToolbarFilterBox   = GTK_WIDGET(gtk_builder_get_object(builder, "filter_box"));

	GtkWidget *modeBrowser = GTK_WIDGET(gtk_builder_get_object(builder, "button_uimode_browser"));
	GtkWidget *modeViewer = GTK_WIDGET(gtk_builder_get_object(builder, "button_uimode_viewer"));
	GtkWidget *modeMap = GTK_WIDGET(gtk_builder_get_object(builder, "button_uimode_map"));
	QuiverUtils::BindRadioWidget(modeBrowser, toolbar, ACTION_QUIVER_UI_MODE_BROWSER);
	QuiverUtils::BindRadioWidget(modeViewer, toolbar, ACTION_QUIVER_UI_MODE_VIEWER);
	QuiverUtils::BindRadioWidget(modeMap, toolbar, ACTION_QUIVER_UI_MODE_MAP);

	/* "Recently Viewed" button: its menu model is the live recent menu, which
	 * RebuildRecentMenu() repopulates as items are viewed or deleted.  The
	 * button is a standalone object in the .ui file and is packed into the
	 * headerbar end (left of the preferences button) in CreateUI(). */
	pQuiverImpl->m_pToolbarRecentBtn   = GTK_WIDGET(gtk_builder_get_object(builder, "button_recent"));
	if (pQuiverImpl->m_pToolbarRecentBtn)
	{
		pQuiverImpl->m_pRecentPopover = gtk_popover_new();
		gtk_menu_button_set_popover(GTK_MENU_BUTTON(pQuiverImpl->m_pToolbarRecentBtn),
			pQuiverImpl->m_pRecentPopover);
		/* Must not steal keyboard focus from the content area (same rule as the
		 * rest of the toolbar/headerbar widgets). */
		gtk_widget_set_focus_on_click(pQuiverImpl->m_pToolbarRecentBtn, FALSE);
		gtk_widget_set_focusable(pQuiverImpl->m_pToolbarRecentBtn, FALSE);
		/* Fill the thumbnail grid when the popover is opened rather than on
		 * every recent-menu rebuild: the grid costs a QuiverFile plus a decode
		 * per entry, which is wasteful (and, on trash://, slow) while hidden. */
		g_signal_connect(pQuiverImpl->m_pRecentPopover, "show",
			G_CALLBACK(+[](GtkPopover*, gpointer ud) {
				static_cast<QuiverImpl*>(ud)->PopulateRecentPopover();
			}), pQuiverImpl);
		pQuiverImpl->RebuildRecentMenu();
	}

	/* Keep the builder alive so its objects stay referenced; the widgets are
	 * later parented into the window tree. */
	pQuiverImpl->m_pToolbar = toolbar;
	g_object_set_data_full(G_OBJECT(pQuiverImpl->m_pQuiverWindow), "toolbar-builder",
	                       builder, (GDestroyNotify)g_object_unref);

	/* Update tooltips with current shortcuts from ShortcutManager */
	update_actionable_tooltips(toolbar);

	/* Toolbar and headerbar buttons must not steal keyboard focus from the content area,
	 * otherwise arrow-key navigation in the browser/icon view and viewer is
	 * lost until the user clicks back in. */
	quiver_toolbar_set_focus_on_click(toolbar, FALSE);
	if (pQuiverImpl->m_pHeaderBar)
	{
		quiver_toolbar_set_focus_on_click(pQuiverImpl->m_pHeaderBar, FALSE);
	}

	pQuiverImpl->CreateFilterPopover();
}

/* Enable/disable the naked "space" / "<Shift>space" accelerators that navigate
 * the image list (ImageNext / ImagePrevious_2).  They are only meaningful in
 * the viewer; in the browser the space key is reserved for the folder tree
 * checkbox selection, so the global accelerators must not steal it. */
void QuiverImpl::SetViewerNavigationAccelerators(bool bEnable)
{
	ShortcutManager::GetInstance().SetViewerMode(bEnable);
}

void Quiver::ShowViewer()
{
	m_QuiverImplPtr->ApplyViewerRegionFilter();

	m_QuiverImplPtr->m_BrowserPtr->Hide();
	m_QuiverImplPtr->m_ViewerPtr->Show();
	m_QuiverImplPtr->m_BrowserPtr->ShowMapView(false);

	m_QuiverImplPtr->m_bViewerMode = true;
	m_QuiverImplPtr->m_bMapMode = false;
	QuiverUtils::SetRadioActionCurrent(ACTION_QUIVER_UI_MODE_VIEWER, 1);
	m_QuiverImplPtr->RebuildMenubar();

	// the browser is hidden now, so it must stop answering for the keys the
	// two panes share (Delete, Shift+Delete, Ctrl+C, Ctrl+X)
	QuiverUtils::SetActivePane(true);

	// F2 is one action for the window; while the viewer is up it is the
	// viewer's, and the browser's stale selection must not disable it
	if (GAction* a = QuiverUtils::GetAction(ACTION_QUIVER_QUICK_RENAME))
		g_simple_action_set_enabled(G_SIMPLE_ACTION(a), TRUE);


	// keep a visible undo toast floating over the image view
	if (gtk_widget_get_visible(m_QuiverImplPtr->m_pUndoToast))
	{
		m_QuiverImplPtr->ParentUndoToast();
	}

	// Naked space/arrow navigation shortcuts are only active in the viewer.
	QuiverImpl::SetViewerNavigationAccelerators(true);

	if (m_QuiverImplPtr->m_ViewerPtr)
	{
		bool bFS = (GDK_WINDOW_STATE_FULLSCREEN & m_QuiverImplPtr->m_WindowState);
		if (bFS && m_QuiverImplPtr->m_ViewerPtr->IsHideFilmstripFS())
		{
			bool bFilmstripActive = QuiverUtils::ToggleActionGetActive(ACTION_VIEWER_VIEW_FILM_STRIP);
			m_QuiverImplPtr->m_bFilmStripVisibleBeforeFS = bFilmstripActive;
			if (bFilmstripActive)
			{
				m_QuiverImplPtr->m_ViewerPtr->SetFilmstripHiddenByFS(true);
			}
		}
		else if (!bFS && m_QuiverImplPtr->m_ViewerPtr->IsFilmstripHiddenByFS())
		{
			m_QuiverImplPtr->m_ViewerPtr->SetFilmstripHiddenByFS(false);
			m_QuiverImplPtr->m_bFilmStripVisibleBeforeFS = false;
		}
	}

	m_QuiverImplPtr->UpdateExternalToolsSensitivity();
	m_QuiverImplPtr->m_ViewerPtr->GrabFocus();
	ImageChanged();
}

void Quiver::ShowBrowser()
{
	QuiverMetricTimer t_show_browser("showbrowser", "total");
	quiver_metric_mark("showbrowser", "begin");

	if (quiver_metrics_enabled())
	{
		quiver_metric_emit("showbrowser", "items",
			(gdouble)(m_QuiverImplPtr->m_ImageListPtr ? m_QuiverImplPtr->m_ImageListPtr->GetSize() : 0u),
			"count");
		if (m_QuiverImplPtr->m_pQuiverWindow)
		{
			quiver_metric_emit("showbrowser", "window width",
				(gdouble)gtk_widget_get_width(m_QuiverImplPtr->m_pQuiverWindow), "px");
			quiver_metric_emit("showbrowser", "window height",
				(gdouble)gtk_widget_get_height(m_QuiverImplPtr->m_pQuiverWindow), "px");
			quiver_metric_emit("showbrowser", "scale",
				(gdouble)gtk_widget_get_scale_factor(m_QuiverImplPtr->m_pQuiverWindow), "factor");
		}
		const gchar* renderer = g_getenv("GSK_RENDERER");
		gchar* renderer_label = g_strdup_printf("renderer %s",
			(NULL != renderer && '\0' != *renderer) ? renderer : "default");
		quiver_metric_mark("showbrowser", renderer_label);
		g_free(renderer_label);
	}

	bool bInSlideShow = QuiverUtils::ToggleActionGetActive(ACTION_QUIVER_SLIDESHOW)
		|| (m_QuiverImplPtr->m_ViewerPtr && m_QuiverImplPtr->m_ViewerPtr->IsSlideShowRunning());
	if (bInSlideShow)
	{
		m_QuiverImplPtr->m_pQuiver->AbortSlideShow();
	}

	{
		QuiverMetricTimer t("showbrowser", "hide viewer");
		m_QuiverImplPtr->m_ViewerPtr->Hide();
		m_QuiverImplPtr->m_BrowserPtr->ShowMapView(false);
	}

	{
		QuiverMetricTimer t("showbrowser", "browser show");
		m_QuiverImplPtr->m_BrowserPtr->Show();
	}

	m_QuiverImplPtr->m_bViewerMode = false;
	m_QuiverImplPtr->m_bMapMode = false;
	QuiverUtils::SetRadioActionCurrent(ACTION_QUIVER_UI_MODE_BROWSER, 0);

	{
		QuiverMetricTimer t("showbrowser", "rebuild menubar");
		m_QuiverImplPtr->RebuildMenubar();
	}

	// the viewer is hidden now, so it hands the shared keys back to the browser
	QuiverUtils::SetActivePane(false);

	/* F2 and external-tool sensitivity both need the same selection.  Fetch
	 * it once: GetSelection() maps the icon-view rows back through the
	 * filtered list, which is O(list size) after a structural change. */
	list<unsigned int> browserSelection;
	if (m_QuiverImplPtr->m_BrowserPtr)
	{
		QuiverMetricTimer t("showbrowser", "get selection");
		browserSelection = m_QuiverImplPtr->m_BrowserPtr->GetSelection();
	}

	// and F2 goes back to the browser, which decides from its own selection
	if (GAction* a = QuiverUtils::GetAction(ACTION_QUIVER_QUICK_RENAME))
	{
		g_simple_action_set_enabled(G_SIMPLE_ACTION(a),
			browserSelection.empty() ? FALSE : TRUE);
	}

	// keep a visible undo toast floating over the icon view
	if (gtk_widget_get_visible(m_QuiverImplPtr->m_pUndoToast))
	{
		m_QuiverImplPtr->ParentUndoToast();
	}

	// Naked space should not advance images while the browser (folder tree,
	// image list) is visible - it is instead used for the folder tree
	// checkbox selection.
	QuiverImpl::SetViewerNavigationAccelerators(false);

	{
		QuiverMetricTimer t("showbrowser", "external tools");
		m_QuiverImplPtr->UpdateExternalToolsSensitivity(&browserSelection);
	}
	m_QuiverImplPtr->m_BrowserPtr->GrabFocus();
	{
		QuiverMetricTimer t("showbrowser", "image changed");
		ImageChanged();
	}

	if (quiver_metrics_enabled() && m_QuiverImplPtr->m_pQuiverWindow)
	{
		const gint64 probe_start_us = quiver_metrics_now_us();
		ShowBrowserFrameProbe* probe = new ShowBrowserFrameProbe{probe_start_us};
		gtk_widget_add_tick_callback(m_QuiverImplPtr->m_pQuiverWindow,
			showbrowser_first_frame_cb, probe, showbrowser_frame_probe_free);

		GdkFrameClock* clock = gtk_widget_get_frame_clock(m_QuiverImplPtr->m_pQuiverWindow);
		if (clock != NULL)
		{
			ShowBrowserPaintProbe* paint_probe = new ShowBrowserPaintProbe{probe_start_us, 0};
			paint_probe->handler = g_signal_connect(clock, "after-paint",
				G_CALLBACK(showbrowser_after_paint_cb), paint_probe);
		}
	}
}

void Quiver::ShowMap()
{
	if (!m_QuiverImplPtr->m_MapViewPtr)
		return;

	MAP_DEBUG("ShowMap enter list=%p listSize=%u base=%u browser=%u "
		"areaActive=%d ready=%d viewer=%d map=%d\n",
		(void*)m_QuiverImplPtr->m_ImageListPtr.get(),
		m_QuiverImplPtr->m_ImageListPtr
			? m_QuiverImplPtr->m_ImageListPtr->GetSize() : 0u,
		m_QuiverImplPtr->m_BaseListFilter
			? m_QuiverImplPtr->m_BaseListFilter->GetSize() : 0u,
		m_QuiverImplPtr->m_BrowserListFilter
			? m_QuiverImplPtr->m_BrowserListFilter->GetSize() : 0u,
		m_QuiverImplPtr->m_FilterState.area.active ? 1 : 0,
		m_QuiverImplPtr->m_bMetadataReady ? 1 : 0,
		m_QuiverImplPtr->m_bViewerMode ? 1 : 0,
		m_QuiverImplPtr->m_bMapMode ? 1 : 0);

	bool bInSlideShow = QuiverUtils::ToggleActionGetActive(ACTION_QUIVER_SLIDESHOW)
		|| (m_QuiverImplPtr->m_ViewerPtr && m_QuiverImplPtr->m_ViewerPtr->IsSlideShowRunning());
	if (bInSlideShow)
	{
		m_QuiverImplPtr->m_pQuiver->AbortSlideShow();
	}

	m_QuiverImplPtr->m_ViewerPtr->Hide();
	m_QuiverImplPtr->m_BrowserPtr->ShowMapView(true);
	m_QuiverImplPtr->m_BrowserPtr->Show();

	m_QuiverImplPtr->m_bViewerMode = false;
	m_QuiverImplPtr->m_bMapMode = true;
	QuiverUtils::SetRadioActionCurrent(ACTION_QUIVER_UI_MODE_MAP, 2);
	m_QuiverImplPtr->RebuildMenubar();

	QuiverUtils::SetActivePane(false);
	QuiverImpl::SetViewerNavigationAccelerators(false);
	m_QuiverImplPtr->UpdateExternalToolsSensitivity();

	m_QuiverImplPtr->m_MapViewPtr->GrabFocus();
	ImageChanged();
	MAP_DEBUG("ShowMap leave mapMode=%d\n",
		m_QuiverImplPtr->m_bMapMode ? 1 : 0);
}

namespace
{
bool ParseFilterDate(const char* text, bool endOfDay, time_t& out)
{
	if (NULL == text || '\0' == text[0])
		return false;
	int year = 0, month = 0, day = 0;
	if (3 != sscanf(text, "%d-%d-%d", &year, &month, &day))
		return false;
	if (year < 1970 || year > 2200 || month < 1 || month > 12 ||
		day < 1 || day > 31)
	{
		return false;
	}
	struct tm value = {};
	value.tm_year = year - 1900;
	value.tm_mon = month - 1;
	value.tm_mday = day;
	value.tm_hour = endOfDay ? 23 : 0;
	value.tm_min = endOfDay ? 59 : 0;
	value.tm_sec = endOfDay ? 59 : 0;
	value.tm_isdst = -1;
	out = mktime(&value);
	return out != (time_t)-1;
}

unsigned long long FilterSizeMb(GtkWidget* spin)
{
	if (!spin || !GTK_IS_SPIN_BUTTON(spin))
		return 0;
	return (unsigned long long)gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(spin));
}
}

void QuiverImpl::ApplyRegionFilter(double latTop, double lonLeft,
	double latBottom, double lonRight)
{
	if (MapDebugVerbose())
	{
		MAP_DEBUG("ApplyRegionFilter top=%f left=%f bottom=%f right=%f "
			"list=%p size=%u base=%u browser=%u ready=%d\n",
			latTop, lonLeft, latBottom, lonRight,
			(void*)m_ImageListPtr.get(),
			m_ImageListPtr ? m_ImageListPtr->GetSize() : 0u,
			m_BaseListFilter ? m_BaseListFilter->GetSize() : 0u,
			m_BrowserListFilter ? m_BrowserListFilter->GetSize() : 0u,
			m_bMetadataReady ? 1 : 0);
	}
	m_bRegionFilterActive = true;
	m_dFilterLatTop = latTop;
	m_dFilterLatBottom = latBottom;
	m_dFilterLonLeft = lonLeft;
	m_dFilterLonRight = lonRight;
	m_FilterState.area.active = true;
	m_FilterState.area.latMin = latBottom;
	m_FilterState.area.latMax = latTop;
	m_FilterState.area.lonMin = lonLeft;
	m_FilterState.area.lonMax = lonRight;
	UpdateSpatialFilters();
	UpdateFilterButtonState();
	IImageListViewPtr active = GetActiveImageListView();
	if (MapDebugVerbose())
	{
		MAP_DEBUG("ApplyRegionFilter result active=%p size=%u base=%u browser=%u\n",
			(void*)active.get(), active ? active->GetSize() : 0u,
			m_BaseListFilter ? m_BaseListFilter->GetSize() : 0u,
			m_BrowserListFilter ? m_BrowserListFilter->GetSize() : 0u);
	}
}

void QuiverImpl::ClearRegionFilter()
{
	MAP_DEBUG("ClearRegionFilter wasActive=%d base=%u browser=%u\n",
		m_FilterState.area.active ? 1 : 0,
		m_BaseListFilter ? m_BaseListFilter->GetSize() : 0u,
		m_BrowserListFilter ? m_BrowserListFilter->GetSize() : 0u);
	m_bRegionFilterActive = false;
	m_FilterState.area = ImageFilterState::MapArea();
	UpdateSpatialFilters();
	UpdateFilterButtonState();
}

void QuiverImpl::CreateFilterPopover()
{
	if (!m_pToolbarFilterBox || m_pFilterButton)
		return;

	m_pFilterButton = gtk_menu_button_new();
	gtk_menu_button_set_icon_name(GTK_MENU_BUTTON(m_pFilterButton),
		"funnel-symbolic");
	gtk_widget_set_tooltip_text(m_pFilterButton, "Filter images");
	gtk_widget_set_focus_on_click(m_pFilterButton, FALSE);
	gtk_widget_set_focusable(m_pFilterButton, FALSE);

	m_pFilterPopover = gtk_popover_new();
	gtk_popover_set_has_arrow(GTK_POPOVER(m_pFilterPopover), FALSE);
	gtk_menu_button_set_popover(GTK_MENU_BUTTON(m_pFilterButton), m_pFilterPopover);

	GtkWidget* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
	gtk_widget_set_margin_top(box, 12);
	gtk_widget_set_margin_bottom(box, 12);
	gtk_widget_set_margin_start(box, 12);
	gtk_widget_set_margin_end(box, 12);
	gtk_widget_set_size_request(box, 300, -1);
	gtk_popover_set_child(GTK_POPOVER(m_pFilterPopover), box);

	m_pFilterTextEntry = gtk_search_entry_new();
	gtk_search_entry_set_placeholder_text(GTK_SEARCH_ENTRY(m_pFilterTextEntry),
		"Filename or path contains");
	gtk_box_append(GTK_BOX(box), m_pFilterTextEntry);
	g_signal_connect(m_pFilterTextEntry, "search-changed",
		G_CALLBACK(+[](GtkSearchEntry*, gpointer data) {
			static_cast<QuiverImpl*>(data)->OnFilterControlsChanged();
		}), this);

	m_pFilterDateCheck = gtk_check_button_new_with_label("Date taken");
	gtk_box_append(GTK_BOX(box), m_pFilterDateCheck);
	GtkWidget* dateRow = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	gtk_widget_set_margin_start(dateRow, 24);
	m_pFilterDateStart = gtk_entry_new();
	gtk_entry_set_placeholder_text(GTK_ENTRY(m_pFilterDateStart), "From YYYY-MM-DD");
	m_pFilterDateEnd = gtk_entry_new();
	gtk_entry_set_placeholder_text(GTK_ENTRY(m_pFilterDateEnd), "To YYYY-MM-DD");
	gtk_widget_set_hexpand(m_pFilterDateStart, TRUE);
	gtk_widget_set_hexpand(m_pFilterDateEnd, TRUE);
	gtk_box_append(GTK_BOX(dateRow), m_pFilterDateStart);
	gtk_box_append(GTK_BOX(dateRow), m_pFilterDateEnd);
	gtk_box_append(GTK_BOX(box), dateRow);
	for (GtkWidget* entry : {m_pFilterDateStart, m_pFilterDateEnd})
	{
		g_signal_connect(entry, "changed",
			G_CALLBACK(+[](GtkEditable*, gpointer data) {
				static_cast<QuiverImpl*>(data)->OnFilterControlsChanged();
			}), this);
	}
	g_signal_connect(m_pFilterDateCheck, "toggled",
		G_CALLBACK(+[](GtkCheckButton*, gpointer data) {
			static_cast<QuiverImpl*>(data)->OnFilterControlsChanged();
		}), this);

	m_pFilterSizeCheck = gtk_check_button_new_with_label("File size (MB, 0 = no limit)");
	gtk_box_append(GTK_BOX(box), m_pFilterSizeCheck);
	GtkWidget* sizeRow = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	gtk_widget_set_margin_start(sizeRow, 24);
	m_pFilterSizeMin = gtk_spin_button_new_with_range(0, 1000000, 1);
	m_pFilterSizeMax = gtk_spin_button_new_with_range(0, 1000000, 1);
	gtk_spin_button_set_numeric(GTK_SPIN_BUTTON(m_pFilterSizeMin), TRUE);
	gtk_spin_button_set_numeric(GTK_SPIN_BUTTON(m_pFilterSizeMax), TRUE);
	gtk_widget_set_hexpand(m_pFilterSizeMin, TRUE);
	gtk_widget_set_hexpand(m_pFilterSizeMax, TRUE);
	gtk_box_append(GTK_BOX(sizeRow), m_pFilterSizeMin);
	gtk_box_append(GTK_BOX(sizeRow), m_pFilterSizeMax);
	gtk_box_append(GTK_BOX(box), sizeRow);
	g_signal_connect(m_pFilterSizeCheck, "toggled",
		G_CALLBACK(+[](GtkCheckButton*, gpointer data) {
			static_cast<QuiverImpl*>(data)->OnFilterControlsChanged();
		}), this);
	for (GtkWidget* spin : {m_pFilterSizeMin, m_pFilterSizeMax})
	{
		g_signal_connect(spin, "value-changed",
			G_CALLBACK(+[](GtkSpinButton*, gpointer data) {
				static_cast<QuiverImpl*>(data)->OnFilterControlsChanged();
			}), this);
	}

	static const char* const kMedia[] = {
		"Any media", "Photos only", "Videos only", NULL };
	static const char* const kGps[] = {
		"Any location", "Has GPS", "No GPS", NULL };
	m_pFilterMediaDropdown = gtk_drop_down_new_from_strings(kMedia);
	m_pFilterGpsDropdown = gtk_drop_down_new_from_strings(kGps);
	gtk_widget_set_tooltip_text(m_pFilterMediaDropdown, "Media type");
	gtk_widget_set_tooltip_text(m_pFilterGpsDropdown, "GPS metadata");
	gtk_box_append(GTK_BOX(box), m_pFilterMediaDropdown);
	gtk_box_append(GTK_BOX(box), m_pFilterGpsDropdown);
	g_signal_connect(m_pFilterMediaDropdown, "notify::selected",
		G_CALLBACK(+[](GObject*, GParamSpec*, gpointer data) {
			static_cast<QuiverImpl*>(data)->OnFilterControlsChanged();
		}), this);
	g_signal_connect(m_pFilterGpsDropdown, "notify::selected",
		G_CALLBACK(+[](GObject*, GParamSpec*, gpointer data) {
			static_cast<QuiverImpl*>(data)->OnFilterControlsChanged();
		}), this);

	m_pFilterIndexLabel = gtk_label_new("");
	gtk_label_set_xalign(GTK_LABEL(m_pFilterIndexLabel), 0.0);
	gtk_widget_add_css_class(m_pFilterIndexLabel, "dim-label");
	gtk_widget_set_visible(m_pFilterIndexLabel, FALSE);
	gtk_box_append(GTK_BOX(box), m_pFilterIndexLabel);

	gtk_box_append(GTK_BOX(m_pToolbarFilterBox), m_pFilterButton);

	m_pFilterClearButton = gtk_button_new_from_icon_name("filter-remove-symbolic");
	gtk_widget_set_tooltip_text(m_pFilterClearButton, "Clear all filters");
	gtk_widget_set_focus_on_click(m_pFilterClearButton, FALSE);
	gtk_widget_set_focusable(m_pFilterClearButton, FALSE);
	g_signal_connect(m_pFilterClearButton, "clicked",
		G_CALLBACK(+[](GtkButton*, gpointer data) {
			static_cast<QuiverImpl*>(data)->ClearAllFilters();
		}), this);
	gtk_box_append(GTK_BOX(m_pToolbarFilterBox), m_pFilterClearButton);

	UpdateFilterButtonState();
}

void QuiverImpl::OnFilterControlsChanged()
{
	if (!m_pFilterTextEntry || m_bUpdatingFilterControls)
		return;

	m_FilterState.text = gtk_editable_get_text(GTK_EDITABLE(m_pFilterTextEntry));

	const bool dateRequested = m_pFilterDateCheck &&
		gtk_check_button_get_active(GTK_CHECK_BUTTON(m_pFilterDateCheck));
	time_t start = 0, end = 0;
	const bool startOk = ParseFilterDate(
		gtk_editable_get_text(GTK_EDITABLE(m_pFilterDateStart)), false, start);
	const bool endOk = ParseFilterDate(
		gtk_editable_get_text(GTK_EDITABLE(m_pFilterDateEnd)), true, end);
	m_FilterState.dateActive = dateRequested && startOk && endOk && start <= end;
	m_FilterState.dateStart = start;
	m_FilterState.dateEnd = end;

	m_FilterState.sizeActive = m_pFilterSizeCheck &&
		gtk_check_button_get_active(GTK_CHECK_BUTTON(m_pFilterSizeCheck));
	const unsigned long long minMb = FilterSizeMb(m_pFilterSizeMin);
	const unsigned long long maxMb = FilterSizeMb(m_pFilterSizeMax);
	constexpr unsigned long long kMb = 1024ULL * 1024ULL;
	m_FilterState.sizeMin = minMb * kMb;
	m_FilterState.sizeMax = maxMb > 0 ? maxMb * kMb
		: std::numeric_limits<unsigned long long>::max();

	const guint media = m_pFilterMediaDropdown
		? gtk_drop_down_get_selected(GTK_DROP_DOWN(m_pFilterMediaDropdown))
		: 0;
	m_FilterState.media = media == 1 ? ImageFilterState::MediaType::Photos
		: media == 2 ? ImageFilterState::MediaType::Videos
		: ImageFilterState::MediaType::Any;

	const guint gps = m_pFilterGpsDropdown
		? gtk_drop_down_get_selected(GTK_DROP_DOWN(m_pFilterGpsDropdown))
		: 0;
	m_FilterState.gps = gps == 1 ? ImageFilterState::GpsFilter::HasGps
		: gps == 2 ? ImageFilterState::GpsFilter::NoGps
		: ImageFilterState::GpsFilter::Any;

	if (m_FilterState.dateActive ||
		m_FilterState.gps != ImageFilterState::GpsFilter::Any)
	{
		m_bMetadataFiltersDirty = true;
	}
	ApplyFilters();
}

void QuiverImpl::ClearAllFilters()
{
	m_FilterState = ImageFilterState();
	m_bRegionFilterActive = false;
	m_bMetadataFiltersDirty = false;
	/* Resetting the controls emits changed/toggled/notify signals.  Without
	 * this guard each one re-enters OnFilterControlsChanged and runs a full
	 * ApplyFilters pass, which rebuilds both filter chains and clears the
	 * viewer/thumbnail caches repeatedly.  On a large list that looks like a
	 * freeze. */
	m_bUpdatingFilterControls = true;
	if (m_pFilterTextEntry)
		gtk_editable_set_text(GTK_EDITABLE(m_pFilterTextEntry), "");
	if (m_pFilterDateCheck)
		gtk_check_button_set_active(GTK_CHECK_BUTTON(m_pFilterDateCheck), FALSE);
	if (m_pFilterDateStart)
		gtk_editable_set_text(GTK_EDITABLE(m_pFilterDateStart), "");
	if (m_pFilterDateEnd)
		gtk_editable_set_text(GTK_EDITABLE(m_pFilterDateEnd), "");
	if (m_pFilterSizeCheck)
		gtk_check_button_set_active(GTK_CHECK_BUTTON(m_pFilterSizeCheck), FALSE);
	if (m_pFilterSizeMin)
		gtk_spin_button_set_value(GTK_SPIN_BUTTON(m_pFilterSizeMin), 0);
	if (m_pFilterSizeMax)
		gtk_spin_button_set_value(GTK_SPIN_BUTTON(m_pFilterSizeMax), 0);
	if (m_pFilterMediaDropdown)
		gtk_drop_down_set_selected(GTK_DROP_DOWN(m_pFilterMediaDropdown), 0);
	if (m_pFilterGpsDropdown)
		gtk_drop_down_set_selected(GTK_DROP_DOWN(m_pFilterGpsDropdown), 0);
	m_bUpdatingFilterControls = false;
	if (m_MapViewPtr)
	{
		m_MapViewPtr->ClearRegionFilterVisual();
		/* Clearing filters from map mode should also leave the user looking
		 * at the whole world, not at a stale close-up. */
		if (m_bMapMode)
			m_MapViewPtr->ZoomToWorld();
	}
	ApplyFilters();
}

void QuiverImpl::UpdateFilterButtonState()
{
	if (!m_pFilterButton)
		return;
	const bool active = !m_FilterState.IsEmpty();
	gtk_menu_button_set_icon_name(GTK_MENU_BUTTON(m_pFilterButton),
		active ? "funnel-off-symbolic" : "funnel-symbolic");
	if (active)
		gtk_widget_add_css_class(m_pFilterButton, "suggested-action");
	else
		gtk_widget_remove_css_class(m_pFilterButton, "suggested-action");
	gtk_widget_set_tooltip_text(m_pFilterButton,
		active ? "Filters active (click to edit)" : "Filter images");

	if (m_pFilterClearButton)
	{
		gtk_widget_set_sensitive(m_pFilterClearButton, active);
		if (active)
			gtk_widget_add_css_class(m_pFilterClearButton, "destructive-action");
		else
			gtk_widget_remove_css_class(m_pFilterClearButton, "destructive-action");
	}

	if (m_pFilterIndexLabel)
	{
		if (!m_bMetadataReady && m_MetadataTotal > 0)
		{
			char text[128];
			g_snprintf(text, sizeof(text), "Indexing dates and GPS… %zu/%zu",
				m_MetadataDone, m_MetadataTotal);
			gtk_label_set_text(GTK_LABEL(m_pFilterIndexLabel), text);
			gtk_widget_set_visible(m_pFilterIndexLabel, TRUE);
		}
		else
		{
			gtk_widget_set_visible(m_pFilterIndexLabel, FALSE);
		}
	}
}

void QuiverImpl::ApplyFilters()
{
	if (!m_BaseListFilter)
		return;

	ImageFilterState baseState = m_FilterState;
	baseState.area.active = false;
	const bool ready = m_bMetadataReady;
	MAP_DEBUG("ApplyFilters before base=%u browser=%u ready=%d area=%d "
		"date=%d gps=%d\n",
		m_BaseListFilter->GetSize(),
		m_BrowserListFilter ? m_BrowserListFilter->GetSize() : 0u,
		ready ? 1 : 0, baseState.area.active ? 1 : 0,
		baseState.dateActive ? 1 : 0, (int)baseState.gps);
	m_BaseListFilter->SetPredicate(
		[baseState, ready](const QuiverFile& f) {
			return baseState.MatchesBase(f, ready);
		});
	UpdateSpatialFilters();
	UpdateFilterButtonState();
	MAP_DEBUG("ApplyFilters after base=%u browser=%u\n",
		m_BaseListFilter->GetSize(),
		m_BrowserListFilter ? m_BrowserListFilter->GetSize() : 0u);
}

void QuiverImpl::UpdateSpatialFilters()
{
	const bool ready = m_bMetadataReady;
	const ImageFilterState state = m_FilterState;
	if (MapDebugVerbose())
	{
		MAP_DEBUG("UpdateSpatialFilters before base=%u browser=%u active=%p "
			"area=%d ready=%d lat=[%f,%f] lon=[%f,%f]\n",
			m_BaseListFilter ? m_BaseListFilter->GetSize() : 0u,
			m_BrowserListFilter ? m_BrowserListFilter->GetSize() : 0u,
			(void*)GetActiveImageListView().get(),
			state.area.active ? 1 : 0, ready ? 1 : 0,
			state.area.latMin, state.area.latMax,
			state.area.lonMin, state.area.lonMax);
	}

	if (m_BrowserListFilter)
	{
		/* The source is m_BaseListFilter, which already applied the
		 * text/date/size/media/GPS half.  Repeating MatchesBase() here ran
		 * the whole base predicate a second time for every item. */
		m_BrowserListFilter->SetPredicate(
			[state, ready](const QuiverFile& f) {
				if (state.area.active && f.IsFolder())
					return false;
				return !state.area.active || !ready || state.MatchesSpatial(f);
			});
	}

	m_bViewerFilterNeedsUpdate = true;
	if (m_bViewerMode)
		ApplyViewerRegionFilter();

	if (m_pQuiver)
		m_pQuiver->ImageChanged();
	IImageListViewPtr active = GetActiveImageListView();
	if (MapDebugVerbose())
	{
		MAP_DEBUG("UpdateSpatialFilters after base=%u browser=%u active=%p "
			"activeSize=%u current=%d\n",
			m_BaseListFilter ? m_BaseListFilter->GetSize() : 0u,
			m_BrowserListFilter ? m_BrowserListFilter->GetSize() : 0u,
			(void*)active.get(), active ? active->GetSize() : 0u,
			active && active->GetSize() > 0
				? (int)active->GetCurrentIndex() : -1);
	}
}

void QuiverImpl::ApplyViewerRegionFilter()
{
	if (!m_bViewerFilterNeedsUpdate || !m_ViewerListFilter)
		return;

	const bool ready = m_bMetadataReady;
	const ImageFilterState state = m_FilterState;
	if (MapDebugVerbose())
	{
		MAP_DEBUG("ApplyViewerRegionFilter ready=%d area=%d before=%u\n",
			ready ? 1 : 0, state.area.active ? 1 : 0,
			m_ViewerListFilter->GetSize());
	}
	/* As with the browser filter, the source is already the base subset. */
	m_ViewerListFilter->SetPredicate(
		[state, ready](const QuiverFile& f) {
			if (f.IsFolder())
				return false;
			return !state.area.active || !ready || state.MatchesSpatial(f);
		});

	if (m_ViewerPtr &&
		m_ViewerPtr->GetImageList() != IImageListViewPtr(m_ViewerListFilter))
	{
		m_ViewerPtr->SetImageList(IImageListViewPtr(m_ViewerListFilter));
	}
	m_bViewerFilterNeedsUpdate = false;
	if (MapDebugVerbose())
	{
		MAP_DEBUG("ApplyViewerRegionFilter after=%u\n",
			m_ViewerListFilter->GetSize());
	}
}



static GtkWidget* find_about_stack(GtkWidget *root)
{
	if (!root) return NULL;
	if (GTK_IS_STACK(root)) return root;
	for (GtkWidget *c = gtk_widget_get_first_child(root); c != NULL; c = gtk_widget_get_next_sibling(c))
	{
		GtkWidget *res = find_about_stack(c);
		if (res) return res;
	}
	return NULL;
}

static void on_about_visible_child_notify(GObject *gobject, GParamSpec *pspec, gpointer user_data)
{
	(void)pspec;
	GtkStack *stack = GTK_STACK(gobject);
	GtkWidget *box = GTK_WIDGET(user_data);
	const char *name = gtk_stack_get_visible_child_name(stack);
	gboolean is_license = (name && strcmp(name, "license") == 0);

	/* When viewing the license page, hide the logo and app name headers so the
	 * license text view expands to fill the full height and width of the dialog. */
	for (GtkWidget *c = gtk_widget_get_first_child(box); c != NULL; c = gtk_widget_get_next_sibling(c))
	{
		if (c != GTK_WIDGET(stack))
		{
			gtk_widget_set_visible(c, !is_license);
		}
	}
}

void Quiver::OnAbout()
{
	static const char szLicenseText[] =
		"Quiver is free software: you can redistribute it and/or modify\n"
		"it under the terms of the GNU General Public License as published by\n"
		"the Free Software Foundation, either version 2 of the License, or\n"
		"(at your option) any later version.\n\n"
		"Quiver is distributed in the hope that it will be useful,\n"
		"but WITHOUT ANY WARRANTY; without even the implied warranty of\n"
		"MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the\n"
		"GNU General Public License for more details.\n\n"
		"===================================================================\n"
		"Third-Party Libraries and Data\n"
		"===================================================================\n\n"
		"• GTK 4, GLib & GIO\n"
		"  License: GNU Lesser General Public License (LGPL) v2.1 or later\n"
		"  Copyright © 1995-2026 The GTK and GLib developers\n\n"
		"• Exiv2\n"
		"  License: GNU General Public License (GPL) v2.0 or later\n"
		"  Copyright © 2004-2026 Andreas Huggel and the Exiv2 authors\n\n"
		"• FFmpeg (libavformat, libavcodec, libavutil, libswscale)\n"
		"  License: GNU Lesser General Public License (LGPL) v2.1 or later\n"
		"  Copyright © 2000-2026 the FFmpeg developers\n\n"
		"• GStreamer\n"
		"  License: GNU Lesser General Public License (LGPL) v2.1 or later\n"
		"  Copyright © 1999-2026 the GStreamer developers\n\n"
		"• ZoneDetect\n"
		"  License: MIT License\n"
		"  Copyright © 2018 Bertold Van den Bergh (vandenbergh@bertold.org)\n"
		"  Permission is hereby granted, free of charge, to any person obtaining a copy\n"
		"  of this software and associated documentation files, to deal in the Software\n"
		"  without restriction, including without limitation the rights to use, copy,\n"
		"  modify, merge, publish, distribute, sublicense, and/or sell copies.\n\n"
		"• Timezone Boundary Data\n"
		"  Contains data from Natural Earth, placed in the Public Domain.\n"
		"  Contains information from timezone-boundary-builder (Evan Siroky),\n"
		"  made available under the Open Database License (ODbL).\n\n"
		"• Independent JPEG Group (libjpeg)\n"
		"  License: IJG License\n"
		"  Copyright © 1991-2010 Thomas G. Lane, Guido Vollbeding\n"
		"  This software is based in part on the work of the Independent JPEG Group.\n\n"
		"• ZLIB\n"
		"  License: zlib License\n"
		"  Copyright © 1995-2022 Jean-loup Gailly and Mark Adler\n\n"
		"• Boost C++ Libraries\n"
		"  License: Boost Software License 1.0\n"
		"  Copyright © Beman Dawes, David Abrahams, et al.\n\n"
		"• Natural Order String Comparison (strnatcmp)\n"
		"  License: zlib License\n"
		"  Copyright © 2000, 2004 Martin Pool\n\n"
		"• RSA Data Security MD5 Message-Digest Algorithm\n"
		"  Copyright © 1991-1992 RSA Data Security, Inc.\n"
		"  License to copy and use this software is granted provided that it is\n"
		"  identified as the 'RSA Data Security, Inc. MD5 Message-Digest Algorithm'.\n\n"
		"• Glycin / GdkPixbuf\n"
		"  License: GNU Lesser General Public License (LGPL) v2.1 or later\n"
		"  Copyright © GNOME Project and contributors\n";

	gtk_show_about_dialog(GTK_WINDOW(m_QuiverImplPtr->m_pQuiverWindow),
		"program-name", GETTEXT_PACKAGE,
		"version", PACKAGE_VERSION,
		"copyright", "Copyright \xc2\xa9 2008-2026 Mike Morrison",
		"comments", "A fast, responsive image and video viewer for GTK",
		"website", PACKAGE_BUGREPORT,
		"website-label", "Quiver Website",
		"license-type", GTK_LICENSE_CUSTOM,
		"license", szLicenseText,
		"wrap-license", TRUE,
		NULL);

	GtkWidget *about = GTK_WIDGET(g_object_get_data(
		G_OBJECT(m_QuiverImplPtr->m_pQuiverWindow), "gtk-about-dialog"));
	if (about)
	{
		gtk_window_set_resizable(GTK_WINDOW(about), TRUE);
		gtk_window_set_default_size(GTK_WINDOW(about), 780, 580);

		GtkWidget *stack = find_about_stack(about);
		GtkWidget *box = stack ? gtk_widget_get_parent(stack) : NULL;
		if (stack && box && !g_object_get_data(G_OBJECT(stack), "quiver-license-handler"))
		{
			g_object_set_data(G_OBJECT(stack), "quiver-license-handler", GINT_TO_POINTER(1));
			g_signal_connect(stack, "notify::visible-child-name",
				G_CALLBACK(on_about_visible_child_notify), box);
		}
	}
}


void Quiver::OnFullScreen()
{
	bool is_fs = gtk_window_is_fullscreen(GTK_WINDOW(m_QuiverImplPtr->m_pQuiverWindow))
		|| (GDK_WINDOW_STATE_FULLSCREEN & m_QuiverImplPtr->m_WindowState);
	if (is_fs)
	{
		gtk_window_unfullscreen(GTK_WINDOW(m_QuiverImplPtr->m_pQuiverWindow));
	}
	else
	{
		// timeout to hide mouse cursor
		gtk_window_fullscreen(GTK_WINDOW(m_QuiverImplPtr->m_pQuiverWindow));
	}
}

void QuiverImpl::UpdateUI()
{
	PreferencesPtr prefsPtr = Preferences::GetInstance();

	bool bInSlideShow = QuiverUtils::ToggleActionGetActive(ACTION_QUIVER_SLIDESHOW)
		|| (m_ViewerPtr && m_ViewerPtr->IsSlideShowRunning());

	if (bInSlideShow)
	{
		QuiverUtils::ToggleActionSetActive(ACTION_QUIVER_VIEW_MENUBAR, FALSE);
		QuiverUtils::ToggleActionSetActive(ACTION_QUIVER_VIEW_TOOLBAR_MAIN, FALSE);
		QuiverUtils::ToggleActionSetActive(ACTION_QUIVER_VIEW_STATUSBAR, FALSE);
		QuiverUtils::ToggleActionSetActive(ACTION_QUIVER_VIEW_PROPERTIES, FALSE);
		if (m_pHeaderBar)
		{
			gtk_widget_set_visible(m_pHeaderBar, FALSE);
		}
	}
	else
	{
		bool bShow = prefsPtr->GetBoolean(QUIVER_PREFS_APP,QUIVER_PREFS_APP_PROPS_SHOW);
		if (bShow)
		{
			QuiverUtils::ToggleActionSetActive(ACTION_QUIVER_VIEW_PROPERTIES, TRUE);
		}

		if (GDK_WINDOW_STATE_FULLSCREEN & m_WindowState)
		{
			bool bShowTB = prefsPtr->GetBoolean(QUIVER_PREFS_APP,QUIVER_PREFS_APP_TOOLBAR_SHOW_FS, false);
			QuiverUtils::ToggleActionSetActive(ACTION_QUIVER_VIEW_TOOLBAR_MAIN, bShowTB);

			bool bShowMB = prefsPtr->GetBoolean(QUIVER_PREFS_APP,QUIVER_PREFS_APP_MENUBAR_SHOW_FS, false);
			QuiverUtils::ToggleActionSetActive(ACTION_QUIVER_VIEW_MENUBAR, bShowMB);
			
			bool bShow = prefsPtr->GetBoolean(QUIVER_PREFS_APP,QUIVER_PREFS_APP_STATUSBAR_SHOW_FS, false);
			QuiverUtils::ToggleActionSetActive(ACTION_QUIVER_VIEW_STATUSBAR, bShow);

			if (m_pHeaderBar)
			{
				gtk_widget_set_visible(m_pHeaderBar, (bShowTB || bShowMB) ? TRUE : FALSE);
			}
		}
		else
		{
			prefsPtr->SetBoolean(QUIVER_PREFS_APP,QUIVER_PREFS_APP_WINDOW_FULLSCREEN, false);
			// show widgets
			bool bShow = prefsPtr->GetBoolean(QUIVER_PREFS_APP,QUIVER_PREFS_APP_TOOLBAR_SHOW);
			QuiverUtils::ToggleActionSetActive(ACTION_QUIVER_VIEW_TOOLBAR_MAIN, bShow);
			
			bShow = prefsPtr->GetBoolean(QUIVER_PREFS_APP,QUIVER_PREFS_APP_MENUBAR_SHOW);
			QuiverUtils::ToggleActionSetActive(ACTION_QUIVER_VIEW_MENUBAR, bShow);
			
			bShow = prefsPtr->GetBoolean(QUIVER_PREFS_APP,QUIVER_PREFS_APP_STATUSBAR_SHOW);
			QuiverUtils::ToggleActionSetActive(ACTION_QUIVER_VIEW_STATUSBAR, bShow);

			if (m_pHeaderBar)
			{
				gtk_widget_set_visible(m_pHeaderBar, TRUE);
			}
		}
	}
}


void QuiverImpl::BrowserEventHandler::HandleSelectionChanged(BrowserEventPtr event_ptr)
{ (void)event_ptr; 
	list<unsigned int> selection = parent->m_BrowserPtr->GetSelection();
	list<unsigned int>::iterator itr;
	
	unsigned long long total_size = 0;
	
	// n items selected (xx kb)
	for (itr = selection.begin(); selection.end() != itr; ++itr)
	{
		if (*itr < parent->m_ImageListPtr->GetSize())
		{
			QuiverFile f = (*parent->m_ImageListPtr)[*itr];
			total_size += f.GetFileSize();
		}
	}
	
	char status_text[256];
	g_snprintf(status_text, 256, "%lu items selected (%llu bytes)",(unsigned long)selection.size(), (unsigned long long)total_size);

	//parent->m_StatusbarPtr->SetText(status_text);
	parent->UpdateExternalToolsSensitivity();
}

void QuiverImpl::BrowserEventHandler::HandleItemActivated(BrowserEventPtr event_ptr)
{ (void)event_ptr; 
	if (0 != parent->m_ImageListPtr->GetSize() && parent->m_ImageListPtr->GetCurrent().IsFolder())
	{
		list<string> file_list;
		GdkModifierType mods = parent->m_BrowserPtr->GetLastActivateModifiers();
		bool bSelectPreview = (0 != (mods & (GDK_SHIFT_MASK | GDK_CONTROL_MASK)));
		string currentItem;
		if (bSelectPreview)
		{
			currentItem = parent->m_BrowserPtr->GetCurrentFolderChild();
		}
		file_list.push_back(parent->m_ImageListPtr->GetCurrent().GetURI());
		parent->m_ImageListPtr->UpdateImageListAsync(&file_list, false, !bSelectPreview, currentItem);
	}
	else
	{
		parent->m_pQuiver->ShowViewer();
	}
}

void QuiverImpl::BrowserEventHandler::HandleCursorChanged(BrowserEventPtr event_ptr)
{ (void)event_ptr; 
	parent->m_pQuiver->ImageChanged();
}

void QuiverImpl::ViewerEventHandler::HandleItemActivated(ViewerEventPtr event_ptr)
{ (void)event_ptr; 
	parent->m_pQuiver->ShowBrowser();
}

void QuiverImpl::ViewerEventHandler::HandleItemClicked(ViewerEventPtr event_ptr)
{ (void)event_ptr; 
	parent->m_pQuiver->OnFullScreen();
}

void QuiverImpl::ViewerEventHandler::HandleCursorChanged(ViewerEventPtr event_ptr)
{ (void)event_ptr; 
	parent->m_pQuiver->ImageChanged();
}


void QuiverImpl::ViewerEventHandler::HandleSlideShowStarted(ViewerEventPtr event_ptr)
{ (void)event_ptr; 
	if (!QuiverUtils::ToggleActionGetActive(ACTION_QUIVER_SLIDESHOW))
	{
		parent->m_bWasViewerModeBeforeSlideShow = parent->m_bViewerMode;
	}
	PreferencesPtr prefs = Preferences::GetInstance();
	
	bool bFS = (gboolean)prefs->GetBoolean(QUIVER_PREFS_SLIDESHOW, QUIVER_PREFS_SLIDESHOW_FULLSCREEN, TRUE);
	bool was_fullscreen = gtk_window_is_fullscreen(GTK_WINDOW(parent->m_pQuiverWindow))
		|| (GDK_WINDOW_STATE_FULLSCREEN & parent->m_WindowState);

	if (bFS && !was_fullscreen)
	{
		parent->m_bSlideShowRestoreFromFS = true;
		parent->m_pQuiver->OnFullScreen();
	}
	else
	{
		parent->m_bSlideShowRestoreFromFS = false;
	}

	QuiverUtils::ToggleActionSetState(ACTION_QUIVER_SLIDESHOW, TRUE);

	parent->UpdateUI();

	/* keep the display on for the whole show */
	parent->SetScreenAwake(true);
}

void QuiverImpl::ViewerEventHandler::HandleSlideShowStopped(ViewerEventPtr event_ptr)
{ (void)event_ptr; 
	// return from FS if necessary
	if (parent->m_bSlideShowRestoreFromFS)
	{
		parent->m_bSlideShowRestoreFromFS = false;
		if (gtk_window_is_fullscreen(GTK_WINDOW(parent->m_pQuiverWindow)) || (GDK_WINDOW_STATE_FULLSCREEN & parent->m_WindowState))
		{
			gtk_window_unfullscreen(GTK_WINDOW(parent->m_pQuiverWindow));
			parent->m_WindowState = 0;
		}
	}

	QuiverUtils::ToggleActionSetState(ACTION_QUIVER_SLIDESHOW, FALSE);

	if (parent->m_bViewerMode && !parent->m_bWasViewerModeBeforeSlideShow)
	{
		parent->m_pQuiver->ShowBrowser();
	}

	parent->UpdateUI();

	// let the display blank again now that the show is over
	parent->SetScreenAwake(false);
}

void QuiverImpl::ViewerEventHandler::HandleVideoPlaybackStarted(ViewerEventPtr event_ptr)
{ (void)event_ptr;
	parent->SetScreenAwake(true);
}

void QuiverImpl::ViewerEventHandler::HandleVideoPlaybackStopped(ViewerEventPtr event_ptr)
{ (void)event_ptr;
	parent->SetScreenAwake(false);
}


void QuiverImpl::PreferencesEventHandler::HandlePreferenceChanged(PreferencesEventPtr event)
{
	if (event != NULL &&
		event->GetSection() == QUIVER_PREFS_APP &&
		event->GetKey() == QUIVER_PREFS_APP_FORCE_DARK_THEME)
	{
		parent->m_pQuiver->ApplyForceDarkTheme();
	}
}

void QuiverImpl::BookmarksEventHandler::HandleBookmarkChanged(BookmarksEventPtr event)
{ (void)event; 
	parent->LoadBookmarks();
}

void QuiverImpl::ExternalToolsEventHandler::HandleExternalToolChanged(ExternalToolsEventPtr event)
{ (void)event; 
	parent->LoadExternalTools();
}

void Quiver::OnShowProperties(bool bShow /* = true */)
{
	PreferencesPtr prefsPtr = Preferences::GetInstance();
	prefsPtr->SetBoolean(QUIVER_PREFS_APP,QUIVER_PREFS_APP_PROPS_SHOW, bShow);

	/* The action can fire while the UI is still being built up, so ignore
	 * a request that arrives before there is a pane to act on. */
	if (NULL == m_QuiverImplPtr->m_pNBProperties) return;
	
	if (bShow)
	{
		gtk_widget_set_visible(m_QuiverImplPtr->m_pNBProperties, TRUE);
		int total_w = gtk_widget_get_width(m_QuiverImplPtr->m_pHPanedMainArea);
		if (total_w <= 0)
		{
			total_w = m_QuiverImplPtr->m_iAppWidth;
		}
		int pos = gtk_paned_get_position(GTK_PANED(m_QuiverImplPtr->m_pHPanedMainArea));
		int saved_pos = prefsPtr->GetInteger(QUIVER_PREFS_APP, QUIVER_PREFS_APP_HPANE_POS, 0);

		if (saved_pos > 50 && saved_pos < total_w - 50)
		{
			gtk_paned_set_position(GTK_PANED(m_QuiverImplPtr->m_pHPanedMainArea), saved_pos);
		}
		else if (pos <= 50 || pos >= total_w - 50)
		{
			int new_pos = total_w > 400 ? total_w - 300 : total_w * 3 / 4;
			gtk_paned_set_position(GTK_PANED(m_QuiverImplPtr->m_pHPanedMainArea), new_pos);
		}

		if (m_QuiverImplPtr->m_ImageListPtr && m_QuiverImplPtr->m_ImageListPtr->GetSize() > 0)
		{
			QuiverFile f = m_QuiverImplPtr->m_ImageListPtr->GetCurrent();
			m_QuiverImplPtr->m_PropertyView.SetQuiverFile(f);
		}
	}
	else
	{
		int pos = gtk_paned_get_position(GTK_PANED(m_QuiverImplPtr->m_pHPanedMainArea));
		int total_w = gtk_widget_get_width(m_QuiverImplPtr->m_pHPanedMainArea);
		if (total_w > 0 && pos > 50 && pos < total_w - 50)
		{
			prefsPtr->SetInteger(QUIVER_PREFS_APP, QUIVER_PREFS_APP_HPANE_POS, pos);
		}
		gtk_widget_set_visible(m_QuiverImplPtr->m_pNBProperties, FALSE);
	}
}

void Quiver::OnQuit()
{
	if (m_QuiverImplPtr->CanClose())
	{
		Close();
	}
}

void Quiver::OnOpenFile()
{
	GtkFileDialog* dialog = gtk_file_dialog_new();
	gtk_file_dialog_set_title(dialog, "Open File");

	GMainLoop *loop = g_main_loop_new(NULL, FALSE);
	GFile *result_file = NULL;
	g_object_ref(dialog);
	g_object_set_data(G_OBJECT(dialog), "loop", loop);

	gtk_file_dialog_open(dialog, GTK_WINDOW(m_QuiverImplPtr->m_pQuiverWindow), NULL,
		GAsyncReadyCallback(+[](GObject *source, GAsyncResult *res, gpointer data) {
			GFile **out = (GFile**)data;
			*out = gtk_file_dialog_open_finish(GTK_FILE_DIALOG(source), res, NULL);
			GMainLoop *l = (GMainLoop*)g_object_get_data(source, "loop");
			g_main_loop_quit(l);
		}), &result_file);

	g_main_loop_run(loop);
	g_main_loop_unref(loop);

	if (result_file)
	{
		char *filename = g_file_get_path(result_file);
		list<string> file_list;
		file_list.push_back(filename);
		m_QuiverImplPtr->m_ImageListPtr->SetImageList(&file_list);
		g_free (filename);
		g_object_unref(result_file);
	}

	g_object_unref(dialog);
}

void Quiver::OnOpenFolder()
{
	GtkFileDialog* dialog = gtk_file_dialog_new();
	gtk_file_dialog_set_title(dialog, "Open Folder");

	GMainLoop *loop = g_main_loop_new(NULL, FALSE);
	GFile *result_file = NULL;
	g_object_ref(dialog);
	g_object_set_data(G_OBJECT(dialog), "loop", loop);

	gtk_file_dialog_select_folder(dialog, GTK_WINDOW(m_QuiverImplPtr->m_pQuiverWindow), NULL,
		GAsyncReadyCallback(+[](GObject *source, GAsyncResult *res, gpointer data) {
			GFile **out = (GFile**)data;
			*out = gtk_file_dialog_select_folder_finish(GTK_FILE_DIALOG(source), res, NULL);
			GMainLoop *l = (GMainLoop*)g_object_get_data(source, "loop");
			g_main_loop_quit(l);
		}), &result_file);

	g_main_loop_run(loop);
	g_main_loop_unref(loop);

	if (result_file)
	{
		char *filename = g_file_get_path(result_file);
		list<string> file_list;
		file_list.push_back(filename);
		m_QuiverImplPtr->m_ImageListPtr->SetImageList(&file_list);
		g_free (filename);
		g_object_unref(result_file);
	}

	g_object_unref(dialog);
}

void Quiver::OnSlideShow(bool bStart)
{
	if( bStart )
	{
		m_QuiverImplPtr->m_bWasViewerModeBeforeSlideShow = m_QuiverImplPtr->m_bViewerMode;
		PreferencesPtr prefsPtr = Preferences::GetInstance();
		bool bRandomOrder = 
			prefsPtr->GetBoolean(QUIVER_PREFS_SLIDESHOW,QUIVER_PREFS_SLIDESHOW_RANDOM_ORDER,false);

		if (bRandomOrder)
		{
			QuiverUtils::SetRadioActionCurrent(ACTION_QUIVER_SORT_BY_NAME_NATURAL, ImageList::SORT_BY_RANDOM);
			m_QuiverImplPtr->m_ImageListPtr->Sort(ImageList::SORT_BY_RANDOM, true, false);
			m_QuiverImplPtr->m_ImageListPtr->SetCurrentIndex(0);
		}

		ShowViewer();
		m_QuiverImplPtr->m_ViewerPtr->SlideShowStart();
	}
	else
	{
		PreferencesPtr prefsPtr = Preferences::GetInstance();
		{
			int sortby = prefsPtr->GetInteger(QUIVER_PREFS_APP,QUIVER_PREFS_APP_SORT_BY,ImageList::SORT_BY_FILENAME_NATURAL);
			if (sortby < ImageList::SORT_BY_FILENAME || sortby > ImageList::SORT_BY_RANDOM)
			{
				sortby = ImageList::SORT_BY_FILENAME_NATURAL;
			}
			QuiverUtils::SetRadioActionCurrent(ACTION_QUIVER_SORT_BY_NAME_NATURAL, sortby);
			bool bDec = prefsPtr->GetBoolean(QUIVER_PREFS_APP, QUIVER_PREFS_APP_SORT_REVERSED, false);
			if (m_QuiverImplPtr->m_ImageListPtr->GetSortBy() != (ImageList::SortBy)sortby ||
			    m_QuiverImplPtr->m_ImageListPtr->GetSortAscending() != !bDec)
			{
				m_QuiverImplPtr->m_ImageListPtr->Sort((ImageList::SortBy)sortby, !bDec, false);
			}
		}

		m_QuiverImplPtr->m_ViewerPtr->SlideShowStop();

		if (m_QuiverImplPtr->m_bSlideShowRestoreFromFS)
		{
			m_QuiverImplPtr->m_bSlideShowRestoreFromFS = false;
			if (gtk_window_is_fullscreen(GTK_WINDOW(m_QuiverImplPtr->m_pQuiverWindow)) || (GDK_WINDOW_STATE_FULLSCREEN & m_QuiverImplPtr->m_WindowState))
			{
				gtk_window_unfullscreen(GTK_WINDOW(m_QuiverImplPtr->m_pQuiverWindow));
				m_QuiverImplPtr->m_WindowState = 0;
			}
		}

		if (!m_QuiverImplPtr->m_bWasViewerModeBeforeSlideShow)
		{
			ShowBrowser();
		}
	}
}

void Quiver::AbortSlideShow()
{
	bool bInSlideShow = QuiverUtils::ToggleActionGetActive(ACTION_QUIVER_SLIDESHOW)
		|| m_QuiverImplPtr->m_ViewerPtr->IsSlideShowRunning();
	if (!bInSlideShow)
		return;

	PreferencesPtr prefsPtr = Preferences::GetInstance();
	int sortby = prefsPtr->GetInteger(QUIVER_PREFS_APP, QUIVER_PREFS_APP_SORT_BY, ImageList::SORT_BY_FILENAME_NATURAL);
	if (sortby < ImageList::SORT_BY_FILENAME || sortby > ImageList::SORT_BY_RANDOM)
	{
		sortby = ImageList::SORT_BY_FILENAME_NATURAL;
	}
	QuiverUtils::SetRadioActionCurrent(ACTION_QUIVER_SORT_BY_NAME_NATURAL, sortby);
	bool bDec = prefsPtr->GetBoolean(QUIVER_PREFS_APP, QUIVER_PREFS_APP_SORT_REVERSED, false);
	if (m_QuiverImplPtr->m_ImageListPtr->GetSortBy() != (ImageList::SortBy)sortby ||
	    m_QuiverImplPtr->m_ImageListPtr->GetSortAscending() != !bDec)
	{
		m_QuiverImplPtr->m_ImageListPtr->Sort((ImageList::SortBy)sortby, !bDec, false);
	}

	m_QuiverImplPtr->m_ViewerPtr->SlideShowStop();
	QuiverUtils::ToggleActionSetState(ACTION_QUIVER_SLIDESHOW, FALSE);

	if (m_QuiverImplPtr->m_bSlideShowRestoreFromFS)
	{
		m_QuiverImplPtr->m_bSlideShowRestoreFromFS = false;
		if (gtk_window_is_fullscreen(GTK_WINDOW(m_QuiverImplPtr->m_pQuiverWindow)) || (GDK_WINDOW_STATE_FULLSCREEN & m_QuiverImplPtr->m_WindowState))
		{
			gtk_window_unfullscreen(GTK_WINDOW(m_QuiverImplPtr->m_pQuiverWindow));
			m_QuiverImplPtr->m_WindowState = 0;
		}
	}

	if (m_QuiverImplPtr->m_bViewerMode && !m_QuiverImplPtr->m_bWasViewerModeBeforeSlideShow)
	{
		ShowBrowser();
	}

	m_QuiverImplPtr->UpdateUI();
}

void Quiver::OnShowToolbar(bool bShow)
{
	PreferencesPtr prefsPtr = Preferences::GetInstance();

	bool bInSlideShow = QuiverUtils::ToggleActionGetActive(ACTION_QUIVER_SLIDESHOW);

	if (!bInSlideShow)
	{
		if (GDK_WINDOW_STATE_FULLSCREEN & m_QuiverImplPtr->m_WindowState)
		{
			prefsPtr->SetBoolean(QUIVER_PREFS_APP,QUIVER_PREFS_APP_TOOLBAR_SHOW_FS, bShow);
		}
		else
		{
			prefsPtr->SetBoolean(QUIVER_PREFS_APP,QUIVER_PREFS_APP_TOOLBAR_SHOW, bShow);
		}
	}

	if (m_QuiverImplPtr->m_pToolbar)
	{
		gtk_widget_set_visible(m_QuiverImplPtr->m_pToolbar, bShow ? TRUE : FALSE);
	}

	if (bShow)
	{
		if (m_QuiverImplPtr->m_pHeaderBar)
		{
			gtk_widget_set_visible(m_QuiverImplPtr->m_pHeaderBar, TRUE);
		}
	}
	else if (GDK_WINDOW_STATE_FULLSCREEN & m_QuiverImplPtr->m_WindowState)
	{
		bool bShowMB = QuiverUtils::ToggleActionGetActive(ACTION_QUIVER_VIEW_MENUBAR);
		if (!bShowMB && m_QuiverImplPtr->m_pHeaderBar)
		{
			gtk_widget_set_visible(m_QuiverImplPtr->m_pHeaderBar, FALSE);
		}
	}
}

void Quiver::OnShowStatusbar(bool bShow)
{
	PreferencesPtr prefsPtr = Preferences::GetInstance();
	bool bInSlideShow = QuiverUtils::ToggleActionGetActive(ACTION_QUIVER_SLIDESHOW);

	if (!bInSlideShow)
	{
		if (GDK_WINDOW_STATE_FULLSCREEN & m_QuiverImplPtr->m_WindowState)
		{
			prefsPtr->SetBoolean(QUIVER_PREFS_APP,QUIVER_PREFS_APP_STATUSBAR_SHOW_FS, bShow);
		}
		else
		{
			prefsPtr->SetBoolean(QUIVER_PREFS_APP,QUIVER_PREFS_APP_STATUSBAR_SHOW, bShow);
		}
	}

	if (bShow)
	{
		gtk_widget_set_visible(m_QuiverImplPtr->m_StatusbarPtr->GetWidget(), TRUE);
	}
	else
	{
		gtk_widget_set_visible(m_QuiverImplPtr->m_StatusbarPtr->GetWidget(), FALSE);
	}
}

void Quiver::OnShowMenubar(bool bShow)
{
	PreferencesPtr prefsPtr = Preferences::GetInstance();

	bool bInSlideShow = QuiverUtils::ToggleActionGetActive(ACTION_QUIVER_SLIDESHOW);

	if (!bInSlideShow)
	{
		if (GDK_WINDOW_STATE_FULLSCREEN & m_QuiverImplPtr->m_WindowState)
		{
			prefsPtr->SetBoolean(QUIVER_PREFS_APP,QUIVER_PREFS_APP_MENUBAR_SHOW_FS, bShow);
		}
		else
		{
			prefsPtr->SetBoolean(QUIVER_PREFS_APP,QUIVER_PREFS_APP_MENUBAR_SHOW, bShow);
		}
	}

	if (m_QuiverImplPtr->m_pMenuButton)
	{
		gtk_widget_set_visible(m_QuiverImplPtr->m_pMenuButton, bShow ? TRUE : FALSE);
	}

	if (bShow)
	{
		if (m_QuiverImplPtr->m_pHeaderBar)
		{
			gtk_widget_set_visible(m_QuiverImplPtr->m_pHeaderBar, TRUE);
		}
	}
	else if (GDK_WINDOW_STATE_FULLSCREEN & m_QuiverImplPtr->m_WindowState)
	{
		bool bShowTB = QuiverUtils::ToggleActionGetActive(ACTION_QUIVER_VIEW_TOOLBAR_MAIN);
		if (!bShowTB && m_QuiverImplPtr->m_pHeaderBar)
		{
			gtk_widget_set_visible(m_QuiverImplPtr->m_pHeaderBar, FALSE);
		}
	}
}

static void quiver_escape_action(QuiverImpl *pQuiverImpl)
{
	QuiverMetricTimer t_escape("input", "escape action");
	const gint64 key_us = g_last_escape_key_us;
	g_last_escape_key_us = 0;
	if (key_us != 0)
	{
		quiver_metric_emit("input", "escape key to action",
			(gdouble)(quiver_metrics_now_us() - key_us) / 1000.0, "ms");
	}

	// this action will do one of the following

	Quiver *pQuiver = pQuiverImpl->m_pQuiver;

	bool bInSlideShow = QuiverUtils::ToggleActionGetActive(ACTION_QUIVER_SLIDESHOW)
		|| pQuiverImpl->m_ViewerPtr->IsSlideShowRunning();
	if (bInSlideShow)
	{
		pQuiver->AbortSlideShow();
		return;
	}

	bool bDoneSomething = false;

	if (GDK_WINDOW_STATE_FULLSCREEN & pQuiverImpl->m_WindowState)
	{
		// 3. if in browser and fullscreen, return to unfullscreen mode
		pQuiver->OnFullScreen();
		bDoneSomething = true;
	}

	if (!bDoneSomething && pQuiverImpl->m_bViewerMode)
	{
		// 1. if in viewer and zoomed return to zoom fit
		bDoneSomething = pQuiverImpl->m_ViewerPtr->ResetViewMode();

		if (!bDoneSomething)
		{
			// 2. if in viewer and zoom fit return to browser
			pQuiver->ShowBrowser();
		}
	}
	else if (!bDoneSomething && pQuiverImpl->m_bMapMode)
	{
		// In map mode Escape first drops an active region filter, then
		// returns to the browser.
		if (pQuiverImpl->m_bRegionFilterActive)
		{
			if (pQuiverImpl->m_MapViewPtr)
				pQuiverImpl->m_MapViewPtr->ClearRegionFilterVisual();
			pQuiverImpl->ClearRegionFilter();
		}
		else
		{
			pQuiver->ShowBrowser();
		}
	}
}

static bool GetSiblingDirectoryURI(ImageListPtr imgList, bool bNext, std::string& outTargetURI)
{
	if (!imgList)
		return false;

	std::list<std::string> folders = imgList->GetFolderList();
	if (folders.empty() && imgList->GetSize() > 0)
	{
		QuiverFile cur = imgList->GetCurrent();
		const char* cur_uri = cur.GetURI();
		if (cur_uri && cur_uri[0] != '\0')
		{
			GFile* curFile = g_file_new_for_uri(cur_uri);
			if (curFile)
			{
				GFile* curParent = g_file_get_parent(curFile);
				if (curParent)
				{
					char* parent_uri = g_file_get_uri(curParent);
					if (parent_uri)
					{
						folders.push_back(parent_uri);
						g_free(parent_uri);
					}
					g_object_unref(curParent);
				}
				g_object_unref(curFile);
			}
		}
	}

	if (folders.empty())
		return false;

	std::string currentFolder = folders.back();
	GFile* curFolderFile = g_file_new_for_uri(currentFolder.c_str());
	if (!curFolderFile)
		return false;

	GFile* parentDir = g_file_get_parent(curFolderFile);
	if (!parentDir)
	{
		g_object_unref(curFolderFile);
		return false;
	}

	std::vector<std::pair<std::string, std::string>> siblings; // name, uri
	GFileEnumerator* enumerator = g_file_enumerate_children(
		parentDir,
		G_FILE_ATTRIBUTE_STANDARD_NAME ","
		G_FILE_ATTRIBUTE_STANDARD_TYPE ","
		G_FILE_ATTRIBUTE_STANDARD_IS_HIDDEN,
		G_FILE_QUERY_INFO_NONE,
		NULL,
		NULL);

	if (enumerator)
	{
		GFileInfo* info = NULL;
		while ((info = g_file_enumerator_next_file(enumerator, NULL, NULL)) != NULL)
		{
			const char* name = g_file_info_get_name(info);
			const bool hidden = g_file_info_has_attribute(info, G_FILE_ATTRIBUTE_STANDARD_IS_HIDDEN)
				&& g_file_info_get_is_hidden(info);
			if (name && name[0] != '.' && !hidden)
			{
				if (g_file_info_get_file_type(info) == G_FILE_TYPE_DIRECTORY)
				{
					GFile* child = g_file_get_child(parentDir, name);
					if (child)
					{
						char* child_uri = g_file_get_uri(child);
						if (child_uri)
						{
							siblings.emplace_back(std::string(name), std::string(child_uri));
							g_free(child_uri);
						}
						g_object_unref(child);
					}
				}
			}
			g_object_unref(info);
		}
		g_object_unref(enumerator);
	}

	g_object_unref(parentDir);

	if (siblings.empty())
	{
		g_object_unref(curFolderFile);
		return false;
	}

	std::sort(siblings.begin(), siblings.end(), [](const auto& a, const auto& b) {
		return strnatcasecmp(a.first.c_str(), b.first.c_str()) < 0;
	});

	int currentIdx = -1;
	for (size_t i = 0; i < siblings.size(); ++i)
	{
		GFile* sibFile = g_file_new_for_uri(siblings[i].second.c_str());
		if (sibFile)
		{
			if (g_file_equal(sibFile, curFolderFile) || siblings[i].second == currentFolder)
			{
				currentIdx = (int)i;
				g_object_unref(sibFile);
				break;
			}
			g_object_unref(sibFile);
		}
	}

	g_object_unref(curFolderFile);

	if (currentIdx == -1)
		return false;

	int targetIdx = bNext ? (currentIdx + 1) : (currentIdx - 1);
	if (targetIdx < 0 || targetIdx >= (int)siblings.size())
		return false;

	outTargetURI = siblings[targetIdx].second;
	return true;
}

static void quiver_new_action_handler_cb(GSimpleAction *action, GVariant *parameter, gpointer data)
{ (void)parameter; 
	QuiverImpl *pQuiverImpl = (QuiverImpl*)data;
	Quiver *pQuiver;
	pQuiver = pQuiverImpl->m_pQuiver;
	
	const gchar * szAction = g_action_get_name(G_ACTION(action));

	//printf("quiver_new_action_handler_cb: %s\n",szAction);

	if (0 == strcmp(szAction,ACTION_QUIVER_CLOSE) 
	    || 0 == strcmp(szAction,ACTION_QUIVER_CLOSE_2) 
	    || 0 == strcmp(szAction,ACTION_QUIVER_CLOSE_3) 
	    || 0 == strcmp(szAction,ACTION_QUIVER_CLOSE_4))
	{
		pQuiver->OnQuit();
	}
	else if (0 == strcmp(szAction,ACTION_QUIVER_ESCAPE) )
	{
		quiver_escape_action(pQuiverImpl);
	}
	else if (0 == strcmp(szAction,ACTION_QUIVER_OPEN))
	{
		pQuiver->OnOpenFile();
	}
	else if (0 == strcmp(szAction,ACTION_QUIVER_OPEN_FOLDER))
	{
		pQuiver->OnOpenFolder();
	}
	else if (0 == strcmp(szAction,ACTION_QUIVER_VIEW_PROPERTIES))
	{
		pQuiver->OnShowProperties(QuiverUtils::ToggleActionGetActive(szAction));
	}
	else if (0 == strcmp(szAction,ACTION_QUIVER_VIEW_TOOLBAR_MAIN))
	{
		pQuiver->OnShowToolbar(QuiverUtils::ToggleActionGetActive(szAction));
	}
	else if (0 == strcmp(szAction,ACTION_QUIVER_VIEW_MENUBAR))
	{
		pQuiver->OnShowMenubar(QuiverUtils::ToggleActionGetActive(szAction));
	}
	else if (0 == strcmp(szAction, ACTION_QUIVER_VIEW_STATUSBAR))
	{
		pQuiver->OnShowStatusbar(QuiverUtils::ToggleActionGetActive(szAction));
	}
	else if (0 == strcmp(szAction,ACTION_QUIVER_FULLSCREEN)
	)
	{
		pQuiver->OnFullScreen();
	}
	else if (0 == strcmp(szAction,ACTION_QUIVER_UI_MODE_BROWSER))
	{
		pQuiver->ShowBrowser();
	}		
	else if (0 == strcmp(szAction,ACTION_QUIVER_UI_MODE_VIEWER))
	{
		pQuiver->ShowViewer();
	}
	else if (0 == strcmp(szAction,ACTION_QUIVER_UI_MODE_MAP))
	{
		pQuiver->ShowMap();
	}
	else if (0 == strcmp(szAction, ACTION_QUIVER_ABOUT))
	{
		pQuiver->OnAbout();
	}
	else if (0 == strcmp(szAction, ACTION_QUIVER_UNDO_DELETE))
	{
		pQuiverImpl->OnUndoDelete();
	}
	else if (0 == strcmp(szAction,ACTION_QUIVER_SLIDESHOW))
	{
		pQuiver->OnSlideShow(QuiverUtils::ToggleActionGetActive(szAction));
	}
	else if (0 == strcmp(szAction,ACTION_QUIVER_PREFERENCES))
	{
		/* PreferencesDialog is a singleton: ShowDialog() reuses an already-open
		 * window instead of stacking duplicates. */
		PreferencesDlg::ShowDialog();
	}
	else if(0 == strcmp(szAction,ACTION_QUIVER_SAVE))
	{
		pQuiverImpl->Save();
	}
	else if(0 == strcmp(szAction,ACTION_QUIVER_SAVE_AS))
	{
		pQuiverImpl->SaveAs();	
	}
	else if (0 == strcmp(szAction, ACTION_QUIVER_OPEN_RECENT))
	{
		if (NULL != parameter)
		{
			pQuiverImpl->OnOpenRecent(g_variant_get_string(parameter, NULL));
		}
	}
	else if(0 == strcmp(szAction,ACTION_QUIVER_SORT_BY_NAME)
	     || 0 == strcmp(szAction,ACTION_QUIVER_SORT_BY_NAME_NATURAL)
	     || 0 == strcmp(szAction,ACTION_QUIVER_SORT_BY_DATE)
	     || 0 == strcmp(szAction,ACTION_QUIVER_SORT_BY_DATE_MODIFIED)
	     || 0 == strcmp(szAction,ACTION_QUIVER_SORT_BY_FILE_SIZE)
	     || 0 == strcmp(szAction,ACTION_QUIVER_SORT_BY_RANDOM))
	{
		bool bAsc = ( FALSE == QuiverUtils::ToggleActionGetActive(ACTION_QUIVER_SORT_DESCENDING) );

		gint sortby = QuiverUtils::GetRadioActionCurrent(szAction);
		pQuiverImpl->m_ImageListPtr->Sort((ImageList::SortBy)sortby, bAsc, true);

		bool bInSlideShow = QuiverUtils::ToggleActionGetActive(ACTION_QUIVER_SLIDESHOW);

		if (!bInSlideShow)
		{
			PreferencesPtr prefsPtr = Preferences::GetInstance();
			prefsPtr->SetInteger(QUIVER_PREFS_APP,QUIVER_PREFS_APP_SORT_BY,sortby);
		}

	}
	else if(0 == strcmp(szAction,ACTION_QUIVER_SORT_DESCENDING))
	{
		// should just reverse the list
		pQuiverImpl->m_ImageListPtr->Reverse();
		PreferencesPtr prefsPtr = Preferences::GetInstance();

		bool bDec = QuiverUtils::ToggleActionGetActive(ACTION_QUIVER_SORT_DESCENDING);
		prefsPtr->SetBoolean(QUIVER_PREFS_APP,QUIVER_PREFS_APP_SORT_REVERSED,bDec);
	}
	else if(0 == strcmp(szAction,ACTION_QUIVER_GO_FOLDER_PARENT))
	{
		list<string> folders;
		folders = pQuiverImpl->m_ImageListPtr->GetFolderList();
		if (folders.empty() && pQuiverImpl->m_ImageListPtr->GetSize() > 0)
		{
			QuiverFile cur = pQuiverImpl->m_ImageListPtr->GetCurrent();
			const char* cur_uri = cur.GetURI();
			if (cur_uri && cur_uri[0] != '\0')
			{
				GFile* curFile = g_file_new_for_uri(cur_uri);
				if (curFile)
				{
					GFile* curParent = g_file_get_parent(curFile);
					if (curParent)
					{
						char* parent_uri = g_file_get_uri(curParent);
						if (parent_uri)
						{
							folders.push_back(parent_uri);
							g_free(parent_uri);
						}
						g_object_unref(curParent);
					}
					g_object_unref(curFile);
				}
			}
		}
		if (!folders.empty())
		{
			std::string lastFolder = folders.back();

			GFile* dir = g_file_new_for_uri(lastFolder.c_str());
			if (dir)
			{
				GFile* parent = g_file_get_parent(dir);
				if (NULL != parent)
				{
					char* uri = g_file_get_uri(parent);
					if (uri)
					{
						std::list<std::string> newFolderList = { uri };
						if (pQuiverImpl->m_BrowserPtr && pQuiverImpl->m_BrowserPtr->GetFolderTree())
						{
							pQuiverImpl->m_BrowserPtr->GetFolderTree()->SetSelectedFolders(newFolderList, false);
						}
						pQuiverImpl->m_ImageListPtr->UpdateImageListAsync(&newFolderList, false, false, lastFolder);
						g_free(uri);
					}
					g_object_unref(parent);
				}
				g_object_unref(dir);
			}
		}
	}
	else if(0 == strcmp(szAction,ACTION_QUIVER_GO_FOLDER_NEXT) || 0 == strcmp(szAction,ACTION_QUIVER_GO_FOLDER_PREV))
	{
		bool bNext = (0 == strcmp(szAction, ACTION_QUIVER_GO_FOLDER_NEXT));
		std::string targetFolder;
		if (GetSiblingDirectoryURI(pQuiverImpl->m_ImageListPtr, bNext, targetFolder))
		{
			std::list<std::string> newFolderList = { targetFolder };
			if (pQuiverImpl->m_BrowserPtr && pQuiverImpl->m_BrowserPtr->GetFolderTree())
			{
				pQuiverImpl->m_BrowserPtr->GetFolderTree()->SetSelectedFolders(newFolderList, false);
			}
			pQuiverImpl->m_ImageListPtr->UpdateImageListAsync(&newFolderList, false, true);
		}
	}
	else if(0 == strcmp(szAction,ACTION_QUIVER_QUICK_RENAME))
	{
		/* F2 renames what the user can actually see: the viewer's current
		 * item when the viewer is up, the browser's selection otherwise. */
		if (pQuiverImpl->m_bViewerMode)
			pQuiverImpl->m_ViewerPtr->Rename();
		else
			pQuiverImpl->m_BrowserPtr->Rename();
	}
	else if(0 == strcmp(szAction,ACTION_QUIVER_RENAME))
	{
		RenameDlg dlg;

		/* The dialog defaults to renaming the browser's current selection
		 * when there is one (folders in the selection are ignored, each
		 * selected file keeps its own folder), otherwise it falls back to a
		 * whole directory pre-set to the current folder.  The user can flip
		 * between the two modes inside the dialog. */
		std::vector<QuiverFile> vectSelected;
		std::list<unsigned int> selection = pQuiverImpl->m_BrowserPtr->GetSelection();
		if (!selection.empty())
		{
			for (std::list<unsigned int>::iterator itr = selection.begin();
				selection.end() != itr; ++itr)
			{
				if (*itr < pQuiverImpl->m_ImageListPtr->GetSize())
				{
					vectSelected.push_back((*pQuiverImpl->m_ImageListPtr)[*itr]);
				}
			}
			if (!vectSelected.empty())
			{
				dlg.SetFiles(vectSelected);
			}
		}

		/* Always preset a folder so the dialog's Folder mode works; the
		 * current directory is the natural default. */
		list<string> folders;
		folders = pQuiverImpl->m_ImageListPtr->GetFolderList();
		if (!folders.empty())
		{
			dlg.SetInputFolder(folders.front());
		}

		if (dlg.Run())
		{
			// organize pictures dialog
			RenameTaskPtr renameTaskPtr(new RenameTask());
			renameTaskPtr->SetTemplate( dlg.GetTemplate() );
			if (dlg.GetFilesMode())
			{
				renameTaskPtr->AddFiles(dlg.GetFiles());
			}
			else
			{
				renameTaskPtr->SetInputFolder( dlg.GetInputFolder() );
			}
			renameTaskPtr->SetTargetImageList(pQuiverImpl->m_ImageListPtr);

			TaskManager::GetInstance()->AddTask(renameTaskPtr);
		}

	}
	else if(0 == strcmp(szAction,ACTION_QUIVER_ORGANIZE))
	{
		OrganizeDlg dlg;

		list<string> folders;
		folders = pQuiverImpl->m_ImageListPtr->GetFolderList();

		if (!folders.empty())
		{
			dlg.SetInputFolder(folders.front());
		}

		if (dlg.Run())
		{
			// organize pictures dialog
			OrganizeTaskPtr organizeTaskPtr(new OrganizeTask());
			organizeTaskPtr->SetInputFolder( dlg.GetInputFolder() );
			organizeTaskPtr->SetOutputFolder( dlg.GetOutputFolder() );
			organizeTaskPtr->SetFolderTemplate( dlg.GetFolderTemplate() );
			organizeTaskPtr->SetFileTemplate( dlg.GetFileTemplate() );
			organizeTaskPtr->SetRenameFiles( dlg.GetRenameFiles() );
			organizeTaskPtr->SetAppendedText( dlg.GetAppendedText() );
			organizeTaskPtr->SetDayExtension( dlg.GetDayExtention() );
			organizeTaskPtr->SetIncludeSubfolders( dlg.GetIncludeSubfolders() );

			/*
			std::list<unsigned int> items = pQuiverImpl->m_BrowserPtr->GetSelection();
			std::list<unsigned int>::iterator itr;
			for (itr = items.begin(); items.end() != itr; ++itr)
			{
				QuiverFile f = (*pQuiverImpl->m_ImageListPtr)[*itr];
				organizeTaskPtr->AddFile(f);	
			}				
			*/
			organizeTaskPtr->SetTargetImageList(pQuiverImpl->m_ImageListPtr);

			TaskManager::GetInstance()->AddTask(organizeTaskPtr);
		}
	}
	else if(0 == strcmp(szAction,ACTION_QUIVER_ADJUST_DATE))
	{
		std::list<unsigned int> selItems = pQuiverImpl->m_BrowserPtr->GetSelection();
		if (selItems.empty() && pQuiverImpl->m_ImageListPtr && pQuiverImpl->m_ImageListPtr->GetCurrentIndex() != (unsigned int)-1)
		{
			selItems.push_back(pQuiverImpl->m_ImageListPtr->GetCurrentIndex());
		}
		if (selItems.empty())
		{
			return;
		}

		AdjustDateDlg dlg;
		if (!selItems.empty())
		{
			QuiverFile f = (*pQuiverImpl->m_ImageListPtr)[selItems.front()];
			time_t t = f.GetTimeT(true);
			if (t > 0)
			{
				struct tm tmDate = {};
				localtime_r(&t, &tmDate);
				char szBuf[64];
				g_snprintf(szBuf, sizeof(szBuf), "%04d:%02d:%02d %02d:%02d:%02d",
					tmDate.tm_year + 1900, tmDate.tm_mon + 1, tmDate.tm_mday,
					tmDate.tm_hour, tmDate.tm_min, tmDate.tm_sec);
				dlg.SetDateString(szBuf);
			}
		}
		if (dlg.Run())
		{
			if (dlg.IsAdjustDate())
			{
				AdjustDateTaskPtr adjustDateTaskPtr(new AdjustDateTask(
								dlg.GetAdjustmentYears(),
								dlg.GetAdjustmentDays(),
								dlg.GetAdjustmentHours(),
								dlg.GetAdjustmentMinutes(),
								dlg.GetAdjustmentSeconds()));

				if (dlg.ModifyModificationTime())
				{
					adjustDateTaskPtr->AddAdjustDateFields(AdjustDateTask::DATE_FIELD_MODIFICATION_TIME);
				}

				if (dlg.ModifyExifDate())
				{
					adjustDateTaskPtr->AddAdjustDateFields(AdjustDateTask::DATE_FIELD_EXIF_DATE_TIME);
				}

				if (dlg.ModifyExifDateOrig())
				{
					adjustDateTaskPtr->AddAdjustDateFields(AdjustDateTask::DATE_FIELD_EXIF_DATE_TIME_ORIG);
				}
				if (dlg.ModifyExifDateDig())
				{
					adjustDateTaskPtr->AddAdjustDateFields(AdjustDateTask::DATE_FIELD_EXIF_DATE_TIME_DIGITIZED);
				}

				// adjust exif date
				std::list<unsigned int>& items = selItems;
				std::list<unsigned int>::iterator itr;
				for (itr = items.begin(); items.end() != itr; ++itr)
				{
					QuiverFile f = (*pQuiverImpl->m_ImageListPtr)[*itr];
					adjustDateTaskPtr->AddFile(f);	
				}				

				TaskManager::GetInstance()->AddTask(adjustDateTaskPtr);
			}
			else if (dlg.IsSetDate())
			{
				std::string strDate = dlg.GetDateString();
				int year = 0, month = 0, day = 0, hour = 0, min = 0, sec = 0;
				if (sscanf(strDate.c_str(), "%04d:%02d:%02d %02d:%02d:%02d",
				           &year, &month, &day, &hour, &min, &sec) == 6)
				{
					struct tm tmDate = {};
					tmDate.tm_year = year - 1900;
					tmDate.tm_mon = month - 1;
					tmDate.tm_mday = day;
					tmDate.tm_hour = hour;
					tmDate.tm_min = min;
					tmDate.tm_sec = sec;
					tmDate.tm_isdst = -1;

					AdjustDateTaskPtr adjustDateTaskPtr(new AdjustDateTask(tmDate));

					if (dlg.ModifyModificationTime())
					{
						adjustDateTaskPtr->AddAdjustDateFields(AdjustDateTask::DATE_FIELD_MODIFICATION_TIME);
					}

					if (dlg.ModifyExifDate())
					{
						adjustDateTaskPtr->AddAdjustDateFields(AdjustDateTask::DATE_FIELD_EXIF_DATE_TIME);
					}

					if (dlg.ModifyExifDateOrig())
					{
						adjustDateTaskPtr->AddAdjustDateFields(AdjustDateTask::DATE_FIELD_EXIF_DATE_TIME_ORIG);
					}
					if (dlg.ModifyExifDateDig())
					{
						adjustDateTaskPtr->AddAdjustDateFields(AdjustDateTask::DATE_FIELD_EXIF_DATE_TIME_DIGITIZED);
					}

					std::list<unsigned int>& items = selItems;
					std::list<unsigned int>::iterator itr;
					for (itr = items.begin(); items.end() != itr; ++itr)
					{
						QuiverFile f = (*pQuiverImpl->m_ImageListPtr)[*itr];
						adjustDateTaskPtr->AddFile(f);
					}

					TaskManager::GetInstance()->AddTask(adjustDateTaskPtr);
				}
			}
		}
	}
	else if (0 == strcmp(szAction, ACTION_QUIVER_COPY_METADATA))
	{
		bool bViewerActive = (pQuiverImpl->m_ViewerPtr && gtk_widget_get_visible(pQuiverImpl->m_ViewerPtr->GetWidget()));
		std::list<unsigned int> selItems;
		if (bViewerActive)
		{
			if (pQuiverImpl->m_ImageListPtr && pQuiverImpl->m_ImageListPtr->GetCurrentIndex() != (unsigned int)-1)
			{
				selItems.push_back(pQuiverImpl->m_ImageListPtr->GetCurrentIndex());
			}
		}
		else
		{
			selItems = pQuiverImpl->m_BrowserPtr->GetSelection();
			if (selItems.empty() && pQuiverImpl->m_ImageListPtr && pQuiverImpl->m_ImageListPtr->GetCurrentIndex() != (unsigned int)-1)
			{
				selItems.push_back(pQuiverImpl->m_ImageListPtr->GetCurrentIndex());
			}
		}
		if (selItems.size() != 1)
		{
			return;
		}

		QuiverFile f = (*pQuiverImpl->m_ImageListPtr)[selItems.front()];
		QuiverMetadata::MetadataPayload payload;
		if (QuiverMetadata::ExtractMetadata(f, payload))
		{
			QuiverMetadata::MetadataClipboard::GetInstance().SetPayload(payload);

			// Replace any standard file copy buffer
			QuiverFileOps::ClipboardClear();
			GdkDisplay *disp = gdk_display_get_default();
			if (disp)
			{
				GdkClipboard *cb = gdk_display_get_clipboard(disp);
				if (cb)
				{
					gdk_clipboard_set_content(cb, NULL);
				}
			}

			GAction* actionPaste = QuiverUtils::GetAction(ACTION_QUIVER_PASTE_METADATA);
			if (actionPaste && G_IS_SIMPLE_ACTION(actionPaste))
			{
				g_simple_action_set_enabled(G_SIMPLE_ACTION(actionPaste), TRUE);
			}
			GAction* actionBrowserPaste = QuiverUtils::GetAction(ACTION_BROWSER_PASTE);
			if (actionBrowserPaste && G_IS_SIMPLE_ACTION(actionBrowserPaste))
			{
				g_simple_action_set_enabled(G_SIMPLE_ACTION(actionBrowserPaste), TRUE);
			}

			std::string msg = "Metadata copied from " + f.GetFileName();
			if (pQuiverImpl->m_StatusbarPtr)
			{
				pQuiverImpl->m_StatusbarPtr->SetText(msg);
			}
			if (pQuiverImpl->m_BrowserPtr)
			{
				pQuiverImpl->m_BrowserPtr->UpdateUI();
			}
			if (pQuiverImpl->m_ViewerPtr)
			{
				pQuiverImpl->m_ViewerPtr->UpdateUI();
			}
		}
	}
	else if (0 == strcmp(szAction, ACTION_QUIVER_PASTE_METADATA))
	{
		if (!QuiverMetadata::MetadataClipboard::GetInstance().HasData())
		{
			return;
		}

		bool bViewerActive = (pQuiverImpl->m_ViewerPtr && gtk_widget_get_visible(pQuiverImpl->m_ViewerPtr->GetWidget()));
		std::list<unsigned int> selItems;
		if (bViewerActive)
		{
			if (pQuiverImpl->m_ImageListPtr && pQuiverImpl->m_ImageListPtr->GetCurrentIndex() != (unsigned int)-1)
			{
				selItems.push_back(pQuiverImpl->m_ImageListPtr->GetCurrentIndex());
			}
		}
		else
		{
			selItems = pQuiverImpl->m_BrowserPtr->GetSelection();
			if (selItems.empty() && pQuiverImpl->m_ImageListPtr && pQuiverImpl->m_ImageListPtr->GetCurrentIndex() != (unsigned int)-1)
			{
				selItems.push_back(pQuiverImpl->m_ImageListPtr->GetCurrentIndex());
			}
		}
		if (selItems.size() != 1)
		{
			return;
		}

		bool allImages = true;
		std::vector<QuiverFile> targets;
		for (unsigned int idx : selItems)
		{
			QuiverFile f = (*pQuiverImpl->m_ImageListPtr)[idx];
			if (f.IsVideo()) allImages = false;
			targets.push_back(f);
		}

		PasteMetadataDlg dlg(QuiverMetadata::MetadataClipboard::GetInstance().GetPayload(),
		                     targets.size(), allImages);
		if (dlg.Run())
		{
			QuiverMetadata::PasteOptions opts = dlg.GetOptions();
			auto notifyCb = [pQuiverImpl](QuiverFile f, bool success) {
				if (!success) return;
				if (pQuiverImpl->m_CurrentQuiverFile.GetURI() && f.GetURI() &&
				    0 == strcmp(pQuiverImpl->m_CurrentQuiverFile.GetURI(), f.GetURI()))
				{
					pQuiverImpl->m_CurrentQuiverFile.Reload();
				}
				pQuiverImpl->m_PropertyView.SetQuiverFile(f);
				if (pQuiverImpl->m_StatusbarPtr)
				{
					pQuiverImpl->m_StatusbarPtr->SetQuiverFile(f);
					pQuiverImpl->m_StatusbarPtr->PushText("Metadata pasted to " + f.GetFileName());
				}
				if (pQuiverImpl->m_BrowserPtr)
				{
					pQuiverImpl->m_BrowserPtr->InvalidateView();
					pQuiverImpl->m_BrowserPtr->UpdateUI();
				}
				if (pQuiverImpl->m_ViewerPtr)
				{
					pQuiverImpl->m_ViewerPtr->UpdateUI();
				}
			};
			PasteMetadataTaskPtr taskPtr(new PasteMetadataTask(
				targets, QuiverMetadata::MetadataClipboard::GetInstance().GetPayload(), opts, notifyCb));
			TaskManager::GetInstance()->AddTask(taskPtr);
		}
	}
	else if (g_str_has_prefix(szAction,"Bookmark_"))
	{
		const gchar* strid = szAction + strlen("Bookmark_");
		int id;

		stringstream ss;
		ss << strid;
		ss >> id;
		BookmarksPtr bookmarksPtr = pQuiverImpl->m_BookmarksPtr;
		const Bookmark* b = bookmarksPtr->GetBookmark(id);
		if (NULL != b)
		{
			std::string unavail_name;
			if (!QuiverUtils::CheckBookmarkLocationAvailable(*b, &unavail_name))
			{
				std::string msg = _("Location unavailable");
				if (!unavail_name.empty())
				{
					msg += ": " + unavail_name;
				}
				pQuiverImpl->ShowHUDToast(msg.c_str(), "dialog-warning-symbolic", 4000);
				return;
			}
			list<string> uris = b->GetURIs();
			if (pQuiverImpl->m_BrowserPtr && pQuiverImpl->m_BrowserPtr->GetFolderTree())
			{
				pQuiverImpl->m_BrowserPtr->GetFolderTree()->SetSelectedFolders(uris, b->GetRecursive());
			}
			pQuiverImpl->m_ImageListPtr->UpdateImageListAsync(&uris, b->GetRecursive(), true);
		}
	}
	else if (g_str_has_prefix(szAction,"ExternalTool_"))
	{
		const gchar* strid = szAction + strlen("ExternalTool_");
		int id;

		stringstream ss;
		ss << strid;
		ss >> id;

		// run external tool
		const ExternalTool* extTool = pQuiverImpl->m_ExternalToolsPtr->GetExternalTool( id );

		if (NULL != extTool)
		{
			list<string> files;
			bool bInViewer = pQuiverImpl->m_bViewerMode;
			if (bInViewer)
			{
				IImageListViewPtr activeList = pQuiverImpl->GetActiveImageListView();
				if (activeList && 0 != activeList->GetSize())
				{
					QuiverFile f = activeList->GetCurrent();
					if (extTool->MatchesFile(f.GetFilePath(), f.IsVideo()))
					{
						files.push_back(f.GetFilePath());
					}
				}
			}
			else
			{
				list<unsigned int> selection = pQuiverImpl->m_BrowserPtr ? pQuiverImpl->m_BrowserPtr->GetSelection() : list<unsigned int>();
				if (pQuiverImpl->m_ImageListPtr)
				{
					list<unsigned int>::iterator itr;
					for (itr = selection.begin(); selection.end() != itr; ++itr)
					{
						if (*itr < pQuiverImpl->m_ImageListPtr->GetSize())
						{
							QuiverFile f = (*pQuiverImpl->m_ImageListPtr)[*itr];
							if (extTool->MatchesFile(f.GetFilePath(), f.IsVideo()))
							{
								files.push_back(f.GetFilePath());
							}
						}
					}
				}
			}

			if (files.empty())
			{
				return;
			}

			if (!bInViewer && files.size() > 1 && !extTool->GetAllowMultiple())
			{
				return;
			}
			
			list<string> commands;

			if (!extTool->GetSeparateProcess())
			{
				vector<string> toolFiles(files.begin(), files.end());
				vector<string> toolDirectories;
				toolDirectories.reserve(toolFiles.size());

				for (const string& file : toolFiles)
				{
					gchar* szDir = g_path_get_dirname(file.c_str());
					toolDirectories.push_back(szDir);
					g_free(szDir);
				}

				commands.push_back(ExternalTool::ExpandCommand(
					extTool->GetCmd(), toolFiles, toolDirectories));
			}
			else
			{
				for (const string& file : files)
				{
					gchar* szDir = g_path_get_dirname(file.c_str());
					const vector<string> toolFiles{file};
					const vector<string> toolDirectories{szDir};
					g_free(szDir);

					commands.push_back(ExternalTool::ExpandCommand(
						extTool->GetCmd(), toolFiles, toolDirectories));
				}
			}

			if (!commands.empty())
			{
				std::vector<std::string> vectCommands(commands.begin(), commands.end());
				ExternalToolTaskPtr toolTaskPtr(new ExternalToolTask(extTool->GetName(), vectCommands, extTool->GetShowOnlyOnError()));
				TaskManager::GetInstance()->AddTask(toolTaskPtr);
			}
		}
	}
	else if(0 == strcmp(szAction,ACTION_QUIVER_EXTERNAL_TOOLS))
	{
		ExternalToolsDlg::ShowDialog();
	}
	else if(0 == strcmp(szAction,ACTION_QUIVER_TASK_MANAGER))
	{
		TaskManagerDlg::GetInstance()->Show();
	}
	else if(0 == strcmp(szAction,ACTION_QUIVER_BOOKMARKS_ADD))
	{
		list<string> folders, files;
		folders = pQuiverImpl->m_ImageListPtr->GetFolderList();
		files = pQuiverImpl->m_ImageListPtr->GetFileList();
		folders.insert(folders.end(), files.begin(), files.end());

		QuiverUtils::PromptAddBookmark(folders);
	}
	else if(0 == strcmp(szAction,ACTION_QUIVER_BOOKMARKS_EDIT))
	{
		/* BookmarksDialog is a singleton: ShowDialog() reuses an already-open
		 * window instead of stacking duplicates. */
		BookmarksDlg::ShowDialog();
	}
}


void QuiverImpl::ImageListEventHandler::HandleLoadProgress(double fraction,
	int current, int total)
{
	if (!parent)
		return;

	if (fraction < 0.0 && 0 == current && 0 == total)
	{
		ImageListAttributesPtr attrs = parent->m_ImageListPtr
			? parent->m_ImageListPtr->GetAttributes()
			: ImageListAttributesPtr();
		ImageListAttributesPtr previous = parent->m_LastImageListAttributes;
		parent->m_bPendingImageListDefinitionChanged = attrs && previous &&
			!attrs->Matches(*previous);
		parent->m_bImageListLoadInProgress = true;
	}
	else if (!parent->m_ImageListPtr ||
		!parent->m_ImageListPtr->IsLoading())
	{
		parent->m_bImageListLoadInProgress = false;
		parent->m_bPendingImageListDefinitionChanged = false;
	}
}

void QuiverImpl::ImageListEventHandler::HandleContentsChanged(ImageListEventPtr event)
{ (void)event; 
	if (parent)
	{
		ImageListAttributesPtr attrs = parent->m_ImageListPtr
			? parent->m_ImageListPtr->GetAttributes()
			: ImageListAttributesPtr();
		ImageListAttributesPtr previous = parent->m_LastImageListAttributes;
		if (attrs)
			parent->m_LastImageListAttributes.reset(new ImageListAttributes(*attrs));
		else
			parent->m_LastImageListAttributes.reset();

		const bool definitionChanged = attrs && previous &&
			!attrs->Matches(*previous);
		const bool newListDefinition = definitionChanged ||
			parent->m_bPendingImageListDefinitionChanged;
		if (newListDefinition && !parent->m_FilterState.IsEmpty())
		{
			parent->ClearAllFilters();
		}
		const bool resetMapForList = attrs && (!previous || newListDefinition ||
			parent->m_bImageListLoadInProgress);
		if (resetMapForList)
		{
			/* A new list definition starts a fresh metadata index.  Keeping
			 * the old list's ready flag set would let the metadata-ready
			 * callback treat the first completion of the new index as a
			 * no-op, leaving the browser filter evaluated against unresolved
			 * GPS caches (and therefore showing a different count from the
			 * viewer, which rebuilds later). */
			parent->m_bMetadataReady = false;
			if (parent->m_MapViewPtr)
				parent->m_MapViewPtr->ResetViewForImageList();
		}

		if (parent->m_FilterState.dateActive ||
			parent->m_FilterState.gps != ImageFilterState::GpsFilter::Any)
		{
			parent->m_bMetadataFiltersDirty = true;
		}
		if (parent->m_bInitialized && parent->m_pQuiver)
			parent->m_pQuiver->ImageChanged();

		if (!parent->m_ImageListPtr || !parent->m_ImageListPtr->IsLoading())
		{
			parent->m_bImageListLoadInProgress = false;
			parent->m_bPendingImageListDefinitionChanged = false;
		}
	}
}
void QuiverImpl::ImageListEventHandler::HandleCurrentIndexChanged(ImageListEventPtr event) 
{ (void)event; 
	if (parent && parent->m_bInitialized && parent->m_pQuiver)
	{
		parent->m_pQuiver->ImageChanged();
	}
}
void QuiverImpl::ImageListEventHandler::HandleItemAdded(ImageListEventPtr event)
{ (void)event; 
	if (parent)
	{
		if (parent->m_FilterState.dateActive ||
			parent->m_FilterState.gps != ImageFilterState::GpsFilter::Any)
		{
			parent->m_bMetadataFiltersDirty = true;
		}
		if (parent->m_bInitialized && parent->m_pQuiver)
			parent->m_pQuiver->ImageChanged();
	}
}
void QuiverImpl::ImageListEventHandler::HandleItemRemoved(ImageListEventPtr event)
{ (void)event; 
	if (parent)
	{
		if (parent->m_FilterState.dateActive ||
			parent->m_FilterState.gps != ImageFilterState::GpsFilter::Any)
		{
			parent->m_bMetadataFiltersDirty = true;
		}
		if (parent->m_bInitialized && parent->m_pQuiver)
			parent->m_pQuiver->ImageChanged();
	}
}
void QuiverImpl::ImageListEventHandler::HandleItemChanged(ImageListEventPtr event)
{ (void)event; 
	if (parent)
	{
		if (parent->m_FilterState.dateActive ||
			parent->m_FilterState.gps != ImageFilterState::GpsFilter::Any)
		{
			parent->m_bMetadataFiltersDirty = true;
		}
		if (parent->m_bInitialized && parent->m_pQuiver)
			parent->m_pQuiver->ImageChanged();
	}
}

