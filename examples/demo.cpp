#include <iostream>

#include "soft_updates.hpp"

int main() {
  using namespace su;
  SoftUpdatesFS fs;

  std::cout << "initial: " << fs.auditDisk().summary() << "\n";

  fs.create(kDir1Inode, "alpha", std::vector<uint8_t>(700, 0x41));
  fs.create(kDir2Inode, "beta", std::vector<uint8_t>(300, 0x42));
  FlushStats first = fs.flushAll();
  std::cout << "create flush: writes=" << first.blockWrites
            << " cycles=" << first.cyclesDetected
            << " rollbacks=" << first.changesRolledBack << "\n";
  std::cout << "after create: " << fs.auditDisk().summary() << "\n";

  FlushStats cycle = fs.runBatch([](SoftUpdatesFS& target) {
    target.rename(kDir1Inode, "alpha", kDir2Inode, "alpha-moved");
    target.rename(kDir2Inode, "beta", kDir1Inode, "beta-moved");
  });
  std::cout << "rename swap: writes=" << cycle.blockWrites
            << " cycles=" << cycle.cyclesDetected
            << " rollbacks=" << cycle.changesRolledBack
            << " edgesReleased=" << cycle.edgesReleased << "\n";
  for (const auto& line : cycle.rollbackLog) {
    std::cout << "  " << line << "\n";
  }
  std::cout << "after swap: " << fs.auditDisk().summary() << "\n";
  std::cout << "dependencies: " << fs.dependencyReport() << "\n";

  FlushStats remove = fs.runBatch([](SoftUpdatesFS& target) {
    target.unlink(kDir2Inode, "alpha-moved");
    target.unlink(kDir1Inode, "beta-moved");
  });
  std::cout << "delete flush: writes=" << remove.blockWrites
            << " rollbacks=" << remove.changesRolledBack << "\n";
  std::cout << "after delete: " << fs.auditDisk().summary() << "\n";
  return fs.auditDisk().ok ? 0 : 1;
}
