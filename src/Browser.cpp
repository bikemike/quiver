#include <config.h>

#include <pthread.h>
#include <memory>
#include <atomic>

#include <gtk/gtk.h>
#include <pango/pangocairo.h>
#include <string.h>
#ifdef __linux__
#include <malloc.h>
#endif
#include <list>
#include <map>
#include <utility>
#include <set>
#include <string_view>

#include <gdk/gdkkeysyms.h>

#include <gio/gio.h>

#include <libquiver/quiver-icon-view.h>
#include <libquiver/quiver-image-view.h>
#include <libquiver/quiver-pixbuf-utils.h>

#include "Browser.h"
#include "FilteredImageList.h"
#include "ThreadUtil.h"
#include "FolderTree.h"
#include "ImageList.h"
#include "ImageCache.h"
#include "ImageLoader.h"
#include "MetadataPrefetch.h"
#include "IPixbufLoaderObserver.h"
#include "QuiverUtils.h"
#include "QuiverMetrics.h"
#include "QuiverPrefs.h"
#include "QuiverFileOps.h"
#include "BrowserHistory.h"
#include "RenameDlg.h"
#include "RenameTask.h"

#include "QuiverClipboard.h"
#include "QuiverMetadata.h"
#include "TaskManager.h"

#include "Statusbar.h"

#include "IImageListEventHandler.h"
#include "IPreferencesEventHandler.h"
#include "IFolderTreeEventHandler.h"
#include "IconViewThumbLoader.h"

#include "QuiverStockIcons.h"

using namespace std;

#if (GLIB_MAJOR_VERSION < 2) || (GLIB_MAJOR_VERSION == 2 && GLIB_MINOR_VERSION < 10)
#define g_object_ref_sink(o) G_STMT_START{	\
	  g_object_ref (o);				\
	  gtk_object_sink ((GtkObject*)o);		\
}G_STMT_END
#endif



// ============================================================================
// Browser::BrowserImpl: private implementation (hidden from header file)
// ============================================================================

typedef boost::shared_ptr<IPixbufLoaderObserver> IPixbufLoaderObserverPtr;


/* Shared, ref-counted handle to the browser's preview image-view widget.
 * Both the loader observer and pixbuf idles posted from the loader thread hold
 * a reference; "destroy" NULLs the pointer so a queued idle cannot write into
 * a freed widget after component teardown. */
struct PixbufTarget {
	QuiverImageView *pImageView;
	int iRefs;
};

static void pixbuf_target_destroyed(GtkWidget *widget, gpointer data)
{
	(void)widget;
	((PixbufTarget*)data)->pImageView = NULL;
}

static PixbufTarget* pixbuf_target_new(QuiverImageView *pImageView)
{
	PixbufTarget *t = new PixbufTarget{pImageView, 1};
	g_signal_connect(G_OBJECT(pImageView), "destroy", G_CALLBACK(pixbuf_target_destroyed), t);
	return t;
}

static void pixbuf_target_ref(PixbufTarget *t)
{
	g_atomic_int_inc(&t->iRefs);
}

static void pixbuf_target_unref(PixbufTarget *t)
{
	if (NULL == t)
		return;
	if (g_atomic_int_dec_and_test(&t->iRefs))
	{
		if (t->pImageView && G_IS_OBJECT(t->pImageView))
		{
			g_signal_handlers_disconnect_by_func(t->pImageView, (gpointer)pixbuf_target_destroyed, t);
		}
		delete t;
	}
}

#if HAVE_GDK_PIXBUF
struct AsyncPixbufData {
	PixbufTarget *pTarget;
	GdkPixbuf *pixbuf;
	gint width, height;
	gboolean bReset;
	bool bAtSize;
};

static gboolean idle_set_pixbuf_b(gpointer data) {
	AsyncPixbufData *p = (AsyncPixbufData*)data;
	/* the preview image view may already be gone (queued before teardown) */
	if (p->pTarget->pImageView != NULL)
	{
		if (p->bAtSize) {
			quiver_image_view_set_pixbuf_at_size_ex(p->pTarget->pImageView, p->pixbuf, p->width, p->height, p->bReset);
		} else {
			quiver_image_view_set_pixbuf(p->pTarget->pImageView, p->pixbuf);
		}
	}
	if (p->pixbuf) g_object_unref(p->pixbuf);
	pixbuf_target_unref(p->pTarget);
	delete p;
	return FALSE;
}
#endif

struct AsyncTextureData {
	PixbufTarget *pTarget;
	GdkTexture *texture;
	gint width, height;
	gboolean bReset;
	bool bAtSize;
};

/* "137px" - the thumbnail size currently being requested.  The decoded texture
 * is rounded up to a bucket (see ThumbnailSizes in src/QuiverFile.cpp). */
static gchar *thumb_scale_size_text(gdouble value)
{
	return g_strdup_printf("%.0fpx", value);
}

static gboolean idle_set_texture_b(gpointer data) {
	AsyncTextureData *p = (AsyncTextureData*)data;
	if (p->pTarget->pImageView != NULL)
	{
		if (p->bAtSize) {
			quiver_image_view_set_texture_at_size_ex(p->pTarget->pImageView, p->texture, p->width, p->height, p->bReset);
		} else {
			quiver_image_view_set_texture(p->pTarget->pImageView, p->texture);
		}
	}
	if (p->texture) g_object_unref(p->texture);
	pixbuf_target_unref(p->pTarget);
	delete p;
	return FALSE;
}

class ImageViewPixbufLoaderObserver : public IPixbufLoaderObserver
{
public:
	ImageViewPixbufLoaderObserver(QuiverImageView *imageview){m_pTarget = pixbuf_target_new(imageview);};
	virtual ~ImageViewPixbufLoaderObserver(){
		if (m_pTarget && m_pTarget->pImageView && G_IS_OBJECT(m_pTarget->pImageView))
		{
			g_signal_handlers_disconnect_by_func(m_pTarget->pImageView, (gpointer)pixbuf_target_destroyed, m_pTarget);
			m_pTarget->pImageView = NULL;
		}
		pixbuf_target_unref(m_pTarget);
	};

#if HAVE_GDK_PIXBUF
	virtual void ConnectSignals(GdkPixbufLoader *loader){
			quiver_image_view_connect_pixbuf_loader_signals(m_pTarget->pImageView,loader);
		};
	virtual void ConnectSignalSizePrepared(GdkPixbufLoader * loader){
			quiver_image_view_connect_pixbuf_size_prepared_signal(m_pTarget->pImageView,loader);
		};

	// custom calls
	virtual void SetPixbuf(GdkPixbuf * pixbuf){
		if (ThreadUtil::IsGUIThread()) {
			quiver_image_view_set_pixbuf(m_pTarget->pImageView,pixbuf);
		} else {
			if (pixbuf) g_object_ref(pixbuf);
			AsyncPixbufData *data = new AsyncPixbufData{m_pTarget, pixbuf, 0, 0, FALSE, false};
			pixbuf_target_ref(m_pTarget);
			g_idle_add_full(G_PRIORITY_HIGH, idle_set_pixbuf_b, data, NULL);
		}
	};
	virtual void SetPixbufAtSize(GdkPixbuf *pixbuf, gint width, gint height, bool bResetViewMode = true ){
		gboolean bReset = bResetViewMode ? TRUE : FALSE;
		if (ThreadUtil::IsGUIThread()) {
			quiver_image_view_set_pixbuf_at_size_ex(m_pTarget->pImageView,pixbuf,width,height,bReset);
		} else {
			if (pixbuf) g_object_ref(pixbuf);
			AsyncPixbufData *data = new AsyncPixbufData{m_pTarget, pixbuf, width, height, bReset, true};
			pixbuf_target_ref(m_pTarget);
			g_idle_add_full(G_PRIORITY_HIGH, idle_set_pixbuf_b, data, NULL);
		}
	};
#endif
	virtual void SetTexture(GdkTexture * texture){
		if (ThreadUtil::IsGUIThread()) {
			quiver_image_view_set_texture(m_pTarget->pImageView, texture);
		} else {
			if (texture) g_object_ref(texture);
			AsyncTextureData *data = new AsyncTextureData{m_pTarget, texture, 0, 0, FALSE, false};
			pixbuf_target_ref(m_pTarget);
			g_idle_add_full(G_PRIORITY_HIGH, idle_set_texture_b, data, NULL);
		}
	};
	virtual void SetTextureAtSize(GdkTexture *texture, gint width, gint height, bool bResetViewMode = true ){
		gboolean bReset = bResetViewMode ? TRUE : FALSE;
		if (ThreadUtil::IsGUIThread()) {
			quiver_image_view_set_texture_at_size_ex(m_pTarget->pImageView, texture, width, height, bReset);
		} else {
			if (texture) g_object_ref(texture);
			AsyncTextureData *data = new AsyncTextureData{m_pTarget, texture, width, height, bReset, true};
			pixbuf_target_ref(m_pTarget);
			g_idle_add_full(G_PRIORITY_HIGH, idle_set_texture_b, data, NULL);
		}
	};
	virtual void SignalBytesRead(long bytes_read,long total){ (void)total;  (void)bytes_read; };
private:
	PixbufTarget *m_pTarget;
};


class Browser::BrowserImpl
{
public:
/* constructors and destructor */
	BrowserImpl(Browser *parent);
	~BrowserImpl();
	
/* member functions */

	void RegisterActions();
	void SetToolbar(GtkWidget *toolbar);
	void Rename();
	void UpdateUI(); // enable/disable toolbar/menu items
	void Show();
	void Hide();

	GtkWidget* GetWidget(){return m_pBrowserWidget;};
	
	ImageListPtr GetImageList();
	
	void SetImageList(ImageListPtr list);
	
	void SetImageIndex(int index, bool bDirectionForward, bool bFromIconView = false);

	void QueueIconViewUpdate(int timeout = 50 /* ms */);

	/* The sidebar column (vpaned) holds two independently toggleable panes:
	 * the folder tree notebook and the preview image view.  It is only hidden
	 * once both are hidden, so switching the sidebar off doesn't take the
	 * preview with it (and vice versa). */
	void UpdateSidebarPanes();

	/* "Hide the sidebar in fullscreen" covers the whole column - the folder
	 * tree and the preview below it - so it is applied from one place, both
	 * when the window changes state and when the preference itself changes.
	 * Only the transitions do anything: re-applying it on every UpdateUI()
	 * would keep pushing the panes back to what the preferences say and undo
	 * the user's own toggling. */
	void UpdateFullscreenSidebar();

/* member variables */
	FolderTreePtr m_FolderTreePtr;
	bool m_bFolderTreeEvent;
	bool m_bBrowserHistoryEvent;

	BrowserHistory m_BrowserHistory;
		
	GtkWidget *m_pIconView;

	GtkWidget *m_pBrowserWidget;
	
	//GtkWidget *hpaned;
	GtkWidget *vpaned;
	GtkWidget *m_pNotebook;
	GtkWidget *m_pSWFolderTree;
	
	GtkWidget *m_pImageView;

	GtkWidget *m_pLocationEntry;
	GtkWidget *hscale;

	GtkWidget *m_pToolItemThumbSizer;
	/* HUD overlay bubble for thumbnail slider dragger. */
	GtkWidget *m_pThumbSizerPopover = NULL;
	GtkWidget *m_pThumbSizerLabel = NULL;
	gboolean m_ThumbSizerDragging = FALSE;
	gboolean m_ThumbSizerDragCancelled = FALSE;
	double m_ThumbSizerStartX = 0.0;
	GtkWidget *m_pToolbar;

	GtkWidget *m_pContextMenuPopover;

	/* A right-click on an icon sets this while the button is held; the
	 * context-menu popover is only built and shown on the matching release,
	 * because popping up a menu mid-press makes the autohide grab pop it
	 * straight back down (the press is still in flight). */
	bool m_bContextMenuPending;

	/* When the pending right-click came down in the icon view's empty area
	 * (no cell under the pointer), the release builds the reduced empty-area
	 * menu (paste / undo-delete) instead of the item menu. */
	bool m_bContextMenuOnEmptyArea;

	/* Set while fullscreen is keeping the sidebar column down, so leaving
	 * fullscreen (or switching the preference off) can tell "the panes are
	 * hidden because of fullscreen" from "the user turned them off". */
	bool m_bSidebarHiddenByFullscreen;

	/* Drag-and-drop: set in the drag-motion handler; used in the drop
	 * handler to know whether the external source offered MOVE or COPY. */
	GdkDragAction m_eDropAction;
	bool m_bDraggingSelection;
	std::set<std::string> m_setDraggedURIs;

	/* What the current drop carries, and the pointer position of the last
	 * motion event.  m_setDraggedURIs only knows about Quiver's own drag
	 * source, so without the contents of a foreign drag the hover cannot
	 * tell that the file manager is dragging the very file that lives in the
	 * folder under the pointer: the drop is refused, but the folder would
	 * still be highlighted as a target.  GTK preloads the contents, which
	 * arrive a moment after the drag enters - notify::value then asks for
	 * the status to be decided again at that position. */
	QuiverClipboard::DropContents m_DropContents;
	gdouble               m_dDropStatusX;
	gdouble               m_dDropStatusY;
	/* TRUE once the user has released: the drop is past the point where a
	 * status may be set, so a payload that lands afterwards must not touch it. */
	bool                  m_bDropFinished;

	/* The empty area's destination, resolved with one stat per drag instead
	 * of one per motion event.  Keyed by the drop and by the folder, so
	 * either a new drag or a new list resolves it again. */
	GdkDrop*              m_pDropBackgroundDrop;
	std::list<std::string> m_lstDropBackgroundRoots;
	bool                   bDropBackgroundRecursive;
	std::string           m_strDropBackgroundUri;


	StatusbarPtr m_StatusbarPtr;
	
	ImageListPtr m_ImageListPtr;
	QuiverFile m_QuiverFileCurrent;
	ImageCache m_ThumbnailCache;
	ImageCache m_IconCache;
	ImageCache m_IconOverlayCache;
	ImageCache m_FilmstripCache;
	
	guint m_iTimeoutUpdateListID;
	guint m_iTimeoutHideLocationID;

	Browser *m_BrowserParent;

	ImageLoader m_ImageLoader;
	MetadataPrefetch m_datePrefetch;
	IPixbufLoaderObserverPtr m_ImageViewPixbufLoaderObserverPtr;

	map<string, string> m_mapFolderToFile;

	std::string m_strPeekFolderURI;
	ImageListPtr m_pPeekImageList;
	GThreadPool* m_pFolderPeekThreadPool;
	std::set<std::string> m_setFolderPeeksInFlight;
	std::mutex m_mutexFolderPeeks;

	void RequestFolderPeekAsync(QuiverIconView* iconview, gulong cell, const std::string& uri, int target_size);

	/* True when the browser is currently showing the trash folder
	 * (trash:///).  Delete then permanently removes items instead of moving
	 * them to trash. */
	bool IsTrashMode() const;

	/* Context-menu state that depends on the current folder (trash vs.
	 * normal), updated in browser_show_context_menu(). */
	GtkWidget *m_pContextMenuTrashBtn;
	GtkWidget *m_pContextMenuRestoreBtn;
	/* In the trash: title row showing the original name and location of the
	 * item the restore action would bring back (menu child at the top). */
	GtkWidget *m_pContextMenuTitleLabel;
	/* Overlay wrapping the icon view (see GetIconViewOverlay()). */
	GtkWidget *m_pIconViewOverlay;
	/* Stack that swaps the icon grid for the map; the rest of the browser
	 * (folder tree, preview, location row) stays in place. */
	GtkWidget *m_pContentStack;

	GtkWidget *m_pLoadingOverlayBox;
	GtkWidget *m_pLoadingOverlayLabel;
	GtkWidget *m_pLoadingOverlayBar;
	guint m_iTimeoutLoadingPulse;

	/* Folder loading and the date/GPS metadata pass share the single bottom
	 * progress pill.  Each job keeps its own state so finishing one job
	 * cannot hide progress for the other. */
	bool m_bLoadingProgressActive;
	std::string m_strLoadingProgressText;
	double m_dLoadingProgressFraction;
	bool m_bMetadataProgressActive;
	std::string m_strMetadataProgressText;
	double m_dMetadataProgressFraction;
	/* The statusbar mirrors folder-load progress only; metadata progress
	 * stays in the bottom pill so it cannot overwrite other status text. */
	bool m_bStatusbarProgressActive;

	void ShowLoadingProgress(const std::string& text, double fraction);
	void HideLoadingProgress();
	void ShowMetadataProgress(const std::string& text, double fraction);
	void HideMetadataProgress();
	void UpdateProgressDisplay();
	void HandleLoadProgress(double fraction, int current, int total);
	
/* nested classes */
	//class ViewerEventHandler;
	class ImageListEventHandler : public IImageListEventHandler
	{
	public:
		ImageListEventHandler(Browser::BrowserImpl *parent){this->parent = parent;};
		virtual void HandleContentsChanged(ImageListEventPtr event);
		virtual void HandleCurrentIndexChanged(ImageListEventPtr event) ;
		virtual void HandleItemAdded(ImageListEventPtr event);
		virtual void HandleItemRemoved(ImageListEventPtr event);
		virtual void HandleItemChanged(ImageListEventPtr event);
		virtual void HandleLoadProgress(double fraction, int current, int total);
	private:
		Browser::BrowserImpl *parent;
	};
	
	class PreferencesEventHandler : public IPreferencesEventHandler
	{
	public:
		PreferencesEventHandler(BrowserImpl* parent) {this->parent = parent;};
		virtual void HandlePreferenceChanged(PreferencesEventPtr event);
	private:
		BrowserImpl* parent;
	};
	

	class FolderTreeEventHandler : public IFolderTreeEventHandler
	{
	public:
		FolderTreeEventHandler(BrowserImpl* pBrowserImpl){this->parent = pBrowserImpl;};
		virtual void HandleSelectionChanged(FolderTreeEventPtr event);
		virtual ~FolderTreeEventHandler(){};
	private:
		BrowserImpl* parent;
	};

	class BrowserThumbLoader : public IconViewThumbLoader
	{
	public:
		BrowserThumbLoader(BrowserImpl* pBrowserImpl, guint iNumThreads, std::shared_ptr<bool> spAlive)  :
			IconViewThumbLoader(iNumThreads, false),
			m_pBrowserImpl(pBrowserImpl),
			m_spAlive(spAlive)
		{
			m_bMapped.store(false, std::memory_order_relaxed);
			m_uiThumbWidth.store(96, std::memory_order_relaxed);
			m_uiThumbHeight.store(96, std::memory_order_relaxed);
			Start();
		}
		
		~BrowserThumbLoader(){}

		void SetIconDimensions(guint uiWidth, guint uiHeight)
		{
			m_uiThumbWidth.store(uiWidth, std::memory_order_relaxed);
			m_uiThumbHeight.store(uiHeight, std::memory_order_relaxed);
		}

		void SetMapped(bool bMapped)
		{
			m_bMapped.store(bMapped, std::memory_order_relaxed);
		}
		
	protected:
		
		virtual void LoadThumbnail(const ThumbLoaderItem &item, guint uiWidth, guint uiHeight);
		virtual void GetVisibleRange(gulong* pulStart, gulong* pulEnd);
		virtual void GetIconSize(guint* puiWidth, guint* puiHeight);
		virtual gulong GetNumItems();
		virtual QuiverFile GetQuiverFile(gulong index);
		virtual void SetIsRunning(bool bIsRunning);
		virtual void SetCacheSize(guint uiCacheSize);

		/* Ask the icon view to repaint one cell on the main thread. */
		void InvalidateCell(gulong index);
	
		
	private:
		BrowserImpl* m_pBrowserImpl; 
		std::shared_ptr<bool> m_spAlive;
		std::atomic<bool> m_bMapped;
		std::atomic<guint> m_uiThumbWidth;
		std::atomic<guint> m_uiThumbHeight;
	};


	IImageListEventHandlerPtr    m_ImageListEventHandlerPtr;
	IPreferencesEventHandlerPtr  m_PreferencesEventHandlerPtr;
	IFolderTreeEventHandlerPtr m_FolderTreeEventHandlerPtr;
	
	std::shared_ptr<bool> m_spAlive;
	BrowserThumbLoader m_ThumbnailLoader;
	
};
// ============================================================================


static void browser_action_handler_cb(GSimpleAction *action, GVariant *parameter, gpointer data);
static void browser_icon_view_map_cb(GtkWidget *widget, gpointer user_data);
static void browser_icon_view_unmap_cb(GtkWidget *widget, gpointer user_data);

#define ACTION_BROWSER_OPEN_LOCATION                      "BrowserOpenLocation"
#define ACTION_BROWSER_HISTORY_BACK                       "BrowserHistoryBack"
#define ACTION_BROWSER_HISTORY_FORWARD                    "BrowserHistoryForward"
#define ACTION_BROWSER_CUT                                "BrowserCut"
#define ACTION_BROWSER_COPY                               "BrowserCopy"
#define ACTION_BROWSER_PASTE                              "BrowserPaste"
#define ACTION_BROWSER_NEW_FOLDER                         "BrowserNewFolder"
#define ACTION_BROWSER_ADD_BOOKMARK                       "BrowserAddBookmark"
#define ACTION_BROWSER_SELECT_ALL                         "BrowserSelectAll"
#define ACTION_BROWSER_TRASH                              "BrowserTrash"
#define ACTION_BROWSER_TRASH_FORCE                        "BrowserTrashForce"
#define ACTION_BROWSER_RESTORE                            "BrowserRestore"
#define ACTION_BROWSER_RELOAD                             "BrowserReload"
#define ACTION_BROWSER_VIEW_PREVIEW                       "BrowserViewPreview"
#define ACTION_BROWSER_VIEW_SIDEBAR                       "BrowserViewSidebar"
#define ACTION_BROWSER_ZOOM_IN                            "BrowserZoomIn"
#define ACTION_BROWSER_ZOOM_OUT                           "BrowserZoomOut"

/* Floors for the two sidebar panes.  Both panes are non-resizable, so these
 * are what stops a small window (or a divider position persisted from a bigger
 * one) from squeezing a pane to nothing and taking its grabber with it. */
#define MIN_SIDEBAR_WIDTH  120
#define MIN_PREVIEW_HEIGHT 96






Browser::Browser() : m_BrowserImplPtr( new BrowserImpl(this) )
{

}


Browser::~Browser()
{

}

list<unsigned int> Browser::GetSelection()
{
	list<unsigned int> selection_list;
	GList *selection = quiver_icon_view_get_selection(QUIVER_ICON_VIEW(m_BrowserImplPtr->m_pIconView));
	GList *item = selection;
	while (NULL != item)
	{
		selection_list.push_back((uintptr_t)item->data);
		item = g_list_next(item);
	}
	g_list_free(selection);

	/* Selection indexes are positions in the filtered browser view, while
	 * Quiver's actions operate on the master list. */
	if (auto* filtered = dynamic_cast<FilteredImageList*>(
			m_BrowserImplPtr->m_ImageListPtr.get()))
	{
		return filtered->MapViewIndicesToMaster(selection_list);
	}
	return selection_list;
}

std::string Browser::GetCurrentFolderChild()
{
	string item;
	if (0 != m_BrowserImplPtr->m_ImageListPtr->GetSize())
	{
		QuiverFile f = m_BrowserImplPtr->m_ImageListPtr->GetCurrent();
		map<string,string>::iterator itr = m_BrowserImplPtr->m_mapFolderToFile.find(f.GetURI());
		if (m_BrowserImplPtr->m_mapFolderToFile.end() != itr)
		{
			item = itr->second;
		}
	}
	return item;
}

GdkModifierType Browser::GetLastActivateModifiers() const
{
	if (m_BrowserImplPtr && m_BrowserImplPtr->m_pIconView)
	{
		return quiver_icon_view_get_last_activate_modifiers(QUIVER_ICON_VIEW(m_BrowserImplPtr->m_pIconView));
	}
	return (GdkModifierType)0;
}

FolderTreePtr Browser::GetFolderTree()
{
	return m_BrowserImplPtr->m_FolderTreePtr;
}



void
Browser::SetStatusbar(StatusbarPtr statusbarPtr)
{
	m_BrowserImplPtr->m_ImageLoader.RemovePixbufLoaderObserver(m_BrowserImplPtr->m_StatusbarPtr.get());
	
	m_BrowserImplPtr->m_StatusbarPtr = statusbarPtr;
	
	m_BrowserImplPtr->m_ImageLoader.AddPixbufLoaderObserver(m_BrowserImplPtr->m_StatusbarPtr.get());

}

void 
Browser::RegisterActions()
{
	m_BrowserImplPtr->RegisterActions();
}

void 
Browser::SetToolbar(GtkWidget *toolbar)
{
	m_BrowserImplPtr->SetToolbar(toolbar);
}

void 
Browser::GrabFocus()
{
	QuiverUtils::GrabFocusForWidget (m_BrowserImplPtr->m_pIconView);
}

void 
Browser::Show()
{
	m_BrowserImplPtr->Show();
}

void 
Browser::Hide()
{
	m_BrowserImplPtr->Hide();
}


void 
Browser::SetImageList(ImageListPtr list)
{
	m_BrowserImplPtr->SetImageList(list);
}


ImageListPtr 
Browser::GetImageList()
{
	return m_BrowserImplPtr->GetImageList();
}

GtkWidget* 
Browser::GetWidget()
{
	return m_BrowserImplPtr->GetWidget();
};

GtkWidget* Browser::GetIconViewOverlay()
{
	return m_BrowserImplPtr->m_pIconViewOverlay;
}

void Browser::SetMapWidget(GtkWidget* mapWidget)
{
	if (!m_BrowserImplPtr->m_pContentStack || !mapWidget)
		return;
	if (gtk_stack_get_child_by_name(GTK_STACK(m_BrowserImplPtr->m_pContentStack), "map") == mapWidget)
		return;
	gtk_stack_add_named(GTK_STACK(m_BrowserImplPtr->m_pContentStack), mapWidget, "map");
	gtk_stack_set_visible_child_name(GTK_STACK(m_BrowserImplPtr->m_pContentStack), "icons");
}

void Browser::ShowMapView(bool show)
{
	if (!m_BrowserImplPtr->m_pContentStack)
		return;
	gtk_stack_set_visible_child_name(GTK_STACK(m_BrowserImplPtr->m_pContentStack),
		show ? "map" : "icons");
}

void Browser::ShowLoadingProgress(const std::string& text, double fraction)
{
	m_BrowserImplPtr->ShowLoadingProgress(text, fraction);
}

void Browser::HideLoadingProgress()
{
	m_BrowserImplPtr->HideLoadingProgress();
}

void Browser::ShowMetadataProgress(const std::string& text, double fraction)
{
	m_BrowserImplPtr->ShowMetadataProgress(text, fraction);
}

void Browser::HideMetadataProgress()
{
	m_BrowserImplPtr->HideMetadataProgress();
}

void Browser::UpdateFullscreenSidebar()
{
	m_BrowserImplPtr->UpdateFullscreenSidebar();
}

