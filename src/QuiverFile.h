#ifndef FILE_QUIVER_FILE_H
#define FILE_QUIVER_FILE_H


#include <memory>
#include <string>

#include <gio/gio.h>

#include <gdk/gdk.h>
#if HAVE_GDK_PIXBUF
#include <gdk-pixbuf/gdk-pixbuf.h>
#endif

#include <boost/shared_ptr.hpp>

#include "QuiverVideoOps.h"

namespace Exiv2 {
class ExifData;
class XmpData;
class IptcData;
}

class QuiverFile {
	// Associations
	// Attributes
public:

	typedef enum _QuiverDataFlags
	{
		QUIVER_FILE_DATA_NONE = 0,
		QUIVER_FILE_DATA_INFO = 1 << 0,
		QUIVER_FILE_DATA_EXIF = 1 << 1,
		QUIVER_FILE_DATA_IPTC = 1 << 2,
		QUIVER_FILE_DATA_DB   = 1 << 3,
	} QuiverDataFlags;

	friend class MetadataPrefetch;

	// Operations
	
	QuiverFile();
	QuiverFile(const gchar*  uri);
	QuiverFile(const gchar* , GFileInfo *info);
	~QuiverFile();

	static void ClearThumbnailCache();
	static void FlushThumbnailThreadPool();

	const gchar* GetURI() const;
	/* Copy the URI while holding the metadata lock.  GetURI() returns a raw
	 * pointer that can be freed by a concurrent SetURI(). */
	std::string GetURIString() const;
	void SetURI(const gchar* newURI);
	static QuiverFile CreateCopy(const QuiverFile& src, const gchar* dstURI);

	bool HasThumbnail(int iSize = 0);

	bool Modified() const;
	bool IsSaving() const;
	void SetSaving(bool bSaving);

	bool IsFolder() const;
	bool IsVideo();

	/* The largest already-cached thumbnail whose bucket is no larger than the
	 * one @iSize would resolve to, or NULL when there is none.  @iSize is a
	 * requested size and is rounded up to a standard size the same way
	 * GetThumbnailTexture() does, so a request below the smallest bucket still
	 * considers that bucket.
	 *
	 * Never generates: a view uses this to show something while the size it
	 * actually wants is being decoded, so generating a placeholder would cost
	 * what the caller is trying to avoid.  Only buckets already decoded or
	 * already on disk are considered. */
	GdkTexture* GetCachedThumbnailAtMost(int iSize = 0);

	GdkTexture *GetThumbnailTexture(int iSize = 0,
		QuiverVideoOps::VideoAbortFn abort_fn = NULL,
		gpointer abort_data = NULL);
	GdkTexture *GetExifThumbnailTexture();
	GdkTexture *GetIconTexture(int width_desired, int height_desired);

#if HAVE_GDK_PIXBUF
	GdkPixbuf *GetExifThumbnail();
	GdkPixbuf *GetThumbnail(int iSize = 0,
		QuiverVideoOps::VideoAbortFn abort_fn = NULL,
		gpointer abort_data = NULL);
	GdkPixbuf* GetIcon(int width_desired,int height_desired);
#endif
	
	void RemoveCachedThumbnail(int iSize = 0);

	std::shared_ptr<Exiv2::ExifData> GetExifData();
	/* Shared, read-only view of the parsed EXIF.  GetExifData() deep-copies
	 * every entry, which for a camera original is thousands of them - fine
	 * for an edit path, far too expensive for redrawing a tab. */
	std::shared_ptr<const Exiv2::ExifData> GetExifDataShared() const;
	/* The EXIF exactly as it was parsed from disk, i.e. the "nothing edited
	 * yet" baseline.  A saver diffs the live GetExifData() against this so
	 * only the tags the user actually touched get rewritten. */
	std::shared_ptr<const Exiv2::ExifData> GetExifDataOriginal() const;
	std::shared_ptr<const Exiv2::XmpData> GetXmpData();
	std::shared_ptr<const Exiv2::IptcData> GetIptcData();
	bool SetExifData(std::shared_ptr<Exiv2::ExifData> pExifData);
	
	const char* GetMimeType();
	GFileInfo* GetFileInfo();

	unsigned long long GetFileSize() const;
	
	gchar* GetIconName();
	
	void Reload();
	guint64 GetReloadGeneration() const;
	
	std::string GetFileName() const;
	std::string GetFilePath() const;

	bool IsWidthHeightSet() const;

	int GetWidth();
	int GetHeight();

	
	int GetOrientation() ;
	/* Records @iOrientation as the Orientation tag, dropping any cached
	 * thumbnails that were rendered at the old one.  Rejects anything outside
	 * 1..8 (Exif 2.3 4.6.4).  The value is written as a SHORT on purpose:
	 * handing Exifdatum an int picks its int32 operator and stores SLongValue,
	 * TIFF type 9, which is not a legal datatype for this tag and which
	 * conformant readers silently drop. */
	bool SetOrientation(int iOrientation);
	
	time_t GetTimeT(bool fromExif = true) const;
	bool HasCachedTimeT() const;
	// true when the timestamp GetTimeT() reports came from real metadata
	// (EXIF DateTimeOriginal or a video container date) rather than from
	// the filesystem modification-time fallback
	bool HasDateMetadata() const;
	bool IsDateMetadataResolved() const;

	/* Date-taken cache used by the filter metadata scan.  The Resolve method
	 * may parse EXIF/container metadata, so only call it from a worker (the
	 * map/metadata index).  The Get/Has methods never parse and are safe in a
	 * GUI predicate. */
	bool ResolveDateTaken() const;
	bool HasCachedDateTaken() const;
	bool GetCachedDateTaken(time_t& outTime) const;

	/* One metadata read for the date/GPS index: resolves GPS, then the
	 * date-taken, so both share a single EXIF parse on photos, and releases
	 * the parsed metadata afterwards.  Worker threads only. */
	bool ResolveMetadataForIndex() const;
	/* True once both the GPS and date-taken halves of the combined pass have
	 * been cached (including "no GPS"/"no date" results). */
	bool IsMetadataResolvedForIndex() const;

	/* Cached GPS lookup.  Photos are read from EXIF; videos from the
	 * container's ISO 6709 location tag (falling back to embedded EXIF).
	 * The parse happens once and is cached on the shared implementation, so
	 * the map's spatial index can call this for every file cheaply. */
	bool GetGPSCoordinates(double& outLat, double& outLon, bool& outHasAlt, double& outAlt) const;
	bool HasGPS() const;
	/* Cached-only GPS lookup: never parses metadata.  Use these from GUI
	 * filter predicates; Resolve GPS on the metadata worker first. */
	bool HasCachedGPS() const;
	bool GetCachedGPSCoordinates(double& outLat, double& outLon,
		bool& outHasAlt, double& outAlt) const;
	
	double GetLoadTimeInSeconds() const;
	
	void SetWidth(int );
	void SetHeight(int);
	void SetLoadTimeInSeconds(double);
	bool IsWriteable();
	
	bool operator== (const QuiverFile &other) const;
	bool operator!= (const QuiverFile &other) const;

private:
	class QuiverFileImpl;
	boost::shared_ptr<QuiverFileImpl> m_QuiverFilePtr;

public:
	boost::shared_ptr<QuiverFileImpl> GetImpl() const { return m_QuiverFilePtr; }

};

#endif
