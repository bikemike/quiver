#include <config.h>

#include <iostream>
#include <algorithm>
#include <random>
#include <memory>
#include <atomic>
#include <thread>
#include <gtk/gtk.h>

#include <gio/gio.h>

#include <stdlib.h>
#include <set>

#ifdef __linux__
#include <malloc.h>
#endif

extern "C"
{
#include "strnatcmp.h"
}

#include <boost/algorithm/string.hpp>


// comment this define out if __gnu_cxx is not available
#ifdef HAVE_CXX0X
#include <unordered_map>
#include <unordered_set>
typedef std::unordered_map<std::string,GFileMonitor*> PathMonitorMap;
typedef std::unordered_set<std::string> StringSet;
typedef std::unordered_map<std::string,GFileMonitorEvent> PathChangedMap; 
#elif defined(HAVE_TR1)
#include <tr1/unordered_map>
#include <tr1/unordered_set>
typedef std::tr1::unordered_map<std::string,GFileMonitor*> PathMonitorMap;
typedef std::tr1::unordered_set<std::string> StringSet;
typedef std::tr1::unordered_map<std::string,GFileMonitorEvent> PathChangedMap; 
#elif defined(HAVE_EXT)
#include <ext/hash_map>
#include <ext/hash_set>

#ifndef QUIVER_STRING_HASH
#define QUIVER_STRING_HASH

namespace __gnu_cxx {
	template<> struct hash<std::string>
	{
		size_t operator()(const std::string &s) const
		{ return __stl_hash_string(s.c_str()); }
	};
}
#endif
typedef __gnu_cxx::hash_map<std::string,GFileMonitor*> PathMonitorMap;
typedef __gnu_cxx::hash_set<std::string> StringSet;
typedef __gnu_cxx::hash_map<std::string,GFileMonitorEvent> PathChangedMap; 
#else

#include <map>
#include <set>

typedef std::map<std::string,GFileMonitor*> PathMonitorMap;
typedef std::set<std::string> StringSet;
typedef std::map<std::string,GFileMonitorEvent> PathChangedMap; 

#endif

typedef std::pair<std::string,GFileMonitor*> PathMonitorPair;
typedef std::pair<std::string,GFileMonitorEvent> PathChangedPair;



#include <vector>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

#include "ImageList.h"

using namespace std;

static std::mutex s_ActiveOpsMutex;
static std::unordered_map<std::string, std::string> s_ActiveRenames;
static std::unordered_set<std::string> s_ActiveRenameDests;
static std::unordered_map<std::string, std::string> s_ActiveCopies; // dst -> src

void ImageList::RegisterActiveRenames(const std::vector<std::pair<std::string, std::string>>& renames)
{
	std::lock_guard<std::mutex> lock(s_ActiveOpsMutex);
	for (const auto& r : renames)
	{
		s_ActiveRenames[r.first] = r.second;
		s_ActiveRenameDests.insert(r.second);
	}
}

void ImageList::UnregisterActiveRenames(const std::vector<std::pair<std::string, std::string>>& renames)
{
	std::lock_guard<std::mutex> lock(s_ActiveOpsMutex);
	for (const auto& r : renames)
	{
		s_ActiveRenames.erase(r.first);
		s_ActiveRenameDests.erase(r.second);
	}
}

bool ImageList::IsActiveRename(const std::string& uri)
{
	std::lock_guard<std::mutex> lock(s_ActiveOpsMutex);
	return (s_ActiveRenames.find(uri) != s_ActiveRenames.end()) ||
	       (s_ActiveRenameDests.find(uri) != s_ActiveRenameDests.end());
}

void ImageList::RegisterActiveCopy(const std::string& src_uri, const std::string& dst_uri)
{
	std::lock_guard<std::mutex> lock(s_ActiveOpsMutex);
	s_ActiveCopies[dst_uri] = src_uri;
}

void ImageList::UnregisterActiveCopy(const std::string& dst_uri)
{
	std::lock_guard<std::mutex> lock(s_ActiveOpsMutex);
	s_ActiveCopies.erase(dst_uri);
}

bool ImageList::GetActiveCopySource(const std::string& dst_uri, std::string& src_uri)
{
	std::lock_guard<std::mutex> lock(s_ActiveOpsMutex);
	auto it = s_ActiveCopies.find(dst_uri);
	if (it != s_ActiveCopies.end())
	{
		src_uri = it->second;
		return true;
	}
	return false;
}

// ============================================================================
// ImageListImpl: private implementation (hidden from header file)
// ============================================================================

typedef std::vector<QuiverFile> QuiverFileList;

class SortByFilenameNatural
{
public:
	bool operator()(const QuiverFile &a, const QuiverFile &b) const
	{
		int rval = 0;

		if (a.IsFolder() && !b.IsFolder())
			return true;
		else if (!a.IsFolder() && b.IsFolder())
			return false;

		string file1 = a.GetURI();
		string file2 = b.GetURI();

		string::size_type sep1 = file1.find_last_of(G_DIR_SEPARATOR);
		string::size_type sep2 = file2.find_last_of(G_DIR_SEPARATOR);
		if (string::npos != sep1 && string::npos != sep2)
		{
			string::size_type ext1 = file1.find_first_of(".",sep1);
			string::size_type ext2 = file2.find_first_of(".",sep2);

			if (0 == rval &&  string::npos != ext1 && string::npos != ext2)
			{
				rval = strnatcasecmp( file1.substr(0,ext1).c_str(), file2.substr(0, ext2).c_str());

				if (0 == rval)
				{
					rval = strnatcasecmp( file1.substr(ext1,file1.size() - ext1).c_str(), file2.substr(ext2, file2.size() - ext2).c_str());
				}

			}
			else
			{
				rval = strnatcasecmp(a.GetURI(),b.GetURI());
			}
		}
		else
		{
			rval =  strnatcasecmp(a.GetURI(),b.GetURI());
		}

		return (0 > rval);
	}
};

struct AsyncFolderLoadData
{
	std::weak_ptr<int> lifetimeToken;
	ImageList::ImageListImpl* impl;
	gint uiGeneration;
	std::list<std::string> folders;
	std::list<std::string> dirs;
	std::list<std::string> files;
	std::list<QuiverFile> quiverFiles;
	std::string strCurrentURI;
	bool bRecursive;
	bool bHasRecursiveFolders;
	bool bSingleFile = false;
	std::set<std::string> recursiveFolders;
	bool bSelectFirstItem;
	/* the viewer sat on the first item when the load was requested; see
	 * UpdateImageListAsync(..., bPreserveCurrentIndex) */
	bool bHoldFirstIndex;
	/* date sorting runs after the enumerated list has been shown */
	bool bSortAfterLoad = false;
	bool bSortUpdateCurrentIndex = false;
};

struct AsyncSortData
{
	std::weak_ptr<int> lifetimeToken;
	ImageList::ImageListImpl* impl;
	gint uiGeneration;
	std::vector<QuiverFile> files;
	bool bSortAscend;
	bool bUpdateCurrentIndex;
	std::string strURI;
};

const char* const szFileInfoAttributes =
	G_FILE_ATTRIBUTE_STANDARD_NAME ","
	G_FILE_ATTRIBUTE_STANDARD_TYPE ","
	G_FILE_ATTRIBUTE_STANDARD_IS_SYMLINK ","
	G_FILE_ATTRIBUTE_STANDARD_IS_HIDDEN ","
	G_FILE_ATTRIBUTE_STANDARD_DISPLAY_NAME ","
	G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE ","
	G_FILE_ATTRIBUTE_STANDARD_SIZE ","
	G_FILE_ATTRIBUTE_STANDARD_ICON ","
	G_FILE_ATTRIBUTE_ACCESS_CAN_READ ","
	G_FILE_ATTRIBUTE_ACCESS_CAN_DELETE ","
	G_FILE_ATTRIBUTE_ACCESS_CAN_WRITE ","
	G_FILE_ATTRIBUTE_ACCESS_CAN_TRASH ","
	G_FILE_ATTRIBUTE_TIME_MODIFIED ","
	G_FILE_ATTRIBUTE_TIME_CREATED;

static void EnumerateChildren(ImageList::ImageListImpl* impl, GFile* dir, AsyncFolderLoadData* pData, bool bRecursive);

std::vector<std::string> ImageList::m_vectIgnorgedExtensions;

class ImageList::ImageListImpl
{
public:
/* constructor*/
	ImageListImpl(ImageList *pImageList);
	
/* destructor */
	~ImageListImpl();
	
/* member functions */
	
	static void LoadMimeTypes();
	
	void Add(const std::list<std::string> *file_list, bool bRecursive = false);
	void SetImageList(const std::list<std::string> *file_list, bool bRecursive = false);
	// like set, but keep the current image
	// selected if it's in the new list 
	bool UpdateImageList(const std::list<std::string> *file_list);
	
	bool AddDirectory(const gchar* uri, bool bRecursive = false);
	bool AddFile(const gchar*  uri);
	bool AddFile(const gchar* uri,GFileInfo *info);
	
	static bool ShouldAddFile(const gchar* uri, GFileInfo *info);
	static gpointer AsyncFolderLoadThread(gpointer data);
	static gboolean AsyncFolderLoadCommit(gpointer data);
	void CommitFolderLoad(AsyncFolderLoadData* pData);
	
	bool RemoveMonitor(string uri);
	void Reload();
	void Clear();

	bool RemoveFile(unsigned int iIndex);

	bool SetCurrentImage(std::string uri);
	
	void Sort();
	void Sort(bool bUpdateCurrentIndex);
	void Sort(ImageList::SortBy o, bool descending, bool bUpdateCurrentIndex, bool bAsync = false);
	void ApplyRenames(const std::vector<std::pair<std::string, std::string>>& renames);
	bool IsURIInImageList(const std::string& uri, const std::string& src_uri = "") const;

	static gpointer AsyncSortThread(gpointer data);
	static gboolean AsyncSortCommit(gpointer data);
	void StartAsyncSortByDate(bool bSortAscend, bool bUpdateCurrentIndex, const std::string& strURI);
	void StopAsyncLoad();
	void StopAsyncSort();
	bool IsLoading() const { return m_pAsyncLoadThread != NULL || m_pAsyncSortThread != NULL; }
	void PostAsyncLoadProgress(gint uiGeneration, double fraction, int current, int total);
	void PostAsyncSortProgress(gint uiGeneration, double fraction, int current, int total);

	/* Update m_pAttributes to the given folder set + recursive flag, allocating
	 * a new object only when the definition actually changed (so unchanged
	 * views keep the same ImageListAttributes pointer identity).  When
	 * pMergeExisting is non-NULL its contents are appended (deduped) to the
	 * folders first, for the Add()/UpdateImageList() merge paths. */
	void SetAttributes(const std::list<std::string>* pNewFolders,
		const std::list<std::string>* pMergeExisting, bool bRecursive,
		const std::set<std::string>& recursiveFolders = std::set<std::string>());
	
/* member variables */
	
	// pointer to the parent structure
	ImageList *m_pImageList; 
	
	// mime types supported by the imagelist
	static StringSet c_setSupportedMimeTypes;
	
	// the actual image list (but really a QuiverFile list)
	QuiverFileList m_QuiverFileList;

	// file monitors
	PathMonitorMap m_mapDirs;
	PathMonitorMap m_mapFiles;
	
	PathChangedMap m_mapPathChanged;
	std::map<std::string, std::string> m_mapMoves;
	
	guint m_iTimeoutPathChanged = 0;
	
	unsigned int m_iCurrentIndex = 0;

	std::shared_ptr<int> m_pLifetimeToken;
	gint m_uiAsyncLoadGeneration = 0;
	gint m_uiAsyncSortGeneration = 0;

	ImageList::SortBy m_SortBy = ImageList::SORT_BY_FILENAME_NATURAL;
	bool m_bSortAscend = true;
	bool m_bEnableMonitor = true;

	/* The definition (root folder set + recursive flag) this list is built
	 * from.  Shared with consumers like the recently-viewed list, which hold
	 * their own pointer to it. */
	ImageListAttributesPtr m_pAttributes;