void Browser::UpdateUI()
{
	m_BrowserImplPtr->UpdateUI();
}

void Browser::InvalidateView()
{
	if (m_BrowserImplPtr && m_BrowserImplPtr->m_pIconView)
	{
		quiver_icon_view_invalidate_window(QUIVER_ICON_VIEW(m_BrowserImplPtr->m_pIconView));
	}
}


void Browser::Rename()
{
	m_BrowserImplPtr->Rename();
}

void Browser::BrowserImpl::Rename()
{
	Browser::BrowserImpl* pBrowserImpl = this;
	GList *selection = quiver_icon_view_get_selection(QUIVER_ICON_VIEW(pBrowserImpl->m_pIconView));
	if (NULL == selection)
		return;

	const guint nSelected = g_list_length(selection);
	if (0 == nSelected)
	{
		g_list_free(selection);
		return;
	}

	/* Multi-select: hand the batch over to the rename task dialog
	 * (template + numbering), not the single-item prompt. */
	if (nSelected > 1)
	{
		std::vector<QuiverFile> files;
		for (const GList *it = selection; NULL != it; it = it->next)
		{
			guint idx = (guint)(uintptr_t)it->data;
			if (idx < (guint)pBrowserImpl->m_ImageListPtr->GetSize())
				files.push_back((*pBrowserImpl->m_ImageListPtr)[idx]);
		}
		g_list_free(selection);
		if (files.empty())
			return;

		/* Rename exactly the selected items; each keeps its own folder.
		 * A parent-folder default is preset so the dialog's Folder mode
		 * works, and a folder-first selection falls back to renaming
		 * the whole folder containing the first item. */
		RenameDlg dlg;
		if (!files.empty())
		{
			const gchar* uri0 = files.front().GetURI();
			if (NULL != uri0)
			{
				GFile* file = g_file_new_for_uri(uri0);
				GFile* parent = g_file_get_parent(file);
				g_object_unref(file);
				if (NULL != parent)
				{
					gchar* parent_uri = g_file_get_uri(parent);
					if (NULL != parent_uri)
					{
						dlg.SetInputFolder(parent_uri);
						g_free(parent_uri);
					}
					g_object_unref(parent);
				}
			}
		}
		dlg.SetFiles(files);

		if (dlg.Run())
		{
			RenameTaskPtr renameTaskPtr(new RenameTask());
			renameTaskPtr->SetTemplate(dlg.GetTemplate());
			if (dlg.GetFilesMode())
			{
				renameTaskPtr->AddFiles(dlg.GetFiles());
			}
			else
			{
				renameTaskPtr->SetInputFolder(dlg.GetInputFolder());
			}
			renameTaskPtr->SetTargetImageList(pBrowserImpl->m_ImageListPtr);
			TaskManager::GetInstance()->AddTask(renameTaskPtr);
		}
		return;
	}

	guint item = (guint)(uintptr_t)selection->data;
	g_list_free(selection);
	if (item >= (guint)pBrowserImpl->m_ImageListPtr->GetSize())
		return;

	QuiverFile f = (*pBrowserImpl->m_ImageListPtr)[item];
	const gchar* old_uri_ptr = f.GetURI();
	if (NULL == old_uri_ptr)
		return;
	const std::string old_uri = old_uri_ptr;

	char* new_uri = QuiverUtils::PromptAndRenameFile(f);
	if (NULL == new_uri)
		return;

	std::vector<std::pair<std::string, std::string>> renames;
	renames.emplace_back(old_uri, new_uri);
	pBrowserImpl->m_ImageListPtr->ApplyRenames(renames);
	pBrowserImpl->m_ImageListPtr->SetCurrentFile(new_uri);
	pBrowserImpl->m_ThumbnailCache.Clear();
	pBrowserImpl->m_ThumbnailLoader.UpdateList(true);

	guint idx = pBrowserImpl->m_ImageListPtr->GetCurrentIndex();
	quiver_icon_view_set_cursor_cell(
		QUIVER_ICON_VIEW(pBrowserImpl->m_pIconView), idx);
	GList *single = g_list_append(NULL, (gpointer)(uintptr_t)idx);
	quiver_icon_view_set_selection(
		QUIVER_ICON_VIEW(pBrowserImpl->m_pIconView), single);
	g_list_free(single);

	pBrowserImpl->m_BrowserHistory.SetCurrentSelected(new_uri);
	g_free(new_uri);
}


//=============================================================================
//=============================================================================
// private browser implementation:
//=============================================================================


//=============================================================================
// BrowswerImpl Callback Prototypes
//=============================================================================

#if HAVE_GDK_PIXBUF
static GdkPixbuf* icon_pixbuf_callback(QuiverIconView *iconview, gulong cell,gpointer user_data);
static GdkPixbuf* thumbnail_pixbuf_callback(QuiverIconView *iconview, gulong cell, gint* actual_width, gint* actual_height, gpointer user_data);
static GdkPixbuf* overlay_pixbuf_callback(QuiverIconView* iconview, gulong cell, QuiverIconOverlayType type, gpointer user_data);
#endif
static GdkTexture* icon_texture_callback(QuiverIconView *iconview, gulong cell, gpointer user_data);
static GdkTexture* thumbnail_texture_callback(QuiverIconView *iconview, gulong cell, gint* actual_width, gint* actual_height, gpointer user_data);
static GdkTexture* overlay_texture_callback(QuiverIconView* iconview, gulong cell, QuiverIconOverlayType type, gpointer user_data);
static GdkTexture* filmstrip_texture_callback(QuiverIconView* iconview, gulong cell,
	gint thumb_natural_w, gint thumb_natural_h,
	gint thumb_drawn_w, gint thumb_drawn_h,
	QuiverIconViewFilmstripSide side, gpointer user_data);
static gchar* text_pixbuf_callback(QuiverIconView *iconview, gulong cell,gpointer user_data);
static gulong n_cells_callback(QuiverIconView *iconview, gpointer user_data);
static void icon_size_value_changed (GtkRange *range,gpointer  user_data);
static gboolean browser_thumb_sizer_capture_event_cb(GtkEventController *controller,
	GdkEvent *event, gpointer user_data);
static void browser_thumb_sizer_drag_begin_cb(GtkGestureDrag *gesture,
	double start_x, double start_y, gpointer user_data);
static void browser_thumb_sizer_drag_update_cb(GtkGestureDrag *gesture,
	double offset_x, double offset_y, gpointer user_data);
static void browser_thumb_sizer_drag_end_cb(GtkGestureDrag *gesture,
	double offset_x, double offset_y, gpointer user_data);
static void browser_thumb_sizer_drag_cancel_cb(GtkGesture *gesture,
	GdkEventSequence *sequence, gpointer user_data);
static void browser_thumb_sizer_popover_realize_cb(GtkWidget *widget, gpointer user_data);
static void iconview_cell_activated_cb(QuiverIconView *iconview, guint cell, gpointer user_data);
static void iconview_cursor_changed_cb(QuiverIconView *iconview, guint cell, gpointer user_data);
static void iconview_selection_changed_cb(QuiverIconView *iconview, gpointer user_data);
	static void iconview_motion_notify(GtkEventControllerMotion *controller, gdouble x, gdouble y, gpointer user_data);
	static void iconview_leave_notify(GtkEventControllerMotion *controller, gpointer user_data);

static void browser_button_press_cb(GtkGestureClick *gesture, int n_press, double x, double y, gpointer user_data); 
static void browser_button_release_cb(GtkGestureClick *gesture, int n_press, double x, double y, gpointer user_data); 
static void browser_show_context_menu(GtkWidget *widget, gdouble x, gdouble y, gpointer userdata);
static gboolean iconview_key_press_cb(GtkEventControllerKey *controller, guint keyval, guint keycode, GdkModifierType state, gpointer user_data);

static GdkContentProvider* browser_drag_source_prepare(GtkDragSource *source, gdouble x, gdouble y, gpointer user_data);
static void browser_drag_source_begin(GtkDragSource *source, GdkDrag *drag, gpointer user_data);
static void browser_drag_source_end(GtkDragSource *source, GdkDrag *drag, gboolean delete_data, gpointer user_data);
static gboolean browser_drag_source_cancel(GtkDragSource *source, GdkDrag *drag, GdkDragCancelReason reason, gpointer user_data);
static gboolean browser_drop_motion_cb(GtkDropTarget *target, gdouble x, gdouble y, gpointer user_data);
static void browser_drop_leave_cb(GtkDropTarget *target, gpointer user_data);
static void browser_drop_value_notify_cb(GObject *object, GParamSpec *pspec, gpointer user_data);
static gboolean browser_drop_cb(GtkDropTarget *target, const GValue *value, gdouble x, gdouble y, gpointer user_data);

static void entry_activate(GtkEntry *entry, gpointer user_data);
static gboolean entry_key_press (GtkEventControllerKey *controller, guint keyval, guint keycode, GdkModifierType state, gpointer user_data);

static void browser_imageview_magnification_changed(QuiverImageView *imageview,gpointer data);
static void browser_imageview_reload(QuiverImageView *imageview,gpointer data);

static void entry_focus_in ( GtkEventControllerFocus *controller, gpointer user_data)
{ (void)controller; 
	Browser::BrowserImpl *pBrowserImpl = (Browser::BrowserImpl*)user_data;

	QuiverUtils::SuppressAllAccelerators(true);
	gtk_widget_set_visible(pBrowserImpl->m_pLocationEntry, TRUE);
	if (0 != pBrowserImpl->m_iTimeoutHideLocationID)
	{
		g_source_remove(pBrowserImpl->m_iTimeoutHideLocationID);
		pBrowserImpl->m_iTimeoutHideLocationID = 0;
	}
}

static gboolean timeout_hide_location (gpointer data)
{
	Browser::BrowserImpl *pBrowserImpl = (Browser::BrowserImpl*)data;
	pBrowserImpl->m_iTimeoutHideLocationID = 0;
	gtk_widget_set_visible(pBrowserImpl->m_pLocationEntry, FALSE);
	QuiverUtils::SuppressAllAccelerators(false);
	return FALSE;
}

static void entry_focus_out ( GtkEventControllerFocus *controller, gpointer user_data)
{ (void)controller; 
	Browser::BrowserImpl *pBrowserImpl = (Browser::BrowserImpl*)user_data;

	QuiverUtils::SuppressAllAccelerators(false);

	if (0 == pBrowserImpl->m_iTimeoutHideLocationID)
	{
		pBrowserImpl->m_iTimeoutHideLocationID = g_timeout_add(10,timeout_hide_location,pBrowserImpl);
	}
}

static void pane_position_changed (GObject* widget, GParamSpec* pspec, gpointer user_data)
{ (void)user_data; (void)pspec; (void)widget;
	PreferencesPtr prefsPtr = Preferences::GetInstance();
	if (GTK_IS_PANED(widget))
	{
		if (gtk_orientable_get_orientation(GTK_ORIENTABLE(widget)) == GTK_ORIENTATION_HORIZONTAL)
		{
			prefsPtr->SetInteger(QUIVER_PREFS_BROWSER,QUIVER_PREFS_BROWSER_FOLDER_HPANE,gtk_paned_get_position(GTK_PANED(widget)));
		}
		else
		{
			prefsPtr->SetInteger(QUIVER_PREFS_BROWSER,QUIVER_PREFS_BROWSER_FOLDER_VPANE,gtk_paned_get_position(GTK_PANED(widget)));
		}
	}
}

/*
	bool visible = false;
	GList* vchildren = gtk_container_get_children(GTK_CONTAINER(pBrowserImpl->vpaned));
	GList* vchild = vchildren;
	while (NULL != vchild)
	{
		if (GTK_WIDGET_VISIBLE(GTK_WIDGET(vchild->data)))
		{
			visible = true;
			break;
		}
		vchild  = g_list_next(vchild);
	}
	if (NULL != vchildren)
	{
		g_list_free(vchildren);
	}
	if (!visible)
	{
		gtk_widget_set_visible(pBrowserImpl->vpaned, FALSE);Initialize
	}
*/

void notebook_page_added  (GtkNotebook *notebook, 
	GtkWidget *child, guint page_num, gpointer user_data)
{ (void)page_num;  (void)child;  (void)user_data;

	gtk_notebook_set_show_tabs(notebook, 1 > gtk_notebook_get_n_pages(notebook));

}

void notebook_page_removed  (GtkNotebook *notebook, 
	GtkWidget *child, guint page_num, gpointer     user_data)
{ (void)page_num;  (void)child; 
	Browser::BrowserImpl *pBrowserImpl = (Browser::BrowserImpl*)user_data;
	
	gtk_notebook_set_show_tabs(notebook, 1 <= gtk_notebook_get_n_pages(notebook));
	if (0 == gtk_notebook_get_n_pages(notebook))
	{
		gtk_widget_set_visible(GTK_WIDGET(notebook), FALSE);
		pBrowserImpl->UpdateSidebarPanes();
	}
}


Browser::BrowserImpl::BrowserImpl(Browser *parent) : 
	m_FolderTreePtr(new FolderTree()),
	m_ImageListPtr(new ImageList()),
	m_ThumbnailCache(100, "browser thumbnail"),
	m_IconCache(100, "browser icon"),
	m_IconOverlayCache(100, "browser overlay"),
	m_FilmstripCache(8, "browser filmstrip"),
	m_ImageListEventHandlerPtr( new ImageListEventHandler(this) ),
	m_PreferencesEventHandlerPtr(new PreferencesEventHandler(this) ),
	m_FolderTreeEventHandlerPtr( new FolderTreeEventHandler(this) ),
	m_spAlive(std::make_shared<bool>(true)),
	m_ThumbnailLoader(this, 4, m_spAlive)
{
	PreferencesPtr prefsPtr = Preferences::GetInstance();
	prefsPtr->AddEventHandler( m_PreferencesEventHandlerPtr );
	m_FolderTreePtr->AddEventHandler(m_FolderTreeEventHandlerPtr);

	m_BrowserParent = parent;
	m_pToolbar = NULL;
	m_bFolderTreeEvent = false;
	m_bBrowserHistoryEvent = false;
	m_pFolderPeekThreadPool = NULL;

	m_iTimeoutUpdateListID = 0;
	m_iTimeoutHideLocationID = 0;
	m_pContextMenuTrashBtn = NULL;
	m_pContextMenuRestoreBtn = NULL;
	m_pContextMenuTitleLabel = NULL;
	m_pContextMenuPopover = NULL;
	m_bContextMenuPending = false;
	m_bContextMenuOnEmptyArea = false;
	m_bSidebarHiddenByFullscreen = false;
	m_eDropAction = GDK_ACTION_COPY;
	m_bDraggingSelection = false;
	m_dDropStatusX = 0;
	m_dDropStatusY = 0;
	m_bDropFinished = false;
	m_pIconViewOverlay = NULL;
	m_pContentStack = NULL;
	m_pLoadingOverlayBox = NULL;
	m_pLoadingOverlayLabel = NULL;
	m_pLoadingOverlayBar = NULL;
	m_iTimeoutLoadingPulse = 0;
	m_bLoadingProgressActive = false;
	m_dLoadingProgressFraction = -1.0;
	m_bMetadataProgressActive = false;
	m_dMetadataProgressFraction = -1.0;
	m_bStatusbarProgressActive = false;
	/*
	 * layout for the browser gui:
	 * hpaned
	 *   -> vpaned
	 *     -> notebook
	 *     -> imageview
	 *   -> vbox
	 *     -> hbox
	 *       -> gtkentry
	 *       -> gtkhscale
	 *     -> scrolled window
	 *       -> icon view
	 */
	GtkWidget *hpaned;
	GtkWidget *scrolled_window;
	GtkWidget *hbox,*vbox;

	/* Upper bound matches the largest ThumbnailSizes bucket (512/"x-large",
	 * src/QuiverFile.cpp).  It used to stop at 256, which made x-large
	 * unreachable: no browser request could ever exceed the 256 bucket. */
	hscale = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL,20,512,1);
	gtk_range_set_value(GTK_RANGE(hscale),128);
	gtk_scale_set_value_pos (GTK_SCALE(hscale),GTK_POS_LEFT);
	/* The slider sets a *requested* size, and GetThumbnailTexture() rounds it up
	 * to the next bucket, so the number the user picks is what matters to them
	 * even though the decoded texture jumps at the bucket edges.  The number is
	 * shown next to the slider while dragging (see m_pThumbSizerLabel) rather
	 * than permanently: an always-on readout competes with the ticks the user
	 * actually steers by. */
	gtk_scale_set_draw_value(GTK_SCALE(hscale),FALSE);
	/* Two ticks marking where the decoded bucket changes, unlabelled so they
	 * stay out of the way of the readout.  No tick at 512: it coincides with
	 * the end of the range and only restates the maximum.
	 *
	 * Keep in sync with ThumbnailSizes in src/QuiverFile.cpp - these are the
	 * sizes that must exist for the rounding to land where the UI implies. */
	static const int thumb_bucket_marks[] = { 128, 256 };
	for (unsigned int i = 0; i < G_N_ELEMENTS(thumb_bucket_marks); i++)
	{
		gtk_scale_add_mark(GTK_SCALE(hscale), thumb_bucket_marks[i],
			GTK_POS_BOTTOM, NULL);
	}
	gtk_widget_set_tooltip_text(hscale, "Thumbnail Size");
	gtk_widget_set_focus_on_click(hscale, FALSE);
	gtk_widget_set_focusable(hscale, FALSE);

	gtk_widget_set_size_request(hscale,200,-1);

	gtk_widget_set_halign(hscale, GTK_ALIGN_END);
	gtk_widget_set_valign(hscale, GTK_ALIGN_CENTER);
	gtk_widget_set_margin_start(hscale, 4);
	gtk_widget_set_margin_end(hscale, 4);
	
	/* HUD overlay bubble for slider dragger.  Anchored to hscale as a popover
	 * with autohide disabled so it hovers cleanly without enlarging the header bar.
	 * Configured as completely input-transparent so dragging over/near it never
	 * intercepts mouse events or distorts scale dragger coordinates. */
	m_pThumbSizerLabel = gtk_label_new("");
	gtk_widget_add_css_class(m_pThumbSizerLabel, "numeric");
	gtk_widget_add_css_class(m_pThumbSizerLabel, "thumb-sizer-readout");
	gtk_widget_set_can_target(m_pThumbSizerLabel, FALSE);

	m_pThumbSizerPopover = gtk_popover_new();
	gtk_widget_add_css_class(m_pThumbSizerPopover, "thumb-sizer-popover");
	gtk_popover_set_autohide(GTK_POPOVER(m_pThumbSizerPopover), FALSE);
	gtk_popover_set_position(GTK_POPOVER(m_pThumbSizerPopover), GTK_POS_BOTTOM);
	gtk_widget_set_can_target(m_pThumbSizerPopover, FALSE);
	gtk_widget_set_focusable(m_pThumbSizerPopover, FALSE);
	gtk_widget_set_focus_on_click(m_pThumbSizerPopover, FALSE);
	gtk_popover_set_child(GTK_POPOVER(m_pThumbSizerPopover), m_pThumbSizerLabel);
	gtk_widget_set_parent(m_pThumbSizerPopover, hscale);
	g_signal_connect(m_pThumbSizerPopover, "realize",
		G_CALLBACK(browser_thumb_sizer_popover_realize_cb), this);

	m_pToolItemThumbSizer = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	gtk_widget_set_hexpand(m_pToolItemThumbSizer, TRUE);
	gtk_box_append(GTK_BOX(m_pToolItemThumbSizer), hscale);

	/* Capture controller on the parent box wrapper: reliably tracks press and
	 * release even if the mouse leaves the scale bounds during a drag. */
	GtkEventController *capture_ctrl = gtk_event_controller_legacy_new();
	gtk_event_controller_set_propagation_phase(capture_ctrl, GTK_PHASE_CAPTURE);
	g_signal_connect(capture_ctrl, "event",
		G_CALLBACK(browser_thumb_sizer_capture_event_cb), this);
	gtk_widget_add_controller(m_pToolItemThumbSizer, capture_ctrl);

	/* Connect to the scale's internal drag gesture so the HUD bubble tracks
	 * press, drag, and release without creating a competing gesture that GTK denies. */
	GListModel *controllers = gtk_widget_observe_controllers(hscale);
	guint n_controllers = g_list_model_get_n_items(controllers);
	for (guint i = 0; i < n_controllers; ++i)
	{
		gpointer item = g_list_model_get_item(controllers, i);
		if (GTK_IS_GESTURE_DRAG(item))
		{
			g_signal_connect(item, "drag-begin",
				G_CALLBACK(browser_thumb_sizer_drag_begin_cb), this);
			g_signal_connect(item, "drag-update",
				G_CALLBACK(browser_thumb_sizer_drag_update_cb), this);
			g_signal_connect(item, "drag-end",
				G_CALLBACK(browser_thumb_sizer_drag_end_cb), this);
			g_signal_connect(item, "cancel",
				G_CALLBACK(browser_thumb_sizer_drag_cancel_cb), this);
		}
		g_object_unref(item);
	}
	g_object_unref(controllers);

	g_object_ref(m_pToolItemThumbSizer);
	
	m_pLocationEntry = gtk_entry_new();
	gtk_widget_set_visible(m_pLocationEntry, FALSE);
	gtk_widget_set_hexpand(m_pLocationEntry, TRUE);
	
	hpaned = gtk_paned_new(GTK_ORIENTATION_HORIZONTAL);
	vpaned = gtk_paned_new(GTK_ORIENTATION_VERTICAL);
	m_pNotebook = gtk_notebook_new();
	
#if (GTK_MAJOR_VERSION > 2) || (GTK_MAJOR_VERSION == 2 && GTK_MINOR_VERSION >= 10)
	g_signal_connect (G_OBJECT (m_pNotebook), "page-added",
	      G_CALLBACK (notebook_page_added), this);
	g_signal_connect (G_OBJECT (m_pNotebook), "page-removed",
	      G_CALLBACK (notebook_page_removed), this);
