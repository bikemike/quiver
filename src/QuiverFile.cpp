#include <config.h>

#include <glib.h>

#if HAVE_GDK_PIXBUF
#define GDK_PIXBUF_ENABLE_BACKEND
#include <gdk-pixbuf/gdk-pixbuf-io.h>
#endif
#include <libquiver/quiver-pixbuf-utils.h>

#include <exiv2/exiv2.hpp>
#include <glib/gstdio.h>

#include <string>
#include <string.h>
#include <vector>

#include "QuiverFile.h"
#include "QuiverAvio.h"
#include "QuiverExifIo.h"
#include "Timer.h"
#include "QuiverUtils.h"
#include "QuiverVideoOps.h"
#include "QuiverGps.h"
#include "ImageCache.h"
#include "ImageDecoder.h"
#include "MD5.h"

#include <map>
#include <cmath>
#include <atomic>
#include <mutex>
#include <semaphore>
#include <thread>
#include <boost/algorithm/string.hpp>

#ifdef __linux__
#include <unistd.h>
#endif

extern "C" {
#include <libavformat/avformat.h>
#include <libavutil/dict.h>
}

namespace
{
/* Opt-in accounting for the large-list metadata pass.  Counters are cheap
 * atomics; the formatted report is only produced when QUIVER_MEM_TRACE is
 * set, so normal runs pay nothing beyond the increments. */
std::atomic<long long> g_memLiveImpls{0};
std::atomic<long long> g_memLiveExif{0};
std::atomic<long long> g_memLiveExifOriginal{0};
std::atomic<long long> g_memLiveXmp{0};
std::atomic<long long> g_memLiveIptc{0};
std::atomic<unsigned long long> g_memIndexResolved{0};
bool g_memTraceEnabled = false;
std::once_flag g_memTraceOnce;

// Semaphore to limit concurrent Exiv2 parses (avoid global mutex bottleneck)
// Default to number of hardware threads, but cap at 4 to avoid memory pressure.
static std::counting_semaphore<16> g_exiv2Semaphore(([]() {
    unsigned int n = std::thread::hardware_concurrency();
    if (n == 0) n = 2;
    if (n > 4) n = 4;
    return static_cast<std::ptrdiff_t>(n);
}()));

bool MemTraceEnabled()
{
	std::call_once(g_memTraceOnce, []() {
		const char* value = g_getenv("QUIVER_MEM_TRACE");
		g_memTraceEnabled = value != nullptr && g_strcmp0(value, "0") != 0;
	});
	return g_memTraceEnabled;
}

unsigned long long ResidentKb()
{
#ifdef __linux__
	gchar* contents = nullptr;
	gsize length = 0;
	if (!g_file_get_contents("/proc/self/statm", &contents, &length, nullptr))
		return 0;
	unsigned long long totalPages = 0;
	unsigned long long residentPages = 0;
	const int fields = sscanf(contents, "%llu %llu", &totalPages,
		&residentPages);
	g_free(contents);
	if (fields < 2)
		return 0;
	const long pageSize = sysconf(_SC_PAGESIZE);
	return pageSize > 0
		? residentPages * (unsigned long long)pageSize / 1024ULL : 0;
#else
	return 0;
#endif
}

void TraceIndexMemory(unsigned long long resolved)
{
	if (!MemTraceEnabled())
		return;

	static std::mutex traceMutex;
	std::lock_guard<std::mutex> lock(traceMutex);
	g_printerr("[mem-trace] resolved=%llu rss=%lluKB impls=%lld "
		"exif=%lld original=%lld xmp=%lld iptc=%lld\n",
		resolved, ResidentKb(),
		(long long)g_memLiveImpls.load(std::memory_order_relaxed),
		(long long)g_memLiveExif.load(std::memory_order_relaxed),
		(long long)g_memLiveExifOriginal.load(std::memory_order_relaxed),
		(long long)g_memLiveXmp.load(std::memory_order_relaxed),
		(long long)g_memLiveIptc.load(std::memory_order_relaxed));
}

void MemCounterAdd(std::atomic<long long>& counter, long long delta)
{
	counter.fetch_add(delta, std::memory_order_relaxed);
}
} // namespace

static bool read_png_metadata_and_dimensions(const char* filepath,
                                            std::map<std::string, std::string>& out_meta,
                                            int* out_w, int* out_h)
{
	if (out_w) *out_w = -1;
	if (out_h) *out_h = -1;
	if (!filepath) return false;

	FILE *f = fopen(filepath, "rb");
	if (!f) return false;

	uint8_t sig[8];
	if (fread(sig, 1, 8, f) != 8 || memcmp(sig, "\x89PNG\r\n\x1a\n", 8) != 0)
	{
		fclose(f);
		return false;
	}

	while (true)
	{
		uint8_t len_buf[4];
		if (fread(len_buf, 1, 4, f) != 4) break;
		uint32_t chunk_len = ((uint32_t)len_buf[0] << 24) |
		                     ((uint32_t)len_buf[1] << 16) |
		                     ((uint32_t)len_buf[2] << 8)  |
		                     ((uint32_t)len_buf[3]);

		uint8_t type_buf[4];
		if (fread(type_buf, 1, 4, f) != 4) break;

		if (memcmp(type_buf, "IHDR", 4) == 0 && chunk_len >= 8)
		{
			uint8_t ihdr_data[8];
			if (fread(ihdr_data, 1, 8, f) == 8)
			{
				if (out_w)
					*out_w = (int)(((uint32_t)ihdr_data[0] << 24) | ((uint32_t)ihdr_data[1] << 16) | ((uint32_t)ihdr_data[2] << 8) | (uint32_t)ihdr_data[3]);
				if (out_h)
					*out_h = (int)(((uint32_t)ihdr_data[4] << 24) | ((uint32_t)ihdr_data[5] << 16) | ((uint32_t)ihdr_data[6] << 8) | (uint32_t)ihdr_data[7]);
				fseek(f, (long)(chunk_len - 8 + 4), SEEK_CUR); // skip rest of IHDR + 4 CRC
			}
			else break;
		}
		else if (memcmp(type_buf, "tEXt", 4) == 0 && chunk_len > 0 && chunk_len < 65536)
		{
			std::vector<char> data(chunk_len + 1, 0);
			if (fread(data.data(), 1, chunk_len, f) == chunk_len)
			{
				const char* key = data.data();
				size_t key_len = strlen(key);
				if (key_len < chunk_len)
				{
					const char* val = key + key_len + 1;
					out_meta[std::string(key)] = std::string(val);
				}
				fseek(f, 4, SEEK_CUR); // skip CRC
			}
			else break;
		}
		else if (memcmp(type_buf, "IDAT", 4) == 0 || memcmp(type_buf, "IEND", 4) == 0)
		{
			break;
		}
		else
		{
			if (fseek(f, (long)(chunk_len + 4), SEEK_CUR) != 0) break;
		}
	}

	fclose(f);
	return true;
}

// =================================================================================================
// Implementation
// =================================================================================================
static void thread_save_thumbnail(gpointer data, gpointer user_data);

typedef struct _ThumbnailSize
{
	int size;
	const char* name;
	int max_entries;
} ThumbnailSize;

/* max_entries is a ceiling on cached textures for this bucket, not a
 * reservation: ImageCache stores entries in an unordered_map and grows as
 * items are added, so an untouched bucket costs nothing.  These are sized per
 * bucket rather than by a flat byte budget because entry count is what
 * actually matters - a bucket that is too small evicts entries that are still
 * on screen, which reads as icons re-decoding while scrolling.  The old flat
 * 16 MB per bucket gave the 256 bucket only 64 entries, which cycled
 * constantly: 517 evictions at a 219 s mean age over a 581-item folder.
 * At 4 bytes/pixel the entries below are ~134 MB each if a bucket fills
 * completely; in practice one or two buckets are in use at a time. */
ThumbnailSize ThumbnailSizes[] =
{
	// these must be in order from smallest to largest
		{128,"normal",2048},
		{256,"large",512},
		{512,"x-large",128},
};


class ThumbnailCache
{
public:
	ThumbnailCache()
	{
		for (unsigned int i = 0; i < G_N_ELEMENTS(ThumbnailSizes); i++)
		{
			int n_images = ThumbnailSizes[i].max_entries;
			/* Name the bucket by its edge size, so a per-size counter can be
			 * traced back to the thumbnail size the icon view asked for. */
			char label[32];
			g_snprintf(label, sizeof(label), "thumbnail %d", ThumbnailSizes[i].size);
			m_mapThumbnailCache.insert(std::pair<int,ImageCache*>(ThumbnailSizes[i].size,new ImageCache(n_images, label)));
		}
		
	};

	void Clear()
	{
		std::map<int,ImageCache*>::iterator itr;
		for (itr = m_mapThumbnailCache.begin(); itr != m_mapThumbnailCache.end(); ++itr)
		{
			itr->second->Clear();
		}
	}
	
	~ThumbnailCache()
	{
		std::map<int,ImageCache*>::iterator itr;
		for (itr = m_mapThumbnailCache.begin(); itr != m_mapThumbnailCache.end(); ++itr)
		{
			delete itr->second;
		}
		m_mapThumbnailCache.clear();
	};
	std::map<int,ImageCache*> m_mapThumbnailCache;
};

static std::string ThumbnailCacheKey(const char* uri, int orientation)
{
	std::string key = (NULL != uri) ? uri : "";
	key += '\x1f';
	key += std::to_string(orientation);
	return key;
}

static void RemoveThumbnailCacheTextures(ImageCache* cache, const char* uri)
{
	if (NULL == cache || NULL == uri)
		return;
	for (int orientation = 0; orientation <= 8; ++orientation)
		cache->RemoveTexture(ThumbnailCacheKey(uri, orientation));
}

struct IptcData;
struct DBData;

class QuiverFile::QuiverFileImpl {

public:
// Methods
	
	QuiverFileImpl(const gchar*  uri);
	QuiverFileImpl(const gchar* , GFileInfo *info);
	~QuiverFileImpl();

	void Init(const gchar *uri, GFileInfo *info);
	void Reload();
	void SetURI(const gchar* new_uri);
	static QuiverFile CreateCopy(const QuiverFile& src, const gchar* dst_uri);
	
	const char* GetMimeType();
	GFileInfo* GetFileInfo();
	std::string GetFileName() const;
	std::string GetURIString() const;
	
	int GetWidth();
	int GetHeight();
	
	void GetVideoDimensions(gint *width, gint *height);

	std::string GetFilePath() const;

	void LoadExifData(bool keepOriginal = false);
	void ReleaseMetadataIfNotModified();
	int GetOrientation();
	bool SetOrientation(int iOrientation);
	time_t GetTimeT(bool fromExif = true);
	bool HasCachedTimeT() const;
	bool HasDateMetadata() const;
	bool IsDateMetadataResolved() const;
	bool ResolveMetadataTimeT();
	bool HasCachedDateTaken() const;
	bool GetCachedDateTaken(time_t& outTime) const;
	bool ResolveMetadataForIndex();
	bool IsMetadataResolvedForIndex() const;

	bool ResolveGps();
	bool GetGPSCoordinates(double& outLat, double& outLon, bool& outHasAlt, double& outAlt);
	bool HasCachedGPS() const;
	bool GetCachedGPSCoordinates(double& outLat, double& outLon, bool& outHasAlt, double& outAlt) const;
	
	std::shared_ptr<Exiv2::ExifData> GetExifData(bool keepOriginal = false);
	std::shared_ptr<const Exiv2::ExifData> GetExifDataOriginal();
	std::shared_ptr<const Exiv2::XmpData> GetXmpData();
	std::shared_ptr<const Exiv2::IptcData> GetIptcData();
	bool SetExifData(std::shared_ptr<Exiv2::ExifData> pExifData);
	GdkTexture* GetExifThumbnailTexture();
	
	bool HasThumbnail(int iSize) ;
	/* Largest cached thumbnail in a bucket at or below the one @iSize resolves
	 * to; NULL if none.  Never generates - see the note on the public method. */
	GdkTexture* GetCachedThumbnailAtMost(int iSize = 0);
	GdkTexture* GetThumbnailTexture(int iSize = 0,
		QuiverVideoOps::VideoAbortFn abort_fn = NULL,
		gpointer abort_data = NULL);
	void SaveThumbnail(GdkTexture* texture, const char* uri, const char* path, time_t mtime, gint64 size, int width, int height, int orientation);

#if HAVE_GDK_PIXBUF
	GdkPixbuf* GetExifThumbnail();
	GdkPixbuf* GetThumbnail(int iSize = 0,
		QuiverVideoOps::VideoAbortFn abort_fn = NULL,
		gpointer abort_data = NULL);
	void SaveThumbnail(GdkPixbuf* pixbuf, const char* uri, const char* path, time_t mtime, gint64 size, int width, int height, int orientation);
#endif
	
	bool Modified() const;
	bool IsSaving() const;
	void SetSaving(bool bSaving);
	bool IsVideo();
	bool IsFolder() const;

	/* Size from the info enumeration already handed us, or -1 when unknown.
	 *
	 * Reads m_pGFileInfo directly instead of going through GetFileInfo(),
	 * which would re-run g_file_query_info() whenever the eager query in the
	 * constructor came back empty.  That is exactly the trash:// case, and
	 * running it here - on the thumbnail worker thread - crashed inside
	 * libgvfs.  Same reasoning as IsFolder(): never query from a predicate the
	 * worker or a sort comparator can reach. */
	goffset KnownSize() const
	{
		return m_pGFileInfo ? g_file_info_get_size(m_pGFileInfo) : (goffset)-1;
	}
	
// Internal methods (assume m_MetadataMutex is already held)
private:
    void LoadExifDataInternal(bool keepOriginal);
    void ReleaseMetadataIfNotModifiedInternal();
    int GetOrientationInternal();
    bool ResolveMetadataTimeTInternal();
    bool ResolveMetadataForIndexInternal();
    std::shared_ptr<Exiv2::ExifData> GetExifDataInternal(bool keepOriginal);
    std::shared_ptr<const Exiv2::ExifData> GetExifDataOriginalInternal();
    std::shared_ptr<const Exiv2::XmpData> GetXmpDataInternal();
    std::shared_ptr<const Exiv2::IptcData> GetIptcDataInternal();
    int GetOrientationInternal() const;
    bool HasDateMetadataInternal() const;
    time_t GetTimeTInternal(bool fromExif);
    bool GetCachedDateTakenInternal(time_t& outTime) const;
    GFileInfo* GetFileInfoInternal();
    const char* GetMimeTypeInternal();
    bool IsVideoInternal();
    bool SetExifDataInternal(std::shared_ptr<Exiv2::ExifData> pExifData);

public:
// variables
	gchar* m_szURI;
	gchar* m_szMimeType;
	GFileInfo* m_pGFileInfo;
 	
 	std::shared_ptr<Exiv2::ExifData> m_ExifData;
 	std::shared_ptr<Exiv2::ExifData> m_ExifDataOriginal;
	/* Track whether embedded EXIF thumbnail exists so a file with none does
	 * not retry on every call. */
	bool m_bExifThumbTried;
	bool m_bHasExifThumb;

	/* XMP and IPTC come out of the same readMetadata() as the EXIF, and are
	 * kept here so the property view does not parse the file again for each
	 * of them.  A file with a MakerNote Exiv2 walks slowly, and that parse is
	 * on the GUI thread, so repeating it is what makes the panel stall. */
	std::shared_ptr<const Exiv2::XmpData> m_XmpData;
	std::shared_ptr<const Exiv2::IptcData> m_IptcData;

	mutable std::mutex m_MetadataMutex;
 	