	/* The request that produced the items currently in m_QuiverFileList.
	 * The monitor maps also contain recursively discovered child directories,
	 * so they cannot be used to decide whether a new request is a no-op. */
	bool m_bLoadedDefinitionValid = false;
	StringSet m_LoadedFolders;
	bool m_bLoadedRecursive = false;
	std::set<std::string> m_LoadedRecursiveFolders;

	GThread* m_pAsyncLoadThread = nullptr;
	std::atomic<bool> m_bAbortAsyncLoad{false};

	GThread* m_pAsyncSortThread = nullptr;
	std::atomic<bool> m_bAbortAsyncSort{false};
};

// sort functions
class SortByFilename;
class SortByFilenameNatural;
class SortByFileExtension;
class SortByDate;
class SortByDateModified;
class SortByFileSize;


static StringSet NormalizeFolderSet(const std::list<std::string>& folders)
{
	StringSet result;
	for (std::list<std::string>::const_iterator itr = folders.begin();
			folders.end() != itr; ++itr)
	{
		GFile* file = g_file_new_for_commandline_arg(itr->c_str());
		char* uri = g_file_get_uri(file);
		if (uri)
		{
			result.insert(uri);
			g_free(uri);
		}
		g_object_unref(file);
	}
	return result;
}

StringSet ImageList::ImageListImpl::c_setSupportedMimeTypes;

// ============================================================================


ImageList::ImageList() : m_ImageListImplPtr( new ImageListImpl(this) )
{
	m_ImageListImplPtr->m_bEnableMonitor = false;
}
ImageList::ImageList(bool bEnableMonitor) : m_ImageListImplPtr( new ImageListImpl(this) )
{
	m_ImageListImplPtr->m_bEnableMonitor = bEnableMonitor;
}

unsigned int
ImageList::GetSize()  const
{
	return m_ImageListImplPtr->m_QuiverFileList.size();
}

unsigned int
ImageList::GetCurrentIndex() const
{
	return m_ImageListImplPtr->m_iCurrentIndex;
}

bool ImageList::SetCurrentFile(std::string file)
{
	bool rval = false;
	int old_index = m_ImageListImplPtr->m_iCurrentIndex;

	m_ImageListImplPtr->SetCurrentImage(file);

	if ((unsigned int)old_index != m_ImageListImplPtr->m_iCurrentIndex)
	{
		rval = true;
		EmitCurrentIndexChangedEvent(m_ImageListImplPtr->m_iCurrentIndex, old_index);
	}

	return rval;
}

bool
ImageList::SetCurrentIndex(unsigned int new_index)
{
	bool rval = false;
	if ( 0 == new_index || new_index  < GetSize())
	{
		if ( new_index != m_ImageListImplPtr->m_iCurrentIndex)
		{
			unsigned int old = m_ImageListImplPtr->m_iCurrentIndex;
			m_ImageListImplPtr->m_iCurrentIndex = new_index;
			EmitCurrentIndexChangedEvent(m_ImageListImplPtr->m_iCurrentIndex, old);
		}
		rval = true;
	}
	return rval;
}


void 
ImageList::Remove(unsigned int iIndex)
{
	unsigned int iOldIndex = GetCurrentIndex();	

	// Removing an entry without an ItemRemoved event leaves any
	// ImageListFilter's lazy view->source map stale: the next ResolveViewIndex()
	// will query the freed slot and trip ImageList::Get()'s bounds assert.
	// Emit the removal with the PRE-removal index so the filter can re-anchor
	// itself before anyone re-reads the list.
	if (m_ImageListImplPtr->RemoveFile(iIndex))
	{
		EmitItemRemovedEvent(iIndex);
	}

	if (iOldIndex != GetCurrentIndex())
	{
		EmitCurrentIndexChangedEvent(GetCurrentIndex(), iOldIndex);
	}
}

void
ImageList::RemoveRange(unsigned int iStart, unsigned int iEnd)
{
	if (iStart >= iEnd)
		return;
	const unsigned int size = GetSize();
	if (iStart >= size)
		return;
	const unsigned int last = std::min(iEnd, size);
	for (unsigned int i = last; i > iStart; i--)
		Remove(i - 1);
}



bool 
ImageList::HasNext()  const
{
	return (0 < GetSize() && GetCurrentIndex() < GetSize()-1);
}

bool
ImageList::HasPrevious()  const
{
	return 0 < GetCurrentIndex() ;
}

QuiverFile
ImageList::GetNext() const
{
	assert( HasNext() );
	return m_ImageListImplPtr->m_QuiverFileList[GetCurrentIndex()+1];
}

QuiverFile
ImageList::GetCurrent() const
{
	if (0 == GetSize())
	{
		return QuiverFile();
	}
	return m_ImageListImplPtr->m_QuiverFileList[GetCurrentIndex()];
}

QuiverFile
ImageList::GetPrevious() const
{
	assert( HasPrevious() );
	return m_ImageListImplPtr->m_QuiverFileList[GetCurrentIndex()-1];
}

QuiverFile
ImageList::GetFirst() const
{
	assert (0 <GetSize() );
	return m_ImageListImplPtr->m_QuiverFileList[0];	
}

QuiverFile
ImageList::GetLast() const
{
	assert (0 <GetSize() );
	return m_ImageListImplPtr->m_QuiverFileList[GetSize()-1];	
}

bool
ImageList::Next() 
{
	bool rval = HasNext();
	if (rval)
	{
		rval = SetCurrentIndex(GetCurrentIndex()+1);
	}
	return rval;
}

bool
ImageList::Previous() 
{
	bool rval = HasPrevious();
	if (rval)
	{
		rval = SetCurrentIndex(GetCurrentIndex()-1);
	}
	return rval;
}

bool
ImageList::First() 
{
	SetCurrentIndex(0);

	return (0 < GetSize());
}

bool
ImageList::Last() 
{
	if (0 < GetSize())
	{
		SetCurrentIndex(GetSize()-1);
	}
	
	return (0 < GetSize());
}

QuiverFile 
ImageList::Get(unsigned int n) const
{
	assert ( n < GetSize() );
	return m_ImageListImplPtr->m_QuiverFileList[n];
}

QuiverFile 
ImageList::operator[](unsigned int n)
{
	assert ( n < GetSize() );
	return m_ImageListImplPtr->m_QuiverFileList[n];
}

QuiverFile const 
ImageList::operator[](unsigned int n) const
{
	assert ( n < GetSize() );
	return m_ImageListImplPtr->m_QuiverFileList[n];
}

void ImageList::Add(const std::list<std::string> *file_list, bool bRecursive/* = false*/)
{
	int iOldSize, iNewSize;
	
	iOldSize = m_ImageListImplPtr->m_mapDirs.size() + m_ImageListImplPtr->m_mapFiles.size();
	
	m_ImageListImplPtr->Add(file_list, bRecursive);
	
	iNewSize = m_ImageListImplPtr->m_mapDirs.size() + m_ImageListImplPtr->m_mapFiles.size();
	
	if (iOldSize != iNewSize)
	{ 
		EmitContentsChangedEvent();
	}
}


void ImageList::SetImageList(std::string file, bool bRecursive /*= false*/)
{
	std::list<std::string> files;
	files.push_back(file);
	SetImageList(&files, bRecursive);
}

void ImageList::SetImageList(const std::list<std::string> *file_list, bool bRecursive /* = false */)
{
	int iOldSize, iNewSize;
	
	iOldSize = m_ImageListImplPtr->m_mapDirs.size() + m_ImageListImplPtr->m_mapFiles.size();
	m_ImageListImplPtr->SetImageList(file_list, bRecursive);
	
	iNewSize = m_ImageListImplPtr->m_mapDirs.size() + m_ImageListImplPtr->m_mapFiles.size();
	
	if (!(0 == iOldSize && 0 == iNewSize))
	{ 
		EmitContentsChangedEvent();
	}	
}

void ImageList::SetToSingleFile(const std::string& uri, ImageListAttributesPtr attributes)
{
	ImageListImpl* impl = m_ImageListImplPtr.get();

	impl->StopAsyncLoad();
	impl->StopAsyncSort();

	impl->Clear();

	if (attributes)
	{
		impl->m_pAttributes = attributes;
	}

	GFile* gFile = g_file_new_for_commandline_arg(uri.c_str());
	if (gFile)
	{
		char* guri = g_file_get_uri(gFile);
		if (guri)
		{
			impl->AddFile(guri);
			g_free(guri);
		}
		g_object_unref(gFile);
	}
	impl->m_iCurrentIndex = 0;

	EmitContentsChangedEvent();
}

void ImageList::UpdateImageList(const list<string> *file_list)
{
	int iOldSize, iNewSize;
	bool bUpdated = false;
	
	iOldSize = m_ImageListImplPtr->m_mapDirs.size() + m_ImageListImplPtr->m_mapFiles.size();
	
	bUpdated = m_ImageListImplPtr->UpdateImageList(file_list);
	
	iNewSize = m_ImageListImplPtr->m_mapDirs.size() + m_ImageListImplPtr->m_mapFiles.size();
	
	if (bUpdated && !(0 == iOldSize && 0 == iNewSize))
	{ 
		EmitContentsChangedEvent();
	}	
}

void ImageList::AddIgnoredExtension(std::string ext)
{
	m_vectIgnorgedExtensions.push_back(ext);
}

void ImageList::ClearIgnoreList(std::string ext)
{ (void)ext; 
	m_vectIgnorgedExtensions.clear();
}


std::list<std::string> ImageList::GetFolderList()
{
	list<string> listFolders;
	PathMonitorMap::iterator itr;
	for (itr = m_ImageListImplPtr->m_mapDirs.begin(); m_ImageListImplPtr->m_mapDirs.end() != itr; ++itr)
	{
		listFolders.push_back(itr->first);
	}	return listFolders;
}

ImageListAttributesPtr ImageList::GetAttributes() const
{
	return m_ImageListImplPtr->m_pAttributes;
}

std::list<std::string> ImageList::GetFileList()
{
	list<string> listFiles;
	PathMonitorMap::iterator itr;
	for (itr = m_ImageListImplPtr->m_mapFiles.begin(); m_ImageListImplPtr->m_mapFiles.end() != itr; ++itr)
	{
		listFiles.push_back(itr->first);
	}
	return listFiles;
}

std::vector<QuiverFile> ImageList::GetQuiverFiles()
{
	return m_ImageListImplPtr->m_QuiverFileList;
}


void ImageList::Sort(SortBy o, bool bSortAscending, bool bAsync)
{
	unsigned int iOldIndex = GetCurrentIndex();	
	bool bNewOrder = false;
	if (o != m_ImageListImplPtr->m_SortBy || bSortAscending != m_ImageListImplPtr->m_bSortAscend)
	{
		bNewOrder = true;
	}
	
	m_ImageListImplPtr->Sort(o, bSortAscending, true, bAsync);

	if (GetSize() > 0 && (bNewOrder || iOldIndex != GetCurrentIndex()))
	{
		EmitContentsChangedEvent();
	}
}

ImageList::SortBy ImageList::GetSortBy() const
{
	return m_ImageListImplPtr->m_SortBy;
}

bool ImageList::GetSortAscending() const
{
	return m_ImageListImplPtr->m_bSortAscend;
}

void ImageList::Reload()
{
	unsigned int iOldIndex = GetCurrentIndex();

	m_ImageListImplPtr->Reload();	

	if (iOldIndex != GetCurrentIndex())
	{
		EmitCurrentIndexChangedEvent(GetCurrentIndex(), iOldIndex);
	}

}

void ImageList::Reverse()
{
	m_ImageListImplPtr->m_bSortAscend = !m_ImageListImplPtr->m_bSortAscend;
	if (!m_ImageListImplPtr->m_QuiverFileList.empty())
	{
		std::reverse(m_ImageListImplPtr->m_QuiverFileList.begin(),m_ImageListImplPtr->m_QuiverFileList.end());
		m_ImageListImplPtr->m_iCurrentIndex = GetSize() - m_ImageListImplPtr->m_iCurrentIndex - 1;
	}
	else
	{
		m_ImageListImplPtr->m_iCurrentIndex = 0;
	}
	EmitContentsChangedEvent();
}

