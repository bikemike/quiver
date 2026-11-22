#ifndef FILE_IMAGE_LIST_FILTER_H
#define FILE_IMAGE_LIST_FILTER_H

#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "IImageListView.h"
#include "IImageListEventHandler.h"

// Decorates an IImageListView (an ImageList or another filter) with a
// predicate, exposing only the matching items as a live view.
//
// - The view->source index map is rebuilt lazily whenever the source
//   reports structural changes.
// - The current item is sticky: it only moves when the source selects a
//   visible item or the view navigates. When the source's current lands on
//   a filtered-out item, the view keeps its own current; when a tracked
//   item disappears from the source, the view re-anchors to the nearest
//   surviving neighbour (previous preferred).
// - Navigation and selection are forwarded to the source so every
//   consumer of the shared list stays in sync.
// - Source events are re-emitted with translated indices; changes that
//   do not affect the filtered subset are swallowed.
class ImageListFilter : public virtual IImageListView
{
public:
	typedef std::function<bool(const QuiverFile&)> Predicate;

	ImageListFilter(IImageListViewPtr pSource, Predicate pred);
	virtual ~ImageListFilter();

	/* Replace the predicate live.  The view->source map is invalidated and
	 * ContentsChanged is emitted so every consumer (viewer, filmstrip, map
	 * counts) reloads against the new subset.  Passing an empty function
	 * makes the filter show everything. */
	void SetPredicate(Predicate pred);
	Predicate GetPredicate() const;

	virtual unsigned int GetSize() const;
	virtual unsigned int GetCurrentIndex() const;

	virtual bool HasNext() const;
	virtual bool HasPrevious() const;
	virtual bool Next();
	virtual bool Previous();
	virtual bool First();
	virtual bool Last();
	virtual bool SetCurrentIndex(unsigned int iIndex);
	virtual bool SetCurrentFile(std::string file) override;

	virtual QuiverFile GetCurrent() const;
	virtual QuiverFile GetNext() const;
	virtual QuiverFile GetPrevious() const;
	virtual QuiverFile GetFirst() const;
	virtual QuiverFile GetLast() const;
	virtual QuiverFile Get(unsigned int nIndex) const;

	virtual void Remove(unsigned int nIndex);

	virtual void ApplyRenames(const std::vector<std::pair<std::string, std::string>>& renames) override;

	virtual bool IsLoading() const override;

protected:

	class FilterEventHandler : public IImageListEventHandler
	{
	public:
		FilterEventHandler(ImageListFilter* pParent) : m_pParent(pParent) {}
		virtual void HandleContentsChanged(ImageListEventPtr event);
		virtual void HandleCurrentIndexChanged(ImageListEventPtr event);
		virtual void HandleItemAdded(ImageListEventPtr event);
		virtual void HandleItemRemoved(ImageListEventPtr event);
		virtual void HandleItemChanged(ImageListEventPtr event);
		virtual void HandleLoadProgress(double fraction, int current, int total);
	private:
		ImageListFilter* m_pParent;
	};

	// rebuilds the map when dirty; called from const getters
	void RebuildIfNeeded() const;
	int ResolveViewIndex() const; // resolves + refreshes m_iLastEmittedView / m_szCurrentURI
	bool MapPosOfSource(unsigned int iSourceIdx, unsigned int& iPos) const;

	// Bounds-checked read of the source list.  Defends ResolveViewIndex()
	// against a stale map (when the source dropped entries without emitting
	// an ItemRemoved/ContentsChanged event): an out-of-range index yields a
	// default QuiverFile() instead of tripping ImageList::Get()'s assert.
	QuiverFile SourceGet(unsigned int iSourceIdx) const;

	void HandleContentsChanged(ImageListEventPtr event);
	void HandleCurrentIndexChanged(ImageListEventPtr event);
	void HandleItemAdded(ImageListEventPtr event);
	void HandleItemRemoved(ImageListEventPtr event);
	void HandleItemChanged(ImageListEventPtr event);
	void HandleLoadProgress(double fraction, int current, int total);

	IImageListViewPtr m_pSource;
	Predicate         m_pred;
	IImageListEventHandlerPtr m_pEventHandlerPtr;

	// The lazy map below is rebuilt on demand from const accessors.  The
	// viewer consults this filter from the GUI thread AND from thumbnail
	// loader worker threads (Viewer.cpp get-size paths), so a rebuild can
	// race with a rebuild/removal on another thread - protect the state.
	// Recursive so the re-entrant remove/emit paths can re-enter getters.
	//
	// Lock order: this mutex before any source filter/list mutex.  Never hold
	// it while emitting an event or mutating the source, because those paths
	// call listeners that may take mutexes in the opposite direction.
	mutable std::recursive_mutex m_MapMutex;

	mutable std::vector<unsigned int> m_vectMap; // view idx -> source idx
	mutable bool                      m_bMapValid;
	mutable unsigned int              m_iLastSourceSize;
	mutable std::string               m_szCurrentURI; // tracked current item; empty = unset
	mutable int                       m_iLastEmittedView; // -1 = none
};

#endif // FILE_IMAGE_LIST_FILTER_H
