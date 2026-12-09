#pragma once

#include <cstdint>
#include <functional>
#include <string_view>

namespace mk {

enum class FaultPoint : std::uint32_t {
    None = 0,
    ManifestTempFsynced,
    BeforeManifestRename,
    AfterManifestRename,
    AfterManifestDirectoryFsync,
    PointerTempFsynced,
    BeforePointerRename,
    AfterPointerRename,
    AfterPointerDirectoryFsync,
    BackupPointerTempFsynced,
    BeforeBackupPointerRename,
    AfterBackupPointerRename,
    AfterBackupPointerDirectoryFsync,
    BeforeObsoleteManifestDelete,
    AfterObsoleteManifestDelete,
    BeforeOrphanDelete,
    AfterOrphanDelete,
    BeforeManifestAppend,
    AfterManifestAppendFsync,
    RecoveryAfterPointerLoad,
    RecoveryAfterManifestDecode,
};

using FaultHook = std::function<void(FaultPoint, std::string_view)>;

void set_fault_hook(FaultHook hook);
void clear_fault_hook();
void fault_check(FaultPoint point, std::string_view context = {});
const char* fault_point_name(FaultPoint point);
FaultPoint fault_point_from_name(std::string_view name);

}  // namespace mk