void ImageList::Clear()
{
	bool bWasEmpty, bIsEmpty;
	bWasEmpty = (0 == m_ImageListImplPtr->m_mapDirs.size() && 0 == m_ImageListImplPtr->m_mapFiles.size());
	
	m_ImageListImplPtr->Clear();
	
	bIsEmpty = (0 == m_ImageListImplPtr->m_mapDirs.size() && 0 == m_ImageListImplPtr->m_mapFiles.size());
	
	if ( bWasEmpty != bIsEmpty )
	{ 
		EmitContentsChangedEvent();
	}
}

//=============================================================================
// ImageListImpl: private implementation 
//=============================================================================

static void queue_path_moved(ImageList::ImageListImpl *impl, const char* src_uri, const char* dst_uri);
static void queue_path_changed(ImageList::ImageListImpl *impl, char* uri, GFileMonitorEvent event_type);

static gboolean timeout_path_changed(gpointer user_data)
{
	ImageList::ImageListImpl *impl = (ImageList::ImageListImpl*)user_data;
	impl->m_iTimeoutPathChanged = 0;

	size_t nTotalOps = impl->m_mapMoves.size() + impl->m_mapPathChanged.size();
	if (0 == nTotalOps)
	{
		return FALSE;
	}

	bool bBulk = (nTotalOps > 3);
	bool bContentsChanged = bBulk;
	bool bNeedsSort = false;
	std::vector<std::string> vectAddedURIs;

	// 1. Process moves (in-place rename/move)
	std::unordered_set<std::string> urisMovedOut;
	for (auto& movePair : impl->m_mapMoves)
	{
		const std::string& src_uri = movePair.first;
		const std::string& dst_uri = movePair.second;

		QuiverFile f(src_uri.c_str());
		auto qitr = find(impl->m_QuiverFileList.begin(), impl->m_QuiverFileList.end(), f);
		if (impl->m_QuiverFileList.end() != qitr)
		{
			if (impl->IsURIInImageList(dst_uri, src_uri))
			{
				auto monItr = impl->m_mapFiles.find(src_uri);
				if (monItr != impl->m_mapFiles.end())
				{
					GFileMonitor* mon = monItr->second;
					impl->m_mapFiles.erase(monItr);
					impl->m_mapFiles[dst_uri] = mon;
				}

				qitr->SetURI(dst_uri.c_str());
				bNeedsSort = true;
				/* A rename changes the URI key used by filtered views.  Report it
				 * as a contents change so their master index is invalidated. */
				bContentsChanged = true;
			}
			else
			{
				urisMovedOut.insert(src_uri);
			}
		}
	}
	impl->m_mapMoves.clear();

	if (!urisMovedOut.empty())
	{
		for (const auto& uri : urisMovedOut)
		{
			auto monItr = impl->m_mapFiles.find(uri);
			if (monItr != impl->m_mapFiles.end())
			{
				if (monItr->second) g_object_unref(monItr->second);
				impl->m_mapFiles.erase(monItr);
			}
		}

		impl->m_QuiverFileList.erase(
			std::remove_if(impl->m_QuiverFileList.begin(), impl->m_QuiverFileList.end(),
				[&urisMovedOut](const QuiverFile& item) {
					return urisMovedOut.find(item.GetURI()) != urisMovedOut.end();
				}),
			impl->m_QuiverFileList.end());

		if (impl->m_iCurrentIndex >= impl->m_QuiverFileList.size())
		{
			impl->m_iCurrentIndex = impl->m_QuiverFileList.empty() ? 0 : impl->m_QuiverFileList.size() - 1;
		}
		bContentsChanged = true;
	}

	// 2. Process bulk deletions efficiently
	std::unordered_set<std::string> setDeleted;
	if (bBulk)
	{
		for (auto& entry : impl->m_mapPathChanged)
		{
			if (entry.second == G_FILE_MONITOR_EVENT_DELETED)
			{
				if (impl->RemoveMonitor(entry.first))
				{
					bContentsChanged = true;
				}
				else
				{
					setDeleted.insert(entry.first);
				}
			}
		}

		if (!setDeleted.empty())
		{
			for (const auto& delUri : setDeleted)
			{
				auto monItr = impl->m_mapFiles.find(delUri);
				if (monItr != impl->m_mapFiles.end())
				{
					if (monItr->second) g_object_unref(monItr->second);
					impl->m_mapFiles.erase(monItr);
				}
			}

			size_t oldSize = impl->m_QuiverFileList.size();
			impl->m_QuiverFileList.erase(
				std::remove_if(impl->m_QuiverFileList.begin(), impl->m_QuiverFileList.end(),
					[&setDeleted](const QuiverFile& file) {
						return setDeleted.find(file.GetURI()) != setDeleted.end();
					}),
				impl->m_QuiverFileList.end());

			if (impl->m_QuiverFileList.size() != oldSize)
			{
				bContentsChanged = true;
				if (impl->m_iCurrentIndex >= impl->m_QuiverFileList.size())
				{
					impl->m_iCurrentIndex = impl->m_QuiverFileList.empty() ? 0 : impl->m_QuiverFileList.size() - 1;
				}
			}
		}
	}

	// 3. Process remaining path changed events
	PathChangedMap::iterator itr;
	for (itr = impl->m_mapPathChanged.begin(); impl->m_mapPathChanged.end() != itr; ++itr)
	{
		GFileMonitorEvent event_type = itr->second;

		switch (event_type)
		{
			case G_FILE_MONITOR_EVENT_DELETED:
				if (!bBulk)
				{
					unsigned int iSizeBefore = impl->m_QuiverFileList.size();

					if (impl->RemoveMonitor(itr->first))
					{
						if (impl->m_QuiverFileList.size() != iSizeBefore)
						{
							bContentsChanged = true;
						}
					}
					else
					{
						QuiverFileList::iterator qitr;
						QuiverFile f(itr->first.c_str());
						qitr = find(impl->m_QuiverFileList.begin(), impl->m_QuiverFileList.end(), f);
						if (impl->m_QuiverFileList.end() != qitr)
						{
							int iIndex = qitr - impl->m_QuiverFileList.begin();
							if (impl->RemoveFile(iIndex))
							{
								if (!bContentsChanged)
								{
									impl->m_pImageList->EmitItemRemovedEvent(iIndex);
								}
							}
						}
					}
				}
				break;

			case G_FILE_MONITOR_EVENT_PRE_UNMOUNT:
			case G_FILE_MONITOR_EVENT_UNMOUNTED:
			case G_FILE_MONITOR_EVENT_MOVED:
				break;

			case G_FILE_MONITOR_EVENT_CREATED:
			case G_FILE_MONITOR_EVENT_CHANGED:
			case G_FILE_MONITOR_EVENT_CHANGES_DONE_HINT:
			case G_FILE_MONITOR_EVENT_ATTRIBUTE_CHANGED:
				{
					QuiverFileList::iterator qitr;
					QuiverFile f(itr->first.c_str());
					qitr = find(impl->m_QuiverFileList.begin(), impl->m_QuiverFileList.end(), f);
					if (impl->m_QuiverFileList.end() == qitr)
					{
						// Check if this newly created file is a known copy of an existing file
						std::string copy_src;
						bool bAddedCopy = false;
						if (ImageList::GetActiveCopySource(itr->first, copy_src))
						{
							QuiverFile srcQuery(copy_src.c_str());
							auto srcItr = find(impl->m_QuiverFileList.begin(), impl->m_QuiverFileList.end(), srcQuery);
							if (srcItr != impl->m_QuiverFileList.end())
							{
								QuiverFile copyFile = QuiverFile::CreateCopy(*srcItr, itr->first.c_str());
								impl->m_QuiverFileList.push_back(copyFile);
								bNeedsSort = true;
								bAddedCopy = true;
								if (!bContentsChanged)
								{
									vectAddedURIs.push_back(itr->first);
								}
							}
							ImageList::UnregisterActiveCopy(itr->first);
						}

						if (!bAddedCopy && impl->AddFile(itr->first.c_str()))
						{
							bNeedsSort = true;
							if (!bContentsChanged)
							{
								vectAddedURIs.push_back(itr->first);
							}
						}
					}
					else
					{
						qitr->Reload();
						if (!bContentsChanged)
						{
							impl->m_pImageList->EmitItemChangedEvent(qitr - impl->m_QuiverFileList.begin());
						}
					}
				}
				break;

			default:
				break;
		}
	}
	impl->m_mapPathChanged.clear();

	// Sort once at the end outside the loop
	if (bNeedsSort)
	{
		impl->Sort(true);
	}

	if (bContentsChanged)
	{
		impl->m_pImageList->EmitContentsChangedEvent();
	}
	else if (!vectAddedURIs.empty())
	{
		for (const auto& uri : vectAddedURIs)
		{
			QuiverFile f(uri.c_str());
			auto qitr = find(impl->m_QuiverFileList.begin(), impl->m_QuiverFileList.end(), f);
			if (qitr != impl->m_QuiverFileList.end())
			{
				impl->m_pImageList->EmitItemAddedEvent(qitr - impl->m_QuiverFileList.begin());
			}
		}
	}

	return FALSE;
}

static void queue_path_changed(ImageList::ImageListImpl *impl, char* uri, GFileMonitorEvent event_type)
{
	if (NULL == uri)
		return;

	if (0 != impl->m_iTimeoutPathChanged)
	{
		g_source_remove(impl->m_iTimeoutPathChanged);
		impl->m_iTimeoutPathChanged = 0;
	}

	impl->m_mapPathChanged[uri] = event_type;

	impl->m_iTimeoutPathChanged = g_timeout_add(50, timeout_path_changed, impl);
}

static void queue_path_moved(ImageList::ImageListImpl *impl, const char* src_uri, const char* dst_uri)
{
	if (!src_uri || !dst_uri)
		return;

	if (0 != impl->m_iTimeoutPathChanged)
	{
		g_source_remove(impl->m_iTimeoutPathChanged);
		impl->m_iTimeoutPathChanged = 0;
	}

	impl->m_mapMoves[src_uri] = dst_uri;
	impl->m_iTimeoutPathChanged = g_timeout_add(50, timeout_path_changed, impl);
}

static
void monitor_callback (
	GFileMonitor     *monitor,
	GFile            *file,
	GFile            *other_file,
	GFileMonitorEvent event_type,
	gpointer          user_data) 
{ (void)monitor; 
	ImageList::ImageListImpl *impl = (ImageList::ImageListImpl*)user_data;

	char* uri = g_file_get_uri(file);
	if (NULL == uri)
		return;

	char* other_uri = (NULL != other_file) ? g_file_get_uri(other_file) : NULL;

	// Check if this event corresponds to an active internal rename
	if (ImageList::IsActiveRename(uri) || (NULL != other_uri && ImageList::IsActiveRename(other_uri)))
	{
		g_free(uri);
		if (NULL != other_uri)
			g_free(other_uri);
		return;
	}

	switch (event_type)
	{
		case G_FILE_MONITOR_EVENT_MOVED_IN:
			if (NULL != other_uri)
			{
				queue_path_changed(impl, other_uri, G_FILE_MONITOR_EVENT_CREATED);
			}
			break;
		case G_FILE_MONITOR_EVENT_MOVED_OUT:
			queue_path_changed(impl, uri, G_FILE_MONITOR_EVENT_DELETED);
			break;
#if GLIB_CHECK_VERSION(2, 42, 0)
		case G_FILE_MONITOR_EVENT_RENAMED:
#endif
		case G_FILE_MONITOR_EVENT_MOVED:
			if (NULL != other_uri)
			{
				queue_path_moved(impl, uri, other_uri);
			}
			else
			{
				queue_path_changed(impl, uri, G_FILE_MONITOR_EVENT_DELETED);
			}
			break;
		case G_FILE_MONITOR_EVENT_CHANGED:
		case G_FILE_MONITOR_EVENT_CHANGES_DONE_HINT:
		case G_FILE_MONITOR_EVENT_DELETED:
		case G_FILE_MONITOR_EVENT_CREATED:
		case G_FILE_MONITOR_EVENT_ATTRIBUTE_CHANGED:
		case G_FILE_MONITOR_EVENT_PRE_UNMOUNT:
		case G_FILE_MONITOR_EVENT_UNMOUNTED:
			queue_path_changed(impl, uri, event_type);
			break;
		default:
			break;
	}

	if (NULL != other_uri)
	{
		g_free(other_uri);
	}
	g_free(uri);
}

