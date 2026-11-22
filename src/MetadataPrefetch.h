#ifndef METADATA_PREFETCH_H
#define METADATA_PREFETCH_H

#include "QuiverFile.h"

#include <functional>
#include <memory>

class MetadataPrefetch
{
public:
	using DoneCallback = std::function<void()>;

	struct TaskState;

	static void Request(const QuiverFile& file, DoneCallback onDone = DoneCallback());
};

#endif