#endif
	
	m_pIconView = quiver_icon_view_new();
	m_ThumbnailLoader.SetMapped(gtk_widget_get_mapped(m_pIconView));
	g_signal_connect(G_OBJECT(m_pIconView), "map", G_CALLBACK(browser_icon_view_map_cb), this);
	g_signal_connect(G_OBJECT(m_pIconView), "unmap", G_CALLBACK(browser_icon_view_unmap_cb), this);

	/* Drag & drop: drag the whole selection out; drop file URIs in.  The
	 * drop target accepts a G_TYPE_STRING, which the uri-list/gome-copied-files
	 * deserializers (QuiverClipboard) feed with the incoming file list. */
	{
		GtkDragSource *drag_source = gtk_drag_source_new();
		GdkDragAction drag_actions = static_cast<GdkDragAction>(GDK_ACTION_COPY | GDK_ACTION_MOVE);
		gtk_drag_source_set_actions(drag_source, drag_actions);
		g_signal_connect(drag_source, "prepare",
			G_CALLBACK(browser_drag_source_prepare), this);
		g_signal_connect(drag_source, "drag-begin",
			G_CALLBACK(browser_drag_source_begin), this);
		g_signal_connect(drag_source, "drag-end",
			G_CALLBACK(browser_drag_source_end), this);
		g_signal_connect(drag_source, "drag-cancel",
			G_CALLBACK(browser_drag_source_cancel), this);
		gtk_widget_add_controller(GTK_WIDGET(m_pIconView),
			GTK_EVENT_CONTROLLER(drag_source));

		GtkDropTarget *drop_target = gtk_drop_target_new(G_TYPE_STRING, drag_actions);
		/* the folder under the pointer can only be judged against what is
		 * being dragged, and only a preloading target knows that before the
		 * user releases; GTK reads it, we just look at ::value.  The cost is
		 * one read of the dragged data per drag, which for a file drag is a
		 * URI list. */
		gtk_drop_target_set_preload(drop_target, TRUE);
		g_signal_connect(drop_target, "motion",
			G_CALLBACK(browser_drop_motion_cb), this);
		g_signal_connect(drop_target, "leave",
			G_CALLBACK(browser_drop_leave_cb), this);
		g_signal_connect(drop_target, "drop",
			G_CALLBACK(browser_drop_cb), this);
		g_signal_connect(drop_target, "notify::value",
			G_CALLBACK(browser_drop_value_notify_cb), this);
		gtk_widget_add_controller(GTK_WIDGET(m_pIconView),
			GTK_EVENT_CONTROLLER(drop_target));

	}
	m_pImageView = quiver_image_view_new();

	/* Both sidebar panes start from their own preference; the column they
	 * share is then shown only if at least one of them is (see
	 * UpdateSidebarPanes below). */
	bool bShowPreview = prefsPtr->GetBoolean(QUIVER_PREFS_BROWSER,QUIVER_PREFS_BROWSER_PREVIEW_SHOW,true);
	gtk_widget_set_visible(m_pImageView, bShowPreview);

	scrolled_window = gtk_scrolled_window_new();
	
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scrolled_window),GTK_POLICY_AUTOMATIC,GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scrolled_window),m_pIconView);
	
	/* wrap the icon-view scroller in an overlay so floating chrome (i.e. the
	 * undo-delete toast) can be placed over the top-right of the image grid
	 * without disturbing the location-entry row above. */
	m_pIconViewOverlay = gtk_overlay_new();
	gtk_overlay_set_child(GTK_OVERLAY(m_pIconViewOverlay), scrolled_window);
	gtk_widget_set_hexpand(m_pIconViewOverlay, TRUE);
	gtk_widget_set_vexpand(m_pIconViewOverlay, TRUE);

	m_pContentStack = gtk_stack_new();
	gtk_stack_set_transition_type(GTK_STACK(m_pContentStack),
		GTK_STACK_TRANSITION_TYPE_CROSSFADE);
	gtk_widget_set_hexpand(m_pContentStack, TRUE);
	gtk_widget_set_vexpand(m_pContentStack, TRUE);
	gtk_stack_add_named(GTK_STACK(m_pContentStack), m_pIconViewOverlay, "icons");
	gtk_stack_set_visible_child_name(GTK_STACK(m_pContentStack), "icons");

	/* Loading/metadata overlays live above the content stack, so the same
	 * pill is visible over both the icon grid and the map. */
	GtkWidget* contentOverlay = gtk_overlay_new();
	gtk_overlay_set_child(GTK_OVERLAY(contentOverlay), m_pContentStack);
	gtk_widget_set_hexpand(contentOverlay, TRUE);
	gtk_widget_set_vexpand(contentOverlay, TRUE);

	m_pLoadingOverlayBox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
	gtk_widget_add_css_class(m_pLoadingOverlayBox, "osd");
	gtk_widget_add_css_class(m_pLoadingOverlayBox, "viewer-overlay-bar");
	gtk_widget_add_css_class(m_pLoadingOverlayBox, "browser-loading-hud");
	gtk_widget_set_halign(m_pLoadingOverlayBox, GTK_ALIGN_CENTER);
	gtk_widget_set_valign(m_pLoadingOverlayBox, GTK_ALIGN_END);
	gtk_widget_set_margin_bottom(m_pLoadingOverlayBox, 50);

	m_pLoadingOverlayLabel = gtk_label_new("Loading folder...");
	gtk_widget_add_css_class(m_pLoadingOverlayLabel, "time-label");
	gtk_widget_set_halign(m_pLoadingOverlayLabel, GTK_ALIGN_CENTER);
	gtk_box_append(GTK_BOX(m_pLoadingOverlayBox), m_pLoadingOverlayLabel);

	m_pLoadingOverlayBar = gtk_progress_bar_new();
	gtk_widget_set_size_request(m_pLoadingOverlayBar, 220, -1);
	gtk_box_append(GTK_BOX(m_pLoadingOverlayBox), m_pLoadingOverlayBar);

	gtk_overlay_add_overlay(GTK_OVERLAY(contentOverlay), m_pLoadingOverlayBox);
	gtk_overlay_set_measure_overlay(GTK_OVERLAY(contentOverlay), m_pLoadingOverlayBox, FALSE);
	gtk_widget_set_visible(m_pLoadingOverlayBox, FALSE);
	
	hbox = gtk_box_new(GTK_ORIENTATION_HORIZONTAL,0);
	vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL,0);
	
	gtk_box_append (GTK_BOX (hbox), m_pLocationEntry);
	//gtk_box_append (GTK_BOX (hbox), hscale);
	gtk_widget_set_hexpand(hbox, TRUE);
	gtk_widget_set_vexpand(vbox, TRUE);
	gtk_box_append (GTK_BOX (vbox), hbox);
	gtk_box_append (GTK_BOX (vbox), contentOverlay);
	/* the preview keeps the height the divider gives it; it must not ask for
	 * more when the sidebar column is resized */
	gtk_widget_set_vexpand(m_pImageView, FALSE);
	/* a floor under the sidebar column: resizing the window may not squeeze the
	 * folder tree (and with it the divider the user has to grab) to nothing */
	gtk_widget_set_size_request(vpaned, MIN_SIDEBAR_WIDTH, -1);
	/* likewise a floor under the preview, so the divider can never be pushed
	 * past the bottom edge and strand the preview off-screen */
	gtk_widget_set_size_request(m_pImageView, -1, MIN_PREVIEW_HEIGHT);
	
	gtk_paned_set_start_child(GTK_PANED(vpaned),m_pNotebook);
	gtk_paned_set_end_child(GTK_PANED(vpaned),m_pImageView);
	
	gtk_paned_set_start_child(GTK_PANED(hpaned),vpaned);
	gtk_paned_set_end_child(GTK_PANED(hpaned),vbox);

	/* In GTK4, paned children must be explicitly allowed to resize/shrink.
	 *
	 * A paned with both children resizable scales the divider proportionally
	 * when the paned is resized, which is what made the folder tree creep
	 * wider every time the window grew.  Give each paned exactly one resizer:
	 *   hpaned  the end child (the icon view) takes every pixel of growth, so
	 *           the sidebar column keeps the width the user set;
	 *   vpaned  the start child (the folder tree) takes the vertical growth,
	 *           so the preview keeps the height the user set.
	 * shrink-start stays enabled on both (the user can still drag the
	 * divider); shrink-end is disabled on the vpaned so the preview cannot be
	 * dragged shut, which keeps the divider -- the only way to bring the
	 * preview back -- permanently on-screen. */
	gtk_paned_set_resize_start_child(GTK_PANED(vpaned), TRUE);
	gtk_paned_set_resize_end_child(GTK_PANED(vpaned), FALSE);
	gtk_paned_set_shrink_start_child(GTK_PANED(vpaned), TRUE);
	gtk_paned_set_shrink_end_child(GTK_PANED(vpaned), FALSE);
	gtk_paned_set_resize_start_child(GTK_PANED(hpaned), FALSE);
	gtk_paned_set_resize_end_child(GTK_PANED(hpaned), TRUE);
	gtk_paned_set_shrink_start_child(GTK_PANED(hpaned), TRUE);
	gtk_paned_set_shrink_end_child(GTK_PANED(hpaned), TRUE);
	
	gtk_widget_set_hexpand(vpaned, TRUE);
	gtk_widget_set_vexpand(vpaned, TRUE);
	gtk_widget_set_hexpand(vbox, TRUE);
	gtk_widget_set_vexpand(vbox, TRUE);
	
	// set the size of the hpane and vpane.  GtkPaned::set_position doesn't
	// clamp, so a position persisted from a larger window is applied as-is
	// and clamped against the real allocation on the first size-allocate (see
	// gtk_paned_calc_position) -- which also rewrites the sane value back to
	// the preferences, healing a stale setting.
	int hpaned_pos = prefsPtr->GetInteger(QUIVER_PREFS_BROWSER,QUIVER_PREFS_BROWSER_FOLDER_HPANE,200);
	if (hpaned_pos < 0)
	{
		hpaned_pos = 0;
	}
	gtk_paned_set_position(GTK_PANED(hpaned),hpaned_pos);

	int vpaned_pos = prefsPtr->GetInteger(QUIVER_PREFS_BROWSER,QUIVER_PREFS_BROWSER_FOLDER_VPANE,300);
	if (vpaned_pos < 0)
	{
		vpaned_pos = 0;
	}
	gtk_paned_set_position(GTK_PANED(vpaned),vpaned_pos);
	
	
	g_signal_connect (G_OBJECT (hpaned), "notify::position",
	      G_CALLBACK (pane_position_changed), this);
	g_signal_connect (G_OBJECT (vpaned), "notify::position",
	      G_CALLBACK (pane_position_changed), this);
	
	m_pBrowserWidget = hpaned;
	
	GtkWidget *pFolderTree = m_FolderTreePtr->GetWidget();
	m_pSWFolderTree = pFolderTree;
	gtk_widget_set_visible(pFolderTree, TRUE);
	gtk_notebook_append_page(GTK_NOTEBOOK(m_pNotebook), pFolderTree, gtk_label_new("Folders"));	
	gtk_widget_set_visible(m_pNotebook,
		prefsPtr->GetBoolean(QUIVER_PREFS_BROWSER,QUIVER_PREFS_BROWSER_FOLDERTREE_SHOW,true));
	UpdateSidebarPanes();

	gtk_notebook_popup_enable(GTK_NOTEBOOK(m_pNotebook));
	gtk_notebook_set_scrollable (GTK_NOTEBOOK(m_pNotebook),TRUE);

	
/*	
	quiver_icon_view_set_text_func(QUIVER_ICON_VIEW(real_iconview),(QuiverIconViewGetTextFunc)text_callback,user_data,NULL);
*/
	quiver_image_view_set_enable_transitions(QUIVER_IMAGE_VIEW(m_pImageView), true);
	quiver_image_view_set_magnification_mode(QUIVER_IMAGE_VIEW(m_pImageView),QUIVER_IMAGE_VIEW_MAGNIFICATION_MODE_SMOOTH);

    g_signal_connect (G_OBJECT (m_pImageView), "magnification-changed",
    			G_CALLBACK (browser_imageview_magnification_changed), this);
	
    g_signal_connect (G_OBJECT (m_pImageView), "reload",
    			G_CALLBACK (browser_imageview_reload), this);

	//popup menu stuff
	{
		GtkGesture *gesture = gtk_gesture_click_new();
		gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(gesture), 0);
		g_signal_connect(gesture, "pressed", G_CALLBACK(browser_button_press_cb), this);
		g_signal_connect(gesture, "released", G_CALLBACK(browser_button_release_cb), this);
		gtk_widget_add_controller(m_pImageView, GTK_EVENT_CONTROLLER(gesture));
	}
	//g_signal_connect(G_OBJECT(m_pImageView), "popup-menu", G_CALLBACK(browser_popup_menu_cb), this);

	quiver_icon_view_set_scroll_type(QUIVER_ICON_VIEW(m_pIconView),QUIVER_ICON_VIEW_SCROLL_SMOOTH);
	quiver_icon_view_set_n_items_func(QUIVER_ICON_VIEW(m_pIconView),(QuiverIconViewGetNItemsFunc)n_cells_callback,this,NULL);
#if HAVE_GDK_PIXBUF
	quiver_icon_view_set_thumbnail_pixbuf_func(QUIVER_ICON_VIEW(m_pIconView),(QuiverIconViewGetThumbnailPixbufFunc)thumbnail_pixbuf_callback,this,NULL);
	quiver_icon_view_set_icon_pixbuf_func(QUIVER_ICON_VIEW(m_pIconView),(QuiverIconViewGetIconPixbufFunc)icon_pixbuf_callback,this,NULL);
	quiver_icon_view_set_overlay_pixbuf_func(QUIVER_ICON_VIEW(m_pIconView),overlay_pixbuf_callback,this,NULL);
#endif
	quiver_icon_view_set_thumbnail_texture_func(QUIVER_ICON_VIEW(m_pIconView),thumbnail_texture_callback,this,NULL);
	quiver_icon_view_set_icon_texture_func(QUIVER_ICON_VIEW(m_pIconView),icon_texture_callback,this,NULL);
	quiver_icon_view_set_overlay_texture_func(QUIVER_ICON_VIEW(m_pIconView),overlay_texture_callback,this,NULL);
	quiver_icon_view_set_text_func(QUIVER_ICON_VIEW(m_pIconView),(QuiverIconViewGetTextFunc)text_pixbuf_callback,this,NULL);
	quiver_icon_view_set_get_filmstrip_texture_func(QUIVER_ICON_VIEW(m_pIconView),filmstrip_texture_callback,this,NULL);

	g_signal_connect (G_OBJECT (hscale), "value_changed",
	      G_CALLBACK (icon_size_value_changed), this);

	g_signal_connect(G_OBJECT(m_pIconView),"cell_activated",G_CALLBACK(iconview_cell_activated_cb),this);
	g_signal_connect(G_OBJECT(m_pIconView),"cursor_changed",G_CALLBACK(iconview_cursor_changed_cb),this);
	g_signal_connect(G_OBJECT(m_pIconView),"selection_changed",G_CALLBACK(iconview_selection_changed_cb),this);

	// popup menu stuff
	{
		GtkGesture *gesture = gtk_gesture_click_new();
		gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(gesture), 0);
		g_signal_connect(gesture, "pressed", G_CALLBACK(browser_button_press_cb), this);
		g_signal_connect(gesture, "released", G_CALLBACK(browser_button_release_cb), this);
		gtk_widget_add_controller(m_pIconView, GTK_EVENT_CONTROLLER(gesture));
	}
	{
		GtkEventController *key_ctrl = gtk_event_controller_key_new();
		g_signal_connect(key_ctrl, "key-pressed", G_CALLBACK(iconview_key_press_cb), this);
		gtk_widget_add_controller(m_pIconView, key_ctrl);
	}
	{
		GtkEventController *motion = gtk_event_controller_motion_new();
		g_signal_connect(motion, "motion", G_CALLBACK(iconview_motion_notify), this);
		g_signal_connect(motion, "leave", G_CALLBACK(iconview_leave_notify), this);
		gtk_widget_add_controller(m_pIconView, motion);
	}
	g_signal_connect(G_OBJECT(m_pLocationEntry),"activate",G_CALLBACK(entry_activate),this);
	{
		GtkEventController *key_ctrl = gtk_event_controller_key_new();
		g_signal_connect(key_ctrl, "key-pressed", G_CALLBACK(entry_key_press), this);
		gtk_widget_add_controller(m_pLocationEntry, key_ctrl);
	}


	{
		GtkEventController *focus_ctrl = gtk_event_controller_focus_new();
		g_signal_connect(focus_ctrl, "enter", G_CALLBACK(entry_focus_in), this);
		gtk_widget_add_controller(m_pLocationEntry, focus_ctrl);
	}
	{
		GtkEventController *focus_ctrl = gtk_event_controller_focus_new();
		g_signal_connect(focus_ctrl, "leave", G_CALLBACK(entry_focus_out), this);
		gtk_widget_add_controller(m_pLocationEntry, focus_ctrl);
	}

	string strBGColorImg   = prefsPtr->GetString(QUIVER_PREFS_APP,QUIVER_PREFS_APP_BG_IMAGEVIEW, "#000");
	string strBGColorThumb = prefsPtr->GetString(QUIVER_PREFS_APP,QUIVER_PREFS_APP_BG_ICONVIEW, "#444");

	if (!prefsPtr->GetBoolean(QUIVER_PREFS_APP,QUIVER_PREFS_APP_USE_THEME_COLOR,true))
	{
		GdkRGBA color;
		if (gdk_rgba_parse(&color, strBGColorThumb.c_str()))
			QuiverUtils::SetWidgetBgColor(m_pIconView, &color);
		if (gdk_rgba_parse(&color, strBGColorImg.c_str()))
			QuiverUtils::SetWidgetBgColor(m_pImageView, &color);
	}

	quiver_icon_view_set_overlay_texture_func(QUIVER_ICON_VIEW(m_pIconView),(QuiverIconViewGetOverlayTextureFunc)overlay_texture_callback,this,NULL);
#if HAVE_GDK_PIXBUF
	quiver_icon_view_set_overlay_pixbuf_func(QUIVER_ICON_VIEW(m_pIconView),(QuiverIconViewGetOverlayPixbufFunc)overlay_pixbuf_callback,this,NULL);
#endif

	IPixbufLoaderObserverPtr tmp ( new ImageViewPixbufLoaderObserver(QUIVER_IMAGE_VIEW(m_pImageView)) );
	m_ImageViewPixbufLoaderObserverPtr = tmp;
	m_ImageLoader.AddPixbufLoaderObserver(m_ImageViewPixbufLoaderObserverPtr.get());
	m_ImageLoader.SetThumbnailCache(&m_ThumbnailCache);

	gtk_widget_set_visible(m_pBrowserWidget, TRUE);
	gtk_widget_set_visible(m_pBrowserWidget, FALSE);

	// The context menu is a real menu model (no buttons); item set depends on
	// the current folder/trash mode, so the popover and its model are built
	// fresh in browser_show_context_menu() on every right-click.  Only the
	// trash-mode title row is long-lived.
	m_pContextMenuTitleLabel = QuiverUtils::MakeMenuTitleLabel("", "");
	gtk_widget_set_visible(m_pContextMenuTitleLabel, FALSE);

	/* The popover is parented to the icon view on each right-click.  If the
	 * icon view is destroyed directly (window teardown), the popover dies with
	 * it, so drop the pointer here -- the destructor must not unparent it then. */
	g_signal_connect(m_pIconView, "destroy",
		G_CALLBACK(+[](GtkWidget*, gpointer user_data) {
			Browser::BrowserImpl* b = static_cast<Browser::BrowserImpl*>(user_data);
			b->m_pContextMenuPopover = NULL;
		}), this);


	gdouble thumb_size = (gdouble)prefsPtr->GetInteger(QUIVER_PREFS_BROWSER,QUIVER_PREFS_BROWSER_THUMB_SIZE);	

	/* Range guard against a corrupted/hand-edited prefs file.  The bounds must
	 * track the slider (20-512); they used to clamp 256, which would silently
	 * discard a saved 512 and reset the icon view to 128 on every launch. */
	if (thumb_size < 20. || 512. < thumb_size)
	{
		thumb_size = 128.;
	}
	gtk_range_set_value(GTK_RANGE(hscale),thumb_size);
	quiver_icon_view_set_icon_size(QUIVER_ICON_VIEW(m_pIconView), (gint)thumb_size, (gint)thumb_size);
	m_ThumbnailLoader.SetIconDimensions((guint)thumb_size, (guint)thumb_size);

	bool bThumbsSquare = prefsPtr->GetBoolean(QUIVER_PREFS_BROWSER,QUIVER_PREFS_BROWSER_THUMBS_SQUARE, false);
	quiver_icon_view_set_thumbnails_square(QUIVER_ICON_VIEW(m_pIconView), bThumbsSquare);

	bool bFilmstrip = prefsPtr->GetBoolean(QUIVER_PREFS_BROWSER,QUIVER_PREFS_BROWSER_THUMBS_FILMSTRIP, true);
	quiver_icon_view_set_filmstrip_enabled(QUIVER_ICON_VIEW(m_pIconView), bFilmstrip);

}

void Browser::BrowserImpl::UpdateSidebarPanes()
{
	/* The folder tree and the preview share the sidebar column, but each has
	 * its own toggle.  Show the column while either of them is on so the two
	 * toggles stay independent -- hiding the column used to hide whichever
	 * pane happened to be inside it, which left a pane switched on in the
	 * menu with nothing on screen. */
	bool bAnyVisible = (gtk_widget_get_visible(m_pNotebook) ||
						gtk_widget_get_visible(m_pImageView));
	gtk_widget_set_visible(vpaned, bAnyVisible);
}

void Browser::BrowserImpl::UpdateFullscreenSidebar()
{
	PreferencesPtr prefsPtr = Preferences::GetInstance();
	const bool bFullscreen = prefsPtr->GetBoolean(QUIVER_PREFS_APP,QUIVER_PREFS_APP_WINDOW_FULLSCREEN);
	const bool bHideInFullscreen = prefsPtr->GetBoolean(QUIVER_PREFS_BROWSER,QUIVER_PREFS_BROWSER_FOLDERTREE_HIDE_FS,true);

	if (bFullscreen && bHideInFullscreen)
	{
		if (m_bSidebarHiddenByFullscreen)
			return;
		/* The preference is about the whole side bar, not the tree alone: the
		 * preview sits in the same column and has to go with it.  Both panes
		 * keep their own preference, so take the widgets down here and leave
		 * the preferences alone - going fullscreen is not a change of mind
		 * about either pane, and writing them would lose the layout the user
		 * had for the next start. */
		m_bSidebarHiddenByFullscreen = true;
		gtk_widget_set_visible(m_pNotebook, FALSE);
		gtk_widget_set_visible(m_pImageView, FALSE);
		QuiverUtils::ToggleActionSetActive(ACTION_BROWSER_VIEW_SIDEBAR, FALSE);
		QuiverUtils::ToggleActionSetActive(ACTION_BROWSER_VIEW_PREVIEW, FALSE);
	}
	else if (m_bSidebarHiddenByFullscreen)
	{
		/* Leaving fullscreen (or switching the preference off) puts each pane
		 * back the way its own preference says, so a pane that was switched
		 * off beforehand stays off instead of being forced back on. */
		m_bSidebarHiddenByFullscreen = false;
		const bool bShowTree = prefsPtr->GetBoolean(QUIVER_PREFS_BROWSER,QUIVER_PREFS_BROWSER_FOLDERTREE_SHOW,true);
		const bool bShowPreview = prefsPtr->GetBoolean(QUIVER_PREFS_BROWSER,QUIVER_PREFS_BROWSER_PREVIEW_SHOW,true);
		gtk_widget_set_visible(m_pNotebook, bShowTree);
		gtk_widget_set_visible(m_pImageView, bShowPreview);
		QuiverUtils::ToggleActionSetActive(ACTION_BROWSER_VIEW_SIDEBAR, bShowTree);
		QuiverUtils::ToggleActionSetActive(ACTION_BROWSER_VIEW_PREVIEW, bShowPreview);
	}
	UpdateSidebarPanes();
}

bool Browser::BrowserImpl::IsTrashMode() const
{
	list<string> dirs = m_ImageListPtr->GetFolderList();
	return (1 == dirs.size() && QuiverFileOps::IsTrashURI(dirs.front().c_str()));
}

Browser::BrowserImpl::~BrowserImpl()
{
	/* the global action group outlives this object: actions still pointing
	 * at it would call back into freed memory */
	QuiverUtils::RemoveActionsFor(this);
	if (m_spAlive)
	{
		*m_spAlive = false;
	}
	if (0 != m_iTimeoutLoadingPulse)
	{
		g_source_remove(m_iTimeoutLoadingPulse);
		m_iTimeoutLoadingPulse = 0;
	}
	m_ThumbnailLoader.Stop();

	if (m_pIconView && QUIVER_IS_ICON_VIEW(m_pIconView))
	{
		g_signal_handlers_disconnect_by_func(m_pIconView, (gpointer)browser_icon_view_map_cb, this);
		g_signal_handlers_disconnect_by_func(m_pIconView, (gpointer)browser_icon_view_unmap_cb, this);
		quiver_icon_view_set_n_items_func(QUIVER_ICON_VIEW(m_pIconView), NULL, NULL, NULL);
#if HAVE_GDK_PIXBUF
		quiver_icon_view_set_thumbnail_pixbuf_func(QUIVER_ICON_VIEW(m_pIconView), NULL, NULL, NULL);
		quiver_icon_view_set_icon_pixbuf_func(QUIVER_ICON_VIEW(m_pIconView), NULL, NULL, NULL);
		quiver_icon_view_set_overlay_pixbuf_func(QUIVER_ICON_VIEW(m_pIconView), NULL, NULL, NULL);
#endif
		quiver_icon_view_set_thumbnail_texture_func(QUIVER_ICON_VIEW(m_pIconView), NULL, NULL, NULL);
		quiver_icon_view_set_icon_texture_func(QUIVER_ICON_VIEW(m_pIconView), NULL, NULL, NULL);
		quiver_icon_view_set_overlay_texture_func(QUIVER_ICON_VIEW(m_pIconView), NULL, NULL, NULL);
		quiver_icon_view_set_text_func(QUIVER_ICON_VIEW(m_pIconView), NULL, NULL, NULL);
		quiver_icon_view_set_get_filmstrip_texture_func(QUIVER_ICON_VIEW(m_pIconView), NULL, NULL, NULL);
	}

	m_ImageLoader.RemovePixbufLoaderObserver(m_StatusbarPtr.get());
	m_ImageLoader.RemovePixbufLoaderObserver(m_ImageViewPixbufLoaderObserverPtr.get());
	m_ImageLoader.StopThread();
	
	PreferencesPtr prefsPtr = Preferences::GetInstance();
	gdouble value = gtk_range_get_value (GTK_RANGE(hscale));

	gint val;

	val = (int)value;

	prefsPtr->SetInteger(QUIVER_PREFS_BROWSER,QUIVER_PREFS_BROWSER_THUMB_SIZE,val);

	prefsPtr->RemoveEventHandler( m_PreferencesEventHandlerPtr );
	m_ImageListPtr->RemoveEventHandler(m_ImageListEventHandlerPtr);

	/* The icon view (and its folder-tree sibling, notebook and preview pane)
	 * live inside m_pBrowserWidget, which is owned by the window tree.  The
	 * window destroy at the end of ~QuiverImpl runs AFTER BrowserImpl has
	 * been freed, and unmapping the window there fires the icon view's
	 * leave/unmap controller, which calls back into this C++ object
	 * (n_cells_callback -> freed BrowserImpl) and crashes.
	 *
	 * The whole widget subtree must therefore be unparented HERE, while `this`
	 * is still alive, so the widgets are torn down before BrowserImpl is. */

	/* disconnect signal handlers on the notebook while it still exists */
	if (m_pNotebook && G_IS_OBJECT(m_pNotebook))
	{
		g_signal_handlers_disconnect_matched(
			m_pNotebook,
			G_SIGNAL_MATCH_DATA,
			0,
			0,
			NULL,
			NULL,
			this);
	}

	/* cancel the icon-view refresh timer before the widgets go away */
	if (0 != m_iTimeoutUpdateListID)
	{
		g_source_remove(m_iTimeoutUpdateListID);
		m_iTimeoutUpdateListID = 0;
	}

	if (0 != m_iTimeoutHideLocationID)
	{
		g_source_remove(m_iTimeoutHideLocationID);
		m_iTimeoutHideLocationID = 0;
	}

	if (m_pFolderPeekThreadPool)
	{
		g_thread_pool_free(m_pFolderPeekThreadPool, TRUE, TRUE);
		m_pFolderPeekThreadPool = NULL;
	}

	/* 1. the context-menu popover is parented to the icon view on demand;
	 *    unparent it before the icon view is destroyed */
	if (m_pContextMenuPopover)
	{
		if (GTK_IS_WIDGET(m_pContextMenuPopover) && gtk_widget_get_parent(m_pContextMenuPopover))
		{
			gtk_widget_unparent(m_pContextMenuPopover);
		}
		m_pContextMenuPopover = NULL;
	}

	/* 2. tear down the FolderTree component while its widget subtree is still
	 *    alive, so ~FolderTreeImpl can unparent its own menu popover */
	m_FolderTreePtr.reset();

	/* 3. the thumb-sizer floats between the app toolbar and the browser; it is
	 *    NOT part of m_pBrowserWidget, release it while both still exist */
	if (m_pThumbSizerPopover)
	{
		if (GTK_IS_WIDGET(m_pThumbSizerPopover) && gtk_widget_get_parent(m_pThumbSizerPopover))
		{
			gtk_widget_unparent(m_pThumbSizerPopover);
		}
		m_pThumbSizerPopover = NULL;
		m_pThumbSizerLabel = NULL;
	}
	if (m_pToolItemThumbSizer)
	{
		if (GTK_IS_WIDGET(m_pToolItemThumbSizer) && gtk_widget_get_parent(m_pToolItemThumbSizer))
		{
			gtk_widget_unparent(m_pToolItemThumbSizer);
		}
		g_object_unref(m_pToolItemThumbSizer);
		m_pToolItemThumbSizer = NULL;
	}

	/* Disconnect all GObject signal handlers that captured `this` */
	if (m_pImageView && G_IS_OBJECT(m_pImageView))
	{
		g_signal_handlers_disconnect_by_data(m_pImageView, this);
	}
	if (m_pIconView && G_IS_OBJECT(m_pIconView))
	{
		g_signal_handlers_disconnect_by_data(m_pIconView, this);
	}
	if (m_pLocationEntry && G_IS_OBJECT(m_pLocationEntry))
	{
		g_signal_handlers_disconnect_by_data(m_pLocationEntry, this);
	}

	/* 4. unparent the whole browser widget subtree: since it is owned through
	 *    the window tree, this destroys it (icon view, folder tree scrolled
	 *    window, notebook and preview pane) while `this` is still valid */
	if (m_pBrowserWidget && gtk_widget_get_parent(m_pBrowserWidget))
	{
		gtk_widget_unparent(m_pBrowserWidget);
	}
	m_pBrowserWidget = NULL;
	m_pSWFolderTree = NULL;
}