bool ImageList::ImageListImpl::IsURIInImageList(const std::string& uri, const std::string& src_uri /* = "" */) const
{
	if (uri.empty())
		return false;

	// Check if the file itself is an individually watched file
	if (m_mapFiles.find(uri) != m_mapFiles.end())
		return true;

	GFile* file = g_file_new_for_uri(uri.c_str());
	if (!file)
		return false;

	GFile* parent = g_file_get_parent(file);
	g_object_unref(file);
	if (!parent)
		return false;

	char* parent_uri_c = g_file_get_uri(parent);
	g_object_unref(parent);
	if (!parent_uri_c)
		return false;

	std::string parent_uri(parent_uri_c);
	g_free(parent_uri_c);

	// Check if parent directory is directly monitored in m_mapDirs
	if (m_mapDirs.find(parent_uri) != m_mapDirs.end())
		return true;

	// Check against attributes (roots and recursive folders)
	if (m_pAttributes && !m_pAttributes->IsEmpty())
	{
		const std::list<std::string>& roots = m_pAttributes->GetFolders();
		bool bRecursive = m_pAttributes->GetRecursive();
		const std::set<std::string>& recFolders = m_pAttributes->GetRecursiveFolders();

		for (const auto& root : roots)
		{
			if (parent_uri == root)
				return true;

			if (bRecursive)
			{
				std::string prefix = root;
				if (!prefix.empty() && prefix.back() != '/')
					prefix += '/';
				if (uri.starts_with(prefix))
					return true;
			}
			else if (!recFolders.empty() && recFolders.find(root) != recFolders.end())
			{
				std::string prefix = root;
				if (!prefix.empty() && prefix.back() != '/')
					prefix += '/';
				if (uri.starts_with(prefix))
					return true;
			}
		}
	}

	// If this is an individual file list (no monitored root directories)
	// and src_uri is provided, check if dst remains in the same directory as src
	if (!src_uri.empty() && m_mapDirs.empty())
	{
		GFile* srcFile = g_file_new_for_uri(src_uri.c_str());
		if (srcFile)
		{
			GFile* srcParent = g_file_get_parent(srcFile);
			g_object_unref(srcFile);
			if (srcParent)
			{
				char* src_parent_uri_c = g_file_get_uri(srcParent);
				g_object_unref(srcParent);
				if (src_parent_uri_c)
				{
					bool bSameDir = (parent_uri == src_parent_uri_c);
					g_free(src_parent_uri_c);
					if (bSameDir)
						return true;
				}
			}
		}
	}

	return false;
}

bool ImageList::IsURIInImageList(const std::string& uri, const std::string& src_uri /* = "" */) const
{
	return m_ImageListImplPtr->IsURIInImageList(uri, src_uri);
}

void ImageList::ImageListImpl::ApplyRenames(const std::vector<std::pair<std::string, std::string>>& renames)
{
	if (renames.empty() || m_QuiverFileList.empty())
		return;

	std::unordered_map<std::string, std::string> mapRenames;
	for (const auto& p : renames)
	{
		mapRenames[p.first] = p.second;
	}

	std::unordered_set<std::string> urisToRemove;
	bool bAnyRenamed = false;
	for (auto& f : m_QuiverFileList)
	{
		auto it = mapRenames.find(f.GetURI());
		if (it != mapRenames.end())
		{
			const std::string& dst_uri = it->second;
			if (IsURIInImageList(dst_uri, f.GetURI()))
			{
				auto monItr = m_mapFiles.find(f.GetURI());
				if (monItr != m_mapFiles.end())
				{
					GFileMonitor* mon = monItr->second;
					m_mapFiles.erase(monItr);
					m_mapFiles[dst_uri] = mon;
				}

				f.SetURI(dst_uri.c_str());
				bAnyRenamed = true;
			}
			else
			{
				urisToRemove.insert(f.GetURI());
			}
		}
	}

	if (!urisToRemove.empty())
	{
		for (const auto& uri : urisToRemove)
		{
			auto monItr = m_mapFiles.find(uri);
			if (monItr != m_mapFiles.end())
			{
				if (monItr->second) g_object_unref(monItr->second);
				m_mapFiles.erase(monItr);
			}
		}

		m_QuiverFileList.erase(
			std::remove_if(m_QuiverFileList.begin(), m_QuiverFileList.end(),
				[&urisToRemove](const QuiverFile& item) {
					return urisToRemove.find(item.GetURI()) != urisToRemove.end();
				}),
			m_QuiverFileList.end());

		if (m_iCurrentIndex >= m_QuiverFileList.size())
		{
			m_iCurrentIndex = m_QuiverFileList.empty() ? 0 : m_QuiverFileList.size() - 1;
		}
		bAnyRenamed = true;
	}

	if (bAnyRenamed)
	{
		Sort(true);
		m_pImageList->EmitContentsChangedEvent();
	}
}

struct AsyncRenameData
{
	ImageList::ImageListImpl* impl;
	std::weak_ptr<int> lifetimeToken;
	std::vector<std::pair<std::string, std::string>> renames;
};

static gboolean async_apply_renames_cb(gpointer data)
{
	AsyncRenameData* pData = static_cast<AsyncRenameData*>(data);
	auto token = pData->lifetimeToken.lock();
	if (token)
	{
		pData->impl->ApplyRenames(pData->renames);
	}
	delete pData;
	return G_SOURCE_REMOVE;
}

static const std::thread::id s_MainThreadId = std::this_thread::get_id();

void ImageList::ApplyRenames(const std::vector<std::pair<std::string, std::string>>& renames)
{
	if (std::this_thread::get_id() == s_MainThreadId || g_main_context_is_owner(g_main_context_default()))
	{
		m_ImageListImplPtr->ApplyRenames(renames);
	}
	else
	{
		AsyncRenameData* pData = new AsyncRenameData{
			m_ImageListImplPtr.get(),
			m_ImageListImplPtr->m_pLifetimeToken,
			renames
		};
		g_idle_add(async_apply_renames_cb, pData);
	}
}


ImageList::ImageListImpl::ImageListImpl(ImageList *pImageList)
{
	m_pImageList = pImageList;
	m_pLifetimeToken = std::make_shared<int>(1);
	
	LoadMimeTypes();
	m_SortBy = ImageList::SORT_BY_FILENAME_NATURAL;

	m_bSortAscend = true;
	m_bEnableMonitor = true;
	m_iTimeoutPathChanged = 0;
	m_iCurrentIndex = 0;
	m_uiAsyncLoadGeneration = 0;
	m_uiAsyncSortGeneration = 0;

	m_pAsyncLoadThread = NULL;
	m_bAbortAsyncLoad = false;

	m_pAsyncSortThread = NULL;
	m_bAbortAsyncSort = false;

	m_pAttributes.reset();
}

ImageList::ImageListImpl::~ImageListImpl()
{
	m_pLifetimeToken.reset();
	StopAsyncLoad();
	StopAsyncSort();
	m_bAbortAsyncLoad = true;
	m_bAbortAsyncSort = true;
	Clear();
}

void ImageList::ImageListImpl::StopAsyncLoad()
{
	m_bAbortAsyncLoad = true;
	g_atomic_int_inc(&m_uiAsyncLoadGeneration);
	if (m_pAsyncLoadThread)
	{
		g_thread_join(m_pAsyncLoadThread);
		m_pAsyncLoadThread = NULL;
	}
	m_bAbortAsyncLoad = false;
}

void ImageList::ImageListImpl::StopAsyncSort()
{
	m_bAbortAsyncSort = true;
	g_atomic_int_inc(&m_uiAsyncSortGeneration);
	if (m_pAsyncSortThread)
	{
		g_thread_join(m_pAsyncSortThread);
		m_pAsyncSortThread = NULL;
	}
	m_bAbortAsyncSort = false;
}

void ImageList::StopAsyncLoad()
{
	m_ImageListImplPtr->StopAsyncLoad();
}

void ImageList::StopAsyncSort()
{
	m_ImageListImplPtr->StopAsyncSort();
}

bool ImageList::IsLoading() const
{
	if (!m_ImageListImplPtr)
		return false;
	return m_ImageListImplPtr->IsLoading();
}


void ImageList::ImageListImpl::LoadMimeTypes()
{
	if ( c_setSupportedMimeTypes.empty())
	{
#if HAVE_GDK_PIXBUF
		GSList *formats = gdk_pixbuf_get_formats ();
		GdkPixbufFormat * fmt;
		while ( NULL != formats )
		{
			fmt = (GdkPixbufFormat*)formats->data;
			gchar ** ext_ptr_head = gdk_pixbuf_format_get_mime_types(fmt);
			gchar ** ext_ptr = ext_ptr_head;
			while (NULL != *ext_ptr)
			{
				c_setSupportedMimeTypes.insert(*ext_ptr);
				ext_ptr++;
			}
			g_strfreev(ext_ptr_head);
			formats = g_slist_next(formats);
		}
		g_slist_free (formats);
#else
		static const char* const default_mimes[] = {
			"image/jpeg", "image/png", "image/gif", "image/webp", "image/tiff",
			"image/bmp", "image/svg+xml", "image/x-icon", "image/vnd.microsoft.icon",
			"image/heif", "image/heic", "image/avif", "image/x-tga",
			"image/x-portable-pixmap", "image/x-portable-graymap", "image/x-portable-bitmap",
			"image/x-portable-anymap", "image/x-xbitmap", "image/x-xpixmap",
			"image/x-canon-cr2", "image/x-canon-crw", "image/x-nikon-nef",
			"image/x-sony-arw", "image/x-adobe-dng", "image/x-olympus-orf",
			"image/x-fuji-raf", "image/x-panasonic-rw2", "image/x-pentax-pef",
			NULL
		};
		for (int i = 0; default_mimes[i] != NULL; ++i)
		{
			c_setSupportedMimeTypes.insert(default_mimes[i]);
		}
#endif
	}
}

bool ImageList::ImageListImpl::SetCurrentImage(string uri)
{
	if (!uri.empty())
	{
		QuiverFileList::iterator itr;
		
		QuiverFile f(uri.c_str());
		
		itr = std::find(m_QuiverFileList.begin(),m_QuiverFileList.end(),f);
		if (m_QuiverFileList.end() != itr)
		{
			m_iCurrentIndex = itr - m_QuiverFileList.begin();
			return true;
		}
	}
	return false;
}


void ImageList::ImageListImpl::SetAttributes(const std::list<std::string>* pNewFolders,
	const std::list<std::string>* pMergeExisting, bool bRecursive,
	const std::set<std::string>& recursiveFolders)
{
	std::list<std::string> combined;
	if (NULL != pMergeExisting)
	{
		combined = *pMergeExisting;
	}
	if (NULL != pNewFolders)
	{
		for (std::list<std::string>::const_iterator itr = pNewFolders->begin();
				pNewFolders->end() != itr; ++itr)
		{
			bool bFound = false;
			for (std::list<std::string>::const_iterator it = combined.begin();
					combined.end() != it; ++it)
			{
				if (*it == *itr)
				{
					bFound = true;
					break;
				}
			}
			if (!bFound)
			{
				combined.push_back(*itr);
			}
		}
	}

	/* Content-equal definition: keep the existing object so pointer identity
	 * (shared with e.g. recently-viewed entries) is preserved. */
	if (m_pAttributes && m_pAttributes->Matches(combined, bRecursive, recursiveFolders))
	{
		m_pAttributes->SetFolders(combined);
		m_pAttributes->SetRecursive(bRecursive);
		m_pAttributes->SetRecursiveFolders(recursiveFolders);
		return;
	}

	ImageListAttributesPtr attrs(new ImageListAttributes());
	attrs->SetFolders(combined);
	attrs->SetRecursive(bRecursive);
	attrs->SetRecursiveFolders(recursiveFolders);
	m_pAttributes = attrs;
}

