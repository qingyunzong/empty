#include "gpt/gpt.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

using namespace gpt;

namespace {

uint64_t parseSize(const std::string& text) {
    std::string number = text;
    uint64_t multiplier = 1;
    if (number.size() >= 3U && number.compare(number.size() - 3U, 3U, "KiB") == 0) {
        multiplier = 1024ULL;
        number.resize(number.size() - 3U);
    } else if (number.size() >= 3U && number.compare(number.size() - 3U, 3U, "MiB") == 0) {
        multiplier = 1024ULL * 1024ULL;
        number.resize(number.size() - 3U);
    } else if (number.size() >= 3U && number.compare(number.size() - 3U, 3U, "GiB") == 0) {
        multiplier = 1024ULL * 1024ULL * 1024ULL;
        number.resize(number.size() - 3U);
    } else if (number.size() >= 2U && number.compare(number.size() - 2U, 2U, "KB") == 0) {
        multiplier = 1000ULL;
        number.resize(number.size() - 2U);
    } else if (number.size() >= 2U && number.compare(number.size() - 2U, 2U, "MB") == 0) {
        multiplier = 1000ULL * 1000ULL;
        number.resize(number.size() - 2U);
    } else if (number.size() >= 2U && number.compare(number.size() - 2U, 2U, "GB") == 0) {
        multiplier = 1000ULL * 1000ULL * 1000ULL;
        number.resize(number.size() - 2U);
    } else if (!number.empty() && (number.back() == 'K' || number.back() == 'k')) {
        multiplier = 1024ULL;
        number.pop_back();
    } else if (!number.empty() && (number.back() == 'M' || number.back() == 'm')) {
        multiplier = 1024ULL * 1024ULL;
        number.pop_back();
    } else if (!number.empty() && (number.back() == 'G' || number.back() == 'g')) {
        multiplier = 1024ULL * 1024ULL * 1024ULL;
        number.pop_back();
    }
    if (number.empty()) {
        throw GptError("invalid size: " + text);
    }
    uint64_t value = 0;
    for (char c : number) {
        if (c < '0' || c > '9') {
            throw GptError("invalid size number: " + text);
        }
        value = value * 10ULL + static_cast<uint64_t>(c - '0');
    }
    return value * multiplier;
}

Guid resolveType(const std::string& text) {
    if (text == "efi" || text == "esp" || text == "efi-system") return Guid::efiSystemPartition();
    if (text == "msr" || text == "microsoft-reserved") return Guid::microsoftReservedPartition();
    if (text == "ms-data" || text == "basic-data" || text == "microsoft-basic-data") {
        return Guid::microsoftBasicData();
    }
    if (text == "winre" || text == "windows-recovery") return Guid::windowsRecoveryEnvironment();
    if (text == "linux" || text == "linux-fs" || text == "linux-filesystem") {
        return Guid::linuxFilesystem();
    }
    if (text == "swap" || text == "linux-swap") return Guid::linuxSwap();
    if (text == "lvm" || text == "linux-lvm") return Guid::linuxLvm();
    if (text == "raid" || text == "linux-raid") return Guid::linuxRaid();
    return Guid::parse(text);
}

uint32_t optionSector(const std::vector<std::string>& args, std::size_t& index) {
    if (index + 1U >= args.size()) {
        throw GptError("missing value for --sector");
    }
    const uint64_t value = parseSize(args[index + 1U]);
    ++index;
    if (value != kSectorSize512 && value != kSectorSize4096) {
        throw GptError("--sector must be 512 or 4096");
    }
    return static_cast<uint32_t>(value);
}

void printReport(const LoadReport& report) {
    std::printf("MBR valid before load: %s\n", report.mbrValidBefore ? "yes" : "no");
    std::printf("Primary  header CRC=%s entry CRC=%s self-LBA=%s valid=%s\n",
                report.primaryHeaderCrcOk ? "ok" : "BAD",
                report.primaryEntryCrcOk ? "ok" : "BAD",
                report.primarySelfLbaOk ? "ok" : "BAD",
                report.primaryTableValid ? "yes" : "no");
    std::printf("Backup   header CRC=%s entry CRC=%s self-LBA=%s valid=%s\n",
                report.backupHeaderCrcOk ? "ok" : "BAD",
                report.backupEntryCrcOk ? "ok" : "BAD",
                report.backupSelfLbaOk ? "ok" : "BAD",
                report.backupTableValid ? "yes" : "no");
    if (report.resizeDetected) {
        std::printf("Resize detected: backup table relocated to new last LBA\n");
    }
    for (const std::string& issue : report.issues) {
        std::printf("  issue: %s\n", issue.c_str());
    }
    for (const RepairAction& action : report.repairs) {
        std::printf("  repair: [%d] %s\n", static_cast<int>(action.kind), action.detail.c_str());
    }
    std::printf("Healed: %s\n", report.healed ? "yes" : "no");
}

void printDisk(const GptDisk& disk, const LoadReport& report) {
    printReport(report);
    std::printf("Sector size: %u bytes\n", disk.sectorSize());
    std::printf("Total sectors: %llu  Last LBA: %llu\n",
                static_cast<unsigned long long>(disk.totalSectors()),
                static_cast<unsigned long long>(disk.lastLba()));
    std::printf("Usable LBA range: [%llu, %llu]\n",
                static_cast<unsigned long long>(disk.firstUsableLba()),
                static_cast<unsigned long long>(disk.lastUsableLba()));
    std::printf("Disk GUID: %s\n", disk.diskGuid().toString().c_str());
    std::printf("Partitions: %zu\n", disk.partitionCount());
    for (std::size_t i = 0; i < disk.partitionCount(); ++i) {
        const PartitionInfo info = disk.partitionInfo(i);
        const std::string typeName = knownGuidName(info.typeGuid);
        std::printf("  [%zu] %-24s %s %s  LBA %llu..%llu (%llu bytes) attrs=0x%016llX\n",
                    i, info.name.c_str(), info.typeGuid.toString().c_str(),
                    typeName.empty() ? "(custom)" : typeName.c_str(),
                    static_cast<unsigned long long>(info.firstLba),
                    static_cast<unsigned long long>(info.lastLba),
                    static_cast<unsigned long long>(info.byteCount(disk.sectorSize())),
                    static_cast<unsigned long long>(info.attributes));
        std::printf("       unique=%s\n", info.uniqueGuid.toString().c_str());
    }
}

void printUsage() {
    std::printf(
        "gpttool - embeddable GPT core CLI\n"
        "Usage:\n"
        "  gpttool create <image> <size> [--sector 512|4096] [--guid <guid>]\n"
        "  gpttool info <image> [--sector 512|4096]\n"
        "  gpttool add <image> --name <name> --size <size> [--type <guid|alias>]\n"
        "                [--align <bytes>] [--attr <hex>] [--sector 512|4096]\n"
        "  gpttool rm <image> <index> [--sector 512|4096]\n"
        "  gpttool rename <image> <index> <name> [--sector 512|4096]\n"
        "  gpttool resize-image <image> <new-size>\n"
        "Sizes accept bytes or K/M/G (binary) and KiB/MiB/GiB suffixes.\n");
}

int runCreate(const std::vector<std::string>& args) {
    if (args.size() < 3U) {
        printUsage();
        return 2;
    }
    const std::string path = args[1];
    const uint64_t size = parseSize(args[2]);
    uint32_t sector = kSectorSize512;
    CreateOptions options;
    for (std::size_t i = 3; i < args.size(); ++i) {
        if (args[i] == "--sector") {
            sector = optionSector(args, i);
        } else if (args[i] == "--guid" && i + 1U < args.size()) {
            options.diskGuid = Guid::parse(args[++i]);
        } else {
            throw GptError("unknown create argument: " + args[i]);
        }
    }
    std::unique_ptr<FileBlockDevice> file = FileBlockDevice::create(path, size);
    auto disk = GptDisk::create(*file, sector, options);
    std::printf("Created GPT image %s (%llu bytes, sector %u)\n", path.c_str(),
                static_cast<unsigned long long>(size), sector);
    std::printf("Disk GUID: %s\n", disk->diskGuid().toString().c_str());
    std::printf("Usable LBA range: [%llu, %llu]; primary header at LBA 1; backup header at LBA %llu\n",
                static_cast<unsigned long long>(disk->firstUsableLba()),
                static_cast<unsigned long long>(disk->lastUsableLba()),
                static_cast<unsigned long long>(disk->backupHeaderLba()));
    return 0;
}

int runInfo(const std::vector<std::string>& args) {
    if (args.size() < 2U) {
        printUsage();
        return 2;
    }
    const std::string path = args[1];
    uint32_t sector = kSectorSize512;
    for (std::size_t i = 2; i < args.size(); ++i) {
        if (args[i] == "--sector") {
            sector = optionSector(args, i);
        } else {
            throw GptError("unknown info argument: " + args[i]);
        }
    }
    std::unique_ptr<FileBlockDevice> file = FileBlockDevice::open(path);
    LoadReport report;
    auto disk = GptDisk::load(*file, sector, &report);
    printDisk(*disk, report);
    return 0;
}

int runAdd(const std::vector<std::string>& args) {
    if (args.size() < 2U) {
        printUsage();
        return 2;
    }
    const std::string path = args[1];
    uint32_t sector = kSectorSize512;
    PartitionRequest request;
    request.typeGuid = Guid::linuxFilesystem();
    for (std::size_t i = 2; i < args.size(); ++i) {
        const std::string& flag = args[i];
        if (flag == "--name" && i + 1U < args.size()) {
            request.name = args[++i];
        } else if (flag == "--size" && i + 1U < args.size()) {
            request.sizeBytes = parseSize(args[++i]);
        } else if (flag == "--type" && i + 1U < args.size()) {
            request.typeGuid = resolveType(args[++i]);
        } else if (flag == "--align" && i + 1U < args.size()) {
            request.alignmentBytes = parseSize(args[++i]);
        } else if (flag == "--attr" && i + 1U < args.size()) {
            request.attributes = static_cast<uint64_t>(std::strtoull(args[++i].c_str(), nullptr, 16));
        } else if (flag == "--sector") {
            sector = optionSector(args, i);
        } else {
            throw GptError("unknown add argument: " + flag);
        }
    }
    if (request.name.empty() || request.sizeBytes == 0U) {
        throw GptError("add requires --name and --size");
    }
    std::unique_ptr<FileBlockDevice> file = FileBlockDevice::open(path);
    LoadReport loadReport;
    auto disk = GptDisk::load(*file, sector, &loadReport);
    const PartitionInfo info = disk->addPartition(request);
    std::printf("Added partition [%zu] '%s' LBA %llu..%llu\n", info.index, info.name.c_str(),
                static_cast<unsigned long long>(info.firstLba),
                static_cast<unsigned long long>(info.lastLba));
    printReport(loadReport);
    return 0;
}

int runRemove(const std::vector<std::string>& args) {
    if (args.size() < 3U) {
        printUsage();
        return 2;
    }
    const std::string path = args[1];
    const std::size_t index = static_cast<std::size_t>(std::strtoull(args[2].c_str(), nullptr, 10));
    uint32_t sector = kSectorSize512;
    for (std::size_t i = 3; i < args.size(); ++i) {
        if (args[i] == "--sector") {
            sector = optionSector(args, i);
        } else {
            throw GptError("unknown rm argument: " + args[i]);
        }
    }
    std::unique_ptr<FileBlockDevice> file = FileBlockDevice::open(path);
    auto disk = GptDisk::load(*file, sector);
    disk->removePartition(index);
    std::printf("Removed partition [%zu]\n", index);
    return 0;
}

int runRename(const std::vector<std::string>& args) {
    if (args.size() < 4U) {
        printUsage();
        return 2;
    }
    const std::string path = args[1];
    const std::size_t index = static_cast<std::size_t>(std::strtoull(args[2].c_str(), nullptr, 10));
    const std::string name = args[3];
    uint32_t sector = kSectorSize512;
    for (std::size_t i = 4; i < args.size(); ++i) {
        if (args[i] == "--sector") {
            sector = optionSector(args, i);
        } else {
            throw GptError("unknown rename argument: " + args[i]);
        }
    }
    std::unique_ptr<FileBlockDevice> file = FileBlockDevice::open(path);
    auto disk = GptDisk::load(*file, sector);
    disk->renamePartition(index, name);
    std::printf("Renamed partition [%zu] to '%s'\n", index, name.c_str());
    return 0;
}

int runResizeImage(const std::vector<std::string>& args) {
    if (args.size() < 3U) {
        printUsage();
        return 2;
    }
    const std::string path = args[1];
    const uint64_t newSize = parseSize(args[2]);
    std::filesystem::resize_file(std::filesystem::path(path),
                                 static_cast<std::uintmax_t>(newSize));
    std::unique_ptr<FileBlockDevice> file = FileBlockDevice::open(path);
    LoadReport report;
    auto disk = GptDisk::load(*file, kSectorSize512, &report);
    std::printf("Resized image to %llu bytes; load healing:\n",
                static_cast<unsigned long long>(newSize));
    printDisk(*disk, report);
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    try {
        std::vector<std::string> args;
        args.reserve(static_cast<std::size_t>(argc > 0 ? argc - 1 : 0));
        for (int i = 1; i < argc; ++i) {
            args.emplace_back(argv[i]);
        }
        if (args.empty() || args[0] == "help" || args[0] == "--help" || args[0] == "-h") {
            printUsage();
            return args.empty() ? 2 : 0;
        }
        const std::string command = args[0];
        if (command == "create") return runCreate(args);
        if (command == "info") return runInfo(args);
        if (command == "add") return runAdd(args);
        if (command == "rm") return runRemove(args);
        if (command == "rename") return runRename(args);
        if (command == "resize-image") return runResizeImage(args);
        std::cerr << "gpttool: unknown command '" << command << "'\n";
        printUsage();
        return 2;
    } catch (const std::exception& error) {
        std::cerr << "gpttool: error: " << error.what() << '\n';
        return 1;
    }
}
