#pragma once

#include <mist/defines.h>

#include <cstdint>

namespace Mist {
  /// How much shared memory may be in use, by anything, while a live track that has a page larger
  /// than the default size takes memory for a page up to pageEnd bytes. Growing a page past its
  /// default size leaves half free. The track's later pages may use up to three quarters, so that
  /// the media after a large key still fits. The rest stays free for tracks that never grow a page:
  /// every stream needs those, and they are written without checking what is left. It also keeps
  /// these tracks from filling shared memory up to where the node counts as unhealthy (90%).
  /// A file's page takes its whole memory when it loads, under the same limit for its size.
  /// Zero means there is no limit.
  inline uint64_t dataPageGrowthLimit(uint64_t shmTotal, uint64_t pageEnd) {
    return pageEnd > DEFAULT_DATA_PAGE_SIZE ? shmTotal / 2 : shmTotal / 4 * 3;
  }

  /// Why a page of such a track cannot get memory up to pageEnd bytes, or FRAME_REFUSED_NONE if it
  /// can. That memory is already part of shmUsed.
  inline uint8_t dataPageGrowthRefusal(uint64_t shmTotal, uint64_t shmUsed, uint64_t pageEnd) {
    const uint64_t limit = dataPageGrowthLimit(shmTotal, pageEnd);
    if (!limit) { return FRAME_REFUSED_NONE; }
    if (pageEnd > limit) { return FRAME_REFUSED_SHM_SMALL; }
    return shmUsed > limit ? FRAME_REFUSED_SHM_BUSY : FRAME_REFUSED_NONE;
  }
} // namespace Mist