void ImageList::ImageListImpl::Add(const std::list<std::string> *file_list, bool bRecursive/* = false*/)
{
	if (0 == file_list->size())
	{
		return;
	}

	m_bLoadedDefinitionValid = false;

	bool bNewList = true;
	
	string strCurrentURI;
	string strURI;

	if (0 < m_QuiverFileList.size())
	{
		strCurrentURI = m_QuiverFileList[m_iCurrentIndex].GetURI();
		bNewList = false;
	}
	else
	{
		m_iCurrentIndex = 0;
	}
	
	list<string>::const_iterator list_itr;
	for (list_itr = file_list->begin(); file_list->end() != list_itr ; ++list_itr)
	{
		bool bAdded = false;

		GFile* gFile = g_file_new_for_commandline_arg(list_itr->c_str());
		
		if (NULL != gFile)
		{
			char* uri = g_file_get_uri(gFile);
			strURI = uri;
			g_free(uri);

			GFileInfo* info = g_file_query_info(gFile,
				G_FILE_ATTRIBUTE_STANDARD_NAME ","
				G_FILE_ATTRIBUTE_STANDARD_TYPE ","
				G_FILE_ATTRIBUTE_STANDARD_IS_SYMLINK ","
				G_FILE_ATTRIBUTE_STANDARD_IS_HIDDEN ","
				G_FILE_ATTRIBUTE_STANDARD_DISPLAY_NAME ","
				G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE ","
				G_FILE_ATTRIBUTE_STANDARD_SIZE ","
				G_FILE_ATTRIBUTE_STANDARD_ICON ","
				G_FILE_ATTRIBUTE_ACCESS_CAN_READ ","
				G_FILE_ATTRIBUTE_ACCESS_CAN_DELETE ","
				G_FILE_ATTRIBUTE_ACCESS_CAN_WRITE ","
				G_FILE_ATTRIBUTE_ACCESS_CAN_TRASH ","
				G_FILE_ATTRIBUTE_TIME_MODIFIED ","
				G_FILE_ATTRIBUTE_TIME_CREATED,
				G_FILE_QUERY_INFO_NONE,
				NULL,
				NULL);

			if ( NULL != info)
			{
				GFileType type = g_file_info_get_file_type(info);
				if (G_FILE_TYPE_DIRECTORY == type)
				{
					AddDirectory(strURI.c_str(), bRecursive);
				}
				else if (G_FILE_TYPE_REGULAR == type)
				{
					if (bNewList && 1 == file_list->size())
					{
						// special case to load the whole directory if only
						// FIXME: add symlink support?

						// get parent directory, then set the current image to uri
						GFile* parent = g_file_get_parent(gFile);
						if (NULL != parent)
						{
							char* path = g_file_get_uri(parent);
							AddDirectory(path);
							g_free(path);

							strCurrentURI = strURI;

							bAdded = true;
						}
						g_object_unref(parent);
					}
					
					if (!bAdded)
					{
						// regular file
						// check if directory is already in the list,
						// if so, don't add the file
						GFile* parent = g_file_get_parent(gFile);
						char *dir_uri = g_file_get_uri(parent);
						
						PathMonitorMap::iterator itr;
						itr = m_mapDirs.find(dir_uri);
						if (m_mapDirs.end() == itr)
						{
							// directory not in list
							if ( AddFile(strURI.c_str(), info) )
							{
								pair<PathMonitorMap::iterator,bool> p;

								p = m_mapFiles.insert(PathMonitorPair(strURI,NULL)); 
								bAdded = p.second;
								if (bAdded && m_bEnableMonitor)
								{
									p.first->second = g_file_monitor(gFile, G_FILE_MONITOR_NONE, NULL, NULL);
									g_signal_connect(G_OBJECT(p.first->second), "changed", G_CALLBACK(monitor_callback), this);
								}
							}
						}
						
						g_object_unref(parent);
						g_free(dir_uri);
					}
				}
				g_object_unref(info);
			}
			g_object_unref(gFile);
		}
	}

	if (!strCurrentURI.empty())
	{
		SetCurrentImage(strCurrentURI);
	}
	
	/* Record the list definition for the merged result.  When items already
	 * existed the previous folders are kept and the new ones appended. */
	{
		std::list<std::string> existing;
		if (!bNewList && m_pAttributes)
		{
			existing = m_pAttributes->GetFolders();
		}
		if (bNewList && 1 == file_list->size() && !m_mapDirs.empty())
		{
			std::list<std::string> dirs;
			for (PathMonitorMap::const_iterator dIt = m_mapDirs.begin(); dIt != m_mapDirs.end(); ++dIt)
			{
				dirs.push_back(dIt->first);
			}
			SetAttributes(&dirs, NULL, bRecursive);
		}
		else
		{
			SetAttributes(file_list, bNewList ? NULL : &existing, bRecursive);
		}
	}

	// sort - update the current index if the 
	// string is not empty
	Sort(!strCurrentURI.empty());

}

void ImageList::ImageListImpl::SetImageList(const std::list<std::string> *file_list, bool bRecursive /* = false */)
{
	Clear();
	Add(file_list, bRecursive);
}


bool ImageList::ImageListImpl::UpdateImageList(const list<string> *file_list)
{
	// create a set to find the differences
	// remove the ones not in the file_list but in
	// the monitor list, then add the difference of 
	// the other way around
	bool bUpdate = false;
	
	// can't use hash_set here because we need sorted
	// sets for set_difference and hash_sets are not 
	// sorted in the proper fashion
	std::set<string> setNewFiles;
	std::set<string> setOldFiles;

	PathMonitorMap::iterator itr;
	for (itr = m_mapDirs.begin(); m_mapDirs.end() != itr; ++itr)
	{
		setOldFiles.insert(itr->first);
	}
	for (itr = m_mapFiles.begin(); m_mapFiles.end() != itr; ++itr)
	{
		setOldFiles.insert(itr->first);
	}

	list<string>::const_iterator listItr;
	for (listItr = file_list->begin(); file_list->end() != listItr; ++listItr)
	{
		GFile* file = g_file_new_for_commandline_arg(listItr->c_str());
		char* uri = g_file_get_uri(file);
		setNewFiles.insert ( uri );
		g_free(uri);
		g_object_unref(file);
	}
	
	StringSet setInBoth;
	set_intersection(setOldFiles.begin(), setOldFiles.end(), setNewFiles.begin(), setNewFiles.end(), inserter(setInBoth,setInBoth.begin()));

	if (0 == setInBoth.size())
	{
		if (0 < setOldFiles.size())
		{
			bUpdate = true;
		}
	}
	else
	{
		StringSet setOnlyInOld;
		set_difference(setOldFiles.begin(), setOldFiles.end(), setNewFiles.begin(), setNewFiles.end(), inserter(setOnlyInOld,setOnlyInOld.begin()));

		StringSet::iterator setItr;
		if (0 < setOnlyInOld.size())
		{
			bUpdate = true;
		}
	}

	StringSet setOnlyInNew;
	set_difference(setNewFiles.begin(), setNewFiles.end(), setOldFiles.begin(), setOldFiles.end(), inserter(setOnlyInNew,setOnlyInNew.begin()));
	
	list<string> listNew;
	listNew.insert(listNew.begin(),setOnlyInNew.begin(), setOnlyInNew.end());

	if (0 < listNew.size())
	{
		bUpdate = true;
	}

	string strCurrentURI;
	if (0 < m_QuiverFileList.size())
	{
		strCurrentURI = m_QuiverFileList[m_iCurrentIndex].GetURI();
	}

	SetImageList(file_list);

	if (!strCurrentURI.empty())
	{
			SetCurrentImage(strCurrentURI);
	}

	return bUpdate;
}


bool ImageList::ImageListImpl::AddDirectory(const gchar* uri, bool bRecursive /* = false */)
{
	bool bAdded = false;
	pair<PathMonitorMap::iterator,bool> p;
	p = m_mapDirs.insert(PathMonitorPair(uri,NULL));
	bAdded = p.second;

	if (bAdded)
	{
		GFile* dir = g_file_new_for_uri(uri);

		p.first->second = NULL;
		// add directory monitor
		if (m_bEnableMonitor)
		{
			p.first->second = g_file_monitor(dir, G_FILE_MONITOR_NONE, NULL, NULL);
			if (NULL != p.first->second)
			{
				g_signal_connect(G_OBJECT(p.first->second), "changed", G_CALLBACK(monitor_callback), this);

				// remove any file monitor entries that are in this directory
				PathMonitorMap::iterator itr;
				itr = m_mapFiles.begin();
				while (m_mapFiles.end() != itr)
				{
					GFile* file = g_file_new_for_uri(itr->first.c_str());
					GFile* parent = g_file_get_parent(file);

					if (g_file_equal(dir, parent))
					{
						QuiverFile qfile(itr->first.c_str());
						QuiverFileList::iterator qitr = m_QuiverFileList.end();
						qitr = find(m_QuiverFileList.begin(),m_QuiverFileList.end(),qfile);
						m_QuiverFileList.erase(qitr);
						
						if (NULL != itr->second)
						{
							g_object_unref(itr->second);
						}
						m_mapFiles.erase(itr++);
					}
					else
					{
						++itr;
					}
					g_object_unref(file);
					g_object_unref(parent);
				}
			}
		}

		// 
		// now add the directory items to the file list
		GFileEnumerator* enumerator = g_file_enumerate_children(dir,
				G_FILE_ATTRIBUTE_STANDARD_NAME ","
				G_FILE_ATTRIBUTE_STANDARD_TYPE ","
				G_FILE_ATTRIBUTE_STANDARD_IS_SYMLINK ","
				G_FILE_ATTRIBUTE_STANDARD_IS_HIDDEN ","
				G_FILE_ATTRIBUTE_STANDARD_DISPLAY_NAME ","
				G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE ","
				G_FILE_ATTRIBUTE_STANDARD_SIZE ","
				G_FILE_ATTRIBUTE_STANDARD_ICON ","
				G_FILE_ATTRIBUTE_ACCESS_CAN_READ ","
				G_FILE_ATTRIBUTE_ACCESS_CAN_DELETE ","
				G_FILE_ATTRIBUTE_ACCESS_CAN_WRITE ","
				G_FILE_ATTRIBUTE_ACCESS_CAN_TRASH ","
				G_FILE_ATTRIBUTE_TIME_MODIFIED ","
				G_FILE_ATTRIBUTE_TIME_CREATED,
				G_FILE_QUERY_INFO_NONE,
				NULL,
				NULL);

		if ( NULL != enumerator )
		{
			GFileInfo* info = NULL;
			while ( NULL != (info = g_file_enumerator_next_file(enumerator, NULL, NULL)) )
			{
				const char* name = g_file_info_get_name(info);
				GFile* child = g_file_get_child(dir, name);
				GFileType type = g_file_info_get_file_type(info);
				char* child_uri = g_file_get_uri(child);

				if (G_FILE_TYPE_REGULAR == type)
				{
					AddFile(child_uri, info);
				}
				else if (G_FILE_TYPE_DIRECTORY == type)
				{
					if (0 != strcmp(".", name) && 0 != strcmp("..", name))
					{
						if (bRecursive)
						{
							AddDirectory(child_uri, bRecursive);
						}
						else
						{
							AddFile(child_uri, info);
						}
					}
				}

				g_object_unref(info);
				g_object_unref(child);
				g_free(child_uri);
			}

			g_object_unref(enumerator);
		}
		g_object_unref(dir);
	}
	return bAdded;
}



bool ImageList::ImageListImpl::AddFile(const gchar*  uri)
{
	bool bAdded = false;
	GFile* gFile = g_file_new_for_uri(uri);
	GFileInfo* info = g_file_query_info(gFile,
		G_FILE_ATTRIBUTE_STANDARD_NAME ","
		G_FILE_ATTRIBUTE_STANDARD_TYPE ","
		G_FILE_ATTRIBUTE_STANDARD_IS_SYMLINK ","
		G_FILE_ATTRIBUTE_STANDARD_IS_HIDDEN ","
		G_FILE_ATTRIBUTE_STANDARD_DISPLAY_NAME ","
		G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE ","
		G_FILE_ATTRIBUTE_STANDARD_SIZE ","
		G_FILE_ATTRIBUTE_STANDARD_ICON ","
		G_FILE_ATTRIBUTE_ACCESS_CAN_READ ","
		G_FILE_ATTRIBUTE_ACCESS_CAN_DELETE ","
		G_FILE_ATTRIBUTE_ACCESS_CAN_WRITE ","
		G_FILE_ATTRIBUTE_ACCESS_CAN_TRASH ","
		G_FILE_ATTRIBUTE_TIME_MODIFIED ","
		G_FILE_ATTRIBUTE_TIME_CREATED,
		G_FILE_QUERY_INFO_NONE,
		NULL,
		NULL);

	if ( NULL != info )
	{
		bAdded = AddFile(uri,info);
		g_object_unref(info);
	}

	g_object_unref(gFile);
	
	return bAdded;
}

