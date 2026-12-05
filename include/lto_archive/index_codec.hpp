#ifndef LTO_ARCHIVE_INDEX_CODEC_HPP
#define LTO_ARCHIVE_INDEX_CODEC_HPP

#include "lto_archive/tape.hpp"
#include "lto_archive/types.hpp"

#include <optional>
#include <vector>

namespace lto_archive {

struct ScannedIndex {
    IndexRecord record;
    std::uint64_t block_span = 0;
};

Bytes encodeIndex(const IndexRecord& record);
IndexRecord decodeIndex(const Bytes& wire);
std::optional<ScannedIndex> readIndexAt(const IBlockStore& store,
                                         std::uint64_t blockPosition);
std::vector<ScannedIndex> scanDataIndexes(const TapePartition& data);

} // namespace lto_archive

#endif