void Browser::BrowserImpl::RegisterActions()
{
	PreferencesPtr prefsPtr = Preferences::GetInstance();

	/* Browser simple actions */
	QuiverUtils::AddSimpleAction(ACTION_BROWSER_OPEN_LOCATION, "<Control>l", browser_action_handler_cb, this);
	QuiverUtils::AddSimpleAction(ACTION_BROWSER_HISTORY_BACK, "<Alt>Left", browser_action_handler_cb, this);
	QuiverUtils::AddSimpleAction(ACTION_BROWSER_HISTORY_FORWARD, "<Alt>Right", browser_action_handler_cb, this);

	QuiverUtils::AddSimpleAction(ACTION_BROWSER_CUT, "<Control>X", browser_action_handler_cb, this);
	QuiverUtils::AddSimpleAction(ACTION_BROWSER_COPY, "<Control>C", browser_action_handler_cb, this);
	QuiverUtils::AddSimpleAction(ACTION_BROWSER_PASTE, "<Control>v", browser_action_handler_cb, this);
	QuiverUtils::AddSimpleAction(ACTION_BROWSER_NEW_FOLDER, "<Control><Shift>N", browser_action_handler_cb, this);
	QuiverUtils::AddSimpleAction(ACTION_BROWSER_ADD_BOOKMARK, NULL, browser_action_handler_cb, this);
	QuiverUtils::AddSimpleAction(ACTION_BROWSER_SELECT_ALL, "<Control>A", browser_action_handler_cb, this);
	QuiverUtils::AddSimpleAction(ACTION_BROWSER_TRASH, "Delete", browser_action_handler_cb, this);
	QuiverUtils::AddSimpleAction(ACTION_BROWSER_TRASH_FORCE, "<Shift>Delete", browser_action_handler_cb, this);
	QuiverUtils::AddSimpleAction(ACTION_BROWSER_RESTORE, NULL, browser_action_handler_cb, this);
	QuiverUtils::AddSimpleAction(ACTION_BROWSER_RELOAD, "<Control>R", browser_action_handler_cb, this);
	/* Browser toggle actions */
	QuiverUtils::AddToggleAction(ACTION_BROWSER_VIEW_SIDEBAR, "<Control><Shift>F", TRUE, browser_action_handler_cb, this);
	QuiverUtils::AddToggleAction(ACTION_BROWSER_VIEW_PREVIEW, "<Control><Shift>p", TRUE, browser_action_handler_cb, this);

	/* initial toggle state from preferences */
	bool bShowPreview = prefsPtr->GetBoolean(QUIVER_PREFS_BROWSER,QUIVER_PREFS_BROWSER_PREVIEW_SHOW,true);
	QuiverUtils::ToggleActionSetActive(ACTION_BROWSER_VIEW_PREVIEW, bShowPreview ? TRUE : FALSE);

	bool bShowFolderTree = prefsPtr->GetBoolean(QUIVER_PREFS_BROWSER,QUIVER_PREFS_BROWSER_FOLDERTREE_SHOW,true);
	QuiverUtils::ToggleActionSetActive(ACTION_BROWSER_VIEW_SIDEBAR, bShowFolderTree ? TRUE : FALSE);
}

void Browser::BrowserImpl::SetToolbar(GtkWidget *toolbar)
{
	m_pToolbar = toolbar;
	if (m_pToolItemThumbSizer)
	{
		if (toolbar && GTK_IS_HEADER_BAR(toolbar))
		{
			gtk_widget_set_hexpand(m_pToolItemThumbSizer, FALSE);
		}
		else
		{
			gtk_widget_set_hexpand(m_pToolItemThumbSizer, TRUE);
		}
	}
}

void Browser::BrowserImpl::UpdateUI()
{	
	GAction* action;
	action = QuiverUtils::GetAction(ACTION_BROWSER_HISTORY_FORWARD);
	if (NULL != action)
	{
		g_simple_action_set_enabled(G_SIMPLE_ACTION(action),m_BrowserHistory.CanGoForward() ? TRUE : FALSE);
	}
	action = QuiverUtils::GetAction(ACTION_BROWSER_HISTORY_BACK);
	if (NULL != action)
	{
		g_simple_action_set_enabled(G_SIMPLE_ACTION(action),m_BrowserHistory.CanGoBack() ? TRUE : FALSE);
	}

	UpdateFullscreenSidebar();
}

void Browser::BrowserImpl::Show()
{
	QuiverMetricTimer t_show("browser", "show total");
	quiver_metric_mark("browser", "show begin");

	if (NULL != m_pToolbar && NULL == gtk_widget_get_parent(GTK_WIDGET(m_pToolItemThumbSizer)))
	{
		if (GTK_IS_HEADER_BAR(m_pToolbar))
		{
			gtk_header_bar_pack_end(GTK_HEADER_BAR(m_pToolbar), m_pToolItemThumbSizer);
		}
		else if (GTK_IS_BOX(m_pToolbar))
		{
			gtk_box_append(GTK_BOX(m_pToolbar), m_pToolItemThumbSizer);
		}
	}

	quiver_metric_mark("browser", "cursor start");
 	if (0 != m_ImageListPtr->GetSize())
	{
		quiver_icon_view_set_cursor_cell( QUIVER_ICON_VIEW(m_pIconView),
			m_ImageListPtr->GetCurrentIndex() );
	}
	
	gint cursor_cell = quiver_icon_view_get_cursor_cell(QUIVER_ICON_VIEW(m_pIconView));
 
	if (0 == m_ImageListPtr->GetSize() || m_QuiverFileCurrent != m_ImageListPtr->GetCurrent())
	{
		quiver_image_view_set_texture(QUIVER_IMAGE_VIEW(m_pImageView),NULL);
	}
	else if (0 != m_ImageListPtr->GetSize())
	{
		if ( (gint)m_ImageListPtr->GetCurrentIndex() != cursor_cell  )
		{
		
			g_signal_handlers_block_by_func(m_pIconView,(gpointer)iconview_cursor_changed_cb,this);
	
			quiver_icon_view_set_cursor_cell(
				QUIVER_ICON_VIEW(m_pIconView),
				m_ImageListPtr->GetCurrentIndex() );
			
			g_signal_handlers_unblock_by_func(m_pIconView,(gpointer)iconview_cursor_changed_cb,this);
		}
	
	}

	quiver_metric_mark("browser", "cursor end");
	gtk_widget_set_visible(m_pBrowserWidget, TRUE);

	if (m_ImageListPtr)
	{
		if (m_ImageListPtr->IsLoading())
		{
			ShowLoadingProgress("Loading folder...", -1.0);
		}
		else
		{
			HideLoadingProgress();
		}
	}

	quiver_metric_mark("browser", "folder tree start");
	if (m_FolderTreePtr && m_ImageListPtr)
	{
		std::list<std::string> treeDirs;
		bool bRecursive = false;
		std::set<std::string> recFolders;
		ImageListAttributesPtr attrs = m_ImageListPtr->GetAttributes();
		if (attrs && !attrs->IsEmpty())
		{
			treeDirs = attrs->GetFolders();
			bRecursive = attrs->GetRecursive();
			recFolders = attrs->GetRecursiveFolders();
		}
		else
		{
			treeDirs = m_ImageListPtr->GetFolderList();
		}
		m_FolderTreePtr->SetSelectedFolders(treeDirs, bRecursive, recFolders);
	}
	quiver_metric_mark("browser", "folder tree end");

	quiver_metric_mark("browser", "set index start");
	if (m_ImageListPtr->GetSize() && m_QuiverFileCurrent != m_ImageListPtr->GetCurrent() )
	{
		SetImageIndex(m_ImageListPtr->GetCurrentIndex(), true);
	}
	quiver_metric_mark("browser", "set index end");
}

void Browser::BrowserImpl::Hide()
{
	HideLoadingProgress();

	gtk_widget_set_visible(m_pBrowserWidget, FALSE);
	if (NULL != m_pToolbar && NULL != gtk_widget_get_parent(GTK_WIDGET(m_pToolItemThumbSizer)))
	{
		if (GTK_IS_HEADER_BAR(m_pToolbar))
		{
			gtk_header_bar_remove(GTK_HEADER_BAR(m_pToolbar), m_pToolItemThumbSizer);
		}
		else if (GTK_IS_BOX(m_pToolbar))
		{
			gtk_box_remove(GTK_BOX(m_pToolbar), m_pToolItemThumbSizer);
		}
	}
}

void Browser::BrowserImpl::SetImageList(ImageListPtr imglist)
{
	m_ImageListPtr->RemoveEventHandler(m_ImageListEventHandlerPtr);
	
	m_ImageListPtr = imglist;
	
	m_ImageListPtr->AddEventHandler(m_ImageListEventHandlerPtr);

	std::list<std::string> dirs;
	bool bRecursive = false;
	std::set<std::string> recFolders;
	ImageListAttributesPtr attrs = m_ImageListPtr->GetAttributes();
	if (attrs && !attrs->IsEmpty())
	{
		dirs = attrs->GetFolders();
		bRecursive = attrs->GetRecursive();
		recFolders = attrs->GetRecursiveFolders();
	}
	else
	{
		dirs = m_ImageListPtr->GetFolderList();
	}
	m_FolderTreePtr->SetSelectedFolders(dirs, bRecursive, recFolders);
	
	list<string> files = m_ImageListPtr->GetFileList();
	dirs.insert(dirs.end(), files.begin(), files.end());
	
	std::string selected;
	if (0 != m_ImageListPtr->GetSize())
	{
		selected = m_ImageListPtr->GetCurrent().GetURI();
	}
	m_BrowserHistory.Add(dirs, selected, bRecursive, recFolders);
	
	UpdateUI();
}


void Browser::BrowserImpl::SetImageIndex(int index, bool bDirectionForward, bool bFromIconView /* = false */)
{
	gint width=0, height=0;

	QuiverImageViewMode mode = quiver_image_view_get_view_mode_unmagnified(QUIVER_IMAGE_VIEW(m_pImageView));
	
	if (mode != QUIVER_IMAGE_VIEW_MODE_ACTUAL_SIZE && gtk_widget_get_realized(m_pImageView))
	{

		width = gtk_widget_get_width(m_pImageView);
		height = gtk_widget_get_height(m_pImageView);
	}

	m_ImageListPtr->BlockHandler(m_ImageListEventHandlerPtr);
	if (0 != m_ImageListPtr->GetSize() && m_ImageListPtr->SetCurrentIndex(index))
	{
		QuiverFile f;
		f = m_ImageListPtr->GetCurrent();
		m_datePrefetch.Request(f);

		m_BrowserHistory.SetCurrentSelected(f.GetURI());

		if (!bFromIconView)
		{
			g_signal_handlers_block_by_func(m_pIconView,(gpointer)iconview_cursor_changed_cb, this);
			
			quiver_icon_view_set_cursor_cell( QUIVER_ICON_VIEW(m_pIconView),
			      m_ImageListPtr->GetCurrentIndex() );	
	
			g_signal_handlers_unblock_by_func(m_pIconView,(gpointer)iconview_cursor_changed_cb, this);
		}
		
		if (gtk_widget_get_mapped(m_pImageView))
		{
			GdkTexture *cached_thumb = m_ImageLoader.InCache(f.GetURI())
				? NULL
				: m_ThumbnailCache.GetTexture(f.GetURI());
			bool bPreviewShown = false;
			if (NULL != cached_thumb)
			{
				int w = f.GetWidth();
				int h = f.GetHeight();
				if (w <= 0 || h <= 0)
				{
					w = gdk_texture_get_width(cached_thumb);
					h = gdk_texture_get_height(cached_thumb);
				}
				if (4 < f.GetOrientation())
				{
					swap(w, h);
				}
				quiver_image_view_set_texture_at_size_ex(QUIVER_IMAGE_VIEW(m_pImageView), cached_thumb, w, h, TRUE);
				g_object_unref(cached_thumb);
				bPreviewShown = true;
			}
			
			m_ImageLoader.LoadImageAtSize(f, width, height, bPreviewShown);
			
			if (bDirectionForward)
			{
				// cache the next image if there is one
				if (m_ImageListPtr->HasNext())
				{
					f = m_ImageListPtr->GetNext();
					m_datePrefetch.Request(f);
					m_ImageLoader.CacheImageAtSize(f,width,height);
				}
			}
			else
			{
				// cache the next image if there is one
				if (m_ImageListPtr->HasPrevious())
				{
					f = m_ImageListPtr->GetPrevious();
					m_datePrefetch.Request(f);
					m_ImageLoader.CacheImageAtSize(f, width, height);
				}
				
			}
		}	
	}
	else
	{
		quiver_image_view_set_texture(QUIVER_IMAGE_VIEW(m_pImageView), NULL);
	}
	
	m_ImageListPtr->UnblockHandler(m_ImageListEventHandlerPtr);
	
	if (m_ImageListPtr->GetSize())
	{
		m_QuiverFileCurrent = m_ImageListPtr->GetCurrent();
	}
	else
	{
		QuiverFile f;
		m_QuiverFileCurrent = f;
	}
	
	// update the toolbar / menu buttons - (un)set sensitive 
	//UpdateUI();
}


ImageListPtr Browser::BrowserImpl::GetImageList()
{
	return m_ImageListPtr;
}


//=============================================================================
// BrowswerImpl Callbacks
//=============================================================================

/* Ensure the HUD overlay bubble surface is completely invisible to mouse events,
 * allowing all pointer events to pass cleanly through to widgets beneath it. */
static void browser_thumb_sizer_make_surface_input_transparent(GdkSurface *surface)
{
	if (!surface)
		return;
	cairo_region_t *empty = cairo_region_create();
	gdk_surface_set_input_region(surface, empty);
	cairo_region_destroy(empty);
}

static void browser_popover_surface_layout_cb(GdkSurface *surface, int width, int height, gpointer user_data)
{
	(void)width;
	(void)height;
	(void)user_data;
	browser_thumb_sizer_make_surface_input_transparent(surface);
}

static void browser_thumb_sizer_popover_realize_cb(GtkWidget *widget, gpointer user_data)
{
	(void)user_data;
	GtkNative *native = GTK_NATIVE(widget);
	GdkSurface *surface = native ? gtk_native_get_surface(native) : NULL;
	if (surface)
	{
		browser_thumb_sizer_make_surface_input_transparent(surface);
		g_signal_connect_object(surface, "layout",
			G_CALLBACK(browser_popover_surface_layout_cb), widget, G_CONNECT_AFTER);
	}
}

/* Update HUD overlay bubble text and position pointing to dragger. */
static void browser_thumb_sizer_update_popover(Browser::BrowserImpl* b, double x)
{
	if (!b->m_pThumbSizerPopover || !b->hscale || !gtk_widget_get_root(b->hscale))
		return;

	gdouble val = gtk_range_get_value(GTK_RANGE(b->hscale));
	gchar *text = thumb_scale_size_text(val);
	if (b->m_pThumbSizerLabel)
		gtk_label_set_text(GTK_LABEL(b->m_pThumbSizerLabel), text ? text : "");
	g_free(text);

	int w = gtk_widget_get_width(b->hscale);
	int h = gtk_widget_get_height(b->hscale);
	if (x < 0)
	{
		GtkAdjustment *adj = gtk_range_get_adjustment(GTK_RANGE(b->hscale));
		double lower = gtk_adjustment_get_lower(adj);
		double upper = gtk_adjustment_get_upper(adj);
		double frac = (upper > lower) ? (val - lower) / (upper - lower) : 0.0;
		x = frac * w;
	}

	GdkRectangle rect;
	rect.x = std::clamp((int)x, 0, std::max(1, w));
	rect.y = 0;
	rect.width = 1;
	rect.height = std::max(1, h);
	gtk_popover_set_pointing_to(GTK_POPOVER(b->m_pThumbSizerPopover), &rect);
	gtk_popover_popup(GTK_POPOVER(b->m_pThumbSizerPopover));
	if (gtk_widget_get_realized(b->m_pThumbSizerPopover))
	{
		GtkNative *native = GTK_NATIVE(b->m_pThumbSizerPopover);
		GdkSurface *surface = native ? gtk_native_get_surface(native) : NULL;
		if (surface)
		{
			browser_thumb_sizer_make_surface_input_transparent(surface);
		}
	}
}

static gboolean browser_thumb_sizer_capture_event_cb(GtkEventController *controller,
	GdkEvent *event, gpointer user_data)
{
	(void)controller;
	Browser::BrowserImpl* b = (Browser::BrowserImpl*)user_data;
	GdkEventType t = gdk_event_get_event_type(event);
	if (t == GDK_BUTTON_PRESS)
	{
		if (gdk_button_event_get_button(event) == GDK_BUTTON_PRIMARY)
		{
			b->m_ThumbSizerDragging = TRUE;
			b->m_ThumbSizerDragCancelled = FALSE;
			browser_thumb_sizer_update_popover(b, -1);
		}
	}
	else if (t == GDK_BUTTON_RELEASE)
	{
		if (gdk_button_event_get_button(event) == GDK_BUTTON_PRIMARY && b->m_ThumbSizerDragging)
		{
			b->m_ThumbSizerDragging = FALSE;
			b->m_ThumbSizerDragCancelled = FALSE;
			if (b->m_pThumbSizerPopover)
			{
				gtk_popover_popdown(GTK_POPOVER(b->m_pThumbSizerPopover));
			}
		}
	}
	else if (t == GDK_MOTION_NOTIFY && b->m_ThumbSizerDragging && b->m_ThumbSizerDragCancelled)
	{
		/* If the internal gesture cancelled because the pointer drifted outside the
		 * scale trough, continue tracking horizontal mouse motion across the widget. */
		double ev_x, ev_y;
		if (gdk_event_get_position(event, &ev_x, &ev_y))
		{
			graphene_point_t p_in, p_scale;
			p_in.x = (float)ev_x;
			p_in.y = (float)ev_y;
			GtkWidget *root = GTK_WIDGET(gtk_widget_get_root(b->hscale));
			if (root && b->hscale && gtk_widget_compute_point(root, b->hscale, &p_in, &p_scale))
			{
				int w = gtk_widget_get_width(b->hscale);
				if (w > 0)
				{
					GtkAdjustment *adj = gtk_range_get_adjustment(GTK_RANGE(b->hscale));
					double lower = gtk_adjustment_get_lower(adj);
					double upper = gtk_adjustment_get_upper(adj);
					double frac = std::clamp((double)p_scale.x / (double)w, 0.0, 1.0);
					double new_val = lower + frac * (upper - lower);
					gtk_range_set_value(GTK_RANGE(b->hscale), new_val);
					browser_thumb_sizer_update_popover(b, p_scale.x);
				}
			}
		}
	}
	else if (t == GDK_KEY_PRESS)
	{
		if (gdk_key_event_get_keyval(event) == GDK_KEY_Escape && b->m_ThumbSizerDragging)
		{
			b->m_ThumbSizerDragging = FALSE;
			b->m_ThumbSizerDragCancelled = FALSE;
			if (b->m_pThumbSizerPopover)
			{
				gtk_popover_popdown(GTK_POPOVER(b->m_pThumbSizerPopover));
			}
		}
	}
	return GDK_EVENT_PROPAGATE;
}

static void browser_thumb_sizer_drag_begin_cb(GtkGestureDrag *gesture,
	double start_x, double start_y, gpointer user_data)
{
	(void)gesture;
	(void)start_y;
	Browser::BrowserImpl* b = (Browser::BrowserImpl*)user_data;
	b->m_ThumbSizerDragging = TRUE;
	b->m_ThumbSizerDragCancelled = FALSE;
	b->m_ThumbSizerStartX = start_x;
	browser_thumb_sizer_update_popover(b, start_x);
}

static void browser_thumb_sizer_drag_update_cb(GtkGestureDrag *gesture,
	double offset_x, double offset_y, gpointer user_data)
{
	(void)gesture;
	(void)offset_y;
	Browser::BrowserImpl* b = (Browser::BrowserImpl*)user_data;
	if (b->m_ThumbSizerDragging)
	{
		browser_thumb_sizer_update_popover(b, b->m_ThumbSizerStartX + offset_x);
	}
}

static void browser_thumb_sizer_drag_cancel_cb(GtkGesture *gesture,
	GdkEventSequence *sequence, gpointer user_data)
{
	(void)gesture;
	(void)sequence;
	Browser::BrowserImpl* b = (Browser::BrowserImpl*)user_data;
	b->m_ThumbSizerDragCancelled = TRUE;
	/* Mouse left the scale trough so GTK cancelled the internal drag gesture,
	 * but the user has NOT released the mouse button.  Do NOT pop down here!
	 * The capture controller will pop down when GDK_BUTTON_RELEASE occurs. */
}

static void browser_thumb_sizer_drag_end_cb(GtkGestureDrag *gesture,
	double offset_x, double offset_y, gpointer user_data)
{
	(void)gesture;
	(void)offset_x;
	(void)offset_y;
	Browser::BrowserImpl* b = (Browser::BrowserImpl*)user_data;
	if (!b->m_ThumbSizerDragCancelled)
	{
		b->m_ThumbSizerDragging = FALSE;
		if (b->m_pThumbSizerPopover)
		{
			gtk_popover_popdown(GTK_POPOVER(b->m_pThumbSizerPopover));
		}
	}
}

static void icon_size_value_changed (GtkRange *range,gpointer  user_data)
{
	Browser::BrowserImpl* b = (Browser::BrowserImpl*)user_data;
	gdouble value = gtk_range_get_value (range);
	quiver_icon_view_set_icon_size(QUIVER_ICON_VIEW(b->m_pIconView), (gint)value,(gint)value);
	b->m_ThumbnailLoader.SetIconDimensions((guint)value, (guint)value);
	if (b->m_ThumbSizerDragging)
	{
		browser_thumb_sizer_update_popover(b, -1);
	}
}

static void browser_icon_view_map_cb(GtkWidget *widget, gpointer user_data)
{
	(void)widget;
	Browser::BrowserImpl* b = (Browser::BrowserImpl*)user_data;
	quiver_metric_mark("browser", "icon view mapped");
	b->m_ThumbnailLoader.SetMapped(true);
	/* The first UpdateList(true) often runs at startup before the
	 * icon view is mapped, so every thumbnail was skipped.  Re-queue
	 * the visible range now that the widget is mapped (and allocated). */
	b->m_ThumbnailLoader.UpdateList(true);
}

static void browser_icon_view_unmap_cb(GtkWidget *widget, gpointer user_data)
{
	(void)widget;
	Browser::BrowserImpl* b = (Browser::BrowserImpl*)user_data;
	b->m_ThumbnailLoader.SetMapped(false);
}

static gulong n_cells_callback(QuiverIconView *iconview, gpointer user_data)
{ (void)iconview; 
	Browser::BrowserImpl* b = (Browser::BrowserImpl*)user_data;
	return b->m_ImageListPtr->GetSize();
}

#if HAVE_GDK_PIXBUF
static GdkPixbuf* icon_pixbuf_callback(QuiverIconView *iconview, gulong cell,gpointer user_data)
{
	Browser::BrowserImpl* b = (Browser::BrowserImpl*)user_data;
	QuiverFile f = (*b->m_ImageListPtr)[cell];
	GdkPixbuf* pixbuf = NULL;

	guint width, height;
	quiver_icon_view_get_icon_size(iconview,&width, &height);

	gchar* icon_name = f.GetIconName();
	if (icon_name)
	{
		gchar cache_icon_name [256] = "";
		g_snprintf(cache_icon_name,256,"%s%d-%d",icon_name,width,height);
		pixbuf = b->m_IconCache.GetPixbuf(cache_icon_name);
		if (NULL == pixbuf)
		{
			pixbuf = f.GetIcon(width,height);
			if (NULL != pixbuf)
			{
				b->m_IconCache.AddPixbuf(cache_icon_name,pixbuf);
			}
		}
		g_free(icon_name);
	}

	return pixbuf;
}
#endif

static GdkTexture* icon_texture_callback(QuiverIconView *iconview, gulong cell, gpointer user_data)
{
	Browser::BrowserImpl* b = (Browser::BrowserImpl*)user_data;
	QuiverFile f = (*b->m_ImageListPtr)[cell];
	GdkTexture* texture = NULL;

	guint width, height;
	quiver_icon_view_get_icon_size(iconview, &width, &height);

	gchar* icon_name = f.GetIconName();
	if (icon_name)
	{
		gchar cache_icon_name [256] = "";
		g_snprintf(cache_icon_name, 256, "%s%d-%d", icon_name, width, height);
		texture = b->m_IconCache.GetTexture(cache_icon_name);
		if (NULL == texture)
		{
			texture = f.GetIconTexture(width, height);
			if (NULL != texture)
			{
				b->m_IconCache.AddTexture(cache_icon_name, texture);
			}
		}
		g_free(icon_name);
	}

	return texture;
}

static gchar* text_pixbuf_callback(QuiverIconView *iconview, gulong cell,gpointer user_data)
{ (void)iconview;
	Browser::BrowserImpl* b = (Browser::BrowserImpl*)user_data;

	if (cell >= b->m_ImageListPtr->GetSize())
		return NULL;

	QuiverFile f = (*b->m_ImageListPtr)[cell];
	if (!f.IsFolder())
		return NULL;

	/* GetDisplayBasename() rather than g_filename_from_uri(): a trash:///
	 * folder has no local path at all, so that returned NULL and the label
	 * came out empty - folders in the trash showed no name at all.  It also
	 * percent-decodes, so a name holding a space is not shown as %20. */
	std::string display = QuiverUtils::GetDisplayBasename(f.GetURI());
	return g_strdup(display.c_str());
}

static gboolean thumbnail_loader_update_list (gpointer data)
{
	Browser::BrowserImpl* b = (Browser::BrowserImpl*)data;
	b->m_ThumbnailLoader.UpdateList();
	b->m_iTimeoutUpdateListID = 0;
	return FALSE;
}

void Browser::BrowserImpl::QueueIconViewUpdate(int timeout)
{
	if (!m_iTimeoutUpdateListID)
	{
		m_iTimeoutUpdateListID = g_timeout_add(timeout,thumbnail_loader_update_list,this);
	}
}


struct FolderPeekTaskData {
	Browser::BrowserImpl* browser;
	QuiverIconView* iconview;
	gulong cell;
	std::string uri;
	int target_size;
	std::weak_ptr<bool> aliveToken;
};

static void FolderPeekWorker(gpointer data, gpointer user_data)
{
	(void)user_data;
	std::unique_ptr<FolderPeekTaskData> task(static_cast<FolderPeekTaskData*>(data));

	auto alive = task->aliveToken.lock();
	if (!alive || !*alive)
		return;

	QuiverFile child(task->uri.c_str());
	GdkTexture* texture = child.GetThumbnailTexture(task->target_size);

	struct PeekResultData {
		Browser::BrowserImpl* browser;
		QuiverIconView* iconview;
		gulong cell;
		std::string uri;
		GdkTexture* texture;
		std::weak_ptr<bool> aliveToken;
	};

	PeekResultData* result = new PeekResultData{
		task->browser,
		task->iconview,
		task->cell,
		task->uri,
		texture,
		task->aliveToken
	};

	g_idle_add([](gpointer d) -> gboolean {
		std::unique_ptr<PeekResultData> res(static_cast<PeekResultData*>(d));
		auto alive = res->aliveToken.lock();
		if (alive && *alive)
		{
			{
				std::lock_guard<std::mutex> lock(res->browser->m_mutexFolderPeeks);
				res->browser->m_setFolderPeeksInFlight.erase(res->uri);
			}
			if (res->texture)
			{
				res->browser->m_ThumbnailCache.AddTexture(res->uri, res->texture);

				if (res->iconview && QUIVER_IS_ICON_VIEW(res->iconview))
				{
					quiver_icon_view_invalidate_cell(res->iconview, res->cell);
				}
			}
			else
			{
				res->browser->m_ThumbnailCache.AddFailure(res->uri);
			}
		}
		if (res->texture)
		{
			g_object_unref(res->texture);
		}
		return G_SOURCE_REMOVE;
	}, result);
}