bool ImageList::ImageListImpl::ShouldAddFile(const gchar* uri, GFileInfo *info)
{
	// don't add hidden files.  Some backends (e.g. the gvfs trash mount)
	// don't report standard::is-hidden even when it is requested, and
	// g_file_info_get_is_hidden() would otherwise raise a GLib critical
	// ("GFileInfo created without standard::is-hidden").
	if (g_file_info_has_attribute(info, G_FILE_ATTRIBUTE_STANDARD_IS_HIDDEN)
		&& g_file_info_get_is_hidden(info))
		return false;

	GFileType type = g_file_info_get_file_type(info);
	if (G_FILE_TYPE_DIRECTORY == type)
		return true;

	std::string strURI = uri;

	bool ignore = false;
	for (std::vector<std::string>::iterator itr = ImageList::m_vectIgnorgedExtensions.begin();
			ImageList::m_vectIgnorgedExtensions.end() != itr; ++itr)
	{
		if (boost::iends_with(strURI, *itr))
		{
			ignore = true;
			break;
		}
	}

	if (ignore)
		return false;

	const char* content_type = g_file_info_get_content_type(info);
	if (NULL != content_type)
	{
		gchar* mimetype = g_content_type_get_mime_type(content_type);
		bool bSupported = false;
		if (NULL != mimetype)
		{
			bSupported = (c_setSupportedMimeTypes.end() != c_setSupportedMimeTypes.find(mimetype))
				|| (g_str_has_prefix(mimetype, "video/"))
				|| (0 == strcmp(mimetype, "application/x-matroska"))
				|| (0 == strcmp(mimetype, "application/ogg"))
				|| (0 == strcmp(mimetype, "application/vnd.rn-realmedia"))
				|| (0 == strcmp(mimetype, "application/vnd.ms-asf"))
				|| (0 == strcmp(mimetype, "application/x-ms-wmv"));
			g_free(mimetype);
		}
		if (bSupported)
			return true;
	}

	// Fallback to extension check for video files
	const char* dot = strrchr(uri, '.');
	if (NULL != dot)
	{
		std::string ext = dot;
		std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
		if (ext == ".mp4" || ext == ".mkv" || ext == ".avi" || ext == ".mov" ||
		    ext == ".wmv" || ext == ".flv" || ext == ".webm" || ext == ".ts" ||
		    ext == ".m2ts" || ext == ".mts" || ext == ".vob" || ext == ".ogv" ||
		    ext == ".3gp" || ext == ".rm" || ext == ".rmvb" || ext == ".asf" ||
		    ext == ".divx")
		{
			return true;
		}
	}

	return false;
}

bool ImageList::ImageListImpl::AddFile(const gchar* uri, GFileInfo *info)
{
	bool bAdded = false;

	if (!ShouldAddFile(uri, info))
		return bAdded;

	QuiverFile f(uri, info);
	m_QuiverFileList.push_back(f);
	bAdded = true;

	return bAdded;
}

struct AsyncProgressMsg
{
	std::weak_ptr<int> lifetimeToken;
	ImageList::ImageListImpl* impl;
	gint uiGeneration;
	double fraction;
	int current;
	int total;
	bool isSort;
};

static gboolean async_progress_idle_cb(gpointer data)
{
	AsyncProgressMsg* msg = (AsyncProgressMsg*)data;
	auto token = msg->lifetimeToken.lock();
	if (token)
	{
		ImageList::ImageListImpl* impl = msg->impl;
		if (!msg->isSort)
		{
			if (!impl->m_bAbortAsyncLoad && g_atomic_int_get(&impl->m_uiAsyncLoadGeneration) == msg->uiGeneration)
			{
				impl->m_pImageList->EmitLoadProgress(msg->fraction, msg->current, msg->total);
			}
		}
		else
		{
			if (!impl->m_bAbortAsyncSort && g_atomic_int_get(&impl->m_uiAsyncSortGeneration) == msg->uiGeneration)
			{
				impl->m_pImageList->EmitLoadProgress(msg->fraction, msg->current, msg->total);
			}
		}
	}
	delete msg;
	return G_SOURCE_REMOVE;
}

void ImageList::ImageListImpl::PostAsyncLoadProgress(gint uiGeneration, double fraction, int current, int total)
{
	if (m_bAbortAsyncLoad || g_atomic_int_get(&m_uiAsyncLoadGeneration) != uiGeneration)
		return;

	AsyncProgressMsg* msg = new AsyncProgressMsg{m_pLifetimeToken, this, uiGeneration, fraction, current, total, false};
	g_idle_add(async_progress_idle_cb, msg);
}

void ImageList::ImageListImpl::PostAsyncSortProgress(gint uiGeneration, double fraction, int current, int total)
{
	if (m_bAbortAsyncSort || g_atomic_int_get(&m_uiAsyncSortGeneration) != uiGeneration)
		return;

	AsyncProgressMsg* msg = new AsyncProgressMsg{m_pLifetimeToken, this, uiGeneration, fraction, current, total, true};
	g_idle_add(async_progress_idle_cb, msg);
}

static bool is_folder_in_recursive_set(const std::string& path_or_uri, const char* entry_uri, const std::set<std::string>& recursiveSet)
{
	if (recursiveSet.find(path_or_uri) != recursiveSet.end())
		return true;
	if (entry_uri && recursiveSet.find(entry_uri) != recursiveSet.end())
		return true;

	std::string s1 = path_or_uri;
	if (!s1.empty() && s1.back() == '/') {
		s1.pop_back();
		if (recursiveSet.find(s1) != recursiveSet.end()) return true;
	} else if (!s1.empty()) {
		s1.push_back('/');
		if (recursiveSet.find(s1) != recursiveSet.end()) return true;
	}

	if (entry_uri) {
		std::string s2 = entry_uri;
		if (!s2.empty() && s2.back() == '/') {
			s2.pop_back();
			if (recursiveSet.find(s2) != recursiveSet.end()) return true;
		} else if (!s2.empty()) {
			s2.push_back('/');
			if (recursiveSet.find(s2) != recursiveSet.end()) return true;
		}
	}
	return false;
}

static void EnumerateChildren(ImageList::ImageListImpl* impl, GFile* dir, AsyncFolderLoadData* pData, bool bRecursive)
{
	GFileEnumerator* enumerator = g_file_enumerate_children(dir, szFileInfoAttributes,
			G_FILE_QUERY_INFO_NONE, NULL, NULL);

	if (NULL == enumerator)
		return;

	GFileInfo* info = NULL;
	while (NULL != (info = g_file_enumerator_next_file(enumerator, NULL, NULL)))
	{
		// a newer load has been started, or abort requested, so stop enumerating
		if (impl->m_bAbortAsyncLoad || g_atomic_int_get(&impl->m_uiAsyncLoadGeneration) != pData->uiGeneration)
		{
			g_object_unref(info);
			break;
		}

		const char* name = g_file_info_get_name(info);
		GFile* child = g_file_get_child(dir, name);
		GFileType type = g_file_info_get_file_type(info);
		char* child_uri = g_file_get_uri(child);

		if (G_FILE_TYPE_DIRECTORY == type
			&& (0 == strcmp(".", name) || 0 == strcmp("..", name)))
		{
			g_object_unref(info);
			g_object_unref(child);
			g_free(child_uri);
			continue;
		}

		if (G_FILE_TYPE_DIRECTORY == type)
		{
			if (bRecursive)
			{
				pData->dirs.push_back(child_uri);
				EnumerateChildren(impl, child, pData, bRecursive);
				if (impl->m_bAbortAsyncLoad || g_atomic_int_get(&impl->m_uiAsyncLoadGeneration) != pData->uiGeneration)
				{
					g_object_unref(info);
					g_object_unref(child);
					g_free(child_uri);
					break;
				}
			}
			else if (ImageList::ImageListImpl::ShouldAddFile(child_uri, info))
			{
				pData->quiverFiles.push_back(QuiverFile(child_uri, info));
			}
		}
		else if (ImageList::ImageListImpl::ShouldAddFile(child_uri, info))
		{
			pData->quiverFiles.push_back(QuiverFile(child_uri, info));
		}

		g_object_unref(info);
		g_object_unref(child);
		g_free(child_uri);

		if (!pData->quiverFiles.empty() && (pData->quiverFiles.size() % 50 == 0))
		{
			impl->PostAsyncLoadProgress(pData->uiGeneration, -1.0, (int)pData->quiverFiles.size(), 0);
		}
	}
	g_object_unref(enumerator);
}

gpointer ImageList::ImageListImpl::AsyncFolderLoadThread(gpointer data)
{
	AsyncFolderLoadData* pData = (AsyncFolderLoadData*)data;
	ImageListImpl* impl = pData->impl;

	impl->PostAsyncLoadProgress(pData->uiGeneration, -1.0, 0, 0);

	// a single file argument means load the whole parent directory
	// and select the file, mirroring the synchronous Add() behavior
	bool bSingleFile = false;
	if (1 == pData->folders.size())
	{
		GFile* file = g_file_new_for_commandline_arg(pData->folders.front().c_str());
		GFileInfo* fileInfo = g_file_query_info(file, G_FILE_ATTRIBUTE_STANDARD_TYPE,
				G_FILE_QUERY_INFO_NONE, NULL, NULL);
		if (NULL != fileInfo && G_FILE_TYPE_REGULAR == g_file_info_get_file_type(fileInfo))
		{
			bSingleFile = true;
		}
		if (NULL != fileInfo)
		{
			g_object_unref(fileInfo);
		}
		g_object_unref(file);
	}
	pData->bSingleFile = bSingleFile;

	std::list<std::string>::const_iterator itr;
	for (itr = pData->folders.begin(); pData->folders.end() != itr; ++itr)
	{
		// a newer load has been started, so stop enumerating
		if (impl->m_bAbortAsyncLoad || g_atomic_int_get(&impl->m_uiAsyncLoadGeneration) != pData->uiGeneration)
			break;

		GFile* entry = g_file_new_for_commandline_arg(itr->c_str());
		GFileInfo* entryInfo = g_file_query_info(entry, szFileInfoAttributes,
				G_FILE_QUERY_INFO_NONE, NULL, NULL);

		if (NULL != entryInfo)
		{
			GFileType entryType = g_file_info_get_file_type(entryInfo);

			if (G_FILE_TYPE_DIRECTORY == entryType)
			{
				bool bFolderRecursive = pData->bRecursive;
				if (pData->bHasRecursiveFolders)
				{
					char* entry_uri = g_file_get_uri(entry);
					bFolderRecursive = is_folder_in_recursive_set(*itr, entry_uri, pData->recursiveFolders);
					if (entry_uri)
						g_free(entry_uri);
				}
				EnumerateChildren(impl, entry, pData, bFolderRecursive);
			}
			else if (G_FILE_TYPE_REGULAR == entryType && bSingleFile)
			{
				// load the whole parent directory and select this file
				GFile* parent = g_file_get_parent(entry);
				if (NULL != parent)
				{
					if (pData->strCurrentURI.empty())
					{
						char* file_uri = g_file_get_uri(entry);
						pData->strCurrentURI = file_uri;
						g_free(file_uri);
					}

					EnumerateChildren(impl, parent, pData, false);

					char* parent_uri = g_file_get_uri(parent);
					pData->dirs.push_back(parent_uri);
					g_free(parent_uri);
				}
				g_object_unref(parent);
			}
			else if (G_FILE_TYPE_REGULAR == entryType)
			{
				char* entry_uri = g_file_get_uri(entry);
				if (ShouldAddFile(entry_uri, entryInfo))
				{
					pData->quiverFiles.push_back(QuiverFile(entry_uri, entryInfo));
					pData->files.push_back(entry_uri);
				}
				g_free(entry_uri);
			}
		}

		if (NULL != entryInfo)
		{
			g_object_unref(entryInfo);
		}
		g_object_unref(entry);
	}

	if (!pData->quiverFiles.empty())
	{
		impl->PostAsyncLoadProgress(pData->uiGeneration, -1.0, (int)pData->quiverFiles.size(), 0);
	}

	/* Commit the filenames immediately. Date metadata is resolved later on
	 * the background sort thread so a large folder becomes visible without
	 * waiting for EXIF/container reads. */

	if (!impl->m_bAbortAsyncLoad && g_atomic_int_get(&impl->m_uiAsyncLoadGeneration) == pData->uiGeneration)
	{
		g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, AsyncFolderLoadCommit, pData, [](gpointer d){
			delete (AsyncFolderLoadData*)d;
#ifdef __linux__
			malloc_trim(0);
#endif
		});
	}
	else
	{
		delete pData;
#ifdef __linux__
		malloc_trim(0);
#endif
	}

	return NULL;
}

