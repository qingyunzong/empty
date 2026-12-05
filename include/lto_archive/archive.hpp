#ifndef LTO_ARCHIVE_ARCHIVE_HPP
#define LTO_ARCHIVE_ARCHIVE_HPP

#include "lto_archive/index_codec.hpp"
#include "lto_archive/tape.hpp"
#include "lto_archive/types.hpp"

#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace lto_archive {

struct ArchiveConfig {
    std::uint32_t block_size = 4096;
    bool repair_on_mount = true;
};

class GenerationView {
public:
    GenerationView(const TapePartition& data,
                   IndexRecord record,
                   std::vector<IndexRecord> chainPrefix);

    std::uint64_t generation() const;
    const IndexRecord& index() const;

    std::vector<std::string> listFiles() const;
    bool hasFile(const std::string& name) const;
    FileInfo fileInfo(const std::string& name) const;

    Bytes readFile(const std::string& name) const;
    std::string readFileString(const std::string& name) const;

    ReclaimReport reclaimReport() const;

private:
    const TapePartition& data_;
    IndexRecord record_;
    std::vector<IndexRecord> chain_prefix_;
};

class ArchiveEngine {
public:
    ArchiveEngine(TapeMedia& media, ArchiveConfig config = {});
    ArchiveEngine(std::unique_ptr<TapeMedia> media, ArchiveConfig config = {});

    static std::unique_ptr<ArchiveEngine> openOrCreate(
        const std::filesystem::path& directory, ArchiveConfig config = {});

    const MountReport& mountReport() const;
    std::uint64_t currentGeneration() const;
    std::vector<std::uint64_t> generationChain() const;
    TapeMedia& media() const;

    std::vector<std::string> listFiles() const;
    bool hasFile(const std::string& name) const;
    FileInfo fileInfo(const std::string& name) const;

    Bytes readFile(const std::string& name) const;
    std::string readFileString(const std::string& name) const;

    void writeFile(const std::string& name, const Bytes& data);
    void writeFile(const std::string& name, std::string_view data);
    void appendFile(const std::string& name, const Bytes& data);
    void appendFile(const std::string& name, std::string_view data);
    void writeAt(const std::string& name, std::uint64_t offset, const Bytes& data);
    void writeAt(const std::string& name, std::uint64_t offset, std::string_view data);
    void deleteFile(const std::string& name);

    std::unique_ptr<GenerationView> openGeneration(std::uint64_t generation) const;
    ReclaimReport reclaimReport() const;

private:
    void mount();
    void publishChain(std::vector<IndexRecord> chain);
    void rebuildCatalog();
    Extent appendDataExtent(std::uint64_t fileOffset, const Bytes& data);
    void writeCommitRecord(IndexRecord& record);
    void commitCurrent();
    void createGenesis();

    std::unique_ptr<TapeMedia> owned_media_;
    TapeMedia& media_;
    ArchiveConfig config_;
    MountReport mount_report_;
    IndexRecord current_index_;
    std::vector<IndexRecord> generation_chain_;
    std::map<std::uint64_t, IndexRecord> records_by_generation_;
    std::map<std::uint64_t, std::uint64_t> generation_by_self_;
    std::map<std::string, FileEntry> active_files_;
    std::uint64_t next_file_id_ = 1;
};

} // namespace lto_archive

#endif