void Browser::BrowserImpl::RequestFolderPeekAsync(QuiverIconView* iconview, gulong cell, const std::string& uri, int target_size)
{
	if (m_ThumbnailCache.HasFailed(uri))
		return;

	{
		std::lock_guard<std::mutex> lock(m_mutexFolderPeeks);
		if (m_setFolderPeeksInFlight.find(uri) != m_setFolderPeeksInFlight.end())
			return;
		m_setFolderPeeksInFlight.insert(uri);
	}

	if (!m_pFolderPeekThreadPool)
	{
		m_pFolderPeekThreadPool = g_thread_pool_new(FolderPeekWorker, this, 2, FALSE, NULL);
	}

	FolderPeekTaskData* task = new FolderPeekTaskData{this, iconview, cell, uri, target_size, m_spAlive};
	g_thread_pool_push(m_pFolderPeekThreadPool, task, NULL);
}

#if HAVE_GDK_PIXBUF
static GdkPixbuf* thumbnail_pixbuf_callback(QuiverIconView *iconview, gulong cell, gint* actual_width, gint* actual_height, gpointer user_data)
{
	Browser::BrowserImpl* b = (Browser::BrowserImpl*)user_data;

	GdkPixbuf *pixbuf = NULL;
	gboolean need_new_thumb = TRUE;
	
	guint width, height;
	quiver_icon_view_get_icon_size(iconview,&width,&height);

	QuiverFile f = (*b->m_ImageListPtr)[cell];

	if (f.IsFolder())
	{
		gulong prelight = quiver_icon_view_get_prelight_cell(iconview);
		if (prelight == cell)
		{
			gint x = 0, y = 0;
			quiver_icon_view_get_cell_mouse_position(iconview, cell, &x, &y);

			if (0 <= x && 0 <= y && x < gint(width) && y < gint(height))
			{
				double percent = double(x) / width;
				if (b->m_strPeekFolderURI != f.GetURI() || !b->m_pPeekImageList)
				{
					b->m_strPeekFolderURI = f.GetURI();
					b->m_pPeekImageList.reset(new ImageList());
					b->m_pPeekImageList->SetImageList(b->m_strPeekFolderURI.c_str());
				}

				unsigned int listSize = b->m_pPeekImageList ? b->m_pPeekImageList->GetSize() : 0;
				if (0 != listSize)
				{
					unsigned int index = (unsigned int)(listSize * percent);
					index = std::min(index, listSize - 1);
					QuiverFile child = (*b->m_pPeekImageList)[index];
					std::string child_uri = child.GetURI();

					pixbuf = b->m_ThumbnailCache.GetPixbuf(child_uri);
					if (pixbuf)
					{
						if (child.IsWidthHeightSet())
						{
							*actual_width = child.GetWidth();
							*actual_height = child.GetHeight();
							if (4 < child.GetOrientation())
							{
								swap(*actual_width,*actual_height);
							}
						}
						else
						{
							*actual_width = gdk_pixbuf_get_width(pixbuf);
							*actual_height = gdk_pixbuf_get_height(pixbuf);
						}
					}
					else
					{
						b->RequestFolderPeekAsync(iconview, cell, child_uri, std::max(width, height));
					}
				}
			}
		}
		need_new_thumb = FALSE;
	}
	else
	{
		pixbuf = b->m_ThumbnailCache.GetPixbuf(f.GetURI());

		if (pixbuf)
		{
			*actual_width = f.GetWidth();
			*actual_height = f.GetHeight();

			if (4 < f.GetOrientation())
			{
				swap(*actual_width,*actual_height);
			}

			guint thumb_width, thumb_height;
			thumb_width = gdk_pixbuf_get_width(pixbuf);
			thumb_height = gdk_pixbuf_get_height(pixbuf);

			guint bound_width, bound_height;
			bound_width = *actual_width;
			bound_height = *actual_height;
			quiver_rect_get_bound_size(width,height, &bound_width,&bound_height,FALSE);

			if (bound_width == thumb_width && bound_height == thumb_height)
			{
				need_new_thumb = FALSE;
			}
			else if (thumb_width >= bound_width && thumb_height >= bound_height)
			{
				need_new_thumb = FALSE;
			}
		}
	}
	
	if (need_new_thumb)
	{
		// add a timeout
		b->QueueIconViewUpdate();
	}
	
	return pixbuf;
}
#endif

static GdkTexture* thumbnail_texture_callback(QuiverIconView *iconview, gulong cell, gint* actual_width, gint* actual_height, gpointer user_data)
{
	Browser::BrowserImpl* b = (Browser::BrowserImpl*)user_data;

	GdkTexture *texture = NULL;
	gboolean need_new_thumb = TRUE;
	
	guint width, height;
	quiver_icon_view_get_icon_size(iconview,&width,&height);

	QuiverFile f = (*b->m_ImageListPtr)[cell];

	if (f.IsFolder())
	{
		gulong prelight = quiver_icon_view_get_prelight_cell(iconview);
		if (prelight == cell)
		{
			gint x = 0, y = 0;
			quiver_icon_view_get_cell_mouse_position(iconview, cell, &x, &y);

			if (0 <= x && 0 <= y && x < gint(width) && y < gint(height))
			{
				double percent = double(x) / width;
				if (b->m_strPeekFolderURI != f.GetURI() || !b->m_pPeekImageList)
				{
					b->m_strPeekFolderURI = f.GetURI();
					b->m_pPeekImageList.reset(new ImageList());
					b->m_pPeekImageList->SetImageList(b->m_strPeekFolderURI.c_str());
				}

				unsigned int listSize = b->m_pPeekImageList ? b->m_pPeekImageList->GetSize() : 0;
				if (0 != listSize)
				{
					unsigned int index = (unsigned int)(listSize * percent);
					index = std::min(index, listSize - 1);
					QuiverFile child = (*b->m_pPeekImageList)[index];
					std::string child_uri = child.GetURI();

					texture = b->m_ThumbnailCache.GetTexture(child_uri);
					if (texture)
					{
						if (child.IsWidthHeightSet())
						{
							*actual_width = child.GetWidth();
							*actual_height = child.GetHeight();
							if (4 < child.GetOrientation())
							{
								swap(*actual_width,*actual_height);
							}
						}
						else
						{
							*actual_width = gdk_texture_get_width(texture);
							*actual_height = gdk_texture_get_height(texture);
						}
					}
					else
					{
						b->RequestFolderPeekAsync(iconview, cell, child_uri, std::max(width, height));
					}
				}
			}
		}
		need_new_thumb = FALSE;
	}
	else
	{
		texture = b->m_ThumbnailCache.GetTexture(f.GetURI());

		if (texture)
		{
			*actual_width = f.GetWidth();
			*actual_height = f.GetHeight();

			if (4 < f.GetOrientation())
			{
				swap(*actual_width,*actual_height);
			}

			guint thumb_width, thumb_height;
			thumb_width = gdk_texture_get_width(texture);
			thumb_height = gdk_texture_get_height(texture);

			guint bound_width, bound_height;
			bound_width = *actual_width;
			bound_height = *actual_height;

			quiver_rect_get_bound_size(width,height, &bound_width,&bound_height,FALSE);

			if (bound_width == thumb_width && bound_height == thumb_height)
			{
				need_new_thumb = FALSE;
			}
			else if (thumb_width >= bound_width && thumb_height >= bound_height)
			{
				need_new_thumb = FALSE;
			}
		}
	}
	
	if (need_new_thumb)
	{
		// add a timeout
		b->QueueIconViewUpdate();
	}
	
	return texture;
}

#if HAVE_GDK_PIXBUF
static GdkPixbuf* overlay_pixbuf_callback(QuiverIconView* iconview, gulong cell, QuiverIconOverlayType type, gpointer user_data)
{ (void)iconview; 
	GdkPixbuf* pixbuf = NULL;
	Browser::BrowserImpl* b = (Browser::BrowserImpl*)user_data;
	QuiverFile f = (*b->m_ImageListPtr)[cell];
	if (type == QUIVER_ICON_OVERLAY_ICON && f.IsFolder())
	{
		gchar* icon_name = f.GetIconName();
		if (icon_name)
		{
			pixbuf = b->m_IconOverlayCache.GetPixbuf(icon_name);
			if (NULL == pixbuf)
			{
				pixbuf = f.GetIcon(32,32);
				if (NULL != pixbuf)
				{
					b->m_IconOverlayCache.AddPixbuf(icon_name,pixbuf);
				}
			}
			g_free(icon_name);
		}
	}
	else if (type == QUIVER_ICON_OVERLAY_LINK && f.IsVideo())
	{
		// show the default icon for the video mime-type, like folders do
		gchar* icon_name = f.GetIconName();
		if (icon_name)
		{
			pixbuf = b->m_IconOverlayCache.GetPixbuf(icon_name);
			if (NULL == pixbuf)
			{
				pixbuf = f.GetIcon(32,32);
				if (NULL != pixbuf)
				{
					b->m_IconOverlayCache.AddPixbuf(icon_name,pixbuf);
				}
			}
			g_free(icon_name);
		}
	}

	return pixbuf;
}
#endif

static GdkTexture* overlay_texture_callback(QuiverIconView* iconview, gulong cell, QuiverIconOverlayType type, gpointer user_data)
{ (void)iconview; 
	GdkTexture* texture = NULL;
	Browser::BrowserImpl* b = (Browser::BrowserImpl*)user_data;
	QuiverFile f = (*b->m_ImageListPtr)[cell];
	if (type == QUIVER_ICON_OVERLAY_ICON && f.IsFolder())
	{
		gchar* icon_name = f.GetIconName();
		if (icon_name)
		{
			texture = b->m_IconOverlayCache.GetTexture(icon_name);
			if (NULL == texture)
			{
				texture = f.GetIconTexture(32, 32);
				if (NULL != texture)
				{
					b->m_IconOverlayCache.AddTexture(icon_name, texture);
				}
			}
			g_free(icon_name);
		}
	}
	else if (type == QUIVER_ICON_OVERLAY_LINK && f.IsVideo())
	{
		gchar* icon_name = f.GetIconName();
		if (icon_name)
		{
			texture = b->m_IconOverlayCache.GetTexture(icon_name);
			if (NULL == texture)
			{
				texture = f.GetIconTexture(32, 32);
				if (NULL != texture)
				{
					b->m_IconOverlayCache.AddTexture(icon_name, texture);
				}
			}
			g_free(icon_name);
		}
	}

	return texture;
}

static GdkTexture* filmstrip_texture_callback(QuiverIconView* iconview, gulong cell,
	gint thumb_natural_w, gint thumb_natural_h,
	gint thumb_drawn_w, gint thumb_drawn_h,
	QuiverIconViewFilmstripSide side, gpointer user_data)
{ (void)iconview; (void)thumb_natural_w; (void)thumb_natural_h; (void)side;
	Browser::BrowserImpl* b = (Browser::BrowserImpl*)user_data;
	QuiverFile f = (*b->m_ImageListPtr)[cell];
	if (!f.IsVideo())
		return NULL;

	gint thumb_drawn_max = MAX(thumb_drawn_w, thumb_drawn_h);
	std::string path = QuiverUtils::GetFilmstripPath(thumb_drawn_max);
	GdkTexture* texture = b->m_FilmstripCache.GetTexture(path);
	if (NULL == texture)
	{
		texture = gdk_texture_new_from_filename(path.c_str(), NULL);
		if (NULL != texture)
		{
			b->m_FilmstripCache.AddTexture(path, texture);
		}
	}

	return texture;
}

static void iconview_cell_activated_cb(QuiverIconView *iconview, guint cell, gpointer user_data)
{ (void)cell;  (void)iconview; 
	Browser::BrowserImpl* b = (Browser::BrowserImpl*)user_data;
	b->m_BrowserParent->EmitItemActivatedEvent();
}

static void iconview_cursor_changed_cb(QuiverIconView *iconview, guint cell, gpointer user_data)
{ (void)iconview; 
	Browser::BrowserImpl* b = (Browser::BrowserImpl*)user_data;
	
	b->SetImageIndex(cell,true,true);
}

static void iconview_selection_changed_cb(QuiverIconView *iconview, gpointer user_data)
{
	Browser::BrowserImpl* b = (Browser::BrowserImpl*)user_data;

	GList *selection = quiver_icon_view_get_selection(iconview);
	const gboolean bHasSelection = (NULL != selection);

	GAction *actionTrash = QuiverUtils::GetAction(ACTION_BROWSER_TRASH);
	if (NULL != actionTrash && G_IS_SIMPLE_ACTION(actionTrash))
	{
		g_simple_action_set_enabled(G_SIMPLE_ACTION(actionTrash), bHasSelection);
	}

	GAction *actionRename = QuiverUtils::GetAction(ACTION_QUIVER_QUICK_RENAME);
	if (NULL != actionRename && G_IS_SIMPLE_ACTION(actionRename))
	{
		g_simple_action_set_enabled(G_SIMPLE_ACTION(actionRename), bHasSelection && !b->IsTrashMode());
	}

	GAction *actionAdjustDate = QuiverUtils::GetAction(ACTION_QUIVER_ADJUST_DATE);
	if (NULL != actionAdjustDate && G_IS_SIMPLE_ACTION(actionAdjustDate))
	{
		g_simple_action_set_enabled(G_SIMPLE_ACTION(actionAdjustDate), bHasSelection && !b->IsTrashMode());
	}

	const gboolean bHasSingleSelection = (NULL != selection && NULL == selection->next);

	GAction *actionCopyMeta = QuiverUtils::GetAction(ACTION_QUIVER_COPY_METADATA);
	if (NULL != actionCopyMeta && G_IS_SIMPLE_ACTION(actionCopyMeta))
	{
		g_simple_action_set_enabled(G_SIMPLE_ACTION(actionCopyMeta), bHasSingleSelection && !b->IsTrashMode());
	}

	GAction *actionPasteMeta = QuiverUtils::GetAction(ACTION_QUIVER_PASTE_METADATA);
	if (NULL != actionPasteMeta && G_IS_SIMPLE_ACTION(actionPasteMeta))
	{
		g_simple_action_set_enabled(G_SIMPLE_ACTION(actionPasteMeta), bHasSingleSelection && !b->IsTrashMode() && QuiverMetadata::MetadataClipboard::GetInstance().HasData());
	}

	GAction *actionCopy = QuiverUtils::GetAction(ACTION_BROWSER_COPY);
	if (NULL != actionCopy && G_IS_SIMPLE_ACTION(actionCopy))
	{
		g_simple_action_set_enabled(G_SIMPLE_ACTION(actionCopy), bHasSelection);
	}

	GAction *actionCut = QuiverUtils::GetAction(ACTION_BROWSER_CUT);
	if (NULL != actionCut && G_IS_SIMPLE_ACTION(actionCut))
	{
		g_simple_action_set_enabled(G_SIMPLE_ACTION(actionCut), bHasSelection && !b->IsTrashMode());
	}

	GAction *actionPaste = QuiverUtils::GetAction(ACTION_BROWSER_PASTE);
	if (NULL != actionPaste && G_IS_SIMPLE_ACTION(actionPaste))
	{
		bool canPasteFiles = false;
		if (b->m_ImageListPtr)
		{
			std::list<std::string> dirs = b->m_ImageListPtr->GetFolderList();
			const gboolean bHasClipboard = (QuiverFileOps::ClipboardHasItems() || QuiverClipboard::HasFiles()) ? TRUE : FALSE;
			canPasteFiles = !b->IsTrashMode() && (1 == dirs.size()) && bHasClipboard;
		}
		bool canPasteMeta = bHasSingleSelection && !b->IsTrashMode() && QuiverMetadata::MetadataClipboard::GetInstance().HasData();
		g_simple_action_set_enabled(G_SIMPLE_ACTION(actionPaste), canPasteFiles || canPasteMeta);
	}

	if (NULL != selection)
	{
		g_list_free(selection);
	}

	b->m_BrowserParent->EmitSelectionChangedEvent();
}

static void iconview_motion_notify(GtkEventControllerMotion *controller, gdouble x, gdouble y, gpointer user_data)
{
	Browser::BrowserImpl* b = (Browser::BrowserImpl*)user_data;
	QuiverIconView *iconview = QUIVER_ICON_VIEW(gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(controller)));

	gint ix = (gint)x;
	gint iy = (gint)y;

	gulong cell =  quiver_icon_view_get_cell_for_xy(iconview, ix, iy);

	if (G_MAXULONG == cell)
	{
		if (!b->m_mapFolderToFile.empty())
		{
			b->m_mapFolderToFile.clear();
			gtk_widget_queue_draw(GTK_WIDGET(iconview));
		}
		return;
	}

	guint width, height;
	quiver_icon_view_get_icon_size(iconview,&width,&height);

	QuiverFile f = (*b->m_ImageListPtr)[cell];

	bool bClearMap = true;
	if (f.IsFolder())
	{
		/* If switching to a different folder, clear old preview mappings */
		if (!b->m_mapFolderToFile.empty() && b->m_mapFolderToFile.find(f.GetURI()) == b->m_mapFolderToFile.end())
		{
			b->m_mapFolderToFile.clear();
		}

		gint cx = 0, cy = 0;
		quiver_icon_view_get_cell_mouse_position(iconview, cell, &cx, &cy);

		if (0 <= cx && 0 <= cy && cx < (gint)width && cy < (gint)height)
		{
			double percent = double(cx) / width;
			if (b->m_strPeekFolderURI != f.GetURI() || !b->m_pPeekImageList)
			{
				b->m_strPeekFolderURI = f.GetURI();
				b->m_pPeekImageList.reset(new ImageList());
				b->m_pPeekImageList->SetImageList(b->m_strPeekFolderURI.c_str());
			}
			unsigned int listSize = b->m_pPeekImageList ? b->m_pPeekImageList->GetSize() : 0;
			if (0 != listSize)
			{
				unsigned int index = (unsigned int)(listSize * percent);
				index = std::min(index, listSize - 1);

				QuiverFile child = (*b->m_pPeekImageList)[index];

				std::string uri_old = b->m_mapFolderToFile[f.GetURI()];
				std::string uri_new = child.GetURI();

				if (uri_new != uri_old)
				{
					quiver_icon_view_invalidate_cell(iconview,cell);
					b->m_mapFolderToFile[f.GetURI()] = uri_new;
				}
				bClearMap = false;
			}
		}
	}

	if (bClearMap)
	{
		if (!b->m_mapFolderToFile.empty())
		{
			b->m_mapFolderToFile.clear();
			quiver_icon_view_invalidate_cell(iconview, cell);
		}
	}
}

static void iconview_leave_notify(GtkEventControllerMotion *controller, gpointer user_data)
{
	(void)controller;
	Browser::BrowserImpl* b = (Browser::BrowserImpl*)user_data;
	if (!b->m_mapFolderToFile.empty())
	{
		b->m_mapFolderToFile.clear();
		if (b->m_pIconView)
		{
			gtk_widget_queue_draw(b->m_pIconView);
		}
	}
}


static gboolean
entry_key_press (GtkEventControllerKey *controller, guint keyval, guint keycode, GdkModifierType state, gpointer user_data)
{ (void)controller; (void)state; (void)user_data; (void)keycode;
	GtkWidget *widget = GTK_WIDGET(gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(controller)));
	switch(keyval)
	{
		case GDK_KEY_Escape:
			gtk_widget_set_visible(widget, FALSE);
			QuiverUtils::SuppressAllAccelerators(false);
			return GDK_EVENT_STOP;
	}
	return GDK_EVENT_PROPAGATE;
}

static void 
browser_button_press_cb(GtkGestureClick *gesture, int n_press, double x, double y, gpointer user_data)
{ (void)n_press;
	GtkWidget *widget = GTK_WIDGET(gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(gesture)));
	guint button = gtk_gesture_single_get_current_button(GTK_GESTURE_SINGLE(gesture));
	if (2 == button)
	{
		GAction *fs = QuiverUtils::GetAction("FullScreen");
		if (fs != NULL)
		{
			g_action_activate(fs, NULL);
		}
		return;
	}
	if (3 != button)
	{
		return;
	}

	Browser::BrowserImpl *b = static_cast<Browser::BrowserImpl*>(user_data);

	/* A right-click in the icon view's empty area opens the reduced
	 * empty-area menu (paste / undo delete) on release instead of acting on an
	 * item; one over an icon selects exactly that icon (deselecting the rest)
	 * so the menu actions act on the item that was clicked. */
	if (widget == GTK_WIDGET(b->m_pIconView))
	{
		gulong cell = quiver_icon_view_get_cell_for_xy(
			QUIVER_ICON_VIEW(widget), (gint)x, (gint)y);
		if (G_MAXULONG == cell)
		{
			b->m_bContextMenuPending = true;
			b->m_bContextMenuOnEmptyArea = true;
			return;
		}

		b->m_bContextMenuPending = true;
		b->m_bContextMenuOnEmptyArea = false;

		GList *sel = quiver_icon_view_get_selection(QUIVER_ICON_VIEW(widget));
		gboolean already = FALSE;
		for (const GList *it = sel; it != NULL; it = it->next)
		{
			if ((gulong)(uintptr_t)it->data == cell)
			{
				already = TRUE;
				break;
			}
		}
		if (!already)
		{
			GList *single = g_list_append(NULL, (gpointer)(uintptr_t)cell);
			quiver_icon_view_set_selection(QUIVER_ICON_VIEW(widget), single);
			g_list_free(single);
		}

		/* Pin the icon view's cursor to the right-clicked cell so the view's
		 * scroll-to-cursor bookkeeping (size-allocate / adjustment-changed /
		 * set_cursor_cell) targets the cell already under the pointer instead
		 * of snapping back toward a previously selected cell. */
		quiver_icon_view_set_cursor_cell_silent(QUIVER_ICON_VIEW(widget), cell);
		g_list_free(sel);
	}
}

static void browser_button_release_cb(GtkGestureClick *gesture, int n_press, double x, double y, gpointer user_data)
{ (void)n_press;
	Browser::BrowserImpl *pBrowserImpl = static_cast<Browser::BrowserImpl*>(user_data);
	GtkWidget *widget = GTK_WIDGET(gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(gesture)));
	guint button = gtk_gesture_single_get_current_button(GTK_GESTURE_SINGLE(gesture));
	if (3 != button)
		return;
	if (!pBrowserImpl->m_bContextMenuPending)
		return;
	pBrowserImpl->m_bContextMenuPending = false;

	browser_show_context_menu(widget, x, y, user_data);
}

static void browser_iconview_scroll_context_menu_cb(QuiverIconView *iconview, gulong cell, gpointer user_data)
{
	Browser::BrowserImpl *pBrowserImpl = static_cast<Browser::BrowserImpl*>(user_data);
	if (!pBrowserImpl || !pBrowserImpl->m_pIconView || GTK_WIDGET(iconview) != pBrowserImpl->m_pIconView)
		return;

	GdkRectangle rect;
	if (quiver_icon_view_get_cell_rect(iconview, cell, &rect))
	{
		int w = gtk_widget_get_width(pBrowserImpl->m_pIconView);
		int h = gtk_widget_get_height(pBrowserImpl->m_pIconView);
		gdouble x = rect.x + rect.width / 2.0;
		gdouble y = rect.y + rect.height / 2.0;
		if (w > 0 && h > 0)
		{
			x = std::clamp(x, 0.0, (double)w);
			y = std::clamp(y, 0.0, (double)h);
		}
		pBrowserImpl->m_bContextMenuOnEmptyArea = false;
		browser_show_context_menu(pBrowserImpl->m_pIconView, x, y, pBrowserImpl);
	}
	else
	{
		pBrowserImpl->m_bContextMenuOnEmptyArea = false;
		browser_show_context_menu(pBrowserImpl->m_pIconView, -1, -1, pBrowserImpl);
	}
}

static gboolean iconview_key_press_cb(GtkEventControllerKey *controller, guint keyval, guint keycode, GdkModifierType state, gpointer user_data)
{
	(void)controller;
	(void)keycode;
	Browser::BrowserImpl *pBrowserImpl = static_cast<Browser::BrowserImpl*>(user_data);
	if (!pBrowserImpl || !pBrowserImpl->m_pIconView)
		return FALSE;

	GdkModifierType mods = (GdkModifierType)(state & (GDK_CONTROL_MASK | GDK_SHIFT_MASK | GDK_ALT_MASK));
	if (mods == GDK_CONTROL_MASK && (keyval == GDK_KEY_v || keyval == GDK_KEY_V))
	{
		GAction *a = QuiverUtils::GetAction(ACTION_BROWSER_PASTE);
		if (a && g_action_get_enabled(a))
		{
			g_action_activate(a, NULL);
			return TRUE;
		}
	}

	if (GDK_KEY_Menu == keyval || ((state & GDK_SHIFT_MASK) && (GDK_KEY_F10 == keyval)))
	{
		gulong cell = quiver_icon_view_get_cursor_cell(QUIVER_ICON_VIEW(pBrowserImpl->m_pIconView));
		gulong n_items = pBrowserImpl->m_ImageListPtr ? pBrowserImpl->m_ImageListPtr->GetSize() : 0;
		if (cell != G_MAXULONG && cell < n_items)
		{
			GList *sel = quiver_icon_view_get_selection(QUIVER_ICON_VIEW(pBrowserImpl->m_pIconView));
			if (NULL == sel)
			{
				GList *single = g_list_append(NULL, (gpointer)(uintptr_t)cell);
				quiver_icon_view_set_selection(QUIVER_ICON_VIEW(pBrowserImpl->m_pIconView), single);
				g_list_free(single);
			}
			else
			{
				g_list_free(sel);
			}
			pBrowserImpl->m_bContextMenuOnEmptyArea = false;

			if (quiver_icon_view_is_cell_visible(QUIVER_ICON_VIEW(pBrowserImpl->m_pIconView), cell))
			{
				GdkRectangle rect;
				if (quiver_icon_view_get_cell_rect(QUIVER_ICON_VIEW(pBrowserImpl->m_pIconView), cell, &rect))
				{
					int w = gtk_widget_get_width(pBrowserImpl->m_pIconView);
					int h = gtk_widget_get_height(pBrowserImpl->m_pIconView);
					gdouble x = rect.x + rect.width / 2.0;
					gdouble y = rect.y + rect.height / 2.0;
					if (w > 0 && h > 0)
					{
						x = std::clamp(x, 0.0, (double)w);
						y = std::clamp(y, 0.0, (double)h);
					}
					browser_show_context_menu(pBrowserImpl->m_pIconView, x, y, pBrowserImpl);
				}
				else
				{
					browser_show_context_menu(pBrowserImpl->m_pIconView, -1, -1, pBrowserImpl);
				}
			}
			else
			{
				/* Scroll to the cell (smoothly if enabled) and then show context menu on arrival */
				quiver_icon_view_scroll_to_cell_with_callback(
					QUIVER_ICON_VIEW(pBrowserImpl->m_pIconView),
					cell,
					browser_iconview_scroll_context_menu_cb,
					pBrowserImpl);
			}
		}
		else
		{
			pBrowserImpl->m_bContextMenuOnEmptyArea = true;
			browser_show_context_menu(pBrowserImpl->m_pIconView, -1, -1, pBrowserImpl);
		}
		return TRUE;
	}
	return FALSE;
}