gboolean ImageList::ImageListImpl::AsyncFolderLoadCommit(gpointer data)
{
	AsyncFolderLoadData* pData = (AsyncFolderLoadData*)data;
	auto token = pData->lifetimeToken.lock();
	if (token)
	{
		ImageListImpl* impl = pData->impl;
		if (!impl->m_bAbortAsyncLoad && g_atomic_int_get(&impl->m_uiAsyncLoadGeneration) == pData->uiGeneration)
		{
			if (impl->m_pAsyncLoadThread)
			{
				g_thread_join(impl->m_pAsyncLoadThread);
				impl->m_pAsyncLoadThread = NULL;
			}
			impl->CommitFolderLoad(pData);
			impl->m_pImageList->EmitContentsChangedEvent();

			if (pData->bSortAfterLoad)
			{
				impl->Sort(ImageList::SORT_BY_DATE, impl->m_bSortAscend,
				           pData->bSortUpdateCurrentIndex, true);
			}
			/* StartAsyncSortByDate reports its own 0.0..1.0 progress. */
			if (NULL == impl->m_pAsyncSortThread)
			{
				impl->m_pImageList->EmitLoadProgress(1.0, 0, 0);
			}
		}
	}

	return FALSE;
}

void ImageList::ImageListImpl::CommitFolderLoad(AsyncFolderLoadData* pData)
{
	Clear();

	m_LoadedFolders = NormalizeFolderSet(pData->folders);
	m_bLoadedRecursive = pData->bRecursive;
	m_LoadedRecursiveFolders = pData->recursiveFolders;
	m_bLoadedDefinitionValid = true;

	if (pData->bSingleFile && !pData->dirs.empty())
	{
		SetAttributes(&(pData->dirs), NULL, pData->bRecursive, pData->recursiveFolders);
	}

	std::list<std::string>::const_iterator itr;
	if (!pData->bSingleFile || pData->dirs.empty())
	{
		for (itr = pData->folders.begin(); pData->folders.end() != itr; ++itr)
		{
			pair<PathMonitorMap::iterator,bool> p = m_mapDirs.insert(PathMonitorPair(*itr,NULL));
			if (p.second && m_bEnableMonitor)
			{
				GFile* dir = g_file_new_for_commandline_arg(itr->c_str());
				p.first->second = g_file_monitor(dir, G_FILE_MONITOR_NONE, NULL, NULL);
				if (NULL != p.first->second)
				{
					g_signal_connect(G_OBJECT(p.first->second), "changed", G_CALLBACK(monitor_callback), this);
				}
				g_object_unref(dir);
			}
		}
	}
	for (itr = pData->dirs.begin(); pData->dirs.end() != itr; ++itr)
	{
		pair<PathMonitorMap::iterator,bool> p = m_mapDirs.insert(PathMonitorPair(*itr,NULL));
		if (p.second && m_bEnableMonitor)
		{
			GFile* dir = g_file_new_for_commandline_arg(itr->c_str());
			p.first->second = g_file_monitor(dir, G_FILE_MONITOR_NONE, NULL, NULL);
			if (NULL != p.first->second)
			{
				g_signal_connect(G_OBJECT(p.first->second), "changed", G_CALLBACK(monitor_callback), this);
			}
			g_object_unref(dir);
		}
	}
	for (itr = pData->files.begin(); pData->files.end() != itr; ++itr)
	{
		pair<PathMonitorMap::iterator,bool> p = m_mapFiles.insert(PathMonitorPair(*itr,NULL));
		if (p.second && m_bEnableMonitor)
		{
			GFile* file = g_file_new_for_commandline_arg(itr->c_str());
			p.first->second = g_file_monitor(file, G_FILE_MONITOR_NONE, NULL, NULL);
			if (NULL != p.first->second)
			{
				g_signal_connect(G_OBJECT(p.first->second), "changed", G_CALLBACK(monitor_callback), this);
			}
			g_object_unref(file);
		}
	}

	m_QuiverFileList.assign(std::make_move_iterator(pData->quiverFiles.begin()),
	                        std::make_move_iterator(pData->quiverFiles.end()));
	pData->quiverFiles.clear();

	m_iCurrentIndex = 0;
	bool bFoundURI = false;
	/* Holding the first index is about the position, not the item: the file
	 * that happens to be first must not drag the selection to wherever it
	 * moved to in the rebuilt list. */
	if (!pData->bHoldFirstIndex && !pData->bSelectFirstItem && !pData->strCurrentURI.empty())
	{
		bFoundURI = SetCurrentImage(pData->strCurrentURI);
	}
	if (0 < m_QuiverFileList.size() && m_iCurrentIndex >= m_QuiverFileList.size())
	{
		m_iCurrentIndex = 0;
	}
	if (0 == m_QuiverFileList.size())
	{
		m_iCurrentIndex = 0;
	}

	if (ImageList::SORT_BY_DATE == m_SortBy)
	{
		/* Show a stable filename order first; the date sort is committed from
		 * the background after the list is visible. */
		SortByFilenameNatural sortby;
		std::sort(m_QuiverFileList.begin(), m_QuiverFileList.end(), sortby);

		if (bFoundURI)
		{
			SetCurrentImage(pData->strCurrentURI);
			pData->bSortUpdateCurrentIndex = true;
		}
		else if (!m_QuiverFileList.empty())
		{
			/* First load, select-first, and hold-first all keep position 0. */
			m_iCurrentIndex = 0;
		}
		pData->bSortAfterLoad = !m_QuiverFileList.empty();
	}
	else
	{
		Sort(bFoundURI);
	}

	// "open this bookmark" semantics: clear the previous selection and
	// land on the first item, matching the bookmark menu (SetImageList ->
	// Clear + Add). The old current URI is not restored, because the
	// bookmark's folders may be unrelated to the previous view.
	if (pData->bSelectFirstItem && 0 < m_QuiverFileList.size())
	{
		m_iCurrentIndex = 0;
	}
}

void ImageList::UpdateImageListAsync(const std::list<std::string> *file_list, bool bRecursive, bool bSelectFirstItem, const std::string& strSelectURI, const std::set<std::string>* pRecursiveFolders, bool bPreserveCurrentIndex /* = false */)
{
	ImageListImpl* impl = m_ImageListImplPtr.get();

	impl->StopAsyncLoad();
	impl->StopAsyncSort();

	/* Record the list definition (folder set + recursive flag + recursive folders) up front, so
	 * GetAttributes() reflects the requested view even while the async load
	 * is still running. */
	std::set<std::string> newRecursiveFolders;
	if (pRecursiveFolders != NULL)
	{
		newRecursiveFolders = *pRecursiveFolders;
	}
	impl->SetAttributes(file_list, NULL, bRecursive, newRecursiveFolders);

	if (0 == file_list->size())
	{
		// discard any in-flight loads
		g_atomic_int_inc(&impl->m_uiAsyncLoadGeneration);

		int iOldSize = impl->m_mapDirs.size() + impl->m_mapFiles.size();
		impl->Clear();
		if (0 != iOldSize)
		{
			EmitContentsChangedEvent();
		}
		EmitLoadProgress(1.0, 0, 0);
		return;
	}

	// skip the load if the requested definition hasn't actually changed
	{
		StringSet setNewFolders = NormalizeFolderSet(*file_list);
		if (impl->m_bLoadedDefinitionValid &&
		    impl->m_LoadedFolders == setNewFolders &&
		    impl->m_bLoadedRecursive == bRecursive &&
		    impl->m_LoadedRecursiveFolders == newRecursiveFolders &&
		    0 < impl->m_QuiverFileList.size())
		{
			if (!strSelectURI.empty())
			{
				int old_index = impl->m_iCurrentIndex;
				if (impl->SetCurrentImage(strSelectURI))
				{
					if ((unsigned int)old_index != impl->m_iCurrentIndex)
					{
						impl->m_pImageList->EmitCurrentIndexChangedEvent(impl->m_iCurrentIndex, old_index);
					}
					EmitLoadProgress(1.0, 0, 0);
					return;
				}
			}
			else
			{
				EmitLoadProgress(1.0, 0, 0);
				return;
			}
		}
	}

	/* Holding the first index means the *position* the user was on, not the
	 * file that occupied it, so there is nothing to reselect afterwards. */
	bool bHoldFirstIndex = bPreserveCurrentIndex && 0 == impl->m_iCurrentIndex;

	// snapshot the current image so it can be reselected after the load
	// (unless the caller wants to land on the first item, like an
	// "open bookmark" action, or the viewer was on the first item already)
	string strCurrentURI = strSelectURI;
	if (strCurrentURI.empty() && 0 < impl->m_QuiverFileList.size() && !bSelectFirstItem && !bHoldFirstIndex)
	{
		strCurrentURI = impl->m_QuiverFileList[impl->m_iCurrentIndex].GetURI();
	}

	gint uiGeneration = g_atomic_int_add(&impl->m_uiAsyncLoadGeneration, 1) + 1;

	AsyncFolderLoadData* pData = new AsyncFolderLoadData();
	pData->lifetimeToken = impl->m_pLifetimeToken;
	pData->impl = impl;
	pData->uiGeneration = uiGeneration;
	pData->strCurrentURI = strCurrentURI;
	pData->folders = *file_list;
	pData->bRecursive = bRecursive;
	pData->bSelectFirstItem = bSelectFirstItem;
	pData->bHoldFirstIndex = bHoldFirstIndex;
	if (pRecursiveFolders != NULL && !pRecursiveFolders->empty())
	{
		pData->bHasRecursiveFolders = true;
		pData->recursiveFolders = *pRecursiveFolders;
	}
	else
	{
		pData->bHasRecursiveFolders = false;
	}

	impl->m_bAbortAsyncLoad = false;
	EmitLoadProgress(-1.0, 0, 0);
	impl->m_pAsyncLoadThread = g_thread_new("quiver-folder-load", ImageList::ImageListImpl::AsyncFolderLoadThread, pData);
}

void ImageList::UpdateImageListAsync(ImageListAttributesPtr attributes, bool bSelectFirstItem, const std::string& strSelectURI)
{
	if (!attributes)
	{
		EmitLoadProgress(1.0, 0, 0);
		return;
	}

	/* Install the attributes object directly so its pointer identity is
	 * preserved for shared holders (recently-viewed entries), then load the
	 * folder set it describes. */
	m_ImageListImplPtr->m_pAttributes = attributes;
	std::list<std::string> folders = attributes->GetFolders();
	std::set<std::string> recursiveFolders = attributes->GetRecursiveFolders();
	UpdateImageListAsync(&folders, attributes->GetRecursive(), bSelectFirstItem, strSelectURI, &recursiveFolders);
}