	IptcData* m_pIPTCData;
	DBData* m_pDBData;
	
	// if load has been tried, set the flags accordingly
	QuiverDataFlags m_fDataLoaded;
	
	// if the load of data is attempted, and the
	// data actually exists set this flag accordingly
	QuiverDataFlags m_fDataExists;

	// indicates if the data has been modified or not
	QuiverDataFlags m_fDataModified;
	
	int m_iWidth;
	int m_iHeight;
	int m_iOrientation;

	double m_dLoadTimeSeconds;
	guint64 m_nReloadGeneration = 0;
	guint64 m_nThumbnailOrientationGeneration = 0;
	
	static ThumbnailCache c_ThumbnailCache;
	std::map<int,bool> m_mapThumbnailExists;

	static boost::shared_ptr<GThreadPool> c_ThreadPoolPtr;

	bool m_bThumbloadFail;
	std::atomic<bool> m_bSaving{false};
	time_t m_cachedTimeT = 0;
	time_t m_cachedMtime = 0;
	time_t m_cachedMetadataTimeT = 0;
	std::atomic<bool> m_bMetadataDateResolved{false};

	/* Cached GPS result.  ResolveGps() serialises its scan with m_GpsMutex;
	 * m_bGpsResolved is atomic so metadata edits can invalidate the cache
	 * without taking that mutex (and without lock-order inversion against the
	 * metadata mutex).
	 *
	 * Lock ordering (to avoid deadlock):
	 *   1. m_GpsMutex - acquired first when both locks are needed
	 *   2. m_MetadataMutex - acquired second, e.g. ResolveGps() reading EXIF
	 *
	 * Never acquire m_GpsMutex while holding m_MetadataMutex.  Metadata edits
	 * only clear the atomic resolved flag, so they do not need m_GpsMutex.
	 */
	mutable std::mutex m_GpsMutex;
	mutable std::atomic<bool> m_bGpsResolved{false};
	mutable bool m_bHasGps = false;
	mutable double m_dGpsLat = 0.0;
	mutable double m_dGpsLon = 0.0;
	mutable bool m_bGpsHasAlt = false;
	mutable double m_dGpsAlt = 0.0;
};

/* Serialises access to c_ThreadPoolPtr.  SaveThumbnail() and
 * FlushThumbnailThreadPool() must use the same lock; otherwise a save can
 * race the reset and push into a pool that is already being freed. */
static GMutex g_thumbnailPoolMutex = { 0 };

class ThreadPoolDestructor
{
public:
	void operator()(GThreadPool *thread_pool)
	{
		/* immediate=FALSE drains queued saves; wait=TRUE waits for the
		 * worker that is currently running. */
		g_thread_pool_free(thread_pool, FALSE, TRUE);
	}
};

// Flush the thumbnail save thread pool, waiting for all pending saves to complete.
// Call this on application shutdown to ensure no thumbnails are lost.
void QuiverFile::FlushThumbnailThreadPool()
{
	g_mutex_lock(&g_thumbnailPoolMutex);
	/* The deleter drains the pool.  Do not call g_thread_pool_free() here as
	 * well: resetting the shared_ptr would then free the same pool twice. */
	QuiverFileImpl::c_ThreadPoolPtr.reset();
	g_mutex_unlock(&g_thumbnailPoolMutex);
}

class ThumbnailSaveThreadData
{
public:
	ThumbnailSaveThreadData(GdkTexture* texture, const char* uri, const char* path, time_t mtime, gint64 size, int width, int height, int orientation)
	{
		m_pTexture = texture ? (GdkTexture*)g_object_ref(texture) : NULL;
		m_strURI = uri;
		m_strPath = path;
		m_mtime = mtime;
		m_iSize = size;
		m_iWidth = width;
		m_iHeight = height;
		m_iOrientation = orientation;
	}
#if HAVE_GDK_PIXBUF
	ThumbnailSaveThreadData(GdkPixbuf* pixbuf, const char* uri, const char* path, time_t mtime, gint64 size, int width, int height, int orientation)
	{
		m_pTexture = QuiverUtils::PixbufToTexture(pixbuf);
		m_strURI = uri;
		m_strPath = path;
		m_mtime = mtime;
		m_iSize = size;
		m_iWidth = width;
		m_iHeight = height;
		m_iOrientation = orientation;
	}
#endif
	~ThumbnailSaveThreadData()
	{
		if (m_pTexture)
		{
			g_object_unref(m_pTexture);
			m_pTexture = NULL;
		}
	}
	GdkTexture* m_pTexture;
	std::string m_strURI;
	std::string m_strPath;
	time_t m_mtime;
	gint64 m_iSize;
   	int m_iWidth;
   	int m_iHeight;
   	int m_iOrientation;
};

boost::shared_ptr<GThreadPool> QuiverFile::QuiverFileImpl::c_ThreadPoolPtr;

static void GetImageDimensions(const gchar *uri, const gchar* mimetype, gint *width, gint *height, goffset known_size = -1);
gchar* quiver_thumbnail_path_for_uri(const char* uri, const char* szSize);
static gchar* quiver_thumbnail_path_for_uri_legacy(const char* uri, const char* szSize);
static gchar* quiver_thumbnail_fail_path_for_uri(const char* uri, const char* size_name);
static gchar* quiver_thumbnail_hash_filename(const char* uri);
static void quiver_thumbnail_write_fail_marker(const char* uri, const char* size_name, time_t mtime);
static gboolean quiver_thumbnail_fail_marker_valid(const char* uri, const char* size_name, time_t mtime);


ThumbnailCache QuiverFile::QuiverFileImpl::c_ThumbnailCache;

QuiverFile::QuiverFileImpl::QuiverFileImpl(const gchar * uri)
{
	MemCounterAdd(g_memLiveImpls, 1);
	// get the file info
	Init(uri, NULL);
}

QuiverFile::QuiverFileImpl::QuiverFileImpl(const gchar *uri, GFileInfo *info)
{
	MemCounterAdd(g_memLiveImpls, 1);
	Init(uri, info);
}

void QuiverFile::QuiverFileImpl::Init(const gchar *uri, GFileInfo *info)
{
	m_bThumbloadFail = false;
	m_bExifThumbTried = false;
	m_bHasExifThumb = false;

	//m_szURI = (gchar*)malloc (sizeof(gchar) * strlen(uri) + 1 );
	if (NULL != uri)
	{
		m_szURI = new gchar [ strlen(uri) + 1 ];
		g_stpcpy(m_szURI,uri);
	}
	else
	{
		m_szURI = NULL;
	}

	m_pGFileInfo = info;

	m_fDataLoaded = QUIVER_FILE_DATA_NONE;
	m_fDataExists = QUIVER_FILE_DATA_NONE;
	
	if (NULL != m_pGFileInfo)
	{
		g_object_ref(m_pGFileInfo);
		m_fDataExists = (QuiverDataFlags)(m_fDataExists | QUIVER_FILE_DATA_INFO);
		m_fDataLoaded = (QuiverDataFlags)(m_fDataLoaded | QUIVER_FILE_DATA_INFO);
	}
	else
	{
		GetFileInfo();
	}
	
	m_szMimeType = NULL;

	m_pIPTCData = NULL;

	m_iWidth = -1;
	m_iHeight = -1;
	
	m_iOrientation = 0;
	
	m_fDataModified = QUIVER_FILE_DATA_NONE;
	m_bSaving.store(false);
	
	m_dLoadTimeSeconds = -1;

	m_cachedTimeT = 0;
	m_cachedMtime = 0;
	m_cachedMetadataTimeT = 0;
	m_bMetadataDateResolved.store(false);

	{
		std::lock_guard<std::mutex> lock(m_GpsMutex);
		m_bGpsResolved.store(false);
		m_bHasGps = false;
		m_dGpsLat = 0.0;
		m_dGpsLon = 0.0;
		m_bGpsHasAlt = false;
		m_dGpsAlt = 0.0;
	}
}

const char* QuiverFile::QuiverFileImpl::GetMimeType()
{
    std::lock_guard<std::mutex> lock(m_MetadataMutex);
    return GetMimeTypeInternal();
}

const char* QuiverFile::QuiverFileImpl::GetMimeTypeInternal()
{
    if (NULL == m_szMimeType)
    {
        GFileInfo *pInfo = GetFileInfoInternal();

        if (NULL != pInfo)
        {
            const char* pContentType = g_file_info_get_content_type(pInfo);
            m_szMimeType = g_content_type_get_mime_type(pContentType);
        }
    }

    return m_szMimeType;
}

bool QuiverFile::QuiverFileImpl::IsVideo()
{
    std::lock_guard<std::mutex> lock(m_MetadataMutex);
    return IsVideoInternal();
}

bool QuiverFile::QuiverFileImpl::IsVideoInternal()
{
    const char* mime = GetMimeTypeInternal();
    if (NULL != mime)
    {
        if (g_str_has_prefix(mime, "video/"))
            return true;
        if (0 == strcmp(mime, "application/x-matroska") ||
            0 == strcmp(mime, "application/ogg") ||
            0 == strcmp(mime, "application/vnd.rn-realmedia") ||
            0 == strcmp(mime, "application/vnd.ms-asf") ||
            0 == strcmp(mime, "application/x-ms-wmv"))
        {
            return true;
        }
    }

    if (NULL != m_szURI)
    {
        const char* dot = strrchr(m_szURI, '.');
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
    }

    return false;
}

std::string QuiverFile::QuiverFileImpl::GetFileName() const
{
	/* GetFileName() goes through the GFile so the name is percent-decoded;
	 * see the note on QuiverUtils::GetDisplayBasename. */
	return QuiverUtils::GetDisplayBasename(m_szURI);
}

GFileInfo* QuiverFile::QuiverFileImpl::GetFileInfo()
{
	std::lock_guard<std::mutex> lock(m_MetadataMutex);
	return GetFileInfoInternal();
}