static void browser_menu_item(GMenu *menu, const char *label, const char *action_name,
	const char *accel, const char *item_id, const char *icon_name = NULL)
{
	GMenuItem *item = g_menu_item_new(label, action_name);
	if (accel != NULL && accel[0] != '\0')
		g_menu_item_set_attribute(item, "accel", "s", accel);
	if (item_id != NULL && item_id[0] != '\0')
		g_menu_item_set_attribute(item, "id", "s", item_id);
	if (icon_name != NULL && icon_name[0] != '\0')
		g_menu_item_set_attribute(item, "icon", "s", icon_name);
	g_menu_append_item(menu, item);
	g_object_unref(item);
}

static void browser_context_menu_closed_cb(GtkPopover *popover, gpointer user_data)
{
	(void)popover;
	(void)user_data;
	GAction *a = QuiverUtils::GetAction(ACTION_BROWSER_PASTE);
	if (a != NULL && G_IS_SIMPLE_ACTION(a))
	{
		g_simple_action_set_enabled(G_SIMPLE_ACTION(a), TRUE);
	}
}

static void browser_show_context_menu(GtkWidget *widget, gdouble x, gdouble y, gpointer userdata)
{
	Browser::BrowserImpl *pBrowserImpl = (Browser::BrowserImpl*)userdata;

	/* Build a fresh popover on every show: a GTK popover that has been
	 * through a popup()/popdown() cycle refuses to map its surface again on
	 * this stack, so reuse (rather than recycle) it. */
	if (pBrowserImpl->m_pContextMenuPopover)
	{
		if (gtk_widget_get_parent(pBrowserImpl->m_pContextMenuPopover))
		{
			gtk_widget_unparent(pBrowserImpl->m_pContextMenuPopover);
		}
		pBrowserImpl->m_pContextMenuPopover = NULL;
	}

	const bool bTrash = pBrowserImpl->IsTrashMode();
	const bool bEmptyArea = pBrowserImpl->m_bContextMenuOnEmptyArea;

	/* The icon view selection and the internal clipboard define which items
	 * should be usable.  Update the enabled states so the model menu greys
	 * out what cannot run right now. */
	GList *selection = quiver_icon_view_get_selection(
		QUIVER_ICON_VIEW(pBrowserImpl->m_pIconView));
	const guint nSel = g_list_length(selection);
	const gboolean bHasSelection = (NULL != selection);
	const gboolean bHasClipboard = (QuiverFileOps::ClipboardHasItems() || QuiverClipboard::HasFiles()) ? TRUE : FALSE;
	bool bHasFolder = false;
	for (const GList *it = selection; it != NULL; it = it->next)
	{
		guint item = (guint)(uintptr_t)it->data;
		if (item < (guint)pBrowserImpl->m_ImageListPtr->GetSize())
		{
			QuiverFile f = (*pBrowserImpl->m_ImageListPtr)[item];
			if (f.IsFolder())
			{
				bHasFolder = true;
				break;
			}
		}
	}
	{
		GAction *a;
		if (NULL != (a = QuiverUtils::GetAction(ACTION_BROWSER_COPY)))
			g_simple_action_set_enabled(G_SIMPLE_ACTION(a), bHasSelection);
		if (NULL != (a = QuiverUtils::GetAction(ACTION_BROWSER_CUT)))
			g_simple_action_set_enabled(G_SIMPLE_ACTION(a), bHasSelection ? (bTrash ? FALSE : TRUE) : FALSE);
		if (NULL != (a = QuiverUtils::GetAction(ACTION_BROWSER_PASTE)))
		{
			std::list<std::string> dirs = pBrowserImpl->m_ImageListPtr->GetFolderList();
			bool canPasteFiles = !bTrash && (dirs.size() == 1) && bHasClipboard;
			bool canPasteMeta = !bTrash && (1 == nSel) && QuiverMetadata::MetadataClipboard::GetInstance().HasData();
			g_simple_action_set_enabled(G_SIMPLE_ACTION(a), canPasteFiles || canPasteMeta);
		}
		if (NULL != (a = QuiverUtils::GetAction(ACTION_BROWSER_NEW_FOLDER)))
		{
			std::list<std::string> dirs = pBrowserImpl->m_ImageListPtr->GetFolderList();
			bool canCreate = !bTrash && (dirs.size() == 1) && QuiverUtils::IsDirectoryURI(dirs.front().c_str());
			g_simple_action_set_enabled(G_SIMPLE_ACTION(a), canCreate);
		}
		if (NULL != (a = QuiverUtils::GetAction(ACTION_BROWSER_ADD_BOOKMARK)))
		{
			bool canBookmark = !bTrash;
			if (bEmptyArea)
			{
				std::list<std::string> dirs = pBrowserImpl->m_ImageListPtr->GetFolderList();
				canBookmark = canBookmark && (dirs.size() == 1) && QuiverUtils::IsDirectoryURI(dirs.front().c_str());
			}
			else
			{
				canBookmark = canBookmark && bHasFolder;
			}
			g_simple_action_set_enabled(G_SIMPLE_ACTION(a), canBookmark);
		}
		/* F2 is one action for the window now.  Only the pane on screen may
		 * decide whether it is usable, otherwise the hidden browser's stale
		 * selection would disable it while the viewer is up. */
		if (gtk_widget_get_visible(pBrowserImpl->m_pBrowserWidget))
		{
			if (NULL != (a = QuiverUtils::GetAction(ACTION_QUIVER_QUICK_RENAME)))
				g_simple_action_set_enabled(G_SIMPLE_ACTION(a), bHasSelection && !bTrash);
			if (NULL != (a = QuiverUtils::GetAction(ACTION_QUIVER_ADJUST_DATE)))
				g_simple_action_set_enabled(G_SIMPLE_ACTION(a), bHasSelection && !bTrash);
			if (NULL != (a = QuiverUtils::GetAction(ACTION_QUIVER_COPY_METADATA)))
				g_simple_action_set_enabled(G_SIMPLE_ACTION(a), (1 == nSel) && !bTrash);
			if (NULL != (a = QuiverUtils::GetAction(ACTION_QUIVER_PASTE_METADATA)))
				g_simple_action_set_enabled(G_SIMPLE_ACTION(a), (1 == nSel) && !bTrash && QuiverMetadata::MetadataClipboard::GetInstance().HasData());
		}
		if (NULL != (a = QuiverUtils::GetAction(ACTION_BROWSER_TRASH)))
			g_simple_action_set_enabled(G_SIMPLE_ACTION(a), bHasSelection);
		if (NULL != (a = QuiverUtils::GetAction(ACTION_BROWSER_RESTORE)))
			g_simple_action_set_enabled(G_SIMPLE_ACTION(a), bHasSelection && bTrash);
	}

	/* Trash title row: the original file name + location of the (first)
	 * selected trash item. */
	bool bShowTitle = false;
	if (bTrash && nSel > 0 && selection != NULL)
	{
		guint item = (guint)(uintptr_t)selection->data;
		if (item < (guint)pBrowserImpl->m_ImageListPtr->GetSize())
		{
			QuiverFile f = (*pBrowserImpl->m_ImageListPtr)[item];
			char *orig = QuiverFileOps::GetTrashItemOrigPath(f.GetURI());
			if (NULL != orig)
			{
				char *name = g_path_get_basename(orig);
				char *dir  = g_path_get_dirname(orig);
				gchar *markup = g_markup_escape_text(name ? name : orig, -1);
				gtk_label_set_markup(GTK_LABEL(pBrowserImpl->m_pContextMenuTitleLabel), markup);
				g_free(markup);
				g_free(dir);
				g_free(name);
				g_free(orig);
				bShowTitle = true;
			}
		}
	}
	gtk_widget_set_visible(pBrowserImpl->m_pContextMenuTitleLabel, bShowTitle);
	const char *title_id = bShowTitle ? "browser-trash-title" : NULL;

	/* Rebuild the model: items depend on trash vs. normal browsing, and on
	 * whether the click came down on an item or the empty area. */
	GMenu *menu = g_menu_new();
	if (bEmptyArea)
	{
		if (!bTrash)
		{
			std::list<std::string> dirs = pBrowserImpl->m_ImageListPtr->GetFolderList();
			if (dirs.size() == 1 && QuiverUtils::IsDirectoryURI(dirs.front().c_str()))
			{
				browser_menu_item(menu, "New Folder", "quiver." ACTION_BROWSER_NEW_FOLDER,
					"<Primary><Shift>n", NULL, "folder-new-symbolic");
				browser_menu_item(menu, "Add Bookmark", "quiver." ACTION_BROWSER_ADD_BOOKMARK,
					NULL, NULL, "bookmark-new-symbolic");
			}
		}
		/* Empty-area menu: "Undo Delete" only makes sense here and only when
		 * there actually is a deletion to undo. */
		if (bHasClipboard)
			browser_menu_item(menu, "Paste", "quiver." ACTION_BROWSER_PASTE,
				"<Control>v", NULL, "edit-paste-symbolic");
		if (QuiverFileOps::UndoStackHasItems() && NULL != QuiverUtils::GetAction("UndoDelete"))
			browser_menu_item(menu, "Undo Delete", "quiver.UndoDelete", "<Control>z", NULL, "edit-undo-symbolic");
	}
	else if (bTrash)
	{
		browser_menu_item(menu, "Copy", "quiver." ACTION_BROWSER_COPY,
			"<Control>c", title_id, "edit-copy-symbolic");
		GMenu *trash_section = g_menu_new();
		browser_menu_item(trash_section, "Delete Permanently", "quiver." ACTION_BROWSER_TRASH,
			"Delete", NULL, "edit-delete-symbolic");
		browser_menu_item(trash_section, "Restore From Trash", "quiver." ACTION_BROWSER_RESTORE,
			NULL, NULL, "edit-undo-symbolic");
		g_menu_append_section(menu, NULL, G_MENU_MODEL(trash_section));
		g_object_unref(trash_section);
	}
	else
	{
		browser_menu_item(menu, "Copy", "quiver." ACTION_BROWSER_COPY,
			"<Control>c", NULL, "edit-copy-symbolic");
		browser_menu_item(menu, "Cut", "quiver." ACTION_BROWSER_CUT,
			"<Control>x", NULL, "edit-cut-symbolic");
		if (bHasClipboard || ((1 == nSel) && QuiverMetadata::MetadataClipboard::GetInstance().HasData()))
		{
			browser_menu_item(menu, "Paste", "quiver." ACTION_BROWSER_PASTE,
				"<Control>v", NULL, "edit-paste-symbolic");
		}
		browser_menu_item(menu, "Rename", "quiver." ACTION_QUIVER_QUICK_RENAME,
			"F2", NULL, "document-edit-symbolic");
		browser_menu_item(menu, "Adjust Date…", "quiver." ACTION_QUIVER_ADJUST_DATE,
			NULL, NULL, "x-office-calendar-symbolic");
		if (1 == nSel)
		{
			browser_menu_item(menu, "Copy Metadata", "quiver." ACTION_QUIVER_COPY_METADATA,
				"<Shift><Control>c", NULL, "edit-copy-symbolic");
		}
		if (bHasFolder)
		{
			browser_menu_item(menu, "Add Bookmark", "quiver." ACTION_BROWSER_ADD_BOOKMARK,
				NULL, NULL, "bookmark-new-symbolic");
		}
		GMenu *actions_section = g_menu_new();
		browser_menu_item(actions_section, "Move To Trash", "quiver." ACTION_BROWSER_TRASH,
			"Delete", NULL, "user-trash-symbolic");
		g_menu_append_section(menu, NULL, G_MENU_MODEL(actions_section));
		g_object_unref(actions_section);
	}
	g_list_free(selection);

	pBrowserImpl->m_pContextMenuPopover = gtk_popover_menu_new_from_model(G_MENU_MODEL(menu));
	g_object_unref(menu);
	if (bShowTitle)
	{
		gtk_popover_menu_add_child(GTK_POPOVER_MENU(pBrowserImpl->m_pContextMenuPopover),
			pBrowserImpl->m_pContextMenuTitleLabel, "browser-trash-title");
	}
	gtk_widget_insert_action_group(pBrowserImpl->m_pContextMenuPopover, "quiver",
		G_ACTION_GROUP(QuiverUtils::GetActionGroup()));
	gtk_widget_set_parent(pBrowserImpl->m_pContextMenuPopover, widget);
	g_signal_connect(pBrowserImpl->m_pContextMenuPopover, "closed",
		G_CALLBACK(browser_context_menu_closed_cb), pBrowserImpl);

	QuiverUtils::ShowContextMenuAt(
		GTK_POPOVER(pBrowserImpl->m_pContextMenuPopover), widget, x, y);
}



static void entry_activate(GtkEntry *entry, gpointer user_data)
{
	Browser::BrowserImpl* b = (Browser::BrowserImpl*)user_data;
	string entry_text = gtk_editable_get_text(GTK_EDITABLE(entry));
	list<string> file_list;
	file_list.push_back(entry_text);
	b->m_ImageListPtr->SetImageList(&file_list);
	gtk_widget_set_visible(GTK_WIDGET(entry), FALSE);
	QuiverUtils::SuppressAllAccelerators(false);
	if (b->m_pIconView)
	{
		gtk_widget_grab_focus(b->m_pIconView);
	}
}

static void browser_imageview_magnification_changed(QuiverImageView *imageview,gpointer data)
{ (void)imageview; 
	Browser::BrowserImpl* pBrowserImpl = (Browser::BrowserImpl*)data;
	
	double mag = quiver_image_view_get_magnification(QUIVER_IMAGE_VIEW(pBrowserImpl->m_pImageView));
	if (pBrowserImpl->m_StatusbarPtr)
	{
		pBrowserImpl->m_StatusbarPtr->SetMagnification((int)(mag*100+.5));
	}
}

static void browser_imageview_reload(QuiverImageView *imageview,gpointer data)
{ (void)imageview; 
	//printf("#### got a reload message from the imageview\n");
	Browser::BrowserImpl* pBrowserImpl = (Browser::BrowserImpl*)data;

	if (!pBrowserImpl->m_ImageListPtr->GetSize())
		return;

	ImageLoader::LoadParams params = {};

	params.orientation = pBrowserImpl->m_ImageListPtr->GetCurrent().GetOrientation();
	params.reload = true;
	params.fullsize = true;
	params.no_thumb_preview = true;
	params.state = ImageLoader::LOAD;

	pBrowserImpl->m_ImageLoader.LoadImage(pBrowserImpl->m_ImageListPtr->GetCurrent(),params);
}

/* Modal "Permanently delete?" confirmation for trash browsing. */
static bool browser_confirm_permanent_delete(const std::string& strDlgText)
{
	return QuiverUtils::ConfirmDialog("Delete Permanently?",
		strDlgText, "Delete Permanently", "Cancel");
}

/* URIs of the currently selected icon-view items, newest first. */
static std::list<std::string> browser_selected_uris(Browser::BrowserImpl *b)
{
	std::list<std::string> uris;
	GList *selection = quiver_icon_view_get_selection(QUIVER_ICON_VIEW(b->m_pIconView));
	if (selection != NULL)
	{
		for (GList *it = selection; it != NULL; it = it->next)
		{
			guint item = (guint)(uintptr_t)it->data;
			if (item < (guint)b->m_ImageListPtr->GetSize())
				uris.push_back((*b->m_ImageListPtr)[item].GetURI());
		}
		g_list_free(selection);
	}
	return uris;
}

/* Paste / drop conflict resolution: prompt once per collision, remember the
 * choice when the user ticks "do this for all remaining conflicts". */
struct BrowserPasteConflictUI
{
	bool bApplyToAll = false;
	QuiverFileOps::PasteConflictAction lastAction = QuiverFileOps::PASTE_SKIP;
};

static QuiverFileOps::PasteConflictAction browser_paste_conflict_cb(
	const gchar *src_uri, const gchar *dest_uri, gpointer user_data)
{
	BrowserPasteConflictUI *ui = (BrowserPasteConflictUI*)user_data;
	if (ui->bApplyToAll)
		return ui->lastAction;
	QuiverFileOps::PasteConflictAction action =
		QuiverUtils::ResolvePasteConflict(src_uri, dest_uri, ui->bApplyToAll);
	ui->lastAction = action;
	return action;
}

/* Drag icon: creates a paintable snapshot of the selected icon view cells,
 * masking out unselected cells with transparency. */
static void browser_drag_source_begin(GtkDragSource *source, GdkDrag *drag, gpointer user_data)
{ (void)drag;
	Browser::BrowserImpl *b = (Browser::BrowserImpl*)user_data;
	gint hot_x = 0, hot_y = 0;
	GdkPaintable *icon = quiver_icon_view_create_drag_icon(
		QUIVER_ICON_VIEW(b->m_pIconView), &hot_x, &hot_y);
	if (NULL != icon)
	{
		gtk_drag_source_set_icon(source, icon, hot_x, hot_y);
		g_object_unref(icon);
	}
	else
	{
		gtk_drag_source_set_icon(source, NULL, 0, 0);
	}
}

/* Drag the whole selection out of the icon view.  Copy-only, so dropping
 * elsewhere can never destroy the sources (a MOVE would require the external
 * target to move files it only sees as URIs). */
static GdkContentProvider* browser_drag_source_prepare(GtkDragSource *source, gdouble x, gdouble y, gpointer user_data)
{ (void)source;
	Browser::BrowserImpl *b = (Browser::BrowserImpl*)user_data;
	QuiverIconView *iconview = QUIVER_ICON_VIEW(b->m_pIconView);
	gulong cell = quiver_icon_view_get_cell_for_xy(iconview, (gint)x, (gint)y);
	if (G_MAXULONG == cell)
	{
		b->m_bDraggingSelection = false;
		b->m_setDraggedURIs.clear();
		return NULL;
	}
	GdkModifierType state = (GdkModifierType)0;
	GdkEvent *ev = gtk_event_controller_get_current_event(GTK_EVENT_CONTROLLER(source));
	if (ev != NULL)
		state = gdk_event_get_modifier_state(ev);
	GList *sel = quiver_icon_view_get_selection(iconview);
	gboolean bInSel = FALSE;
	for (const GList *it = sel; it != NULL; it = it->next)
	{
		if ((gulong)(uintptr_t)it->data == cell)
		{
			bInSel = TRUE;
			break;
		}
	}
	if (!bInSel)
	{
		GList *subject = NULL;
		if (0 == (state & GDK_CONTROL_MASK))
			subject = g_list_append(NULL, (gpointer)(uintptr_t)cell);
		else
			subject = g_list_append(g_list_copy(sel), (gpointer)(uintptr_t)cell);
		quiver_icon_view_set_selection(iconview, subject);
		g_list_free(subject);
	}
	g_list_free(sel);
	std::list<std::string> uris = browser_selected_uris(b);
	if (uris.empty())
	{
		b->m_bDraggingSelection = false;
		b->m_setDraggedURIs.clear();
		return NULL;
	}
	b->m_bDraggingSelection = true;
	b->m_setDraggedURIs.clear();
	for (const auto &u : uris)
	{
		b->m_setDraggedURIs.insert(u);
	}
	/* The default drag is a *file* drag: it offers text/uri-list and the
	 * gnome copied-files payload as well as the path text, so dropping on
	 * another folder - in Quiver, Nautilus, a desktop icon - moves or copies
	 * the files.  Alt-drag degrades to the plain file-path text only (no file
	 * list at all), so a drop into a text editor or terminal inserts the
	 * paths as text instead of the target trying to open the images.
	 *
	 * Ctrl still picks copy over move: it flips the gnome "copy"/"cut"
	 * header other file managers act on. */
	bool bCutDrag = (0 == (state & GDK_CONTROL_MASK));
	const bool bTextOnly = 0 != (state & GDK_ALT_MASK);
	return QuiverClipboard::MakeContentProvider(uris, bCutDrag,
		bTextOnly, !bTextOnly);
}

static void browser_drag_source_end(GtkDragSource *source, GdkDrag *drag, gboolean delete_data, gpointer user_data)
{ (void)source; (void)drag; (void)delete_data;
	Browser::BrowserImpl *b = (Browser::BrowserImpl*)user_data;
	if (b != NULL)
	{
		b->m_bDraggingSelection = false;
		b->m_setDraggedURIs.clear();
	}
}

static gboolean browser_drag_source_cancel(GtkDragSource *source, GdkDrag *drag, GdkDragCancelReason reason, gpointer user_data)
{ (void)source; (void)drag; (void)reason;
	Browser::BrowserImpl *b = (Browser::BrowserImpl*)user_data;
	if (b != NULL)
	{
		b->m_bDraggingSelection = false;
		b->m_setDraggedURIs.clear();
	}
	return FALSE;
}

/* True when Quiver's own drag has to be refused at `target_uri`: the target
 * is one of the items being dragged, or the same no-op and subtree cases the
 * preloaded contents are judged by.  This needs no payload, so it also covers
 * a drag whose contents never arrive. */
static bool browser_drop_is_excluded(Browser::BrowserImpl* b,
	const std::string& target_uri)
{
	if (b->m_setDraggedURIs.count(target_uri) > 0)
		return true;
	/* dragging our own items: the same no-op and subtree cases, applied to
	 * the URIs this process is dragging */
	std::list<std::string> dragged(b->m_setDraggedURIs.begin(), b->m_setDraggedURIs.end());
	return QuiverFileOps::DropRefused(dragged, target_uri);
}

/* The folder the empty area of the icon view drops into.
 *
 * Only defined when the list has one unambiguous destination - a single
 * non-recursive folder, i.e. an ordinary folder navigation.  A search, tag,
 * album or recursive collection spans several roots, so there the empty
 * space means nothing and is not a drop target. */
static std::string browser_background_drop_target(Browser::BrowserImpl* b, GdkDrop* drop)
{
	if (b == NULL || !b->m_ImageListPtr)
		return std::string();

	std::list<std::string> roots;
	bool bRecursive = false;
	ImageListAttributesPtr attributes = b->m_ImageListPtr->GetAttributes();
	if (attributes)
	{
		roots = attributes->GetFolders();
		bRecursive = attributes->GetRecursive();
	}

	/* the same drag over the same list: reuse the answer, the stat is not free */
	if (drop == b->m_pDropBackgroundDrop && roots == b->m_lstDropBackgroundRoots &&
		bRecursive == b->bDropBackgroundRecursive)
		return b->m_strDropBackgroundUri;

	/* the root may be a single file (the location bar accepts one), and a
	 * file is not a destination: ask the file system before offering it */
	bool root_is_directory = false;
	if (!bRecursive && 1 == roots.size())
	{
		GFile *file = g_file_new_for_uri(roots.begin()->c_str());
		GError *error = NULL;
		GFileInfo *info = g_file_query_info(file, G_FILE_ATTRIBUTE_STANDARD_TYPE,
			G_FILE_QUERY_INFO_NONE, NULL, &error);
		if (NULL != info)
		{
			root_is_directory = (G_FILE_TYPE_DIRECTORY == g_file_info_get_file_type(info));
			g_object_unref(info);
		}
		g_object_unref(file);
		if (NULL != error)
			g_error_free(error);
	}

	std::string result = QuiverFileOps::EmptyAreaDropTarget(roots, bRecursive, root_is_directory);

	b->m_pDropBackgroundDrop = drop;
	b->m_lstDropBackgroundRoots = roots;
	b->bDropBackgroundRecursive = bRecursive;
	b->m_strDropBackgroundUri = result;
	return result;
}

static gboolean browser_drop_update_status(Browser::BrowserImpl* b,
	GtkDropTarget* target, GdkDrop* drop, gdouble x, gdouble y);

static gboolean browser_drop_motion_cb(GtkDropTarget *target, gdouble x, gdouble y, gpointer user_data)
{
	Browser::BrowserImpl *b = (Browser::BrowserImpl*)user_data;
	GdkDrop *drop = gtk_drop_target_get_current_drop(target);
	if (drop == NULL || b == NULL || !b->m_pIconView || !QUIVER_IS_ICON_VIEW(b->m_pIconView))
		return GDK_EVENT_PROPAGATE;
	b->m_dDropStatusX = x;
	b->m_dDropStatusY = y;
	b->m_bDropFinished = false;

	return browser_drop_update_status(b, target, drop, x, y)
		? GDK_EVENT_STOP : GDK_EVENT_PROPAGATE;
}

/* The contents of the drag arrive a moment after it enters, and a drag that
 * stops moving gets no further motion event: decide the status again at the
 * position the pointer is actually at. */
static void browser_drop_value_notify_cb(GObject *object, GParamSpec *pspec, gpointer user_data)
{
	(void)pspec;
	Browser::BrowserImpl *b = (Browser::BrowserImpl*)user_data;
	if (b == NULL || !b->m_pIconView || !QUIVER_IS_ICON_VIEW(b->m_pIconView))
		return;
	GtkDropTarget *target = GTK_DROP_TARGET(object);
	GdkDrop *drop = gtk_drop_target_get_current_drop(target);
	if (drop == NULL || b->m_bDropFinished)
	{
		quiver_icon_view_set_drop_cell(QUIVER_ICON_VIEW(b->m_pIconView), G_MAXULONG);
		return;
	}
	browser_drop_update_status(b, target, drop, b->m_dDropStatusX, b->m_dDropStatusY);
}

/* Decide what this position means: a target with a move/copy action, or no
 * target at all.  Returns FALSE when the drop is refused. */
static gboolean browser_drop_update_status(Browser::BrowserImpl* b,
	GtkDropTarget* target, GdkDrop* drop, gdouble x, gdouble y)
{
	/* a folder cell is a target itself; everything else is only a target on
	 * the empty area, which belongs to the one folder the list shows. */
	gulong cell = quiver_icon_view_get_cell_for_xy(QUIVER_ICON_VIEW(b->m_pIconView), (gint)x, (gint)y);
	bool bOnFolderCell = false;
	std::string target_uri;
	if (cell != G_MAXULONG && b->m_ImageListPtr && cell < b->m_ImageListPtr->GetSize())
	{
		QuiverFile cell_file = (*b->m_ImageListPtr)[cell];
		const char *cell_uri = cell_file.IsFolder() ? cell_file.GetURI() : NULL;
		if (cell_uri != NULL && '\0' != cell_uri[0])
		{
			target_uri = cell_uri;
			bOnFolderCell = true;
		}
	}
	if (!bOnFolderCell && G_MAXULONG == cell)
		target_uri = browser_background_drop_target(b, drop);

	/* highlighting the cell under the pointer only makes sense when the
	 * pointer is on it: the empty area has no cell to mark. */
	gulong target_cell = bOnFolderCell ? cell : G_MAXULONG;

	/* dragging our own selection and hovering one of the selected cells */
	bool bExcluded = (bOnFolderCell && b->m_bDraggingSelection &&
		quiver_icon_view_is_cell_selected(QUIVER_ICON_VIEW(b->m_pIconView), cell));

	/* What is being dragged decides whether this folder is a target at all:
	 * a file over the folder it already lives in, or a folder over itself
	 * or its own subtree, must not be highlighted.  While GTK is still
	 * preloading the contents nothing is highlighted either - guessing
	 * there is what made a refused drop look accepted.  The drop handler
	 * applies the same policy to the value it is handed, so hover and drop
	 * cannot disagree. */
	std::list<std::string> drop_uris;
	bool bDropCut = false;
	if (!target_uri.empty() && !bExcluded)
		bExcluded = !b->m_DropContents.Accepts(target, target_uri, drop_uris, bDropCut);
	if (!bExcluded && !target_uri.empty())
		bExcluded = browser_drop_is_excluded(b, target_uri);

	quiver_icon_view_set_drop_cell(QUIVER_ICON_VIEW(b->m_pIconView),
		bExcluded ? G_MAXULONG : target_cell);

	if (bExcluded)
	{
		gdk_drop_status(drop, (GdkDragAction)0, (GdkDragAction)0);
		return GDK_EVENT_PROPAGATE;
	}

	GdkDragAction actions = gdk_drop_get_actions(drop);
	GdkDragAction chosen = (actions & GDK_ACTION_MOVE) ? GDK_ACTION_MOVE : GDK_ACTION_COPY;
	b->m_eDropAction = chosen;
	gdk_drop_status(drop, chosen, chosen);
	return GDK_EVENT_STOP;
}

