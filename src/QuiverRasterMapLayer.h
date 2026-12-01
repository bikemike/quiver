#ifndef FILE_QUIVER_RASTER_MAP_LAYER_H
#define FILE_QUIVER_RASTER_MAP_LAYER_H

#ifdef __cplusplus
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <type_traits>
#include <utility>
#define this self
#endif
#include <shumate/shumate.h>
#ifdef __cplusplus
#undef this
#endif

G_BEGIN_DECLS

ShumateLayer* quiver_raster_map_layer_new(ShumateMapSource* source,
	ShumateViewport* viewport);

G_END_DECLS

#endif // FILE_QUIVER_RASTER_MAP_LAYER_H