GFileInfo* QuiverFile::QuiverFileImpl::GetFileInfoInternal()
{
	GFileInfo* gFileInfo = NULL;

	if ((m_fDataExists & QUIVER_FILE_DATA_INFO) && m_pGFileInfo)
	{
		gFileInfo = m_pGFileInfo;
	}
	
	if (!(m_fDataLoaded & QUIVER_FILE_DATA_INFO) && NULL != m_szURI && NULL == m_pGFileInfo)
	{
		GFile* file = g_file_new_for_uri(m_szURI);
		gFileInfo = g_file_query_info(file,
			G_FILE_ATTRIBUTE_STANDARD_TYPE ","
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
		g_object_unref(file);

		if (NULL != gFileInfo)
		{
			m_pGFileInfo = gFileInfo;
			
			m_fDataExists = (QuiverDataFlags)(m_fDataExists | QUIVER_FILE_DATA_INFO);
			m_fDataLoaded = (QuiverDataFlags)(m_fDataLoaded | QUIVER_FILE_DATA_INFO);
		}
	}
	
	return gFileInfo;
}

QuiverFile::QuiverFileImpl::~QuiverFileImpl()
{
	if (m_ExifData)
		MemCounterAdd(g_memLiveExif, -1);
	if (m_ExifDataOriginal)
		MemCounterAdd(g_memLiveExifOriginal, -1);
	if (m_XmpData)
		MemCounterAdd(g_memLiveXmp, -1);
	if (m_IptcData)
		MemCounterAdd(g_memLiveIptc, -1);
	MemCounterAdd(g_memLiveImpls, -1);

	if (m_pGFileInfo != NULL)
	{
		g_object_unref(m_pGFileInfo);
	}
	
	if (NULL != m_szURI)
	{
		delete [] m_szURI;
	}

	if (NULL != m_szMimeType)
	{
		g_free(m_szMimeType);
	}
}

GdkTexture * QuiverFile::QuiverFileImpl::GetExifThumbnailTexture()
{
    std::lock_guard<std::mutex> lock(m_MetadataMutex);

    if (IsVideoInternal() || (m_bExifThumbTried && !m_bHasExifThumb))
    {
        return NULL;
    }

	GdkTexture *thumb_texture = NULL;
	bool bWasExifLoaded = (m_fDataLoaded & QUIVER_FILE_DATA_EXIF) != 0;
	LoadExifDataInternal(false);

	if (m_fDataExists & QUIVER_FILE_DATA_EXIF && NULL != m_ExifData.get())
	{
		try
		{
			Exiv2::DataBuf buf = Exiv2::ExifThumbC(*m_ExifData).copy();

#if EXIV2_TEST_VERSION(0,28,0)
			if (0 < buf.size())
			{
				GBytes *bytes = g_bytes_new_static(buf.c_data(), buf.size());
				thumb_texture = ImageDecoder::DecodeBytesTexture(bytes);
				g_bytes_unref(bytes);
			}
#else
			if (0 < buf.size_)
			{
				GBytes *bytes = g_bytes_new_static(buf.pData_, buf.size_);
				thumb_texture = ImageDecoder::DecodeBytesTexture(bytes);
				g_bytes_unref(bytes);
			}
#endif
		}
		catch (...)
		{
			thumb_texture = NULL;
		}
	}

	if (!bWasExifLoaded)
	{
		ReleaseMetadataIfNotModifiedInternal();
	}

	m_bExifThumbTried = true;
	m_bHasExifThumb = (thumb_texture != NULL);

	return thumb_texture;
}

#if HAVE_GDK_PIXBUF
static void pixbuf_data_destroy(guint8 *pixels, gpointer data)
{
	(void)pixels;
	g_free(data);
}

static GdkPixbuf *texture_to_pixbuf(GdkTexture *tex)
{
	if (!tex) return NULL;
	gint w = gdk_texture_get_width(tex);
	gint h = gdk_texture_get_height(tex);
	gsize stride = (gsize)w * 4;
	guint8 *data = (guint8 *)g_malloc(stride * h);
	gdk_texture_download(tex, data, stride);
	return gdk_pixbuf_new_from_data(data, GDK_COLORSPACE_RGB, TRUE, 8, w, h,
		stride, pixbuf_data_destroy, data);
}
#endif

#if HAVE_GDK_PIXBUF
GdkPixbuf * QuiverFile::QuiverFileImpl::GetExifThumbnail()
{
	GdkTexture *tex = GetExifThumbnailTexture();
	if (!tex) return NULL;
	GdkPixbuf *pb = texture_to_pixbuf(tex);
	g_object_unref(tex);
	return pb;
}
#endif

bool QuiverFile::QuiverFileImpl::HasThumbnail(int iSize)
{
	std::lock_guard<std::mutex> lock(m_MetadataMutex);
	bool bExists = false;
	ThumbnailSize* thumbSize = NULL;
	
	unsigned int n_elements = G_N_ELEMENTS(ThumbnailSizes);
	for (unsigned int i = 0 ; i < n_elements; i++)
	{
		if (iSize <= ThumbnailSizes[i].size || i == n_elements - 1 )
		{
			thumbSize = &ThumbnailSizes[i];
			break;
		}
	}
	
	if (m_mapThumbnailExists.end() == m_mapThumbnailExists.find(thumbSize->size))
	{
		gchar * thumb_path ;
		thumb_path = quiver_thumbnail_path_for_uri(m_szURI,thumbSize->name);
		
		struct stat s = {};
		if (0 == g_stat(thumb_path,&s))
		{
			bExists = true;
		}
		g_free(thumb_path);
	}
	else
	{
		bExists = m_mapThumbnailExists[thumbSize->size];
	}
	m_mapThumbnailExists[thumbSize->size] = bExists;
		
	return bExists;
}

GdkTexture * QuiverFile::QuiverFileImpl::GetCachedThumbnailAtMost(int iSize)
{
	if (IsFolder())
		return NULL;

	/* Round up to the bucket GetThumbnailTexture() would pick, then consider that
	 * bucket and everything smaller.  Testing buckets against iSize directly gets
	 * this backwards for the common case of a cell below the smallest bucket: a
	 * 40px cell still gets a 128 thumbnail, so 128 is the one to look for, but
	 * "bucket <= 40" matches nothing and the cell never gets a fallback. */
	const ThumbnailSize *target = NULL;
	const unsigned int n_elements = G_N_ELEMENTS(ThumbnailSizes);
	for (unsigned int i = 0; i < n_elements; i++)
	{
		if (iSize <= (int)ThumbnailSizes[i].size || i == n_elements - 1)
		{
			target = &ThumbnailSizes[i];
			break;
		}
	}

	const std::string uri = GetURIString();
	const int orientation = GetOrientation();
	GdkTexture *best = NULL;
	for (unsigned int i = 0; i < n_elements; i++)
	{
		if (ThumbnailSizes[i].size > target->size)
			break;

		GdkTexture *tex = c_ThumbnailCache.m_mapThumbnailCache[ThumbnailSizes[i].size]->GetTexture(
			ThumbnailCacheKey(uri.c_str(), orientation));
		if (NULL == tex)
		{
			/* Trust the disk only when the file is actually there.  HasThumbnail()
			 * also answers true from m_mapThumbnailExists, which outlives an
			 * evicted cache entry, and asking GetThumbnailTexture() in that state
			 * finds nothing and decodes - the one thing this must not do. */
			gchar *path = quiver_thumbnail_path_for_uri(uri.c_str(), ThumbnailSizes[i].name);
			struct stat s = {};
			gboolean exists = (0 == g_stat(path, &s));
			g_free(path);
			if (!exists)
				continue;

			tex = GetThumbnailTexture(ThumbnailSizes[i].size);
		}
		if (NULL == tex)
			continue;

		/* Ascending order, so a later (larger) bucket replaces what we held. */
		if (NULL != best)
			g_object_unref(best);
		best = tex;
	}

	return best;
}

GdkTexture * QuiverFile::QuiverFileImpl::GetThumbnailTexture(int iSize /* = 0 */,
	QuiverVideoOps::VideoAbortFn abort_fn /* = NULL */,
	gpointer abort_data /* = NULL */)
{
	/* Only folders are unconditionally un-thumbnailable.  An earlier version
	 * also bailed on m_bThumbloadFail, which latched for the lifetime of this
	 * object: once a thumbnail failed, a file replaced on disk was never
	 * retried in that session even though its mtime had changed.  The failure
	 * marker below already encodes "this exact file failed", keyed by mtime, so
	 * the marker governs retries whenever there is an mtime to key it on.  With
	 * no mtime there is nothing to write, so the flag is the only thing standing
	 * between a failure and a retry on every repaint.
	 */
	std::string uri;
	std::string filepath;
	std::string mimeType;
	gboolean bHaveFileInfo = FALSE;
	gint64 fileMtime = 0;
	goffset fileSize = -1;
	bool bVideo = false;
	bool bExifLoaded = false;
	bool bThumbloadFail = false;
	guint64 generation = 0;
	guint64 orientationGeneration = 0;
	int width = -1;
	int height = -1;
	int orientation = 1;

{
        std::lock_guard<std::mutex> lock(m_MetadataMutex);
        if (IsFolder())
            return NULL;

        GFileInfo* gFileInfo = GetFileInfoInternal();
        if (NULL != gFileInfo)
        {
            bHaveFileInfo = TRUE;
            fileSize = g_file_info_get_size(gFileInfo);
            GDateTime* datetime = g_file_info_get_modification_date_time(gFileInfo);
            if (NULL != datetime)
            {
                fileMtime = g_date_time_to_unix(datetime);
                g_date_time_unref(datetime);
            }
        }
        if (NULL != m_szURI)
        {
            uri = m_szURI;
        }
        filepath = GetFilePath();
        const char* mime = GetMimeTypeInternal();
        if (NULL != mime)
        {
            mimeType = mime;
        }
        bVideo = IsVideoInternal();
        bExifLoaded = (0 != (m_fDataLoaded & QUIVER_FILE_DATA_EXIF));
        bThumbloadFail = m_bThumbloadFail;
        generation = m_nReloadGeneration;
        orientationGeneration = m_nThumbnailOrientationGeneration;
        width = m_iWidth;
        height = m_iHeight;
        const bool orientationWasUnknown = (0 == m_iOrientation);
        orientation = GetOrientationInternal();
        if (orientationWasUnknown && 0 != orientation && !bExifLoaded)
        {
            /* GetOrientationInternal() may release the EXIF snapshot after
             * reading it; the resolved value is still authoritative for
             * deciding whether a cached PNG was written for this orientation. */
            bExifLoaded = true;
        }
    }

	const char* uriPtr = uri.c_str();
	const char* mimePtr = mimeType.empty() ? NULL : mimeType.c_str();
	auto is_current_locked = [this, &uri, generation, orientationGeneration]() {
		return m_nReloadGeneration == generation &&
			m_nThumbnailOrientationGeneration == orientationGeneration &&
			NULL != m_szURI && 0 == g_strcmp0(m_szURI, uri.c_str());
	};
	auto is_current = [this, &is_current_locked]() {
		std::lock_guard<std::mutex> lock(m_MetadataMutex);
		return is_current_locked();
	};
	auto set_dimensions = [this, &uri, generation](int w, int h) {
		if (w <= 0 || h <= 0)
			return;
		std::lock_guard<std::mutex> lock(m_MetadataMutex);
		if (m_nReloadGeneration != generation || NULL == m_szURI ||
			0 != g_strcmp0(m_szURI, uri.c_str()))
			return;
		m_iWidth = w;
		m_iHeight = h;
	};
	auto fill_unknown_dimensions = [this, &uri, generation](int w, int h) {
		if (w <= 0 || h <= 0)
			return;
		std::lock_guard<std::mutex> lock(m_MetadataMutex);
		if (m_nReloadGeneration != generation || NULL == m_szURI ||
			0 != g_strcmp0(m_szURI, uri.c_str()))
			return;
		if (-1 == m_iWidth)
			m_iWidth = w;
		if (-1 == m_iHeight)
			m_iHeight = h;
	};
	auto fill_unknown_orientation = [this, &uri, generation](int value) {
		if (value < 1 || value > 8)
			return;
		std::lock_guard<std::mutex> lock(m_MetadataMutex);
		if (m_nReloadGeneration != generation || NULL == m_szURI ||
			0 != g_strcmp0(m_szURI, uri.c_str()))
			return;
		if (0 == m_iOrientation)
			m_iOrientation = value;
	};
	gboolean save_thumbnail_to_cache = TRUE;
	GdkTexture * thumb_texture = NULL;

	ThumbnailSize* thumbSize = NULL;
	unsigned int n_elements = G_N_ELEMENTS(ThumbnailSizes);
	for (unsigned int i = 0 ; i < n_elements; i++)
	{
		if (iSize <= ThumbnailSizes[i].size || i == n_elements - 1 )
		{
			thumbSize = &ThumbnailSizes[i];
			break;
		}
	}
	thumb_texture = c_ThumbnailCache.m_mapThumbnailCache[thumbSize->size]->GetTexture(
		ThumbnailCacheKey(uriPtr, orientation));
	if (NULL != thumb_texture)
	{
		if (is_current())
			return thumb_texture;
		g_object_unref(thumb_texture);
		thumb_texture = NULL;
	}

	gchar* thumb_path = quiver_thumbnail_path_for_uri(uriPtr, thumbSize->name);
	gchar* legacy_thumb_path = quiver_thumbnail_path_for_uri_legacy(uriPtr, thumbSize->name);
	const char* candidate_paths[2] = { thumb_path, legacy_thumb_path };
	gboolean loaded_from_legacy = FALSE;
	GError *tmp_error = NULL;

	for (int path_index = 0; path_index < 2 && NULL == thumb_texture; path_index++)
	{
		if (!g_file_test(candidate_paths[path_index], G_FILE_TEST_EXISTS))
			continue;

		std::map<std::string, std::string> png_meta;
		int thumb_w = -1, thumb_h = -1;
		if (!read_png_metadata_and_dimensions(candidate_paths[path_index], png_meta, &thumb_w, &thumb_h))
			continue;

		loaded_from_legacy = (0 < path_index);
		bool valid = true;

		auto mtime_itr = png_meta.find("Thumb::MTime");
		if (mtime_itr != png_meta.end())
		{
			time_t mtime = (time_t)atol(mtime_itr->second.c_str());
			gint64 tv_sec_local = bHaveFileInfo ? fileMtime : 0;
			if (tv_sec_local != mtime)
			{
				valid = false;
				save_thumbnail_to_cache = TRUE;
			}
			else
			{
				save_thumbnail_to_cache = FALSE;
			}
		}

		if (valid)
		{
			auto size_itr = png_meta.find("Thumb::Size");
			if (size_itr != png_meta.end() && bHaveFileInfo)
			{
				gint64 thumb_size = g_ascii_strtoll(size_itr->second.c_str(), NULL, 10);
				gint64 file_size = fileSize;
				if (file_size > 0 && thumb_size != file_size)
				{
					valid = false;
					save_thumbnail_to_cache = TRUE;
				}
			}
		}

		if (valid)
		{
			auto ori_itr = png_meta.find("Thumb::Image::Orientation");
			if (ori_itr != png_meta.end())
			{
				int thumb_ori = atoi(ori_itr->second.c_str());
				if (bExifLoaded && orientation != 0 && thumb_ori != orientation)
				{
					valid = false;
					save_thumbnail_to_cache = TRUE;
				}
				else if (thumb_ori >= 1 && thumb_ori <= 8 && 0 == orientation)
				{
					orientation = thumb_ori;
					fill_unknown_orientation(thumb_ori);
				}
			}
		}

		if (valid)
		{
			int img_width = -1;
			int img_height = -1;
			auto w_itr = png_meta.find("Thumb::Image::Width");
			auto h_itr = png_meta.find("Thumb::Image::Height");
			if (w_itr != png_meta.end() && h_itr != png_meta.end())
			{
				img_width = atoi(w_itr->second.c_str());
				img_height = atoi(h_itr->second.c_str());
			}

			if (-1 == img_width || -1 == img_height)
			{
				if (bVideo)
				{
					valid = false;
				}
				save_thumbnail_to_cache = TRUE;
			}
			else
			{
				guint act_width = img_width;
				guint act_height = img_height;
				if (4 < orientation)
				{
					std::swap(act_width, act_height);
				}
				quiver_rect_get_bound_size(thumbSize->size, thumbSize->size, &act_width, &act_height, FALSE);

				if ((int)act_width != thumb_w || (int)act_height != thumb_h)
				{
					valid = false;
					save_thumbnail_to_cache = TRUE;
				}
				else
				{
					if (-1 == width || -1 == height)
					{
						width = img_width;
						height = img_height;
						fill_unknown_dimensions(width, height);
					}
				}
			}
		}

		if (valid)
		{
			GFile *f = g_file_new_for_path(candidate_paths[path_index]);
			thumb_texture = gdk_texture_new_from_file(f, NULL);
			g_object_unref(f);
		}
	}

	g_free(legacy_thumb_path);

	if (NULL != thumb_texture && loaded_from_legacy)
	{
		save_thumbnail_to_cache = TRUE;
	}

	gint64 tv_sec = bHaveFileInfo ? fileMtime : 0;

	/* The marker is the authority when the file has an mtime, because it goes
	 * stale by itself once the file changes.  Without one, fall back to the
	 * in-memory flag so an undecodable file is not retried on every repaint. */
	const gboolean bAlreadyFailed = (0 < tv_sec)
		? quiver_thumbnail_fail_marker_valid(uriPtr, thumbSize->name, tv_sec)
		: bThumbloadFail;

	gboolean bSkipGeneration = (NULL == thumb_texture && bAlreadyFailed);

	if (!bSkipGeneration)
	{
		if (NULL == thumb_texture)
		{
			int size = thumbSize->size;
			if (bVideo)
			{
				gint n = 1, d = 1;
				gint vw = 0, vh = 0;
				GdkTexture *video_tex = QuiverVideoOps::LoadTexture(uriPtr, &n, &d, -1, size, size, abort_fn, abort_data, &vw, &vh);
				if (NULL != video_tex)
				{
					/* The texture is already pixel-aspect corrected by the grab,
					 * so its size is the display size. */
					guint tex_width = gdk_texture_get_width(video_tex);
					guint tex_height = gdk_texture_get_height(video_tex);

					if (vw <= 0 || vh <= 0)
					{
						vw = (gint)tex_width;
						vh = (gint)tex_height;
					}
					width = vw;
					height = vh;
					set_dimensions(width, height);

					if (tex_width > (guint)size || tex_height > (guint)size)
					{
						quiver_rect_get_bound_size(size, size, &tex_width, &tex_height, FALSE);
						thumb_texture = QuiverUtils::ScaleTexture(video_tex, tex_width, tex_height);
						g_object_unref(video_tex);
					}
					else
					{
						/* Video frame grabs are expensive; always cache the
						 * generated thumbnail even when it already fits the
						 * requested bucket. */
						thumb_texture = video_tex;
					}
				}
			}
			else
			{
				GFile* gfile = g_file_new_for_uri(uriPtr);
				int orig_w = width;
				int orig_h = height;
				if (-1 == width || -1 == height)
				{
					ImageDecoder::GetDimensions(gfile, mimePtr, &orig_w, &orig_h, fileSize);
					if (orig_w > 0 && orig_h > 0)
					{
						width = orig_w;
						height = orig_h;
						set_dimensions(width, height);
					}
				}

				thumb_texture = ImageDecoder::DecodeFileTextureAtSize(gfile, mimePtr,
					size, size, NULL, &tmp_error, fileSize);
				g_object_unref(gfile);
				if (tmp_error)
				{
					g_error_free(tmp_error);
					tmp_error = NULL;
				}

				if (NULL != thumb_texture)
				{
					/* A loader that dropped the EXIF orientation would hand back
					 * landscape pixels that are then cached and validated against
					 * the rotated dimensions, which is how an unrotated thumbnail
					 * ends up in a portrait frame. */
					thumb_texture = ImageDecoder::EnsureExifOrientation(thumb_texture,
						orientation);

					guint tex_w = gdk_texture_get_width(thumb_texture);
					guint tex_h = gdk_texture_get_height(thumb_texture);
					if (tex_w > (guint)size || tex_h > (guint)size)
					{
						quiver_rect_get_bound_size(size, size, &tex_w, &tex_h, FALSE);
						GdkTexture *scaled = QuiverUtils::ScaleTexture(thumb_texture, tex_w, tex_h);
						g_object_unref(thumb_texture);
						thumb_texture = scaled;
					}
					else if (orig_w > 0 && orig_h > 0 && orig_w <= size && orig_h <= size)
					{
						save_thumbnail_to_cache = FALSE;
					}
				}
			}
		}
	}

	gchar *base_thumb_dir = g_build_filename(g_get_user_cache_dir(), "thumbnails", NULL);
	gchar *base_thumb_dir_legacy = g_build_filename(g_get_home_dir(), ".thumbnails", NULL);

	if (save_thumbnail_to_cache)
	{
		if ((NULL != base_thumb_dir && NULL != strstr(filepath.c_str(), base_thumb_dir)) ||
		    (NULL != base_thumb_dir_legacy && NULL != strstr(filepath.c_str(), base_thumb_dir_legacy)))
		{
			save_thumbnail_to_cache = FALSE;
		}
	}

	g_free(base_thumb_dir);
	g_free(base_thumb_dir_legacy);

	if (NULL != thumb_texture && save_thumbnail_to_cache && bHaveFileInfo && is_current())
	{
		SaveThumbnail(thumb_texture, uriPtr, thumb_path, tv_sec, fileSize, width, height, orientation);
	}

	g_free(thumb_path);


	if (NULL != thumb_texture)
	{
		std::lock_guard<std::mutex> lock(m_MetadataMutex);
		if (is_current_locked())
		{
			c_ThumbnailCache.m_mapThumbnailCache[thumbSize->size]->AddTexture(
				ThumbnailCacheKey(uriPtr, orientation), thumb_texture);
			m_mapThumbnailExists[thumbSize->size] = true;
		}
		else
		{
			g_object_unref(thumb_texture);
			thumb_texture = NULL;
		}
	}
	else
	{
		bool current = false;
		{
			std::lock_guard<std::mutex> lock(m_MetadataMutex);
			current = is_current_locked();
			if (current && 0 >= tv_sec)
			{
				/* No mtime to key a marker on, so nothing else would stop this
				 * from being retried on every repaint for the whole session. */
				m_bThumbloadFail = true;
			}
		}
		if (current && 0 < tv_sec)
		{
			/* The marker records the failure against this file's mtime, so the
			 * skip above suppresses retries until the file actually changes.
			 * That is the retry policy; latching the flag as well would make
			 * the marker pointless. */
			quiver_thumbnail_write_fail_marker(uriPtr, thumbSize->name, tv_sec);
		}
	}

	return thumb_texture;
}

void QuiverFile::QuiverFileImpl::SaveThumbnail(GdkTexture* texture, const char* uri, const char* path, time_t mtime, gint64 size, int width, int height, int orientation)
{
	g_mutex_lock (&g_thumbnailPoolMutex);
	if (NULL == c_ThreadPoolPtr.get())
	{
		c_ThreadPoolPtr = boost::shared_ptr<GThreadPool> (
				g_thread_pool_new(thread_save_thumbnail, NULL, 1, FALSE, NULL),
				ThreadPoolDestructor()
				);
	}

	ThumbnailSaveThreadData *thread_data = new ThumbnailSaveThreadData(texture, uri, path, mtime, size, width, height, orientation);

	g_thread_pool_push(c_ThreadPoolPtr.get(), thread_data, NULL);
	g_mutex_unlock (&g_thumbnailPoolMutex);
}

#if HAVE_GDK_PIXBUF
GdkPixbuf * QuiverFile::QuiverFileImpl::GetThumbnail(int iSize /* = 0 */,
	QuiverVideoOps::VideoAbortFn abort_fn /* = NULL */,
	gpointer abort_data /* = NULL */)
{
	GdkTexture *tex = GetThumbnailTexture(iSize, abort_fn, abort_data);
	if (!tex) return NULL;
	GdkPixbuf *pb = texture_to_pixbuf(tex);
	g_object_unref(tex);
	return pb;
}

void QuiverFile::QuiverFileImpl::SaveThumbnail(GdkPixbuf* pixbuf, const char* uri, const char* path, time_t mtime, gint64 size, int width, int height, int orientation)
{
	g_mutex_lock (&g_thumbnailPoolMutex);
	if (NULL == c_ThreadPoolPtr.get())
	{
		c_ThreadPoolPtr = boost::shared_ptr<GThreadPool> (
				g_thread_pool_new(thread_save_thumbnail, NULL, 1, FALSE, NULL),
				ThreadPoolDestructor()
				);
	}

	ThumbnailSaveThreadData *thread_data = new ThumbnailSaveThreadData(pixbuf, uri, path, mtime, size, width, height, orientation);

	g_thread_pool_push(c_ThreadPoolPtr.get(), thread_data, NULL);
	g_mutex_unlock (&g_thumbnailPoolMutex);
}
#endif

void QuiverFile::QuiverFileImpl::Reload()
{
    std::string strURI;
    GFileInfo* pNewInfo = NULL;

    {
        std::lock_guard<std::mutex> lock(m_MetadataMutex);
        ++m_nReloadGeneration;

        if (NULL != m_szURI)
        {
            strURI = m_szURI;
        }

        if (NULL != m_pGFileInfo)
        {
            g_object_unref(m_pGFileInfo);
            m_pGFileInfo = NULL;
        }

        delete [] m_szURI;
        m_szURI = NULL;

        if (m_ExifData)
            MemCounterAdd(g_memLiveExif, -1);
        if (m_ExifDataOriginal)
            MemCounterAdd(g_memLiveExifOriginal, -1);
        if (m_XmpData)
            MemCounterAdd(g_memLiveXmp, -1);
        if (m_IptcData)
            MemCounterAdd(g_memLiveIptc, -1);
        m_ExifData.reset();
        m_ExifDataOriginal.reset();
        /* EXIF is about to be re-parsed, so the cached decoded thumbnail may
         * no longer describe this file. */
        m_bExifThumbTried = false;
        m_bHasExifThumb = false;
        m_XmpData.reset();
        m_IptcData.reset();

        /* Fetch fresh file info while we still hold the lock, so Init()
         * doesn't need to call GetFileInfo() (which would deadlock). */
        pNewInfo = GetFileInfoInternal();
        if (NULL != pNewInfo)
        {
            g_object_ref(pNewInfo);
        }
    }

    /* Clear thumbnails for the old URI - do this outside the lock to avoid
     * holding it during filesystem operations. */
    unsigned int n_elements = G_N_ELEMENTS(ThumbnailSizes);
    for (unsigned int i = 0 ; i < n_elements; i++)
    {
        RemoveThumbnailCacheTextures(c_ThumbnailCache.m_mapThumbnailCache[ThumbnailSizes[i].size],
            strURI.c_str());
        gchar *thumb_path = quiver_thumbnail_path_for_uri(strURI.c_str(), ThumbnailSizes[i].name);
        g_remove(thumb_path);
        g_free(thumb_path);
        gchar *legacy_thumb_path = quiver_thumbnail_path_for_uri_legacy(strURI.c_str(), ThumbnailSizes[i].name);
        g_remove(legacy_thumb_path);
        g_free(legacy_thumb_path);
    }
    {
        std::lock_guard<std::mutex> lock(m_MetadataMutex);
        m_mapThumbnailExists.clear();
    }

    /* Re-initialize with the fresh file info.  Init() will adopt the
     * reference we took above. */
    Init(strURI.c_str(), pNewInfo);
}


void QuiverFile::QuiverFileImpl::LoadExifData(bool keepOriginal)
{
	std::lock_guard<std::mutex> lock(m_MetadataMutex);
	LoadExifDataInternal(keepOriginal);
}

void QuiverFile::QuiverFileImpl::LoadExifDataInternal(bool keepOriginal)
{
    static std::once_flag s_exiv2_init;
    std::call_once(s_exiv2_init, []() {
        Exiv2::LogMsg::setLevel(Exiv2::LogMsg::mute);
    });

    /* Read-only metadata users (date/GPS indexing, property views, thumbnails)
     * do not need the load-time snapshot.  Only an edit/save path asks for it,
     * via GetExifDataOriginal(), because that is the only place that has to
     * diff what the user changed against what was on disk. */
    if (keepOriginal && (m_fDataLoaded & QUIVER_FILE_DATA_EXIF) &&
        !m_ExifDataOriginal && m_ExifData &&
        !(m_fDataModified & QUIVER_FILE_DATA_EXIF))
    {
        m_ExifDataOriginal =
            std::make_shared<Exiv2::ExifData>(*m_ExifData);
        MemCounterAdd(g_memLiveExifOriginal, 1);
    }

    if (NULL != m_szURI && !( m_fDataLoaded & QUIVER_FILE_DATA_EXIF ) )
    {
        if (IsVideoInternal())
        {
            m_fDataLoaded = (QuiverDataFlags)(m_fDataLoaded | QUIVER_FILE_DATA_EXIF);
            return;
        }

        GFile *gfile = g_file_new_for_uri(m_szURI);
        auto io = GioBasicIo::open(gfile, m_szURI);
        if (nullptr != gfile)
        {
            g_object_unref(gfile);
        }
        if (nullptr != io.get())
        {
            // Limit concurrent Exiv2 parses to avoid global mutex bottleneck
            g_exiv2Semaphore.acquire();
            /* GioBasicIo: works for URIs with no local path (trash:///, ...),
             * so nothing gets copied to a staging directory */
#if EXIV2_TEST_VERSION(0, 28, 0)
            auto image = Exiv2::ImageFactory::open(std::move(io));
#else
            auto image = Exiv2::ImageFactory::open(io);
#endif
            if (nullptr != image.get())
            {
                try
                {
                    image->readMetadata();

                    Exiv2::ExifData exifData = image->exifData();
                    if (!exifData.empty())
                    {
                        if (!m_ExifData)
                            MemCounterAdd(g_memLiveExif, 1);
                        m_ExifData =
                            std::make_shared<Exiv2::ExifData>(std::move(exifData));
                        m_fDataExists =
                            (QuiverDataFlags)(m_fDataExists | QUIVER_FILE_DATA_EXIF);

                        /* the "did the user edit anything" baseline; allocated
                         * only when an edit/save path explicitly asks for it */
                        if (keepOriginal && !m_ExifDataOriginal)
                        {
                            m_ExifDataOriginal =
                                std::make_shared<Exiv2::ExifData>(*m_ExifData);
                            MemCounterAdd(g_memLiveExifOriginal, 1);
                        }
                    }

                    /* taken from the parse just done, not from another one */
                    auto xmp = image->xmpData();
                    if (!xmp.empty())
                    {
                        if (!m_XmpData)
                            MemCounterAdd(g_memLiveXmp, 1);
                        m_XmpData = std::make_shared<const Exiv2::XmpData>(std::move(xmp));
                    }

                    auto iptc = image->iptcData();
                    if (!iptc.empty())
                    {
                        if (!m_IptcData)
                            MemCounterAdd(g_memLiveIptc, 1);
                        m_IptcData = std::make_shared<const Exiv2::IptcData>(std::move(iptc));
                    }
                }
                catch (...)
                {
                    // unreadable metadata counts as no-exif
                }
            }
            g_exiv2Semaphore.release();
        }

        m_fDataLoaded = (QuiverDataFlags)(m_fDataLoaded | QUIVER_FILE_DATA_EXIF);
    }
}

void QuiverFile::QuiverFileImpl::ReleaseMetadataIfNotModified()
{
	std::lock_guard<std::mutex> lock(m_MetadataMutex);
	ReleaseMetadataIfNotModifiedInternal();
}

void QuiverFile::QuiverFileImpl::ReleaseMetadataIfNotModifiedInternal()
{
	if (!(m_fDataModified & QUIVER_FILE_DATA_EXIF))
	{
		if (m_ExifData)
			MemCounterAdd(g_memLiveExif, -1);
		if (m_ExifDataOriginal)
			MemCounterAdd(g_memLiveExifOriginal, -1);
		if (m_XmpData)
			MemCounterAdd(g_memLiveXmp, -1);
		if (m_IptcData)
			MemCounterAdd(g_memLiveIptc, -1);
		m_ExifData.reset();
		m_ExifDataOriginal.reset();
		m_XmpData.reset();
		m_IptcData.reset();
		m_fDataLoaded = (QuiverDataFlags)(m_fDataLoaded & ~QUIVER_FILE_DATA_EXIF);
	}
}

std::shared_ptr<Exiv2::ExifData> QuiverFile::QuiverFileImpl::GetExifData(
	bool keepOriginal)
{
	std::lock_guard<std::mutex> lock(m_MetadataMutex);
	return GetExifDataInternal(keepOriginal);
}

std::shared_ptr<Exiv2::ExifData> QuiverFile::QuiverFileImpl::GetExifDataInternal(
	bool keepOriginal)
{
	/* WARNING: This holds m_MetadataMutex. Do NOT call ResolveGps() (which
	 * takes m_GpsMutex) while this lock is held - that would violate the
	 * lock order (m_MetadataMutex before m_GpsMutex is prohibited). */
	LoadExifDataInternal(keepOriginal);
	return m_ExifData;
}

std::shared_ptr<const Exiv2::ExifData> QuiverFile::QuiverFileImpl::GetExifDataOriginal()
{
	std::lock_guard<std::mutex> lock(m_MetadataMutex);
	return GetExifDataOriginalInternal();
}

std::shared_ptr<const Exiv2::ExifData> QuiverFile::QuiverFileImpl::GetExifDataOriginalInternal()
{
	LoadExifDataInternal(true);
	return m_ExifDataOriginal;
}

std::shared_ptr<const Exiv2::XmpData> QuiverFile::QuiverFileImpl::GetXmpData()
{
	std::lock_guard<std::mutex> lock(m_MetadataMutex);
	return GetXmpDataInternal();
}

std::shared_ptr<const Exiv2::XmpData> QuiverFile::QuiverFileImpl::GetXmpDataInternal()
{
	LoadExifDataInternal(false);
	return m_XmpData;
}

std::shared_ptr<const Exiv2::IptcData> QuiverFile::QuiverFileImpl::GetIptcData()
{
	std::lock_guard<std::mutex> lock(m_MetadataMutex);
	return GetIptcDataInternal();
}

std::shared_ptr<const Exiv2::IptcData> QuiverFile::QuiverFileImpl::GetIptcDataInternal()
{
	LoadExifDataInternal(false);
	return m_IptcData;
}

// Parses a container date string ("creation_time"/"date" metadata).
// ISO-8601 strings with an explicit zone ('Z' suffix or ±HH:MM/±HHMM offset) are
// flagged as zoned; unzoned "YYYY-MM-DD HH:MM:SS" or
// "YYYY-MM-DDTHH:MM:SS" strings come back as local wall clock.
static GDateTime* ParseContainerDateString(const gchar* szValue, bool* pbHasOffset, bool* pbIsUTC)
{
	if (NULL != pbHasOffset) *pbHasOffset = false;
	if (NULL != pbIsUTC) *pbIsUTC = false;
	if (NULL == szValue || '\0' == szValue[0])
		return NULL;

	GDateTime* pDate = g_date_time_new_from_iso8601(szValue, NULL);
	if (NULL != pDate)
	{
		size_t len = strlen(szValue);
		if (len >= 20) // minimum "YYYY-MM-DDTHH:MM:SSZ"
		{
			// Check for 'Z' suffix (UTC) at the end
			char cLast = szValue[len - 1];
			if ('Z' == cLast || 'z' == cLast)
			{
				if (NULL != pbIsUTC) *pbIsUTC = true;
			}
			else
			{
				// Check for explicit ±HH:MM or ±HHMM offset at the end
				// Format: ...HH:MM:SS±HH:MM or ...HH:MM:SS±HHMM
				const char* pSign = NULL;
				if (len >= 6 && (szValue[len - 6] == '+' || szValue[len - 6] == '-'))
					pSign = szValue + len - 6;
				else if (len >= 5 && (szValue[len - 5] == '+' || szValue[len - 5] == '-'))
					pSign = szValue + len - 5;

				if (NULL != pSign && pSign > szValue)
				{
					const char* p = pSign + 1;
					const bool colon = (p[2] == ':');
					if (g_ascii_isdigit(p[0]) && g_ascii_isdigit(p[1]) &&
						((colon && g_ascii_isdigit(p[3]) && g_ascii_isdigit(p[4]) && p[5] == '\0') ||
						 (!colon && g_ascii_isdigit(p[2]) && g_ascii_isdigit(p[3]) && p[4] == '\0')))
					{
						if (NULL != pbHasOffset) *pbHasOffset = true;
					}
				}
			}
		}
		return pDate;
	}

	// GLib's ISO-8601 parser requires a zone, so manually handle unzoned
	// container timestamps with either a space or 'T' separator.
	int y = 0, mo = 0, d = 0, h = 0, mi = 0, s = 0;
	char cSep = '\0';
	if (7 == sscanf(szValue, "%04d-%02d-%02d%c%02d:%02d:%02d",
			&y, &mo, &d, &cSep, &h, &mi, &s) &&
		(' ' == cSep || 'T' == cSep) &&
		y >= 1970 && y < 2100)
	{
		return g_date_time_new_local(y, mo, d, h, mi, s);
	}
	return NULL;
}

// True for phones that follow the ISO/QuickTime UTC standard and write
// true UTC container times: Google Pixels, other Android devices
// (recognised by the com.android.* tags) and Apple iPhones/iPads.
static bool ContainerIsKnownUTCSource(const AVFormatContext* pFmt)
{
	if (NULL == pFmt || NULL == pFmt->metadata)
		return false;

	const AVDictionary* pMeta = pFmt->metadata;

	// Android/Google devices tag the container even when the plain
	// make/model keys are absent
	if (NULL != av_dict_get(pMeta, "com.android.version", NULL, 0) ||
		NULL != av_dict_get(pMeta, "com.android.manufacturer", NULL, 0) ||
		NULL != av_dict_get(pMeta, "com.android.model", NULL, 0))
	{
		return true;
	}

	AVDictionaryEntry* pMake = av_dict_get(pMeta, "make", NULL, 0);
	if (NULL == pMake || NULL == pMake->value)
		return false;

	gchar* make_low = g_ascii_strdown(pMake->value, -1);
	std::string strMake = (NULL != make_low) ? make_low : "";
	g_free(make_low);

	AVDictionaryEntry* pModel = av_dict_get(pMeta, "model", NULL, 0);
	gchar* model_low = (NULL != pModel && NULL != pModel->value)
		? g_ascii_strdown(pModel->value, -1) : NULL;
	std::string strModel = (NULL != model_low) ? model_low : "";
	g_free(model_low);

	return (std::string::npos != strMake.find("google") &&
			std::string::npos != strModel.find("pixel")) ||
		(std::string::npos != strMake.find("apple") &&
			(std::string::npos != strModel.find("iphone") ||
			 std::string::npos != strModel.find("ipad")));
}

// Soft hint for containers whose device tags were stripped: Google
// camera files carry a "PXL_" (Pixel) or "VID_" prefix, either at the
// start of the name or after the numeric camera id Google prepends for
// specialty captures (e.g. "1773602849-PXL_...").
static bool FileNameHasCameraPrefix(const gchar* szURI)
{
	if (NULL == szURI)
		return false;

	const char* base = strrchr(szURI, '/');
	const char* name = (NULL != base) ? base + 1 : szURI;

	gchar* low = g_ascii_strdown(name, -1);
	std::string strName = (NULL != low) ? low : "";
	g_free(low);

	size_t pos = 0;
	while (pos < strName.size() && g_ascii_isdigit(strName[pos]))
		pos++;
	if (pos < strName.size() && '-' == strName[pos])
		pos++;

	return (0 == strName.compare(pos, 4, "pxl_")) ||
		(0 == strName.compare(pos, 4, "vid_"));
}

// Resolves the file's own date metadata (EXIF DateTimeOriginal for photos,
// a container creation date for videos) into m_cachedMetadataTimeT.  Kept
// separate from GetTimeT so that a GetTimeT(false) call -- which caches the
// modification time into m_cachedTimeT -- cannot mask the answer.  Callers
// must hold m_MetadataMutex.
bool QuiverFile::QuiverFileImpl::IsMetadataResolvedForIndex() const
{
	return m_bGpsResolved.load() && m_bMetadataDateResolved.load();
}

bool QuiverFile::QuiverFileImpl::ResolveMetadataForIndex()
{
	if (IsFolder())
		return false;

	/* Lock order: m_GpsMutex (in ResolveGps) then m_MetadataMutex (in ResolveMetadataTimeTInternal).
	 * This matches the documented order: m_MetadataMutex before m_GpsMutex is prohibited.
	 * Here we acquire m_GpsMutex first, release it, then acquire m_MetadataMutex. */
	const bool hasGps = ResolveGps();
	{
		std::lock_guard<std::mutex> lock(m_MetadataMutex);
		ResolveMetadataTimeTInternal();
		ReleaseMetadataIfNotModifiedInternal();
	}

	if (MemTraceEnabled())
	{
		const unsigned long long resolved =
			g_memIndexResolved.fetch_add(1, std::memory_order_relaxed) + 1;
		if ((resolved % 256) == 0)
			TraceIndexMemory(resolved);
	}
	return hasGps;
}

bool QuiverFile::QuiverFileImpl::ResolveMetadataTimeT()
{
	std::lock_guard<std::mutex> lock(m_MetadataMutex);
	return ResolveMetadataTimeTInternal();
}

bool QuiverFile::QuiverFileImpl::ResolveMetadataTimeTInternal()
{
    if (m_bMetadataDateResolved.load())
        return 0 != m_cachedMetadataTimeT;

    if (0 != m_cachedMetadataTimeT)
    {
        m_bMetadataDateResolved.store(true);
        return true;
    }

    bool bWasExifLoaded = (m_fDataLoaded & QUIVER_FILE_DATA_EXIF);

    if (!IsVideoInternal())
    {
        std::shared_ptr<Exiv2::ExifData> pExifData = GetExifDataInternal(false);
        if (NULL != pExifData.get())
        {
            // use date_time_original, or digitized, or date_time
            auto it = pExifData->findKey(
                Exiv2::ExifKey("Exif.Photo.DateTimeOriginal"));
            if (pExifData->end() == it)
            {
                it = pExifData->findKey(
                    Exiv2::ExifKey("Exif.Photo.DateTimeDigitized"));
            }
            if (pExifData->end() == it)
            {
                it = pExifData->findKey(
                    Exiv2::ExifKey("Exif.Image.DateTime"));
            }
            if (pExifData->end() != it)
            {
                char szDate[20];
                g_strlcpy(szDate, it->toString().c_str(), sizeof(szDate));

                struct tm tm_exif_time = {};
                int num_substs = sscanf(szDate,"%04d:%02d:%02d %02d:%02d:%02d",
                    &tm_exif_time.tm_year,
                    &tm_exif_time.tm_mon,
                    &tm_exif_time.tm_mday,
                    &tm_exif_time.tm_hour,
                    &tm_exif_time.tm_min,
                    &tm_exif_time.tm_sec);

                if (6 == num_substs && tm_exif_time.tm_year >= 1970 && tm_exif_time.tm_year < 2100)
                {
                    tm_exif_time.tm_year -= 1900;
                    tm_exif_time.tm_mon -= 1;
                    tm_exif_time.tm_isdst = -1;

                    // successfully parsed date
                    m_cachedMetadataTimeT = mktime(&tm_exif_time);
                }

            }
        }

        if (0 == m_iOrientation && m_ExifData)
        {
            try
            {
                auto it = m_ExifData->findKey(
                    Exiv2::ExifKey("Exif.Image.Orientation"));
                if (m_ExifData->end() != it)
                {
#if EXIV2_TEST_VERSION(0,28,0)
                    m_iOrientation = it->toInt64();
#else
                    m_iOrientation = it->toLong();
#endif
                }
                else
                {
                    m_iOrientation = 1;
                }
            }
            catch (...)
            {
                m_iOrientation = 1;
            }
        }

        if (!bWasExifLoaded)
        {
            ReleaseMetadataIfNotModifiedInternal();
        }
    }
    else
    {
        // read the container's creation date in-process via libavformat
        // (header-only open, no stream probing); fall through to mtime
        // when unavailable.  avformat is not documented thread-safe:
        // GetTimeT runs on the GUI thread and on worker threads.
        static std::mutex s_avformatMutex;
        static std::once_flag s_avformatInitFlag;
        std::lock_guard<std::mutex> lock(s_avformatMutex);
        // keep ffmpeg's chatter off stderr; quiver keeps logs clean
        std::call_once(s_avformatInitFlag,
            [](){ av_log_set_level(AV_LOG_ERROR); });

        /* Header-only open, straight from the URI: the container has no local
         * path when it lives on trash:///, and QuiverAvio::Container reads it
         * through a GInputStream rather than copying it to a temp file first. */
        QuiverAvio::Container container;
        container.SetProbeStreams(false);
        if (container.Open(m_szURI))
        {
            {
                AVFormatContext* pFmt = container.fmt();
                // Prefer tags that usually carry an explicit timezone
                // (QuickTime/Android) before the unzoned container
                // creation_time; first parseable value wins.
                static const char* const kContainerDateTags[] = {
                    "com.apple.quicktime.creationdate",
                    "creation_date",
                    "date",
                    "creation_time",
                };

                bool bHasOffset = false;
                bool bIsUTC = false;
                GDateTime* pGDate = NULL;
                for (size_t i = 0; NULL == pGDate &&
                    i < G_N_ELEMENTS(kContainerDateTags); i++)
                {
                    AVDictionaryEntry* pTag = av_dict_get(
                        pFmt->metadata, kContainerDateTags[i], NULL, 0);
                    if (NULL != pTag)
                    {
                        pGDate = ParseContainerDateString(
                            pTag->value, &bHasOffset, &bIsUTC);
                    }
                }
                for (unsigned i = 0; NULL == pGDate &&
                    i < pFmt->nb_streams; i++)
                {
                    // some muxers only tag the streams
                    AVDictionaryEntry* pTag = av_dict_get(
                        pFmt->streams[i]->metadata,
                        "creation_time", NULL, 0);
                    if (NULL != pTag)
                    {
                        pGDate = ParseContainerDateString(
                            pTag->value, &bHasOffset, &bIsUTC);
                    }
                }

                if (NULL != pGDate)
                {
                    if (bHasOffset)
                    {
                        // Explicitly zoned tag with local offset (e.g. +07:00): the camera/device
                        // recorded the local wall-clock time plus offset. Preserve the recorded
                        // local wall-clock time so it displays the actual time of day the video
                        // was captured (matching photos).
                        m_cachedMetadataTimeT = g_date_time_to_unix(pGDate);
                    }
                    else if (bIsUTC || ContainerIsKnownUTCSource(pFmt) ||
                        FileNameHasCameraPrefix(m_szURI))
                    {
                        // Time is UTC (either explicitly 'Z' or ISO/QuickTime standard on Pixel/iPhone).
                        // Rebuild as UTC so we can query the recording location's timezone.
                        GDateTime* pUtc = bIsUTC ? g_date_time_ref(pGDate) : g_date_time_new_utc(
                            g_date_time_get_year(pGDate),
                            g_date_time_get_month(pGDate),
                            g_date_time_get_day_of_month(pGDate),
                            g_date_time_get_hour(pGDate),
                            g_date_time_get_minute(pGDate),
                            g_date_time_get_seconds(pGDate));
                        if (NULL != pUtc)
                        {
                            bool bConverted = false;
                            // Look for GPS location metadata in the container
                            static const char* const kGpsTags[] = {
                                "location",
                                "location-eng",
                                "com.apple.quicktime.location.ISO6709",
                                "com.apple.quicktime.location.iso6709",
                                "location.ISO6709",
                            };
                            const char* pLocStr = NULL;
                            for (size_t k = 0; NULL == pLocStr && k < G_N_ELEMENTS(kGpsTags); k++)
                            {
                                AVDictionaryEntry* e = av_dict_get(pFmt->metadata, kGpsTags[k], NULL, 0);
                                if (NULL != e && NULL != e->value && '\0' != e->value[0])
                                    pLocStr = e->value;
                            }
                            for (unsigned k = 0; NULL == pLocStr && k < pFmt->nb_streams; k++)
                            {
                                for (size_t j = 0; NULL == pLocStr && j < G_N_ELEMENTS(kGpsTags); j++)
                                {
                                    AVDictionaryEntry* e = av_dict_get(pFmt->streams[k]->metadata, kGpsTags[j], NULL, 0);
                                    if (NULL != e && NULL != e->value && '\0' != e->value[0])
                                        pLocStr = e->value;
                                }
                            }

                            double lat = 0.0, lon = 0.0, alt = 0.0;
                            bool hasAlt = false;
                            bool hasCoords = false;
                            if (NULL != pLocStr && QuiverGps::ParseIso6709(pLocStr, lat, lon, hasAlt, alt))
                            {
                                hasCoords = true;
                            }
                            else if (NULL != GetExifDataInternal(false).get() && QuiverGps::GetExifGps(*GetExifDataInternal(false), lat, lon, hasAlt, alt))
                            {
                                hasCoords = true;
                            }

                            if (hasCoords)
                            {
                                GTimeZone* pDestTz = QuiverGps::GetGTimeZone(lat, lon);
                                if (NULL != pDestTz)
                                {
                                    GDateTime* pDest = g_date_time_to_timezone(pUtc, pDestTz);
                                    if (NULL != pDest)
                                    {
                                        m_cachedMetadataTimeT = g_date_time_to_unix(pDest);
                                        bConverted = true;
                                        g_date_time_unref(pDest);
                                    }
                                    g_time_zone_unref(pDestTz);
                                }
                            }

                            if (!bConverted)
                            {
                                m_cachedMetadataTimeT = g_date_time_to_unix(pUtc);
                            }
                            g_date_time_unref(pUtc);
                        }
                    }
                    else
                    {
                        // treat the fields as local wall clock
                        m_cachedMetadataTimeT = g_date_time_to_unix(pGDate);
                    }
                    g_date_time_unref(pGDate);
                }
            }
        }
        if (!bWasExifLoaded)
        {
            ReleaseMetadataIfNotModifiedInternal();
        }
    }

    m_bMetadataDateResolved.store(true);
    return 0 != m_cachedMetadataTimeT;
}

bool QuiverFile::QuiverFileImpl::ResolveGps()
{
	std::lock_guard<std::mutex> lock(m_GpsMutex);
	if (m_bGpsResolved.load())
	{
		return m_bHasGps;
	}
	m_bHasGps = false;
	m_bGpsHasAlt = false;
	m_dGpsLat = 0.0;
	m_dGpsLon = 0.0;
	m_dGpsAlt = 0.0;

	if (NULL == m_szURI || IsFolder())
	{
		m_bGpsResolved.store(true);
		return false;
	}

	double lat = 0.0, lon = 0.0, alt = 0.0;
	bool hasAlt = false;

	if (IsVideo())
	{
		// avformat is not documented thread-safe: serialise access the same
		// way the metadata-time path does.
		static std::mutex s_avformatMutex;
		static std::once_flag s_avformatInitFlag;
		std::lock_guard<std::mutex> avLock(s_avformatMutex);
		std::call_once(s_avformatInitFlag,
			[](){ av_log_set_level(AV_LOG_ERROR); });

		QuiverAvio::Container container;
		container.SetProbeStreams(false);
		if (container.Open(m_szURI))
		{
			AVFormatContext* pFmt = container.fmt();
			static const char* const kGpsTags[] = {
				"location",
				"location-eng",
				"com.apple.quicktime.location.ISO6709",
				"com.apple.quicktime.location.iso6709",
				"location.ISO6709",
			};
			const char* pLocStr = NULL;
			for (size_t k = 0; NULL == pLocStr && k < G_N_ELEMENTS(kGpsTags); k++)
			{
				AVDictionaryEntry* e = av_dict_get(pFmt->metadata, kGpsTags[k], NULL, 0);
				if (NULL != e && NULL != e->value && '\0' != e->value[0])
					pLocStr = e->value;
			}
			for (unsigned k = 0; NULL == pLocStr && k < pFmt->nb_streams; k++)
			{
				for (size_t j = 0; NULL == pLocStr && j < G_N_ELEMENTS(kGpsTags); j++)
				{
					AVDictionaryEntry* e = av_dict_get(pFmt->streams[k]->metadata, kGpsTags[j], NULL, 0);
					if (NULL != e && NULL != e->value && '\0' != e->value[0])
						pLocStr = e->value;
				}
			}
			if (NULL != pLocStr)
			{
				m_bHasGps = QuiverGps::ParseIso6709(pLocStr, lat, lon, hasAlt, alt);
			}
		}

		if (!m_bHasGps)
		{
			std::shared_ptr<Exiv2::ExifData> pExif = GetExifData();
			if (NULL != pExif.get())
			{
				m_bHasGps = QuiverGps::GetExifGps(*pExif, lat, lon, hasAlt, alt);
			}
		}
	}
	else
	{
		std::shared_ptr<Exiv2::ExifData> pExif = GetExifData();
		if (NULL != pExif.get())
		{
			m_bHasGps = QuiverGps::GetExifGps(*pExif, lat, lon, hasAlt, alt);
		}
	}

	if (m_bHasGps && std::isfinite(lat) && std::isfinite(lon) &&
		lat >= -90.0 && lat <= 90.0 && lon >= -180.0 && lon <= 180.0)
	{
		m_dGpsLat = lat;
		m_dGpsLon = lon;
		m_bGpsHasAlt = hasAlt;
		m_dGpsAlt = alt;
	}
	else
	{
		m_bHasGps = false;
	}

	/* Publish only once every coordinate field is written.  Cached readers
	 * use the acquire load as their synchronisation point. */
	m_bGpsResolved.store(true);
	return m_bHasGps;
}

bool QuiverFile::QuiverFileImpl::GetGPSCoordinates(double& outLat, double& outLon, bool& outHasAlt, double& outAlt)
{
	ResolveGps();
	std::lock_guard<std::mutex> lock(m_GpsMutex);
	if (!m_bGpsResolved.load() || !m_bHasGps)
	{
		return false;
	}
	outLat = m_dGpsLat;
	outLon = m_dGpsLon;
	outHasAlt = m_bGpsHasAlt;
	outAlt = m_dGpsAlt;
	return true;
}

bool QuiverFile::QuiverFileImpl::HasCachedGPS() const
{
	double lat = 0.0, lon = 0.0, alt = 0.0;
	bool hasAlt = false;
	return GetCachedGPSCoordinates(lat, lon, hasAlt, alt);
}

bool QuiverFile::QuiverFileImpl::GetCachedGPSCoordinates(double& outLat,
	double& outLon, bool& outHasAlt, double& outAlt) const
{
	std::lock_guard<std::mutex> lock(m_GpsMutex);
	if (!m_bGpsResolved.load() || !m_bHasGps)
		return false;
	outLat = m_dGpsLat;
	outLon = m_dGpsLon;
	outHasAlt = m_bGpsHasAlt;
	outAlt = m_dGpsAlt;
	return true;
}

time_t QuiverFile::QuiverFileImpl::GetTimeT(bool fromExif /* = true */)
{
	std::lock_guard<std::mutex> lock(m_MetadataMutex);
	return GetTimeTInternal(fromExif);
}

time_t QuiverFile::QuiverFileImpl::GetTimeTInternal(bool fromExif /* = true */)
{
	if (fromExif)
	{
		if (ResolveMetadataTimeTInternal())
		{
			m_cachedTimeT = m_cachedMetadataTimeT;
			return m_cachedTimeT;
		}
		if (m_bMetadataDateResolved.load() && 0 != m_cachedTimeT)
			return m_cachedTimeT;
	}
	else if (0 != m_cachedMtime)
	{
		return m_cachedMtime;
	}

	if (fromExif && 0 == m_cachedTimeT) // unable to get exif date
	{
		// use ctime or mtime
		GFileInfo *pInfo = GetFileInfoInternal();

		if (NULL != pInfo)
		{
			GDateTime* datetime = g_file_info_get_modification_date_time(pInfo);
			if (NULL != datetime)
			{
				m_cachedTimeT = g_date_time_to_unix(datetime);
				g_date_time_unref(datetime);
			}
		}
	}
	else if (!fromExif && 0 == m_cachedMtime)
	{
		GFileInfo *pInfo = GetFileInfoInternal();

		if (NULL != pInfo)
		{
			GDateTime* datetime = g_file_info_get_modification_date_time(pInfo);
			if (NULL != datetime)
			{
				m_cachedMtime = g_date_time_to_unix(datetime);
				g_date_time_unref(datetime);
			}
		}
	}

	return fromExif ? m_cachedTimeT : m_cachedMtime;
}

bool QuiverFile::QuiverFileImpl::IsDateMetadataResolved() const
{
	std::lock_guard<std::mutex> lock(m_MetadataMutex);
	return m_bMetadataDateResolved.load();
}

bool QuiverFile::QuiverFileImpl::HasCachedTimeT() const
{
	std::lock_guard<std::mutex> lock(m_MetadataMutex);
	return m_cachedTimeT != 0;
}

bool QuiverFile::QuiverFileImpl::HasDateMetadata() const
{
	std::lock_guard<std::mutex> lock(m_MetadataMutex);
	// const_cast is safe here: ResolveMetadataTimeTInternal() only mutates cache state
	// (m_bMetadataDateResolved, m_cachedMetadataTimeT) which is logically
	// part of the object's observable const state (lazy initialization).
	return const_cast<QuiverFileImpl*>(this)->ResolveMetadataTimeTInternal();
}

bool QuiverFile::QuiverFileImpl::HasCachedDateTaken() const
{
	time_t value = 0;
	return GetCachedDateTakenInternal(value);
}

bool QuiverFile::QuiverFileImpl::GetCachedDateTaken(time_t& outTime) const
{
	std::lock_guard<std::mutex> lock(m_MetadataMutex);
	return GetCachedDateTakenInternal(outTime);
}

bool QuiverFile::QuiverFileImpl::GetCachedDateTakenInternal(time_t& outTime) const
{
	if (!m_bMetadataDateResolved.load() || 0 == m_cachedMetadataTimeT)
		return false;
	outTime = m_cachedMetadataTimeT;
	return true;
}



// structural comparison for change detection (ignores byte-order and
// format normalization differences that raw serialization would flag)
static bool ExifDataEqual(const Exiv2::ExifData& a, const Exiv2::ExifData& b)
{
	if (a.count() != b.count())
	{
		return false;
	}

	auto ia = a.begin();
	auto ib = b.begin();
	for (; ia != a.end() && ib != b.end(); ++ia, ++ib)
	{
		if (ia->key() != ib->key() || ia->value().toString() != ib->value().toString())
		{
			return false;
		}
	}
	return true;
}

bool QuiverFile::QuiverFileImpl::SetExifData(std::shared_ptr<Exiv2::ExifData> pExifData)
{
    std::lock_guard<std::mutex> lock(m_MetadataMutex);
    return SetExifDataInternal(pExifData);
}

bool QuiverFile::QuiverFileImpl::SetExifDataInternal(std::shared_ptr<Exiv2::ExifData> pExifData)
{
    bool bSet = false;
    bool bModified = false;

    /* This is the edit/save path: it needs the on-disk snapshot to diff. */
    LoadExifDataInternal(true);

	auto invalidate_orientation_thumbnails = [this]() {
		// remove cached thumbnails because they are cached
		// at a certain orientation and that has now changed
		unsigned int n_elements = G_N_ELEMENTS(ThumbnailSizes);
		++m_nThumbnailOrientationGeneration;
		for (unsigned int i = 0 ; i < n_elements; i++)
		{
			RemoveThumbnailCacheTextures(c_ThumbnailCache.m_mapThumbnailCache[ThumbnailSizes[i].size],
				m_szURI);
			gchar *thumb_path = quiver_thumbnail_path_for_uri(m_szURI, ThumbnailSizes[i].name);
			g_remove(thumb_path);
			g_free(thumb_path);
			gchar *legacy_thumb_path = quiver_thumbnail_path_for_uri_legacy(m_szURI, ThumbnailSizes[i].name);
			g_remove(legacy_thumb_path);
			g_free(legacy_thumb_path);
		}
		m_mapThumbnailExists.clear();
	};

	const int iOldOrientation = GetOrientationInternal();

	if (NULL != pExifData.get() && NULL != m_ExifDataOriginal.get())
	{
		bModified = !ExifDataEqual(*pExifData, *m_ExifDataOriginal);

		if (bModified)
		{
			if (!m_ExifData)
				MemCounterAdd(g_memLiveExif, 1);
			m_ExifData = std::make_shared<Exiv2::ExifData>(*pExifData);
			m_fDataExists = (QuiverDataFlags)(m_fDataExists|QUIVER_FILE_DATA_EXIF);

			// set the modified flag
			m_fDataModified = (QuiverDataFlags)(m_fDataModified|QUIVER_FILE_DATA_EXIF);
		}
		else
		{
			m_ExifData = m_ExifDataOriginal;

			// unset the modified flag
			if (QUIVER_FILE_DATA_EXIF & m_fDataModified)
			{
				m_fDataModified = (QuiverDataFlags)(m_fDataModified ^ QUIVER_FILE_DATA_EXIF );
			}
		}
		
		m_iOrientation = 0;

		if (GetOrientationInternal() != iOldOrientation)
			invalidate_orientation_thumbnails();

		bSet = true;
	}
	else if (NULL != pExifData.get() && NULL == m_ExifDataOriginal.get())
	{
		if (!m_ExifData)
			MemCounterAdd(g_memLiveExif, 1);
		m_ExifData = std::make_shared<Exiv2::ExifData>(*pExifData);
		m_fDataExists = (QuiverDataFlags)(m_fDataExists|QUIVER_FILE_DATA_EXIF);
		m_fDataModified = (QuiverDataFlags)(m_fDataModified|QUIVER_FILE_DATA_EXIF);

		m_iOrientation = 0;
		if (GetOrientationInternal() != iOldOrientation)
			invalidate_orientation_thumbnails();

		bSet = true;
	}
	if (bSet)
	{
		/* The map cache may hold the previous coordinates. */
		m_bGpsResolved.store(false);
	}
	return bSet;
}

bool QuiverFile::QuiverFileImpl::Modified() const
{
	return (0 != m_fDataModified) && !m_bSaving.load();
}

bool QuiverFile::QuiverFileImpl::IsSaving() const
{
	return m_bSaving.load();
}

void QuiverFile::QuiverFileImpl::SetSaving(bool bSaving)
{
	m_bSaving.store(bSaving);
}

bool QuiverFile::QuiverFileImpl::IsFolder() const
{
	/* Pure read of the info the constructor already obtained - deliberately no
	 * query here.  GetThumbnailTexture() tests this before doing anything else,
	 * so it is on the thumbnail worker path, and the sort comparators in
	 * ImageList call it on both operands; fetching on demand turned it into a
	 * blocking g_file_query_info() - a D-Bus round trip per call over gvfs - on
	 * exactly the trash:// case where the constructor's own query had already
	 * failed.  That stalled the queue until no video produced a thumbnail or a
	 * quick preview at all.  Enumeration supplies GFileInfo (see
	 * ImageList::EnumerateChildren), so the normal path is already warm. */
	bool isDir = false;
	if (NULL != m_pGFileInfo)
	{
		GFileType type = g_file_info_get_file_type(m_pGFileInfo);
		isDir = (G_FILE_TYPE_DIRECTORY == type);
	}
	return isDir;
}

std::string QuiverFile::QuiverFileImpl::GetFilePath() const
{
	std::string s;

	/* a default QuiverFile has no URI yet - an empty list hands one out - and
	 * g_file_new_for_uri(NULL) returns NULL, which then has no path to give */
	if (NULL == m_szURI)
		return s;

	GFile* file = g_file_new_for_uri(m_szURI);
	char* path = g_file_get_path(file);
	if (NULL != path)
	{
		s = path;
		g_free(path);
	}
	else
	{
		s = m_szURI;
	}
	g_object_unref(file);
	return s;
}


int QuiverFile::QuiverFileImpl::GetWidth()
{
    std::lock_guard<std::mutex> lock(m_MetadataMutex);
    if (-1 == m_iWidth)
    {
        if (IsVideoInternal())
            GetVideoDimensions(&m_iWidth, &m_iHeight);
        else
            GetImageDimensions(m_szURI, GetMimeTypeInternal(), &m_iWidth, &m_iHeight, KnownSize());
    }
	return m_iWidth;
}

int QuiverFile::QuiverFileImpl::GetHeight()
{
    std::lock_guard<std::mutex> lock(m_MetadataMutex);
    if (-1 == m_iHeight)
    {
        if (IsVideoInternal())
            GetVideoDimensions(&m_iWidth, &m_iHeight);
        else
            GetImageDimensions(m_szURI, GetMimeTypeInternal(), &m_iWidth, &m_iHeight, KnownSize());
    }
    return m_iHeight;
}


int QuiverFile::QuiverFileImpl::GetOrientation()
{
	std::lock_guard<std::mutex> lock(m_MetadataMutex);
	return GetOrientationInternal();
}

int QuiverFile::QuiverFileImpl::GetOrientationInternal()
{
    if (IsVideoInternal())
    {
        return 1;
    }

	if (0 != m_iOrientation && !(m_fDataModified & QUIVER_FILE_DATA_EXIF))
	{
		return m_iOrientation;
	}

	bool bWasExifLoaded = (m_fDataLoaded & QUIVER_FILE_DATA_EXIF);

	if (!(m_fDataLoaded & QUIVER_FILE_DATA_EXIF))
	{
		LoadExifDataInternal(false);
	}

	// if we have loaded the exif data or the orientation flag is set,
	// check the exif data for the orientation value.
	// otherwise just return the cached value
	if (0 == m_iOrientation || (m_fDataLoaded & QUIVER_FILE_DATA_EXIF))
	{
		if (m_fDataExists & QUIVER_FILE_DATA_EXIF)
		{
			std::shared_ptr<Exiv2::ExifData> pExifData = GetExifDataInternal(false);
			int orientation = 1;

			if (NULL != pExifData.get())
			{
				try
				{
					auto it = pExifData->findKey(
						Exiv2::ExifKey("Exif.Image.Orientation"));
					if (pExifData->end() != it)
					{
#if EXIV2_TEST_VERSION(0,28,0)
						orientation = it->toInt64();
#else
						orientation = it->toLong();
#endif
					}
				}
				catch (...)
				{
					orientation = 1;
				}
			}

			m_iOrientation = orientation;
		}
	}
	
	if (0 == m_iOrientation)
	{
		m_iOrientation = 1;
	}

	if (!bWasExifLoaded)
	{
		ReleaseMetadataIfNotModifiedInternal();
	}
	
	return m_iOrientation;
}

bool QuiverFile::QuiverFileImpl::SetOrientation(int iOrientation)
{
    std::lock_guard<std::mutex> lock(m_MetadataMutex);

    /* the tag only has these eight values, and a 0 or a 9 would be as wrong as
     * the wrong datatype was */
    if (iOrientation < 1 || iOrientation > 8)
    {
        return false;
    }

    LoadExifDataInternal(true);
	if (NULL == m_ExifData.get())
	{
		m_ExifData = std::make_shared<Exiv2::ExifData>();
		MemCounterAdd(g_memLiveExif, 1);
	}

	/* SetExifData() diffs what it is given against the load-time snapshot and
	 * resets the cache, so edit a private copy rather than the live one */
	std::shared_ptr<Exiv2::ExifData> pExifData =
		std::make_shared<Exiv2::ExifData>(*m_ExifData);

#if EXIV2_TEST_VERSION(0,28,0)
	Exiv2::Value::UniquePtr value = Exiv2::Value::create(Exiv2::unsignedShort);
#else
	Exiv2::Value::AutoPtr value = Exiv2::Value::create(Exiv2::unsignedShort);
#endif
	value->read(std::to_string(iOrientation));

	// operator[] creates the entry if it doesn't exist
	(*pExifData)["Exif.Image.Orientation"].setValue(value.get());

	bool res = SetExifDataInternal(pExifData);
	if (res)
	{
		m_iOrientation = iOrientation;
	}
	return res;
}

// =================================================================================================
// QuiverFile Wrapper Class
// =================================================================================================

QuiverFile::QuiverFile() : m_QuiverFilePtr( new QuiverFileImpl(NULL) )
{
}

QuiverFile::QuiverFile(const gchar*  uri)  : m_QuiverFilePtr( new QuiverFileImpl(uri) )
{
	
}

QuiverFile::QuiverFile(const gchar* uri, GFileInfo *info) : m_QuiverFilePtr( new QuiverFileImpl(uri,info) )
{
	
}
QuiverFile::~QuiverFile()
{
	
}

void QuiverFile::ClearThumbnailCache()
{
	QuiverFileImpl::c_ThumbnailCache.Clear();
}

bool QuiverFile::Modified() const
{
	return m_QuiverFilePtr ? m_QuiverFilePtr->Modified() : false;
}

bool QuiverFile::IsSaving() const
{
	return m_QuiverFilePtr ? m_QuiverFilePtr->IsSaving() : false;
}

void QuiverFile::SetSaving(bool bSaving)
{
	if (m_QuiverFilePtr)
	{
		m_QuiverFilePtr->SetSaving(bSaving);
	}
}

bool QuiverFile::IsFolder() const
{
	return m_QuiverFilePtr->IsFolder();
}

bool QuiverFile::IsVideo()
{
	return m_QuiverFilePtr->IsVideo();
}

bool QuiverFile::operator== (const QuiverFile &other) const
{
	bool bMatch = false;
	if (NULL != GetURI() && NULL != other.GetURI())
	{
		GFile* file1 = g_file_new_for_uri(GetURI());
		GFile* file2 = g_file_new_for_uri(other.GetURI());

		bMatch = g_file_equal(file1, file2);

		g_object_unref(file1);
		g_object_unref(file2);
	}
	else if (NULL == GetURI() && NULL == other.GetURI())
	{
		bMatch = true;
	}
	return bMatch;
}

bool QuiverFile::operator!= (const QuiverFile &other) const
{
	return !operator==(other);
}

const char* QuiverFile::GetMimeType()
{
	return m_QuiverFilePtr->GetMimeType();
}

GFileInfo* QuiverFile::GetFileInfo()
{
	GFileInfo* fileInfo = NULL;
	fileInfo = m_QuiverFilePtr->GetFileInfo();
	if (NULL != fileInfo)
	{
		g_object_ref(fileInfo);
	}
	return fileInfo;
}

unsigned long long QuiverFile::GetFileSize() const
{
	long long size = 0;
	GFileInfo *info = const_cast<QuiverFile*>(this)->GetFileInfo();
	if (NULL != info)
	{
		size = g_file_info_get_size(info);
		g_object_unref(info);
	}
	return size;
}

std::string QuiverFile::GetFileName() const
{
	return m_QuiverFilePtr->GetFileName();
}

std::string QuiverFile::GetFilePath() const
{
	return m_QuiverFilePtr->GetFilePath();
}

const gchar* QuiverFile::GetURI() const
{
	return m_QuiverFilePtr->m_szURI;
}

std::string QuiverFile::GetURIString() const
{
	return m_QuiverFilePtr ? m_QuiverFilePtr->GetURIString() : std::string();
}

std::string QuiverFile::QuiverFileImpl::GetURIString() const
{
	std::lock_guard<std::mutex> lock(m_MetadataMutex);
	return m_szURI ? std::string(m_szURI) : std::string();
}

void QuiverFile::QuiverFileImpl::SetURI(const gchar* new_uri)
{
	std::lock_guard<std::mutex> lock(m_MetadataMutex);
	if (NULL == new_uri)
		return;

	if (NULL != m_szURI)
	{
		unsigned int n_elements = G_N_ELEMENTS(ThumbnailSizes);
		for (unsigned int i = 0; i < n_elements; i++)
		{
			RemoveThumbnailCacheTextures(c_ThumbnailCache.m_mapThumbnailCache[ThumbnailSizes[i].size],
				m_szURI);
		}
		m_mapThumbnailExists.clear();
		delete [] m_szURI;
	}

	m_szURI = new gchar [ strlen(new_uri) + 1 ];
	g_stpcpy(m_szURI, new_uri);

	if (NULL != m_szMimeType)
	{
		g_free(m_szMimeType);
		m_szMimeType = NULL;
	}

	if (NULL != m_pGFileInfo)
	{
		GFile* file = g_file_new_for_uri(m_szURI);
		char* basename = g_file_get_basename(file);
		if (NULL != basename)
		{
			g_file_info_set_name(m_pGFileInfo, basename);
			g_file_info_set_display_name(m_pGFileInfo, basename);
			g_free(basename);
		}
		g_object_unref(file);
	}
}

void QuiverFile::SetURI(const gchar* newURI)
{
	if (m_QuiverFilePtr)
	{
		m_QuiverFilePtr->SetURI(newURI);
	}
}

QuiverFile QuiverFile::QuiverFileImpl::CreateCopy(const QuiverFile& src, const gchar* dst_uri)
{
	if (!src.m_QuiverFilePtr || !dst_uri)
		return QuiverFile(dst_uri);

	std::lock_guard<std::mutex> lockSrc(src.m_QuiverFilePtr->m_MetadataMutex);

	GFileInfo* dup_info = NULL;
	if (src.m_QuiverFilePtr->m_pGFileInfo)
	{
		dup_info = g_file_info_dup(src.m_QuiverFilePtr->m_pGFileInfo);
		GFile* file = g_file_new_for_uri(dst_uri);
		char* basename = g_file_get_basename(file);
		if (basename)
		{
			g_file_info_set_name(dup_info, basename);
			g_file_info_set_display_name(dup_info, basename);
			g_free(basename);
		}
		g_object_unref(file);
	}

	QuiverFile dst(dst_uri, dup_info);
	if (dup_info)
	{
		g_object_unref(dup_info);
	}

	if (dst.m_QuiverFilePtr)
	{
		std::lock_guard<std::mutex> lockDst(dst.m_QuiverFilePtr->m_MetadataMutex);
		dst.m_QuiverFilePtr->m_iWidth = src.m_QuiverFilePtr->m_iWidth;
		dst.m_QuiverFilePtr->m_iHeight = src.m_QuiverFilePtr->m_iHeight;
		dst.m_QuiverFilePtr->m_iOrientation = src.m_QuiverFilePtr->m_iOrientation;
		dst.m_QuiverFilePtr->m_cachedTimeT = src.m_QuiverFilePtr->m_cachedTimeT;
		dst.m_QuiverFilePtr->m_cachedMtime = src.m_QuiverFilePtr->m_cachedMtime;
		dst.m_QuiverFilePtr->m_cachedMetadataTimeT = src.m_QuiverFilePtr->m_cachedMetadataTimeT;
		if (src.m_QuiverFilePtr->m_szMimeType)
		{
			if (dst.m_QuiverFilePtr->m_szMimeType)
			{
				g_free(dst.m_QuiverFilePtr->m_szMimeType);
			}
			dst.m_QuiverFilePtr->m_szMimeType = g_strdup(src.m_QuiverFilePtr->m_szMimeType);
		}
		dst.m_QuiverFilePtr->m_ExifData = src.m_QuiverFilePtr->m_ExifData;
		dst.m_QuiverFilePtr->m_ExifDataOriginal = src.m_QuiverFilePtr->m_ExifDataOriginal;
		dst.m_QuiverFilePtr->m_XmpData = src.m_QuiverFilePtr->m_XmpData;
		dst.m_QuiverFilePtr->m_IptcData = src.m_QuiverFilePtr->m_IptcData;
		if (dst.m_QuiverFilePtr->m_ExifData)
			MemCounterAdd(g_memLiveExif, 1);
		if (dst.m_QuiverFilePtr->m_ExifDataOriginal)
			MemCounterAdd(g_memLiveExifOriginal, 1);
		if (dst.m_QuiverFilePtr->m_XmpData)
			MemCounterAdd(g_memLiveXmp, 1);
		if (dst.m_QuiverFilePtr->m_IptcData)
			MemCounterAdd(g_memLiveIptc, 1);
		dst.m_QuiverFilePtr->m_fDataLoaded = src.m_QuiverFilePtr->m_fDataLoaded;
		dst.m_QuiverFilePtr->m_fDataExists = src.m_QuiverFilePtr->m_fDataExists;
	}

	return dst;
}

QuiverFile QuiverFile::CreateCopy(const QuiverFile& src, const gchar* dstURI)
{
	return QuiverFileImpl::CreateCopy(src, dstURI);
}


void QuiverFile::SetLoadTimeInSeconds(double seconds)
{
	m_QuiverFilePtr->m_dLoadTimeSeconds = seconds;
}

double QuiverFile::GetLoadTimeInSeconds() const
{
	return m_QuiverFilePtr->m_dLoadTimeSeconds;
}

void QuiverFile::SetWidth(int w)
{
	std::lock_guard<std::mutex> lock(m_QuiverFilePtr->m_MetadataMutex);
	m_QuiverFilePtr->m_iWidth = w;
}
void QuiverFile::SetHeight(int h)
{
	std::lock_guard<std::mutex> lock(m_QuiverFilePtr->m_MetadataMutex);
	m_QuiverFilePtr->m_iHeight = h;
}

void QuiverFile::Reload()
{
	m_QuiverFilePtr->Reload();
}

guint64 QuiverFile::GetReloadGeneration() const
{
	std::lock_guard<std::mutex> lock(m_QuiverFilePtr->m_MetadataMutex);
	return m_QuiverFilePtr->m_nReloadGeneration;
}


void QuiverFile::QuiverFileImpl::GetVideoDimensions(gint *width, gint *height)
{
	/* Prefer the container metadata: it gives the coded frame size plus the
	 * pixel aspect ratio, without decoding a frame (fast). */
	gint n=1, d=1;
	gint w=0, h=0;

	if (QuiverVideoOps::Probe(m_szURI, NULL, &w, &h, &n, &d))
	{
		if (n > d)
			w = (gint)((w * n) / double(d) + .5);
		else
			h = (gint)((h * d) / double(n) + .5);
		*width = w;
		*height = h;
		return;
	}

	GdkTexture* tex = GetThumbnailTexture();
	if (NULL != tex)
	{
		*width = gdk_texture_get_width(tex);
		*height = gdk_texture_get_height(tex);
		g_object_unref(tex);
	}
}

/* Probes the header for the image's dimensions.  `known_size` is passed on so
 * the decoder never has to query the file itself: this runs on the icon view's
 * thumbnail worker thread, and a query there for a trash:// URI crashed inside
 * libgvfs (see is_size_too_large() in ImageDecoder.cpp). */
static void GetImageDimensions(const gchar *uri, const gchar* mimetype, gint *width, gint *height, goffset known_size)
{
	GFile* gfile = g_file_new_for_uri(uri);
	if (gfile)
	{
		ImageDecoder::GetDimensions(gfile, mimetype, width, height, known_size);
		g_object_unref(gfile);
	}
}


bool QuiverFile::IsWidthHeightSet() const
{
	std::lock_guard<std::mutex> lock(m_QuiverFilePtr->m_MetadataMutex);
	return (-1 != m_QuiverFilePtr->m_iWidth && -1 != m_QuiverFilePtr->m_iHeight);
}

int QuiverFile::GetWidth()
{
	return m_QuiverFilePtr->GetWidth();
}

int QuiverFile::GetHeight()
{
	return m_QuiverFilePtr->GetHeight();
}	

bool QuiverFile::IsWriteable()
{
	bool rval = false;

	GFileInfo* gFileInfo = GetFileInfo();
	if (NULL != gFileInfo)
	{
		rval = g_file_info_get_attribute_boolean(gFileInfo, G_FILE_ATTRIBUTE_ACCESS_CAN_WRITE);
		g_object_unref(gFileInfo);
	}
	return rval;
}

/* The largest already-cached thumbnail whose bucket is no larger than the one
 * @iSize resolves to, or NULL when there is none.  Never asks for a decode: a
 * view calls this to put something on screen while the size it really wants is
 * still being generated, and generating a placeholder would cost exactly what
 * the caller is trying to avoid. */
GdkTexture * QuiverFile::GetCachedThumbnailAtMost(int iSize /* = 0 */)
{
	return m_QuiverFilePtr->GetCachedThumbnailAtMost(iSize);
}

GdkTexture * QuiverFile::GetThumbnailTexture(int iSize /* = 0 */,
	QuiverVideoOps::VideoAbortFn abort_fn /* = NULL */,
	gpointer abort_data /* = NULL */)
{
	return m_QuiverFilePtr->GetThumbnailTexture(iSize, abort_fn, abort_data);
}

GdkTexture * QuiverFile::GetExifThumbnailTexture()
{
	return m_QuiverFilePtr->GetExifThumbnailTexture();
}

#if HAVE_GDK_PIXBUF
GdkPixbuf * QuiverFile::GetThumbnail(int iSize /* = 0 */,
	QuiverVideoOps::VideoAbortFn abort_fn /* = NULL */,
	gpointer abort_data /* = NULL */)
{
	return m_QuiverFilePtr->GetThumbnail(iSize, abort_fn, abort_data);
}

GdkPixbuf * QuiverFile::GetExifThumbnail()
{
	return m_QuiverFilePtr->GetExifThumbnail();
}
#endif

bool QuiverFile::HasThumbnail(int iSize )
{
	return m_QuiverFilePtr->HasThumbnail(iSize);
}

gchar* QuiverFile::GetIconName()
{
	if (IsFolder())
	{
		const char* special_name = QuiverUtils::GetSpecialFolderIconName(GetURI());
		if (special_name)
		{
			return g_strdup(special_name);
		}
	}

	gchar *icon_name = NULL;

	GFileInfo *file_info = GetFileInfo();
	
	if (NULL == file_info)
		return NULL;
	
	const char* content_type = g_file_info_get_content_type(file_info);
	GIcon* icon = g_content_type_get_icon(content_type);
	if (NULL != icon)
	{
		icon_name = g_icon_to_string(icon);
		g_object_unref(icon);
	}
	g_object_unref(file_info);
	return icon_name;
}

GdkTexture* QuiverFile::GetIconTexture(int width_desired, int height_desired)
{
	GtkIconTheme* icon_theme = gtk_icon_theme_get_for_display(gdk_display_get_default());
	gint size_wanted = MIN(width_desired, height_desired);
	GFileInfo* file_info = GetFileInfo();
	GdkTexture* texture = NULL;

	if (IsFolder())
	{
		if (file_info)
		{
			const char* custom_icon = g_file_info_get_attribute_string(file_info, "metadata::custom-icon");
			if (custom_icon && custom_icon[0])
			{
				GFile* cf = g_file_new_for_commandline_arg(custom_icon);
				texture = gdk_texture_new_from_file(cf, NULL);
				g_object_unref(cf);
				if (texture)
				{
					g_object_unref(file_info);
					return texture;
				}
			}
		}

		const char* special_name = QuiverUtils::GetSpecialFolderIconName(GetURI());
		if (special_name && gtk_icon_theme_has_icon(icon_theme, special_name))
		{
			GtkIconPaintable* paintable = gtk_icon_theme_lookup_icon(
				icon_theme, special_name, NULL, size_wanted, 1,
				GTK_TEXT_DIR_NONE, GTK_ICON_LOOKUP_FORCE_REGULAR);
			if (paintable)
			{
				GFile* icon_file = gtk_icon_paintable_get_file(paintable);
				if (icon_file)
				{
					texture = gdk_texture_new_from_file(icon_file, NULL);
					g_object_unref(icon_file);
				}
				g_object_unref(paintable);
				if (texture)
				{
					if (file_info) g_object_unref(file_info);
					return texture;
				}
			}
		}
	}

	const char* content_type = file_info ? g_file_info_get_content_type(file_info) : NULL;
	GIcon* icon = content_type ? g_content_type_get_icon(content_type) : NULL;

	if (NULL != icon)
	{
		if (G_IS_THEMED_ICON(icon))
		{
			const char* const* names = g_themed_icon_get_names(G_THEMED_ICON(icon));
			for (int i = 0; names && names[i]; ++i)
			{
				if (!gtk_icon_theme_has_icon(icon_theme, names[i]))
					continue;

				GtkIconPaintable* paintable = gtk_icon_theme_lookup_icon(
					icon_theme, names[i], NULL, size_wanted, 1,
					GTK_TEXT_DIR_NONE, GTK_ICON_LOOKUP_FORCE_REGULAR);
				if (NULL == paintable)
					continue;

				GFile* icon_file = gtk_icon_paintable_get_file(paintable);
				if (NULL != icon_file)
				{
					texture = gdk_texture_new_from_file(icon_file, NULL);
					g_object_unref(icon_file);
				}
				g_object_unref(paintable);
				if (NULL != texture)
					break;
			}
		}
		else if (G_IS_FILE_ICON(icon))
		{
			GFile* icon_file = g_file_icon_get_file(G_FILE_ICON(icon));
			if (NULL != icon_file)
			{
				texture = gdk_texture_new_from_file(icon_file, NULL);
			}
		}
		g_object_unref(icon);
	}

	if (NULL == texture)
	{
		GtkIconPaintable* paintable = gtk_icon_theme_lookup_icon(
			icon_theme, "image-x-generic", NULL, size_wanted, 1,
			GTK_TEXT_DIR_NONE, GTK_ICON_LOOKUP_FORCE_REGULAR);
		if (paintable)
		{
			GFile* icon_file = gtk_icon_paintable_get_file(paintable);
			if (icon_file)
			{
				texture = gdk_texture_new_from_file(icon_file, NULL);
				g_object_unref(icon_file);
			}
			g_object_unref(paintable);
		}
	}

	if (file_info)
		g_object_unref(file_info);

	return texture;
}

#if HAVE_GDK_PIXBUF
GdkPixbuf* QuiverFile::GetIcon(int width_desired,int height_desired)
{
	GdkTexture *tex = GetIconTexture(width_desired, height_desired);
	if (!tex) return NULL;
	GdkPixbuf *pb = texture_to_pixbuf(tex);
	g_object_unref(tex);
	return pb;
}
#endif


std::shared_ptr<Exiv2::ExifData> QuiverFile::GetExifData()
{
	// return a copy of the exif data
	std::shared_ptr<Exiv2::ExifData> pExifDataCopy;
	std::shared_ptr<Exiv2::ExifData> pExifData = m_QuiverFilePtr->GetExifData();
	if (pExifData)
	{
		pExifDataCopy = std::make_shared<Exiv2::ExifData>(*pExifData);
	}
	return pExifDataCopy;
}

std::shared_ptr<const Exiv2::ExifData> QuiverFile::GetExifDataShared() const
{
	return m_QuiverFilePtr->GetExifData();
}

std::shared_ptr<const Exiv2::ExifData> QuiverFile::GetExifDataOriginal() const
{
	return m_QuiverFilePtr->GetExifDataOriginal();
}

std::shared_ptr<const Exiv2::XmpData> QuiverFile::GetXmpData()
{
	/* handed out as a shared, read-only pointer on purpose: copying it the
	 * way GetExifData() does would repeat that cost for every viewer of it */
	return m_QuiverFilePtr->GetXmpData();
}

std::shared_ptr<const Exiv2::IptcData> QuiverFile::GetIptcData()
{
	return m_QuiverFilePtr->GetIptcData();
}

bool QuiverFile::SetExifData(std::shared_ptr<Exiv2::ExifData> pExifData)
{
	return m_QuiverFilePtr->SetExifData(pExifData);
}


int QuiverFile::GetOrientation()
{
	return m_QuiverFilePtr->GetOrientation();
}

bool QuiverFile::SetOrientation(int iOrientation)
{
	return m_QuiverFilePtr->SetOrientation(iOrientation);
}


void QuiverFile::RemoveCachedThumbnail(int iSize /* = 0*/)
{
	ThumbnailSize* thumbSize = NULL;
	const std::string uri = m_QuiverFilePtr->GetURIString();
	
	unsigned int n_elements = G_N_ELEMENTS(ThumbnailSizes);
	for (unsigned int i = 0 ; i < n_elements; i++)
	{
		if (-1 == iSize)
		{
			// remove all
			RemoveThumbnailCacheTextures(m_QuiverFilePtr->c_ThumbnailCache.m_mapThumbnailCache[ThumbnailSizes[i].size],
				uri.c_str());
			gchar * thumb_path ;
			thumb_path = quiver_thumbnail_path_for_uri(uri.c_str(),ThumbnailSizes[i].name);
			g_remove(thumb_path);
			g_free (thumb_path);
			gchar * legacy_thumb_path = quiver_thumbnail_path_for_uri_legacy(uri.c_str(),ThumbnailSizes[i].name);
			g_remove(legacy_thumb_path);
			g_free (legacy_thumb_path);
			
		}
		else if (iSize <= ThumbnailSizes[i].size || i == n_elements - 1 )
		{
			thumbSize = &ThumbnailSizes[i];
			break;
		}
	}
	
	if (-1 != iSize && thumbSize)
	{
		RemoveThumbnailCacheTextures(m_QuiverFilePtr->c_ThumbnailCache.m_mapThumbnailCache[thumbSize->size],
			uri.c_str());
	
		gchar * thumb_path ;
		thumb_path = quiver_thumbnail_path_for_uri(uri.c_str(),thumbSize->name);
		g_remove(thumb_path);
		g_free (thumb_path);
		gchar * legacy_thumb_path = quiver_thumbnail_path_for_uri_legacy(uri.c_str(),thumbSize->name);
		g_remove(legacy_thumb_path);
		g_free (legacy_thumb_path);
	}

	{
		std::lock_guard<std::mutex> lock(m_QuiverFilePtr->m_MetadataMutex);
		if (NULL != m_QuiverFilePtr->m_szURI && 0 == g_strcmp0(m_QuiverFilePtr->m_szURI, uri.c_str()))
			m_QuiverFilePtr->m_mapThumbnailExists.clear();
	}

	for (unsigned int i = 0; i < G_N_ELEMENTS(ThumbnailSizes); i++)
	{
		gchar* fail_path = quiver_thumbnail_fail_path_for_uri(uri.c_str(),
			ThumbnailSizes[i].name);
		g_remove(fail_path);
		g_free(fail_path);
	}

	/* Markers written before the size became part of the key are no longer read,
	 * but drop them here so they do not linger in the cache forever. */
	gchar* legacy_hash = quiver_thumbnail_hash_filename(uri.c_str());
	gchar* legacy_fail_path = g_build_filename(g_get_user_cache_dir(), "thumbnails",
		"fail", "quiver-" PACKAGE_VERSION, legacy_hash, NULL);
	g_remove(legacy_fail_path);
	g_free(legacy_fail_path);
	g_free(legacy_hash);
}

time_t QuiverFile::GetTimeT(bool fromExif /* = true */) const
{
	return m_QuiverFilePtr->GetTimeT(fromExif);
}

bool QuiverFile::HasCachedTimeT() const
{
	if (m_QuiverFilePtr)
	{
		return m_QuiverFilePtr->HasCachedTimeT();
	}
	return false;
}

bool QuiverFile::HasDateMetadata() const
{
	if (m_QuiverFilePtr)
	{
		return m_QuiverFilePtr->HasDateMetadata();
	}
	return false;
}

bool QuiverFile::IsDateMetadataResolved() const
{
	if (m_QuiverFilePtr)
	{
		return m_QuiverFilePtr->IsDateMetadataResolved();
	}
	return false;
}

bool QuiverFile::ResolveDateTaken() const
{
	if (m_QuiverFilePtr)
	{
		// const_cast is safe here: ResolveMetadataTimeT() only mutates cache state
		// (m_bMetadataDateResolved, m_cachedMetadataTimeT) which is logically
		// part of the object's observable const state (lazy initialization).
		return const_cast<QuiverFileImpl*>(m_QuiverFilePtr.get())->ResolveMetadataTimeT();
	}
	return false;
}

bool QuiverFile::ResolveMetadataForIndex() const
{
	if (m_QuiverFilePtr)
	{
		return const_cast<QuiverFileImpl*>(m_QuiverFilePtr.get())->ResolveMetadataForIndex();
	}
	return false;
}

bool QuiverFile::IsMetadataResolvedForIndex() const
{
	if (m_QuiverFilePtr)
	{
		return m_QuiverFilePtr->IsMetadataResolvedForIndex();
	}
	return false;
}

bool QuiverFile::HasCachedDateTaken() const
{
	if (m_QuiverFilePtr)
	{
		return m_QuiverFilePtr->HasCachedDateTaken();
	}
	return false;
}

bool QuiverFile::GetCachedDateTaken(time_t& outTime) const
{
	if (m_QuiverFilePtr)
	{
		return m_QuiverFilePtr->GetCachedDateTaken(outTime);
	}
	return false;
}

bool QuiverFile::GetGPSCoordinates(double& outLat, double& outLon, bool& outHasAlt, double& outAlt) const
{
	if (m_QuiverFilePtr)
	{
		return m_QuiverFilePtr->GetGPSCoordinates(outLat, outLon, outHasAlt, outAlt);
	}
	return false;
}

bool QuiverFile::HasGPS() const
{
	double lat = 0.0, lon = 0.0, alt = 0.0;
	bool hasAlt = false;
	return GetGPSCoordinates(lat, lon, hasAlt, alt);
}

bool QuiverFile::HasCachedGPS() const
{
	double lat = 0.0, lon = 0.0, alt = 0.0;
	bool hasAlt = false;
	return GetCachedGPSCoordinates(lat, lon, hasAlt, alt);
}

bool QuiverFile::GetCachedGPSCoordinates(double& outLat, double& outLon,
	bool& outHasAlt, double& outAlt) const
{
	if (m_QuiverFilePtr)
	{
		return m_QuiverFilePtr->GetCachedGPSCoordinates(outLat, outLon,
			outHasAlt, outAlt);
	}
	return false;
}

static gchar* quiver_thumbnail_hash_filename(const char* uri)
{
	unsigned char* digest = NULL;
	MD5 md5((unsigned char*)uri);	
	digest = md5.raw_digest();
	
	char szMD5Hash[37];
	g_snprintf(szMD5Hash,37,"%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x.png",
	           digest[0], digest[1], digest[2], digest[3], digest[4],
	           digest[5], digest[6], digest[7], digest[8], digest[9],
    	       digest[10], digest[11], digest[12], digest[13],
        	   digest[14], digest[15]);
	delete [] digest;

	return g_strdup(szMD5Hash);
}

gchar* quiver_thumbnail_path_for_uri(const char* uri, const char* szSize)
{
	// freedesktop.org Thumbnail Managing Standard 0.9.0:
	// $XDG_CACHE_HOME/thumbnails/{normal,large,x-large,xx-large}/<md5>.png
	gchar* hash = quiver_thumbnail_hash_filename(uri);
	gchar* path = g_build_filename(g_get_user_cache_dir(), "thumbnails", szSize, hash, NULL);
	g_free(hash);
	return path;
}

static gchar* quiver_thumbnail_path_for_uri_legacy(const char* uri, const char* szSize)
{
	// old pre-0.9 location (~/.thumbnails), kept as a read fallback so
	// thumbnails generated by older Quiver builds are still reused.
	gchar* hash = quiver_thumbnail_hash_filename(uri);
	gchar* path = g_build_filename(g_get_home_dir(), ".thumbnails", szSize, hash, NULL);
	g_free(hash);
	return path;
}

/* Keyed by size as well as URI: a thumbnail that fails to generate at 128 says
 * nothing about whether 512 can be generated, and treating it as if it did meant
 * one failure suppressed every larger size for the rest of the file's life. */
static gchar* quiver_thumbnail_fail_path_for_uri(const char* uri, const char* size_name)
{
	gchar* hash = quiver_thumbnail_hash_filename(uri);
	gchar* path = g_build_filename(g_get_user_cache_dir(), "thumbnails", "fail",
		"quiver-" PACKAGE_VERSION, size_name, hash, NULL);
	g_free(hash);
	return path;
}

static void quiver_thumbnail_write_fail_marker(const char* uri, const char* size_name, time_t mtime)
{
	gchar* fail_path = quiver_thumbnail_fail_path_for_uri(uri, size_name);
	gchar* fail_dir = g_path_get_dirname(fail_path);
	g_mkdir_with_parents(fail_dir, S_IRUSR | S_IWUSR | S_IXUSR);
	g_free(fail_dir);

	gchar *temp_file_name = g_strconcat(fail_path, ".XXXXXX", NULL);
	gint fhandle = g_mkstemp(temp_file_name);
	if (-1 != fhandle)
	{
		close(fhandle);
		guint32 pixel = 0;
		GBytes *bytes = g_bytes_new_static(&pixel, 4);
		GdkTexture *marker = gdk_memory_texture_new(1, 1, GDK_MEMORY_DEFAULT, bytes, 4);
		g_bytes_unref(bytes);
		if (marker)
		{
			ImageDecoder::SaveThumbnail(marker, fail_path, uri, mtime, 0, 1, 1, 1);
			g_object_unref(marker);
		}
		g_remove(temp_file_name);
	}
	g_free(temp_file_name);
	g_free(fail_path);
}

static gboolean quiver_thumbnail_fail_marker_valid(const char* uri, const char* size_name, time_t mtime)
{
	gchar* fail_path = quiver_thumbnail_fail_path_for_uri(uri, size_name);
	if (!g_file_test(fail_path, G_FILE_TEST_EXISTS))
	{
		g_free(fail_path);
		return FALSE;
	}
	std::map<std::string, std::string> meta;
	int w = -1, h = -1;
	gboolean valid = FALSE;
	if (read_png_metadata_and_dimensions(fail_path, meta, &w, &h))
	{
		auto itr = meta.find("Thumb::MTime");
		if (itr != meta.end() && mtime == (time_t)atol(itr->second.c_str()))
		{
			valid = TRUE;
		}
	}
	g_free(fail_path);
	return valid;
}

static void thread_save_thumbnail(gpointer data, gpointer user_data)
{
	(void)user_data;
	ThumbnailSaveThreadData* thumb_data = (ThumbnailSaveThreadData*)data;
	if (thumb_data->m_pTexture)
	{
		ImageDecoder::SaveThumbnail(thumb_data->m_pTexture,
		                            thumb_data->m_strPath.c_str(),
		                            thumb_data->m_strURI.c_str(),
		                            thumb_data->m_mtime,
		                            thumb_data->m_iSize,
		                            thumb_data->m_iWidth,
		                            thumb_data->m_iHeight,
		                            thumb_data->m_iOrientation);
	}
	delete thumb_data;
}