static void browser_drop_leave_cb(GtkDropTarget *target, gpointer user_data)
{
	(void)target;
	Browser::BrowserImpl *b = (Browser::BrowserImpl*)user_data;
	if (b != NULL && b->m_pIconView && QUIVER_IS_ICON_VIEW(b->m_pIconView))
	{
		quiver_icon_view_set_drop_cell(QUIVER_ICON_VIEW(b->m_pIconView), G_MAXULONG);
	}
	if (b != NULL)
	{
		b->m_DropContents.Reset();
		b->m_bDropFinished = false;
	}
}

struct BrowserDropData
{
	Browser::BrowserImpl *browser;
	std::shared_ptr<bool> alive;
	std::list<std::string> uris;
	std::string target_uri;
	bool bMove;
};

static gboolean browser_drop_idle_cb(gpointer user_data)
{
	BrowserDropData *data = static_cast<BrowserDropData*>(user_data);
	if (!data->alive || !*data->alive)
	{
		delete data;
		return G_SOURCE_REMOVE;
	}

	BrowserPasteConflictUI ui;
	std::list<std::string> moved;
	int transferred = QuiverFileOps::TransferFiles(data->uris, data->bMove, data->target_uri.c_str(),
		browser_paste_conflict_cb, &ui, &moved);
	if (data->bMove)
		QuiverFileOps::ClipboardRemoveURIs(moved);

	if (transferred > 0 && data->alive && *data->alive)
	{
		data->browser->m_ImageListPtr->Reload();
		data->browser->m_ThumbnailCache.Clear();
		data->browser->m_ThumbnailLoader.UpdateList(true);
		if (data->browser->m_StatusbarPtr)
		{
			gchar msg[64];
			g_snprintf(msg, sizeof(msg), "%s %d file(s)",
				data->bMove ? "Moved" : "Copied", transferred);
			data->browser->m_StatusbarPtr->PushText(msg);
		}
	}

	delete data;
	return G_SOURCE_REMOVE;
}

static gboolean browser_drop_cb(GtkDropTarget *target, const GValue *value, gdouble x, gdouble y, gpointer user_data)
{
	Browser::BrowserImpl *b = (Browser::BrowserImpl*)user_data;
	if (b != NULL)
		b->m_bDropFinished = true;
	if (b != NULL && b->m_pIconView && QUIVER_IS_ICON_VIEW(b->m_pIconView))
	{
		quiver_icon_view_set_drop_cell(QUIVER_ICON_VIEW(b->m_pIconView), G_MAXULONG);
	}
	if (value == NULL || !G_VALUE_HOLDS_STRING(value) || b == NULL || !b->m_pIconView || !QUIVER_IS_ICON_VIEW(b->m_pIconView))
		return GDK_EVENT_PROPAGATE;

	GdkDrop *drop = gtk_drop_target_get_current_drop(target);

	/* Same target resolution as the motion handler: the folder cell under
	 * the pointer, else the folder the empty area belongs to. */
	gulong cell = quiver_icon_view_get_cell_for_xy(QUIVER_ICON_VIEW(b->m_pIconView), (gint)x, (gint)y);
	bool bOnFolderCell = false;
	std::string target_uri;
	if (cell != G_MAXULONG && b->m_ImageListPtr && cell < b->m_ImageListPtr->GetSize())
	{
		QuiverFile target_file = (*b->m_ImageListPtr)[cell];
		const char *cell_uri = target_file.IsFolder() ? target_file.GetURI() : NULL;
		if (cell_uri != NULL && '\0' != cell_uri[0])
		{
			target_uri = cell_uri;
			bOnFolderCell = true;
		}
	}
	if (!bOnFolderCell && G_MAXULONG == cell)
		target_uri = browser_background_drop_target(b, drop);
	if (target_uri.empty())
		return GDK_EVENT_PROPAGATE;

	std::list<std::string> uris;
	bool bCut = false;
	const char *text = g_value_get_string(value);
	if (!QuiverClipboard::ParseClipboardText(text ? text : "", uris, bCut) || uris.empty())
		return GDK_EVENT_PROPAGATE;

	/* The value is only handed over when the user releases, so this is the
	 * first moment the drag contents are known: the shared policy runs here
	 * rather than while hovering, which could only be geometric.  Refusing
	 * here leaves the file where it is and GTK finishes the drop for us. */
	if (QuiverFileOps::DropRefused(uris, target_uri))
		return GDK_EVENT_PROPAGATE;

	/* Our own selection: never drop onto a selected cell, and never onto a
	 * folder that is part of the drag. */
	if (b->m_bDraggingSelection || !b->m_setDraggedURIs.empty())
	{
		if (bOnFolderCell &&
		    quiver_icon_view_is_cell_selected(QUIVER_ICON_VIEW(b->m_pIconView), cell))
			return GDK_EVENT_PROPAGATE;
		if (b->m_setDraggedURIs.count(target_uri) > 0)
			return GDK_EVENT_PROPAGATE;
	}

	/* Default to MOVE unless explicit copy was requested (e.g. Ctrl held) */
	bool bMove = true;
	if (drop != NULL)
	{
		GdkDragAction actions = gdk_drop_get_actions(drop);
		if (actions == GDK_ACTION_COPY && !bCut)
			bMove = false;
		else if (b->m_eDropAction == GDK_ACTION_COPY && !bCut)
			bMove = false;
	}
	else
		bMove = bCut;

	/* Defer the file transfer to an idle callback so the drop event finishes
	 * in GTK immediately. Otherwise, resolving paste conflicts with a modal
	 * dialog inside the drop callback spins a nested main loop while the drop
	 * is active, causing gtk_drop_begin_event assertion failure. */
	BrowserDropData *data = new BrowserDropData();
	data->browser = b;
	data->alive = b->m_spAlive;
	data->uris = uris;
	data->target_uri = target_uri;
	data->bMove = bMove;

	/* The value has been copied out above, and returning STOP hands the
	 * drop back to GtkDropTarget, which finishes it for us: calling
	 * gdk_drop_finish() here would be wrong, since the drop is only in
	 * GDK_DROP_STATE_DROPPING while an async read is outstanding. */

	g_idle_add(browser_drop_idle_cb, data);

	return GDK_EVENT_STOP;
}

static void browser_action_handler_cb(GSimpleAction *action, GVariant *parameter, gpointer data)
{ (void)parameter; 
	Browser::BrowserImpl* pBrowserImpl;
	pBrowserImpl = (Browser::BrowserImpl*)data;
	PreferencesPtr prefsPtr = Preferences::GetInstance();
	
	//printf("Browser Action: %s\n",g_action_get_name(G_ACTION(action)));
	
	const gchar * szAction = g_action_get_name(G_ACTION(action));
	
	if (0 == strcmp(szAction,ACTION_BROWSER_RELOAD))
	{
		// clear the caches
		pBrowserImpl->m_ImageListPtr->Reload();

		pBrowserImpl->m_ThumbnailCache.Clear();
			
		pBrowserImpl->m_ThumbnailLoader.UpdateList(true);
		
	}
	else if (0 == strcmp(szAction,ACTION_BROWSER_VIEW_SIDEBAR))
	{
		/* This is the folder tree's own toggle; the preview has its own, and
		 * the column they share is re-evaluated by UpdateSidebarPanes().  The
		 * fullscreen preference is what takes the whole column away, and it
		 * does not touch these preferences - hence no writes while
		 * fullscreen. */
		const bool bFullscreen = prefsPtr->GetBoolean(QUIVER_PREFS_APP,QUIVER_PREFS_APP_WINDOW_FULLSCREEN);
		if( QuiverUtils::ToggleActionGetActive(szAction) )
		{
			gtk_widget_set_visible(pBrowserImpl->m_pNotebook, TRUE);
			if (!bFullscreen)
			{
				prefsPtr->SetBoolean(QUIVER_PREFS_BROWSER,QUIVER_PREFS_BROWSER_FOLDERTREE_SHOW,true);
			}
		}
		else
		{
			gtk_widget_set_visible(pBrowserImpl->m_pNotebook, FALSE);
			if (!bFullscreen)
			{
				prefsPtr->SetBoolean(QUIVER_PREFS_BROWSER,QUIVER_PREFS_BROWSER_FOLDERTREE_SHOW,false);
			}
		}
		pBrowserImpl->UpdateSidebarPanes();
	}
	else if (0 == strcmp(szAction,ACTION_BROWSER_VIEW_PREVIEW))
	{
		/* Both directions have to touch the widget: only the "off" branch used
		 * to, so switching the preview back on updated the menu and the saved
		 * setting while leaving the pane hidden until the next restart.  As
		 * with the folder tree, a fullscreen must not overwrite the saved
		 * setting. */
		const bool bFullscreen = prefsPtr->GetBoolean(QUIVER_PREFS_APP,QUIVER_PREFS_APP_WINDOW_FULLSCREEN);
		if( QuiverUtils::ToggleActionGetActive(szAction) )
		{
			gtk_widget_set_visible(pBrowserImpl->m_pImageView, TRUE);
			if (!bFullscreen)
			{
				prefsPtr->SetBoolean(QUIVER_PREFS_BROWSER,QUIVER_PREFS_BROWSER_PREVIEW_SHOW,true);
			}
		}
		else
		{
			gtk_widget_set_visible(pBrowserImpl->m_pImageView, FALSE);	
			if (!bFullscreen)
			{
				prefsPtr->SetBoolean(QUIVER_PREFS_BROWSER,QUIVER_PREFS_BROWSER_PREVIEW_SHOW,false);
			}
		}
		pBrowserImpl->UpdateSidebarPanes();
	}
	else if (0 == strcmp(szAction,ACTION_BROWSER_OPEN_LOCATION))
	{
		gtk_widget_grab_focus(pBrowserImpl->m_pLocationEntry);
	}
	else if (0 == strcmp(szAction,ACTION_BROWSER_HISTORY_BACK))
	{
		if (pBrowserImpl->m_BrowserHistory.GoBack())
		{
			pBrowserImpl->m_bBrowserHistoryEvent = true;
			const list<string>& files = pBrowserImpl->m_BrowserHistory.GetCurrentFiles();
			string selected = pBrowserImpl->m_BrowserHistory.GetCurrentSelected();
			bool bRec = pBrowserImpl->m_BrowserHistory.GetCurrentRecursive();
			const std::set<std::string>& recFolders = pBrowserImpl->m_BrowserHistory.GetCurrentRecursiveFolders();
			pBrowserImpl->m_ImageListPtr->UpdateImageListAsync(&files, bRec, selected.empty(), selected, &recFolders);
			pBrowserImpl->UpdateUI();
		}
	}
	else if (0 == strcmp(szAction,ACTION_BROWSER_HISTORY_FORWARD))
	{
		if (pBrowserImpl->m_BrowserHistory.GoForward())
		{
			pBrowserImpl->m_bBrowserHistoryEvent = true;
			const list<string>& files = pBrowserImpl->m_BrowserHistory.GetCurrentFiles();
			string selected = pBrowserImpl->m_BrowserHistory.GetCurrentSelected();
			bool bRec = pBrowserImpl->m_BrowserHistory.GetCurrentRecursive();
			const std::set<std::string>& recFolders = pBrowserImpl->m_BrowserHistory.GetCurrentRecursiveFolders();
			pBrowserImpl->m_ImageListPtr->UpdateImageListAsync(&files, bRec, selected.empty(), selected, &recFolders);
			pBrowserImpl->UpdateUI();
		}
	}	
	else if (0 == strcmp(szAction,ACTION_BROWSER_COPY))
	{
		/* Feed both the system clipboard (uri-list / gnome-copied-files /
		 * plain text, so file managers AND text editors can paste the URLs)
		 * and the internal quiver clipboard (so Paste inside quiver can
		 * duplicate files). */
		std::list<std::string> uris = browser_selected_uris(pBrowserImpl);
		if (uris.empty())
			return;
		QuiverFileOps::ClipboardSet(uris, false);
		QuiverClipboard::SetClipboard(uris, false);
		QuiverMetadata::MetadataClipboard::GetInstance().Clear();
		GAction* actionPasteMeta = QuiverUtils::GetAction(ACTION_QUIVER_PASTE_METADATA);
		if (actionPasteMeta && G_IS_SIMPLE_ACTION(actionPasteMeta))
		{
			g_simple_action_set_enabled(G_SIMPLE_ACTION(actionPasteMeta), FALSE);
		}
		if (pBrowserImpl->m_StatusbarPtr)
			pBrowserImpl->m_StatusbarPtr->PushText("Copied to clipboard");
	}
	else if (0 == strcmp(szAction,ACTION_BROWSER_CUT))
	{
		std::list<std::string> uris = browser_selected_uris(pBrowserImpl);
		if (uris.empty())
			return;
		QuiverFileOps::ClipboardSet(uris, true);
		QuiverClipboard::SetClipboard(uris, true);
		QuiverMetadata::MetadataClipboard::GetInstance().Clear();
		GAction* actionPasteMeta = QuiverUtils::GetAction(ACTION_QUIVER_PASTE_METADATA);
		if (actionPasteMeta && G_IS_SIMPLE_ACTION(actionPasteMeta))
		{
			g_simple_action_set_enabled(G_SIMPLE_ACTION(actionPasteMeta), FALSE);
		}
		if (pBrowserImpl->m_StatusbarPtr)
			pBrowserImpl->m_StatusbarPtr->PushText("Cut to clipboard");
	}
	else if (0 == strcmp(szAction,ACTION_BROWSER_PASTE))
	{
		if (QuiverMetadata::MetadataClipboard::GetInstance().HasData())
		{
			GAction *a = QuiverUtils::GetAction(ACTION_QUIVER_PASTE_METADATA);
			if (a)
			{
				g_action_activate(a, NULL);
			}
			return;
		}

		std::list<std::string> dirs = pBrowserImpl->m_ImageListPtr->GetFolderList();
		if (1 != dirs.size() || pBrowserImpl->IsTrashMode())
			return; /* single-folder view only */

		/* The internal clipboard is authoritative for in-app cut/copy.  When
		 * it is empty or external clipboard has newer items, best-effort read
		 * of the system clipboard so files copied elsewhere can be pasted here. */
		std::list<std::string> uris = *QuiverFileOps::ClipboardGetUris();
		bool bCut = QuiverFileOps::ClipboardIsCut();
		GdkDisplay *disp = gdk_display_get_default();
		GdkClipboard *cb = disp ? gdk_display_get_clipboard(disp) : NULL;
		if (uris.empty() || (cb && !gdk_clipboard_is_local(cb)))
		{
			std::list<std::string> ext_uris;
			bool ext_cut = false;
			if (QuiverClipboard::GetClipboardUris(ext_uris, ext_cut, cb))
			{
				uris.swap(ext_uris);
				bCut = ext_cut;
			}
		}

		if (uris.empty())
			return;

		std::string dest_dir = dirs.front();
		if (!dest_dir.empty() && dest_dir.back() != '/')
			dest_dir += '/';

		std::list<std::string> to_transfer;
		std::vector<std::string> duplicated_dsts;

		for (std::list<std::string>::const_iterator it = uris.begin(); it != uris.end(); ++it)
		{
			gchar *base = NULL;
			if (QuiverFileOps::IsTrashURI(it->c_str()))
			{
				char *orig = QuiverFileOps::GetTrashItemOrigPath(it->c_str());
				if (orig != NULL)
				{
					gchar *orig_base = g_path_get_basename(orig);
					if (orig_base != NULL)
					{
						base = g_uri_escape_string(orig_base, NULL, FALSE);
						g_free(orig_base);
					}
					g_free(orig);
				}
			}
			if (base == NULL)
			{
				base = g_path_get_basename(it->c_str());
			}
			if (NULL == base || '\0' == base[0])
			{
				if (base) g_free(base);
				continue;
			}

			std::string candidate_dst = dest_dir + base;
			g_free(base);

			if (!bCut && candidate_dst == *it)
			{
				GFile *desired = g_file_new_for_uri(candidate_dst.c_str());
				GFile *free_file = QuiverFileOps::FreeSiblingName(desired);
				g_object_unref(desired);
				if (free_file != NULL)
				{
					char *dup_uri = g_file_get_uri(free_file);
					if (dup_uri != NULL)
					{
						QuiverFile srcFile(it->c_str());
						QuiverFile dstFile(dup_uri);
						if (QuiverFileOps::CopyFile(srcFile, dstFile))
						{
							duplicated_dsts.push_back(dup_uri);
						}
						g_free(dup_uri);
					}
					g_object_unref(free_file);
				}
			}
			else
			{
				to_transfer.push_back(*it);
			}
		}

		int transferred = 0;
		if (!to_transfer.empty())
		{
			BrowserPasteConflictUI ui;
			std::list<std::string> moved;
			transferred = QuiverFileOps::TransferFiles(to_transfer, bCut,
				dest_dir.c_str(), browser_paste_conflict_cb, &ui, &moved);
			if (bCut)
				QuiverFileOps::ClipboardRemoveURIs(moved);
		}

		if (!duplicated_dsts.empty())
		{
			QuiverFileOps::UndoStackRecordCopy(duplicated_dsts);
		}

		int total = transferred + (int)duplicated_dsts.size();
		if (total <= 0)
			return;

		pBrowserImpl->m_ImageListPtr->Reload();
		pBrowserImpl->m_ThumbnailCache.Clear();
		pBrowserImpl->m_ThumbnailLoader.UpdateList(true);
		if (pBrowserImpl->m_StatusbarPtr)
		{
			gchar msg[64];
			g_snprintf(msg, sizeof(msg), "%s %d file(s)",
				bCut ? "Moved" : "Copied", total);
			pBrowserImpl->m_StatusbarPtr->PushText(msg);
		}
	}
	else if (0 == strcmp(szAction, ACTION_BROWSER_NEW_FOLDER))
	{
		std::list<std::string> dirs = pBrowserImpl->m_ImageListPtr->GetFolderList();
		if (dirs.size() != 1 || pBrowserImpl->IsTrashMode() || !QuiverUtils::IsDirectoryURI(dirs.front().c_str()))
			return;

		GFile *parent = QuiverUtils::FileFromURIOrPath(dirs.front().c_str());
		if (NULL == parent)
			return;

		std::string initial_name = QuiverUtils::GetUniqueFolderName(parent, "New Folder");
		char *folder_name = QuiverUtils::PromptForString("New Folder", "Folder name:", initial_name.c_str(), "Create");
		if (NULL == folder_name || '\0' == folder_name[0])
		{
			if (folder_name)
				g_free(folder_name);
			g_object_unref(parent);
			return;
		}

		GFile *child = g_file_get_child(parent, folder_name);
		GError *error = NULL;
		gboolean ok = g_file_make_directory(child, NULL, &error);
		if (!ok)
		{
			QuiverUtils::ConfirmDialog("Create Folder Failed",
				error && error->message ? error->message : "The folder could not be created.",
				"OK", "Close");
			if (error)
				g_error_free(error);
		}
		else
		{
			char *child_uri = g_file_get_uri(child);
			pBrowserImpl->m_ImageListPtr->Reload();
			pBrowserImpl->m_ThumbnailCache.Clear();
			pBrowserImpl->m_ThumbnailLoader.UpdateList(true);

			if (NULL != child_uri)
			{
				pBrowserImpl->m_ImageListPtr->SetCurrentFile(child_uri);
				guint idx = pBrowserImpl->m_ImageListPtr->GetCurrentIndex();
				quiver_icon_view_set_cursor_cell(
					QUIVER_ICON_VIEW(pBrowserImpl->m_pIconView), idx);
				GList *single = g_list_append(NULL, (gpointer)(uintptr_t)idx);
				quiver_icon_view_set_selection(
					QUIVER_ICON_VIEW(pBrowserImpl->m_pIconView), single);
				g_list_free(single);

				pBrowserImpl->m_BrowserHistory.SetCurrentSelected(child_uri);

				if (pBrowserImpl->m_FolderTreePtr)
				{
					char *parent_uri = g_file_get_uri(parent);
					pBrowserImpl->m_FolderTreePtr->AddChildFolder(
						parent_uri ? parent_uri : dirs.front().c_str(),
						child_uri, folder_name);
					g_free(parent_uri);
				}
				QuiverFileOps::UndoStackRecordNewFolder(child_uri);
				g_free(child_uri);
			}
		}
		g_object_unref(child);
		g_object_unref(parent);
		g_free(folder_name);
	}
	else if (0 == strcmp(szAction, ACTION_BROWSER_ADD_BOOKMARK))
	{
		std::list<std::string> uris;
		if (pBrowserImpl->m_bContextMenuOnEmptyArea)
		{
			uris = pBrowserImpl->m_ImageListPtr->GetFolderList();
		}
		else
		{
			GList *selection = quiver_icon_view_get_selection(
				QUIVER_ICON_VIEW(pBrowserImpl->m_pIconView));
			for (const GList *it = selection; it != NULL; it = it->next)
			{
				guint item = (guint)(uintptr_t)it->data;
				if (item < (guint)pBrowserImpl->m_ImageListPtr->GetSize())
				{
					QuiverFile f = (*pBrowserImpl->m_ImageListPtr)[item];
					if (f.IsFolder())
					{
						uris.push_back(f.GetURI());
					}
				}
			}
			g_list_free(selection);
		}

		if (!uris.empty())
		{
			QuiverUtils::PromptAddBookmark(uris);
		}
	}
	else if (0 == strcmp(szAction,ACTION_BROWSER_SELECT_ALL))
	{
		/* The action's <Control>A accelerator is claimed by the window, so
		 * the icon view's own key handler never gets to see the key. */
		if (NULL != pBrowserImpl->m_pIconView)
			quiver_icon_view_set_select_all(QUIVER_ICON_VIEW(pBrowserImpl->m_pIconView), TRUE);
	}
	else if (0 == strcmp(szAction,ACTION_BROWSER_TRASH)
			|| 0 == strcmp(szAction, ACTION_BROWSER_TRASH_FORCE))
	{
		bool bForce = (0 == strcmp(szAction, ACTION_BROWSER_TRASH_FORCE));

		GList *selection;
		selection = quiver_icon_view_get_selection(QUIVER_ICON_VIEW(pBrowserImpl->m_pIconView));
		set<int> items;
		if (NULL != selection)
		{
			// delete the items!
			GList *sel_itr = selection;
			while (NULL != sel_itr)
			{
				items.insert((uintptr_t)sel_itr->data);
				sel_itr = g_list_next(sel_itr);
			}
			g_list_free(selection);
		}

		if (0 == items.size())
		{
			// nothing to delete
		}
		else if (pBrowserImpl->IsTrashMode())
		{
			/* Browsing the trash: Delete removes files for good.  Confirm
			 * unless the user held Shift (ACTION_BROWSER_TRASH_FORCE). */
			bool bProceed = bForce;
			if (!bProceed)
			{
				std::string strDlgText = (1 == items.size())
					? "Permanently delete this item from the trash?"
					: "Permanently delete these items from the trash?";
				bProceed = browser_confirm_permanent_delete(strDlgText);
			}

			if (bProceed)
			{
				pBrowserImpl->m_ImageListPtr->BlockHandler(pBrowserImpl->m_ImageListEventHandlerPtr);
				for (set<int>::reverse_iterator ritr = items.rbegin(); items.rend() != ritr; ++ritr)
				{
					QuiverFile f = (*pBrowserImpl->m_ImageListPtr)[*ritr];
					if (QuiverFileOps::PermanentlyDeleteTrashItem(f))
					{
						pBrowserImpl->m_ImageListPtr->Remove(*ritr);
					}
				}
				pBrowserImpl->m_ImageListPtr->UnblockHandler(pBrowserImpl->m_ImageListEventHandlerPtr);
				quiver_icon_view_set_cursor_cell(QUIVER_ICON_VIEW(pBrowserImpl->m_pIconView), pBrowserImpl->m_ImageListPtr->GetCurrentIndex());
				pBrowserImpl->m_ThumbnailLoader.UpdateList(true);
			}
		}
		else
		{
			/* Normal folder: move to trash without asking, then record the
			 * batch so Ctrl+Z / the undo button can restore it. */
			std::list<QuiverFile> trashed;

			pBrowserImpl->m_ImageListPtr->BlockHandler(pBrowserImpl->m_ImageListEventHandlerPtr);

			for (set<int>::reverse_iterator ritr = items.rbegin(); items.rend() != ritr; ++ritr)
			{
				QuiverFile f = (*pBrowserImpl->m_ImageListPtr)[*ritr];

				if (QuiverFileOps::MoveToTrash(f))
				{
					trashed.push_back(f);
					pBrowserImpl->m_ImageListPtr->Remove(*ritr);
				}
			}

			pBrowserImpl->m_ImageListPtr->UnblockHandler(pBrowserImpl->m_ImageListEventHandlerPtr);

			QuiverFileOps::UndoStackRecord(trashed);

			quiver_icon_view_set_cursor_cell(QUIVER_ICON_VIEW(pBrowserImpl->m_pIconView), pBrowserImpl->m_ImageListPtr->GetCurrentIndex());

			pBrowserImpl->m_ThumbnailLoader.UpdateList(true);
		}
	}
	else if (0 == strcmp(szAction, ACTION_BROWSER_RESTORE))
	{
		if (!pBrowserImpl->IsTrashMode())
		{
			/* 'r' in a normal folder is reserved; restore only makes sense
			 * while browsing the trash. */
			return;
		}

		GList *selection;
		selection = quiver_icon_view_get_selection(QUIVER_ICON_VIEW(pBrowserImpl->m_pIconView));
		set<int> items;
		if (NULL != selection)
		{
			GList *sel_itr = selection;
			while (NULL != sel_itr)
			{
				items.insert((uintptr_t)sel_itr->data);
				sel_itr = g_list_next(sel_itr);
			}
			g_list_free(selection);
		}

		if (0 == items.size())
		{
			return;
		}

		pBrowserImpl->m_ImageListPtr->BlockHandler(pBrowserImpl->m_ImageListEventHandlerPtr);
		for (set<int>::reverse_iterator ritr = items.rbegin(); items.rend() != ritr; ++ritr)
		{
			QuiverFile f = (*pBrowserImpl->m_ImageListPtr)[*ritr];
			if (QuiverFileOps::RestoreTrashItem(f))
			{
				pBrowserImpl->m_ImageListPtr->Remove(*ritr);
			}
		}
		pBrowserImpl->m_ImageListPtr->UnblockHandler(pBrowserImpl->m_ImageListEventHandlerPtr);
		quiver_icon_view_set_cursor_cell(QUIVER_ICON_VIEW(pBrowserImpl->m_pIconView), pBrowserImpl->m_ImageListPtr->GetCurrentIndex());
		pBrowserImpl->m_ThumbnailLoader.UpdateList(true);
	}
}