bool ImageList::ImageListImpl::RemoveMonitor(string uri)
{
	bool bErased = false;
	PathMonitorMap::iterator itr;

	// find the path in the dirs map.
	// if it exists, remove all files in that directory
	itr = m_mapDirs.find(uri);
	if (m_mapDirs.end() != itr)
	{
		QuiverFileList::iterator qitr;
		qitr = m_QuiverFileList.begin();

		GFile* file = g_file_new_for_uri(uri.c_str());

		while (m_QuiverFileList.end() != qitr)
		{
			GFile* qfile = g_file_new_for_uri(qitr->GetURI());
			GFile* parent = g_file_get_parent(qfile);

			if (g_file_equal(file, parent))
			{
				int iIndex = qitr - m_QuiverFileList.begin();
				RemoveFile(iIndex);
			}
			else
			{
				++qitr;
			}
			g_object_unref(parent);
			g_object_unref(qfile);
		}
		g_object_unref(file);
		if (NULL != itr->second)
		{
			g_object_unref(itr->second);
		}
		m_mapDirs.erase(itr);
		bErased = true;
	}
	else
	{
		itr = m_mapFiles.find(uri);
		if (m_mapFiles.end() != itr)
		{
			QuiverFile qfile(itr->first.c_str());
			
			QuiverFileList::iterator qitr = m_QuiverFileList.end();
			qitr = find(m_QuiverFileList.begin(),m_QuiverFileList.end(),qfile);
			if ( m_QuiverFileList.end() != qitr )
			{
				int iIndex = qitr - m_QuiverFileList.begin();
				RemoveFile(iIndex);
			}
			else
			{
				if (NULL != itr->second)
				{
					g_object_unref(itr->second);
				}
				m_mapFiles.erase(itr);
			}

			bErased = true;
		}
	}
		
	return bErased;
}

void ImageList::ImageListImpl::Reload()
{
	string strURI;
	
	if (m_QuiverFileList.size())
	{
		strURI = m_QuiverFileList[m_iCurrentIndex].GetURI();
		//printf("%d: %s\n",iOldIndex,strURI.c_str());
	}
	
	list<string> files;
	PathMonitorMap::iterator itr;
	for (itr = m_mapDirs.begin(); m_mapDirs.end() != itr; ++itr)
	{
		files.push_back(itr->first);
		if (NULL != itr->second)
		{
			g_object_unref(itr->second);
		}
	}
	for (itr = m_mapFiles.begin(); m_mapFiles.end() != itr; ++itr)
	{
		files.push_back(itr->first);
		if (NULL != itr->second)
		{
			g_object_unref(itr->second);
		}
	}
	m_mapDirs.clear();
	m_mapFiles.clear();
	
	Clear();
	
	Add(&files);
	
	if (!strURI.empty())
	{
		SetCurrentImage(strURI);
	}
}

void ImageList::ImageListImpl::Clear()
{
	m_bLoadedDefinitionValid = false;

	PathMonitorMap::iterator itr;
	for (itr = m_mapDirs.begin(); m_mapDirs.end() != itr; ++itr)
	{
		if (NULL != itr->second)
		{
			g_object_unref(itr->second);
		}
	}
	for (itr = m_mapFiles.begin(); m_mapFiles.end() != itr; ++itr)
	{
		if (NULL != itr->second)
		{
			g_object_unref(itr->second);
		}
	}
	
	if (0 != m_iTimeoutPathChanged)
	{
		g_source_remove(m_iTimeoutPathChanged);
		m_iTimeoutPathChanged = 0;
	}
	m_mapMoves.clear();
	m_mapPathChanged.clear();

	m_mapDirs.clear();
	m_mapFiles.clear();
	m_QuiverFileList.clear();
	m_QuiverFileList.shrink_to_fit();
#ifdef __linux__
	malloc_trim(0);
#endif
	m_iCurrentIndex = 0;
}

bool ImageList::ImageListImpl::RemoveFile(unsigned int iIndex)
{
	bool bErased = false;

	QuiverFileList::iterator itr = m_QuiverFileList.begin();
	
	if (iIndex < m_QuiverFileList.size())
	{
		itr += iIndex;
		
		if (m_QuiverFileList.end() != itr)
		{
			PathMonitorMap::iterator path_itr;
			path_itr = m_mapFiles.find(itr->GetURI());
			if (m_mapFiles.end() != path_itr)
			{
				if (NULL != path_itr->second)
				{
					g_object_unref(path_itr->second);
				}
				m_mapFiles.erase(path_itr);
			}
			
			m_QuiverFileList.erase(itr);
			bErased = true;
	
			if (m_iCurrentIndex > iIndex)
			{
				m_iCurrentIndex--;
			}
			else if (m_iCurrentIndex == iIndex)
			{
				m_iCurrentIndex =
					MIN(m_iCurrentIndex,m_QuiverFileList.size()-1);
			}
		}
	}
	return bErased;
}


void ImageList::ImageListImpl::Sort()
{
	Sort(m_SortBy,m_bSortAscend, true);
}

void ImageList::ImageListImpl::Sort(bool bUpdateCurrentIndex)
{
	Sort(m_SortBy, m_bSortAscend, bUpdateCurrentIndex);
}


class SortByFilename
{
public:
	bool operator()(const QuiverFile &a, const QuiverFile &b) const
	{
		if (a.IsFolder() && !b.IsFolder())
			return true;
		else if (!a.IsFolder() && b.IsFolder())
			return false;

		return strnatcasecmp(a.GetFileName().c_str(), b.GetFileName().c_str()) < 0;
	}
};

class SortByDateModified
{
public:

	bool operator()(const QuiverFile &a, const QuiverFile &b) const
	{
		if (a.IsFolder() && !b.IsFolder())
			return true;
		else if (!a.IsFolder() && b.IsFolder())
			return false;

		time_t ta = a.GetTimeT(false);
		time_t tb = b.GetTimeT(false);
		if (ta == tb)
		{
			SortByFilenameNatural byFile;
			return byFile(a,b);
		}
		return ( ta < tb );
	}
};

class SortByDate
{
public:

	bool operator()(const QuiverFile &a, const QuiverFile &b) const
	{
		if (a.IsFolder() && !b.IsFolder())
			return true;
		else if (!a.IsFolder() && b.IsFolder())
			return false;

		time_t ta = a.GetTimeT();
		time_t tb = b.GetTimeT();
		if (ta == tb)
		{
			SortByFilenameNatural byFile;
			return byFile(a,b);
		}
		return ( ta < tb );
	}
};

class SortByFileSize
{
public:

	bool operator()(const QuiverFile &a, const QuiverFile &b) const
	{
		if (a.IsFolder() && !b.IsFolder())
			return true;
		else if (!a.IsFolder() && b.IsFolder())
			return false;

		unsigned long long sa = a.GetFileSize();
		unsigned long long sb = b.GetFileSize();
		if (sa == sb)
		{
			SortByFilenameNatural byFile;
			return byFile(a, b);
		}
		return ( sa < sb );
	}
};

void ImageList::ImageListImpl::Sort(ImageList::SortBy o, bool bSortAscend, bool bUpdateCurrentIndex, bool bAsync)
{
	StopAsyncSort();

	m_SortBy = o;
	m_bSortAscend = bSortAscend;
	
	string strURI;
	if (m_QuiverFileList.size())
	{
		strURI = m_QuiverFileList[m_iCurrentIndex].GetURI();
	}
	
	switch (m_SortBy)
	{
		case ImageList::SORT_BY_FILENAME:
		{
			SortByFilename sortby;
			std::sort(m_QuiverFileList.begin(), m_QuiverFileList.end(), sortby);
			break;
		}
		case ImageList::SORT_BY_FILENAME_NATURAL:
		{
			SortByFilenameNatural sortby;
			std::sort(m_QuiverFileList.begin(), m_QuiverFileList.end(), sortby);
			break;
		}
		case ImageList::SORT_BY_FILE_TYPE:
			//std::sort(m_QuiverFileList.begin(), m_QuiverFileList.end(), SortByFilename());
			break;
		case ImageList::SORT_BY_DATE:
		{
			if (bAsync)
			{
				size_t uncached = 0;
				for (const auto& f : m_QuiverFileList)
				{
					if (!f.IsFolder() && !f.HasCachedTimeT())
					{
						uncached++;
					}
				}
				if (uncached > 0)
				{
					StartAsyncSortByDate(bSortAscend, bUpdateCurrentIndex, strURI);
					return;
				}
			}
			SortByDate sortby;
			std::sort(m_QuiverFileList.begin(), m_QuiverFileList.end(), sortby);
			break;
		}
		case ImageList::SORT_BY_DATE_MODIFIED:
		{
			SortByDateModified sortby;
			std::sort(m_QuiverFileList.begin(), m_QuiverFileList.end(), sortby);
			break;
		}
		case ImageList::SORT_BY_FILE_SIZE:
		{
			SortByFileSize sortby;
			std::sort(m_QuiverFileList.begin(), m_QuiverFileList.end(), sortby);
			break;
		}
		case ImageList::SORT_BY_RANDOM:
		{
			std::random_device rd;
			std::mt19937 g(rd());
			std::shuffle(m_QuiverFileList.begin(), m_QuiverFileList.end(), g);
			break;
		}
		default:
			break;
	}
	
	if (!m_bSortAscend)
	{
		std::reverse(m_QuiverFileList.begin(),m_QuiverFileList.end());
	}
	
	if (bUpdateCurrentIndex)
	{
		if (!strURI.empty())
		{
			SetCurrentImage(strURI);
		}
	}
}

void ImageList::ImageListImpl::StartAsyncSortByDate(bool bSortAscend, bool bUpdateCurrentIndex, const std::string& strURI)
{
	StopAsyncSort();

	gint uiGeneration = g_atomic_int_add(&m_uiAsyncSortGeneration, 1) + 1;
	m_bAbortAsyncSort = false;
	m_pImageList->EmitLoadProgress(0.0, 0, (int)m_QuiverFileList.size());

	AsyncSortData* pData = new AsyncSortData();
	pData->lifetimeToken = m_pLifetimeToken;
	pData->impl = this;
	pData->uiGeneration = uiGeneration;
	pData->files = m_QuiverFileList;
	pData->bSortAscend = bSortAscend;
	pData->bUpdateCurrentIndex = bUpdateCurrentIndex;
	pData->strURI = strURI;

	m_pAsyncSortThread = g_thread_new("quiver-sort-date", AsyncSortThread, pData);
}

gpointer ImageList::ImageListImpl::AsyncSortThread(gpointer data)
{
	AsyncSortData* pData = (AsyncSortData*)data;
	ImageListImpl* impl = pData->impl;

	size_t total = pData->files.size();
	size_t processed = 0;
	for (size_t i = 0; i < total; ++i)
	{
		if (impl->m_bAbortAsyncSort || g_atomic_int_get(&impl->m_uiAsyncSortGeneration) != pData->uiGeneration)
			break;

		pData->files[i].ResolveMetadataForIndex();
		pData->files[i].GetTimeT();
		processed++;
		if (processed % 25 == 0 || processed == total)
		{
			impl->PostAsyncSortProgress(pData->uiGeneration, (double)processed / (double)total, (int)processed, (int)total);
		}
	}

	if (!impl->m_bAbortAsyncSort && g_atomic_int_get(&impl->m_uiAsyncSortGeneration) == pData->uiGeneration)
	{
		g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, AsyncSortCommit, pData, [](gpointer d){ delete (AsyncSortData*)d; });
	}
	else
	{
		delete pData;
	}

	return NULL;
}

gboolean ImageList::ImageListImpl::AsyncSortCommit(gpointer data)
{
	AsyncSortData* pData = (AsyncSortData*)data;
	auto token = pData->lifetimeToken.lock();
	if (token)
	{
		ImageListImpl* impl = pData->impl;
		if (!impl->m_bAbortAsyncSort && g_atomic_int_get(&impl->m_uiAsyncSortGeneration) == pData->uiGeneration)
		{
			if (impl->m_pAsyncSortThread)
			{
				g_thread_join(impl->m_pAsyncSortThread);
				impl->m_pAsyncSortThread = NULL;
			}
			impl->m_QuiverFileList = std::move(pData->files);
			SortByDate sortby;
			std::sort(impl->m_QuiverFileList.begin(), impl->m_QuiverFileList.end(), sortby);
			if (!pData->bSortAscend)
			{
				std::reverse(impl->m_QuiverFileList.begin(), impl->m_QuiverFileList.end());
			}
			if (pData->bUpdateCurrentIndex && !pData->strURI.empty())
			{
				impl->SetCurrentImage(pData->strURI);
			}
			impl->m_pImageList->EmitContentsChangedEvent();
			impl->m_pImageList->EmitLoadProgress(1.0, 0, 0);
		}
	}

	return FALSE;
}



