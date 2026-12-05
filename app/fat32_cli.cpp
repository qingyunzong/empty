// Minimal command-line front-end for the fat32core library:
//   fat32_cli info   <image>
//   fat32_cli ls     <image> [path]
//   fat32_cli cat    <image> <path>
//   fat32_cli mkdir  <image> <path>
//   fat32_cli write  <image> <path> <host-file>
//   fat32_cli rm     <image> <path>
//   fat32_cli rename <image> <old> <new>
//   fat32_cli repair <image> [--lost-dir|--reclaim]
// The repair command writes the repaired image back in place.
#include "fat32/fat32.hpp"

#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace {

int fail(const std::string& message) {
    std::cerr << "error: " << message << '\n';
    return 1;
}

std::vector<uint8_t> readHostFile(const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) throw fat32::FatError("cannot open host file: " + path);
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(file)),
                                std::istreambuf_iterator<char>());
}

int cmdInfo(const std::string& imagePath) {
    fat32::FatImage image = fat32::FatImage::openFile(imagePath);
    const fat32::Geometry& geo = image.geometry();
    const fat32::FsInfoState fs = image.readFsInfo();
    std::cout << "FAT32 image: " << imagePath << '\n';
    std::cout << "  bytes/sector=" << geo.bytesPerSector
              << " sectors/cluster=" << static_cast<unsigned>(geo.sectorsPerCluster)
              << " reserved=" << geo.reservedSectors
              << " fats=" << static_cast<unsigned>(geo.numFats)
              << " fatSize=" << geo.fatSizeSectors << " sectors\n";
    std::cout << "  totalSectors=" << geo.totalSectors
              << " rootCluster=" << geo.rootCluster
              << " dataClusters=" << geo.totalDataClusters() << '\n';
    std::cout << "  fsInfo signatures: lead=" << (fs.leadSignatureOk ? "ok" : "BAD")
              << " struct=" << (fs.structSignatureOk ? "ok" : "BAD")
              << " trail=" << (fs.trailSignatureOk ? "ok" : "BAD")
              << " freeCount=" << fs.freeCount
              << " nextFree=" << fs.nextFree << '\n';
    std::cout << "  scanned free clusters=" << image.countFreeClusters() << '\n';
    return 0;
}

int cmdLs(const std::string& imagePath, const std::string& dirPath) {
    fat32::FatImage image = fat32::FatImage::openFile(imagePath);
    for (const fat32::DirEntry& entry : image.listDirectory(dirPath)) {
        std::cout << (entry.isDirectory() ? 'd' : '-')
                  << (entry.hasLfn ? 'L' : ' ') << ' '
                  << entry.shortName;
        if (entry.hasLfn) std::cout << "  -> " << entry.name;
        std::cout << "  cluster=" << entry.firstCluster
                  << " size=" << entry.size << '\n';
    }
    return 0;
}

int cmdCat(const std::string& imagePath, const std::string& filePath) {
    fat32::FatImage image = fat32::FatImage::openFile(imagePath);
    const std::vector<uint8_t> data = image.readFile(filePath);
    std::cout.write(reinterpret_cast<const char*>(data.data()),
                    static_cast<std::streamsize>(data.size()));
    return 0;
}

int cmdMkdir(const std::string& imagePath, const std::string& dirPath) {
    fat32::FatImage image = fat32::FatImage::openFile(imagePath);
    image.createDirectory(dirPath);
    image.saveFile(imagePath);
    std::cout << "created directory " << dirPath << '\n';
    return 0;
}

int cmdWrite(const std::string& imagePath, const std::string& filePath,
             const std::string& hostPath) {
    fat32::FatImage image = fat32::FatImage::openFile(imagePath);
    image.writeFile(filePath, readHostFile(hostPath));
    image.saveFile(imagePath);
    std::cout << "wrote " << filePath << '\n';
    return 0;
}

int cmdRm(const std::string& imagePath, const std::string& targetPath) {
    fat32::FatImage image = fat32::FatImage::openFile(imagePath);
    image.remove(targetPath);
    image.saveFile(imagePath);
    std::cout << "removed " << targetPath << '\n';
    return 0;
}

int cmdRename(const std::string& imagePath, const std::string& oldPath,
              const std::string& newPath) {
    fat32::FatImage image = fat32::FatImage::openFile(imagePath);
    image.rename(oldPath, newPath);
    image.saveFile(imagePath);
    std::cout << "renamed " << oldPath << " -> " << newPath << '\n';
    return 0;
}

int cmdRepair(const std::string& imagePath, const std::string& policy) {
    fat32::FatImage image = fat32::FatImage::openFile(imagePath);
    fat32::RepairOptions options;
    options.orphanPolicy =
        (policy == "--reclaim") ? fat32::OrphanPolicy::Reclaim
                                : fat32::OrphanPolicy::LostDir;
    const fat32::RepairReport report = fat32::checkAndRepair(image, options);
    image.saveFile(imagePath);
    std::cout << report.summary() << '\n';
    return report.ok ? 0 : 2;
}

int cmdFormat(const std::string& imagePath, uint32_t totalSectors) {
    fat32::FatImage image = fat32::FatImage::format(totalSectors, 512, 1, 32);
    image.saveFile(imagePath);
    std::cout << "formatted " << imagePath << " (" << totalSectors
              << " sectors, " << image.geometry().totalDataClusters()
              << " data clusters)\n";
    return 0;
}

void printUsage() {
    std::cerr
        << "usage: fat32_cli <command> [args...]\n"
        << "  format <image> [total-sectors]\n"
        << "  info   <image>\n"
        << "  ls     <image> [path]\n"
        << "  cat    <image> <path>\n"
        << "  mkdir  <image> <path>\n"
        << "  write  <image> <fat-path> <host-file>\n"
        << "  rm     <image> <path>\n"
        << "  rename <image> <old> <new>\n"
        << "  repair <image> [--lost-dir|--reclaim]\n";
}

}  // namespace

int main(int argc, char** argv) {
    try {
        if (argc < 2) {
            printUsage();
            return 1;
        }
        const std::string command = argv[1];
        if (command == "format" && (argc == 3 || argc == 4)) {
            const uint32_t sectors = (argc == 4)
                                         ? static_cast<uint32_t>(std::stoul(argv[3]))
                                         : 4096u;
            return cmdFormat(argv[2], sectors);
        }
        if (command == "info" && argc == 3) return cmdInfo(argv[2]);
        if (command == "ls" && (argc == 3 || argc == 4)) {
            return cmdLs(argv[2], argc == 4 ? argv[3] : "/");
        }
        if (command == "cat" && argc == 4) return cmdCat(argv[2], argv[3]);
        if (command == "mkdir" && argc == 4) return cmdMkdir(argv[2], argv[3]);
        if (command == "write" && argc == 5)
            return cmdWrite(argv[2], argv[3], argv[4]);
        if (command == "rm" && argc == 4) return cmdRm(argv[2], argv[3]);
        if (command == "rename" && argc == 5)
            return cmdRename(argv[2], argv[3], argv[4]);
        if (command == "repair" && (argc == 3 || argc == 4))
            return cmdRepair(argv[2], argc == 4 ? argv[3] : "--lost-dir");
        printUsage();
        return 1;
    } catch (const fat32::FatError& error) {
        return fail(error.what());
    } catch (const std::exception& error) {
        return fail(error.what());
    }
}