//=============================================================================
// private browser implementation nested classes:
//=============================================================================
void Browser::BrowserImpl::ImageListEventHandler::HandleContentsChanged(ImageListEventPtr event)
{ (void)event; 
	parent->m_ThumbnailCache.Clear();
	QuiverFile::ClearThumbnailCache();
#ifdef __linux__
	malloc_trim(0);
#endif
	parent->HideLoadingProgress();
	// get the list of files and folders in the image list
	list<string> dirs  = parent->m_ImageListPtr->GetFolderList();
	list<string> files = parent->m_ImageListPtr->GetFileList();

	/* 'r' restores from trash only while browsing the trash; outside of it
	 * the reader's rotate action owns the plain-r key. */
	GAction *restoreAction = QuiverUtils::GetAction(ACTION_BROWSER_RESTORE);
	if (NULL != restoreAction && G_IS_SIMPLE_ACTION(restoreAction))
	{
		g_simple_action_set_enabled(G_SIMPLE_ACTION(restoreAction), parent->IsTrashMode());
	}

	// add new history event
	if (!parent->m_bBrowserHistoryEvent)
	{
		std::string selected;
		if (0 != parent->m_ImageListPtr->GetSize())
		{
			selected = parent->m_ImageListPtr->GetCurrent().GetURI();
		}
		dirs.insert(dirs.end(), files.begin(), files.end());
		bool bRec = false;
		std::set<std::string> recFolders;
		ImageListAttributesPtr attrs = parent->m_ImageListPtr->GetAttributes();
		if (attrs && !attrs->IsEmpty())
		{
			bRec = attrs->GetRecursive();
			recFolders = attrs->GetRecursiveFolders();
		}
		parent->m_BrowserHistory.Add(dirs, selected, bRec, recFolders);
	}
	parent->m_bBrowserHistoryEvent = false;

	// refresh the list
	if (0 != parent->m_ImageListPtr->GetSize())
	{
		parent->SetImageIndex(parent->m_ImageListPtr->GetCurrentIndex(),true);
	}
	else
	{
		parent->SetImageIndex(0, true);
	}
			
	quiver_icon_view_invalidate_window(QUIVER_ICON_VIEW(parent->m_pIconView));
	parent->m_ThumbnailLoader.UpdateList(true);	
	
	if (1 == dirs.size() && 0 == files.size())
	{
		GFile* file = g_file_new_for_uri(dirs.front().c_str()); 
		char* local_path = g_file_get_path(file);
		if (NULL != local_path)
		{
			gtk_editable_set_text(GTK_EDITABLE(parent->m_pLocationEntry),local_path);
			g_free(local_path);
		}
		else
		{
			gtk_editable_set_text(GTK_EDITABLE(parent->m_pLocationEntry),dirs.front().c_str());
		}
		g_object_unref(file);
	}
	else if (0 == dirs.size() && 1 == files.size())
	{
		gtk_editable_set_text(GTK_EDITABLE(parent->m_pLocationEntry),files.front().c_str());
	}
	else if (0 == dirs.size() && 0 == files.size())
	{
		gtk_editable_set_text(GTK_EDITABLE(parent->m_pLocationEntry),"");
	}
	else
	{
		gchar szText[256] = "";
		if (0 == dirs.size())
		{
			g_snprintf(szText,256,"%zu files", files.size());
		}
		else if (0 == files.size())
		{
			g_snprintf(szText,256,"%zu folders", dirs.size());
		}
		else
		{
			g_snprintf(szText,256,"%zu folders, %zu files", dirs.size(), files.size());
		}
		gtk_editable_set_text(GTK_EDITABLE(parent->m_pLocationEntry),szText);
		
	}
	
	if (!parent->m_bFolderTreeEvent)
	{
		std::list<std::string> treeDirs;
		bool bRecursive = false;
		std::set<std::string> recFolders;
		ImageListAttributesPtr attrs = parent->m_ImageListPtr->GetAttributes();
		if (attrs && !attrs->IsEmpty())
		{
			treeDirs = attrs->GetFolders();
			bRecursive = attrs->GetRecursive();
			recFolders = attrs->GetRecursiveFolders();
		}
		else
		{
			treeDirs = dirs;
		}
		parent->m_FolderTreePtr->SetSelectedFolders(treeDirs, bRecursive, recFolders);
	}
	parent->m_bFolderTreeEvent = false;
	parent->UpdateUI();
}

void Browser::BrowserImpl::ImageListEventHandler::HandleCurrentIndexChanged(ImageListEventPtr event) 
{
	if (!gtk_widget_get_visible(parent->m_pBrowserWidget))
	{
		return;
	}
	parent->SetImageIndex(event->GetIndex(),true);
	
	parent->m_BrowserParent->EmitCursorChangedEvent();
}

void Browser::BrowserImpl::ImageListEventHandler::HandleItemAdded(ImageListEventPtr event)
{ (void)event; 
	// refresh the list
	parent->SetImageIndex(parent->m_ImageListPtr->GetCurrentIndex(),true);
	parent->m_ThumbnailLoader.UpdateList(true);
}

void Browser::BrowserImpl::ImageListEventHandler::HandleItemRemoved(ImageListEventPtr event)
{ (void)event; 
	parent->SetImageIndex(parent->m_ImageListPtr->GetCurrentIndex(),true);
	parent->m_ThumbnailLoader.UpdateList(true);
}

void Browser::BrowserImpl::ImageListEventHandler::HandleItemChanged(ImageListEventPtr event)
{
	QuiverFile f = parent->m_ImageListPtr->Get(event->GetIndex());
	//printf ("image list item changed %d: %s\n",event->GetIndex() , f.GetURI());

	parent->m_ThumbnailCache.RemoveTexture(f.GetURI());
		
	parent->SetImageIndex(parent->m_ImageListPtr->GetCurrentIndex(),true);
	// refresh the list
	parent->m_ThumbnailLoader.UpdateList(true);	
	
}

void Browser::BrowserImpl::ImageListEventHandler::HandleLoadProgress(double fraction, int current, int total)
{
	if (!gtk_widget_get_visible(parent->m_pBrowserWidget))
	{
		if (fraction >= 1.0)
		{
			parent->HideLoadingProgress();
		}
		return;
	}
	parent->HandleLoadProgress(fraction, current, total);
}

static gboolean browser_loading_pulse_cb(gpointer data)
{
	Browser::BrowserImpl* pImpl = static_cast<Browser::BrowserImpl*>(data);
	if (pImpl->m_pLoadingOverlayBar && GTK_IS_PROGRESS_BAR(pImpl->m_pLoadingOverlayBar))
	{
		gtk_progress_bar_pulse(GTK_PROGRESS_BAR(pImpl->m_pLoadingOverlayBar));
	}
	if (pImpl->m_bStatusbarProgressActive && pImpl->m_StatusbarPtr)
	{
		pImpl->m_StatusbarPtr->PulseProgress();
	}
	return G_SOURCE_CONTINUE;
}

void Browser::BrowserImpl::UpdateProgressDisplay()
{
	if (!m_pLoadingOverlayBox)
		return;

	const bool showLoad = m_bLoadingProgressActive;
	const bool showMetadata = !showLoad && m_bMetadataProgressActive;

	if (!showLoad && !showMetadata)
	{
		if (0 != m_iTimeoutLoadingPulse)
		{
			g_source_remove(m_iTimeoutLoadingPulse);
			m_iTimeoutLoadingPulse = 0;
		}
		gtk_widget_set_visible(m_pLoadingOverlayBox, FALSE);
		if (m_pLoadingOverlayBar)
			gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(m_pLoadingOverlayBar), 0.0);
		if (m_bStatusbarProgressActive && m_StatusbarPtr)
		{
			m_StatusbarPtr->SetProgressFraction(0.0);
			m_StatusbarPtr->SetText("");
		}
		m_bStatusbarProgressActive = false;
		return;
	}

	const std::string& text = showLoad ? m_strLoadingProgressText : m_strMetadataProgressText;
	const double fraction = showLoad ? m_dLoadingProgressFraction : m_dMetadataProgressFraction;

	if (m_pLoadingOverlayLabel)
		gtk_label_set_text(GTK_LABEL(m_pLoadingOverlayLabel), text.c_str());

	if (m_pLoadingOverlayBar)
	{
		if (fraction < 0.0)
		{
			if (0 == m_iTimeoutLoadingPulse)
				m_iTimeoutLoadingPulse = g_timeout_add(80, browser_loading_pulse_cb, this);
			gtk_progress_bar_pulse(GTK_PROGRESS_BAR(m_pLoadingOverlayBar));
		}
		else
		{
			if (0 != m_iTimeoutLoadingPulse)
			{
				g_source_remove(m_iTimeoutLoadingPulse);
				m_iTimeoutLoadingPulse = 0;
			}
			gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(m_pLoadingOverlayBar), fraction);
		}
	}

	gtk_widget_set_visible(m_pLoadingOverlayBox, TRUE);

	if (showLoad && m_StatusbarPtr)
	{
		if (fraction < 0.0)
			m_StatusbarPtr->PulseProgress();
		else
			m_StatusbarPtr->SetProgressFraction(fraction);
		m_StatusbarPtr->SetText(text);
		m_bStatusbarProgressActive = true;
	}
	else if (m_bStatusbarProgressActive && m_StatusbarPtr)
	{
		/* The folder load finished while metadata is still running. */
		m_StatusbarPtr->SetProgressFraction(0.0);
		m_StatusbarPtr->SetText("");
		m_bStatusbarProgressActive = false;
	}
}

void Browser::BrowserImpl::ShowLoadingProgress(const std::string& text, double fraction)
{
	m_bLoadingProgressActive = true;
	m_strLoadingProgressText = text;
	m_dLoadingProgressFraction = fraction;
	UpdateProgressDisplay();
}

void Browser::BrowserImpl::HideLoadingProgress()
{
	m_bLoadingProgressActive = false;
	UpdateProgressDisplay();
}

void Browser::BrowserImpl::ShowMetadataProgress(const std::string& text, double fraction)
{
	m_bMetadataProgressActive = true;
	m_strMetadataProgressText = text;
	m_dMetadataProgressFraction = fraction;
	UpdateProgressDisplay();
}

void Browser::BrowserImpl::HideMetadataProgress()
{
	m_bMetadataProgressActive = false;
	UpdateProgressDisplay();
}

void Browser::BrowserImpl::HandleLoadProgress(double fraction, int current, int total)
{
	if (fraction >= 1.0)
	{
		HideLoadingProgress();
		return;
	}

	char szMsg[128] = {0};
	if (fraction < 0.0)
	{
		if (current > 0)
		{
			snprintf(szMsg, sizeof(szMsg), "Loading folder... (%d items)", current);
		}
		else
		{
			snprintf(szMsg, sizeof(szMsg), "Loading folder...");
		}
	}
	else
	{
		if (total > 0)
		{
			snprintf(szMsg, sizeof(szMsg), "Reading dates and GPS... %d / %d", current, total);
		}
		else
		{
			snprintf(szMsg, sizeof(szMsg), "Loading... %d%%", (int)(fraction * 100));
		}
	}

	ShowLoadingProgress(szMsg, fraction);
}

void Browser::BrowserImpl::PreferencesEventHandler::HandlePreferenceChanged(PreferencesEventPtr event)
{
	PreferencesPtr prefsPtr = Preferences::GetInstance();
	if (QUIVER_PREFS_APP == event->GetSection() )
	{
		if (QUIVER_PREFS_APP_USE_THEME_COLOR == event->GetKey() )
		{
			if (event->GetNewBoolean())
			{
				// use theme color
				QuiverUtils::SetWidgetBgColor(parent->m_pIconView, NULL);
				QuiverUtils::SetWidgetBgColor(parent->m_pImageView, NULL);
			}
			else
			{
				string strBGColorThumb = prefsPtr->GetString(QUIVER_PREFS_APP,QUIVER_PREFS_APP_BG_ICONVIEW, "#444");						
				string strBGColorImg   = prefsPtr->GetString(QUIVER_PREFS_APP,QUIVER_PREFS_APP_BG_IMAGEVIEW, "#000");
				GdkRGBA color;
				if (gdk_rgba_parse(&color, strBGColorThumb.c_str()))
					QuiverUtils::SetWidgetBgColor(parent->m_pIconView, &color);
				if (gdk_rgba_parse(&color, strBGColorImg.c_str()))
					QuiverUtils::SetWidgetBgColor(parent->m_pImageView, &color);
			}
		}
		else if (QUIVER_PREFS_APP_BG_IMAGEVIEW == event->GetKey() )
		{
			if ( !prefsPtr->GetBoolean(QUIVER_PREFS_APP,QUIVER_PREFS_APP_USE_THEME_COLOR,true) )
			{
				string strBGColorImg = prefsPtr->GetString(QUIVER_PREFS_APP,QUIVER_PREFS_APP_BG_IMAGEVIEW, "#000");
				GdkRGBA color;
				if (gdk_rgba_parse(&color, strBGColorImg.c_str()))
					QuiverUtils::SetWidgetBgColor(parent->m_pImageView, &color);
			}
		}
		else if (QUIVER_PREFS_APP_BG_ICONVIEW == event->GetKey() )
		{
			if ( !prefsPtr->GetBoolean(QUIVER_PREFS_APP,QUIVER_PREFS_APP_USE_THEME_COLOR,true) )
			{
				string strBGColorThumb = prefsPtr->GetString(QUIVER_PREFS_APP,QUIVER_PREFS_APP_BG_ICONVIEW, "#444");
				GdkRGBA color;
				if (gdk_rgba_parse(&color, strBGColorThumb.c_str()))
					QuiverUtils::SetWidgetBgColor(parent->m_pIconView, &color);
			}
		}
		else if (QUIVER_PREFS_APP_WINDOW_FULLSCREEN == event->GetKey() )
		{
			parent->UpdateUI();
		}
	}
	else if ( QUIVER_PREFS_BROWSER == event->GetSection() )
	{
		if (QUIVER_PREFS_BROWSER_FOLDERTREE_HIDE_FS == event->GetKey() )
		{
			/* Switching the setting while the window is already fullscreen has
			 * to take effect there and then, not on the next fullscreen. */
			parent->UpdateFullscreenSidebar();
		}
		else if (QUIVER_PREFS_BROWSER_THUMBS_SQUARE == event->GetKey() )
		{
			quiver_icon_view_set_thumbnails_square(QUIVER_ICON_VIEW(parent->m_pIconView), event->GetNewBoolean());
			parent->m_ThumbnailLoader.UpdateList(true);
		}
		else if (QUIVER_PREFS_BROWSER_THUMBS_FILMSTRIP == event->GetKey() )
		{
			quiver_icon_view_set_filmstrip_enabled(QUIVER_ICON_VIEW(parent->m_pIconView), event->GetNewBoolean());
			quiver_icon_view_invalidate_window(QUIVER_ICON_VIEW(parent->m_pIconView));
		}
	}
}


void Browser::BrowserImpl::FolderTreeEventHandler::HandleSelectionChanged(FolderTreeEventPtr event)
{
	parent->m_bFolderTreeEvent = true;

	if (event && event->HasBookmarkData())
	{
		const std::list<std::string>& uris = event->GetURIs();
		// landing on the first item mirrors the bookmark menu behavior
		parent->m_ImageListPtr->UpdateImageListAsync(&uris, event->GetRecursive(), true);
		return;
	}

	list<string> listFolders = parent->m_FolderTreePtr->GetSelectedFolders();
	bool bFoldersRecursive = parent->m_FolderTreePtr->GetSelectedFoldersRecursive();
	std::set<std::string> recursiveFolders = parent->m_FolderTreePtr->GetSelectedRecursiveFolders();
	/* Ticking a folder extends the list already on screen, so the viewer keeps
	 * its place: on the first item it stays there, otherwise the current item
	 * stays selected wherever the merged list put it.  A plain row click
	 * navigates instead and still lands on the first item of the new folder. */
	bool bPreserveIndex = (NULL == event) || event->PreserveCurrentIndex();
	parent->m_ImageListPtr->UpdateImageListAsync(&listFolders, bFoldersRecursive, !bPreserveIndex, "", &recursiveFolders, bPreserveIndex);
}




struct BrowserThumbLoaderSyncData {
	GtkWidget* iconview;
	Statusbar* statusbar;
	gulong index;
	bool is_running;
	std::weak_ptr<bool> aliveToken;
};

static gboolean idle_invalidate_cell(gpointer data) {
	BrowserThumbLoaderSyncData* pData = (BrowserThumbLoaderSyncData*)data;
	auto alive = pData->aliveToken.lock();
	if (alive && *alive && pData->iconview && QUIVER_IS_ICON_VIEW(pData->iconview))
	{
		quiver_icon_view_invalidate_cell(QUIVER_ICON_VIEW(pData->iconview), pData->index);
	}
	delete pData;
	return G_SOURCE_REMOVE;
}

static gboolean idle_set_is_running(gpointer data) {
	BrowserThumbLoaderSyncData* pData = (BrowserThumbLoaderSyncData*)data;
	auto alive = pData->aliveToken.lock();
	if (alive && *alive && pData->statusbar)
	{
		if (pData->is_running) {
			pData->statusbar->StartProgressPulse();
		} else {
			pData->statusbar->StopProgressPulse();
		}
	}
	delete pData;
	return G_SOURCE_REMOVE;
}

void Browser::BrowserImpl::BrowserThumbLoader::LoadThumbnail(const ThumbLoaderItem &item, guint uiWidth, guint uiHeight)
{
	if (IsStopped() || !m_spAlive || !*m_spAlive || !m_pBrowserImpl)
		return;

	bool is_mapped = m_bMapped.load(std::memory_order_relaxed);

	if (is_mapped && m_pBrowserImpl->m_ImageListPtr && item.m_ulIndex < m_pBrowserImpl->m_ImageListPtr->GetSize())
	{
		QuiverFile f((*m_pBrowserImpl->m_ImageListPtr)[item.m_ulIndex]);
		if (NULL == f.GetURI())
			return;

		const std::string uri = f.GetURI();
		const guint64 generation = f.GetReloadGeneration();
		const int orientation = f.GetOrientation();
		auto stamp_changed = [&f, &uri, generation, orientation]() {
			const gchar* current_uri = f.GetURI();
			return f.GetReloadGeneration() != generation ||
				f.GetOrientation() != orientation ||
				NULL == current_uri || uri != current_uri;
		};

		/* Square mode center-crops at draw time, but fetch the cell size
		 * regardless: an earlier version asked for 2x so the crop would
		 * downscale rather than upscale, which for an ordinary photo bought
		 * nothing - a 4:3 image in a 128px cell is already 128x96, and
		 * cropping to 96x96 and scaling back up to 128x128 costs a whole
		 * larger bucket of decode and cache for a barely visible difference.
		 * The crop takes the larger dimension of the cell from the thumbnail
		 * it has and scales up the shortfall. */

		GdkTexture *texture = NULL;
		texture = m_pBrowserImpl->m_ThumbnailCache.GetTexture(f.GetURI());				
	
		if (NULL != texture)
		{
			// check if the thumbnail is the correct size
			guint thumb_width, thumb_height;
			guint bound_width = f.GetWidth();
			guint bound_height = f.GetHeight();

			if (4 < f.GetOrientation())
			{
				swap(bound_width,bound_height);
			}

			thumb_width = gdk_texture_get_width(texture);
			thumb_height = gdk_texture_get_height(texture);
			
			quiver_rect_get_bound_size(uiWidth,uiHeight, &bound_width,&bound_height,FALSE);
			if (stamp_changed())
			{
				g_object_unref(texture);
				return;
			}

			if (bound_width > 0 && bound_height > 0 && thumb_width == bound_width && thumb_height == bound_height)
			{
				// Cache hit! Thumbnail is already present in cache at the target size.
				g_object_unref(texture);
				return;
			}

			// need a new thumbnail because the current cached size
			// is not the same as the size needed
			g_object_unref(texture);
			texture = NULL;
		}

		/* The long edge of the cell, which is only a request:
		 * GetThumbnailTexture() rounds it up to the nearest standard size
		 * (a 40px cell still gets a 128 thumbnail), so it must not be read
		 * as the size that will come back. */
		const guint uiRequestedSize = std::max(uiWidth, uiHeight);

		if (NULL == texture)
		{
			/* Show whatever smaller thumbnail is already cached rather than the
			 * generic icon for the whole decode.  The cell scales whatever it is
			 * handed and keeps need_new_thumb set, so this displays immediately
			 * and is replaced by the real size without a second request.  Only
			 * buckets already decoded or on disk are considered, so this cannot
			 * cost the very decode it is meant to cover for. */
			GdkTexture *smaller = f.GetCachedThumbnailAtMost(uiRequestedSize);
			if (NULL != smaller)
			{
				if (stamp_changed())
				{
					g_object_unref(smaller);
					return;
				}
				m_pBrowserImpl->m_ThumbnailCache.AddTexture(uri, smaller);
				g_object_unref(smaller);
				InvalidateCell(item.m_ulIndex);
			}

			if (m_pBrowserImpl->m_ImageLoader.IsWorking())
			{
				usleep(2000);
			}
			/* This is the expensive half: a cache miss falls through to a gvfs
			 * read plus a decode on this worker thread.  The iconcell fetch
			 * timing covers only the main-thread lookup, so without this the
			 * log shows near-zero fetch cost while the loader looks stalled. */
			QuiverMetricTimer t_generate("iconcell", "thumbnail generate");
			texture = f.GetThumbnailTexture(uiRequestedSize);
		}

		if (NULL != texture && stamp_changed())
		{
			g_object_unref(texture);
			return;
		}

		if (NULL != texture)
		{
			quiver_metric_emit("iconcell", "requested size",
				(double)uiRequestedSize, "px");
			guint thumb_width, thumb_height;
			thumb_width = gdk_texture_get_width(texture);
			thumb_height = gdk_texture_get_height(texture);

			guint bound_width = f.GetWidth();
			guint bound_height = f.GetHeight();
			
			if (4 < f.GetOrientation())
			{
				swap(bound_width,bound_height);
			}

			quiver_rect_get_bound_size(uiWidth,uiHeight, &bound_width,&bound_height,FALSE);

			if (bound_width > 0 && bound_height > 0 && (thumb_width != bound_width || thumb_height != bound_height))
			{
				GdkTexture* scaled = QuiverUtils::ScaleTexture(texture, bound_width, bound_height);
				g_object_unref(texture);
				texture = scaled;
			}

			if (NULL != texture)
			{
				if (stamp_changed())
				{
					g_object_unref(texture);
					return;
				}
				m_pBrowserImpl->m_ThumbnailCache.AddTexture(uri, texture);
				g_object_unref(texture);
			}

			InvalidateCell(item.m_ulIndex);
		}
	}
}

void Browser::BrowserImpl::BrowserThumbLoader::InvalidateCell(gulong index)
{
	BrowserThumbLoaderSyncData* pInvData = new BrowserThumbLoaderSyncData();
	pInvData->iconview = m_pBrowserImpl->m_pIconView;
	pInvData->index = index;
	pInvData->aliveToken = m_spAlive;
	if (!ThreadUtil::IsGUIThread()) { g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, idle_invalidate_cell, pInvData, NULL); } else { idle_invalidate_cell(pInvData); }
}

void Browser::BrowserImpl::BrowserThumbLoader::GetVisibleRange(gulong* pulStart, gulong* pulEnd)
{
	if (pulStart) *pulStart = 0;
	if (pulEnd) *pulEnd = 0;
	if (IsStopped() || !m_spAlive || !*m_spAlive || !m_pBrowserImpl)
	{
		return;
	}
	if (m_pBrowserImpl->m_pIconView && QUIVER_IS_ICON_VIEW(m_pBrowserImpl->m_pIconView))
	{
		quiver_icon_view_get_visible_range(QUIVER_ICON_VIEW(m_pBrowserImpl->m_pIconView), pulStart, pulEnd);
	}
}

void Browser::BrowserImpl::BrowserThumbLoader::GetIconSize(guint* puiWidth, guint* puiHeight)
{
	if (puiWidth) *puiWidth = m_uiThumbWidth.load(std::memory_order_relaxed);
	if (puiHeight) *puiHeight = m_uiThumbHeight.load(std::memory_order_relaxed);
}

gulong Browser::BrowserImpl::BrowserThumbLoader::GetNumItems()
{
	if (IsStopped() || !m_spAlive || !*m_spAlive || !m_pBrowserImpl || !m_pBrowserImpl->m_ImageListPtr)
		return 0;
	return m_pBrowserImpl->m_ImageListPtr->GetSize();
}

QuiverFile Browser::BrowserImpl::BrowserThumbLoader::GetQuiverFile(gulong index)
{
	if (IsStopped() || !m_spAlive || !*m_spAlive || !m_pBrowserImpl || !m_pBrowserImpl->m_ImageListPtr)
		return QuiverFile();
	if (index < m_pBrowserImpl->m_ImageListPtr->GetSize())
	{
		return (*m_pBrowserImpl->m_ImageListPtr)[index];
	}
	return QuiverFile();
}

void Browser::BrowserImpl::BrowserThumbLoader::SetIsRunning(bool bIsRunning)
{
	if (IsStopped() || !m_spAlive || !*m_spAlive || !m_pBrowserImpl)
		return;
	BrowserThumbLoaderSyncData* pData = new BrowserThumbLoaderSyncData();
	pData->statusbar = m_pBrowserImpl->m_StatusbarPtr.get();
	pData->is_running = bIsRunning;
	pData->aliveToken = m_spAlive;
	if (!ThreadUtil::IsGUIThread()) { g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, idle_set_is_running, pData, NULL); } else { idle_set_is_running(pData); }
}

void Browser::BrowserImpl::BrowserThumbLoader::SetCacheSize(guint uiCacheSize)
{
	if (IsStopped() || !m_spAlive || !*m_spAlive || !m_pBrowserImpl)
		return;
	m_pBrowserImpl->m_ThumbnailCache.SetSize(uiCacheSize);
}

