#include "manifest_kernel/fault.hpp"

#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string_view>
#include <unistd.h>

namespace mk {

namespace {

std::mutex g_hook_mutex;
FaultHook g_fault_hook;

bool name_equals(std::string_view name, std::string_view expected) {
    return name == expected;
}

}  // namespace

void set_fault_hook(FaultHook hook) {
    std::lock_guard<std::mutex> lock(g_hook_mutex);
    g_fault_hook = std::move(hook);
}

void clear_fault_hook() {
    std::lock_guard<std::mutex> lock(g_hook_mutex);
    g_fault_hook = {};
}

const char* fault_point_name(FaultPoint point) {
    switch (point) {
        case FaultPoint::None: return "none";
        case FaultPoint::ManifestTempFsynced: return "manifest_temp_fsynced";
        case FaultPoint::BeforeManifestRename: return "before_manifest_rename";
        case FaultPoint::AfterManifestRename: return "after_manifest_rename";
        case FaultPoint::AfterManifestDirectoryFsync: return "after_manifest_dir_fsync";
        case FaultPoint::PointerTempFsynced: return "pointer_temp_fsynced";
        case FaultPoint::BeforePointerRename: return "before_pointer_rename";
        case FaultPoint::AfterPointerRename: return "after_pointer_rename";
        case FaultPoint::AfterPointerDirectoryFsync: return "after_pointer_dir_fsync";
        case FaultPoint::BackupPointerTempFsynced: return "backup_pointer_temp_fsynced";
        case FaultPoint::BeforeBackupPointerRename: return "before_backup_pointer_rename";
        case FaultPoint::AfterBackupPointerRename: return "after_backup_pointer_rename";
        case FaultPoint::AfterBackupPointerDirectoryFsync: return "after_backup_pointer_dir_fsync";
        case FaultPoint::BeforeObsoleteManifestDelete: return "before_obsolete_manifest_delete";
        case FaultPoint::AfterObsoleteManifestDelete: return "after_obsolete_manifest_delete";
        case FaultPoint::BeforeOrphanDelete: return "before_orphan_delete";
        case FaultPoint::AfterOrphanDelete: return "after_orphan_delete";
        case FaultPoint::BeforeManifestAppend: return "before_manifest_append";
        case FaultPoint::AfterManifestAppendFsync: return "after_manifest_append_fsync";
        case FaultPoint::RecoveryAfterPointerLoad: return "recovery_after_pointer_load";
        case FaultPoint::RecoveryAfterManifestDecode: return "recovery_after_manifest_decode";
    }
    return "unknown";
}

FaultPoint fault_point_from_name(std::string_view name) {
    for (std::uint32_t value = 1; value <= 22; ++value) {
        const auto point = static_cast<FaultPoint>(value);
        if (name_equals(name, fault_point_name(point))) return point;
    }
    return FaultPoint::None;
}

void fault_check(FaultPoint point, std::string_view context) {
    if (point == FaultPoint::None) return;

    FaultHook hook;
    {
        std::lock_guard<std::mutex> lock(g_hook_mutex);
        hook = g_fault_hook;
    }
    if (hook) hook(point, context);

    const char* requested = std::getenv("MANIFEST_KERNEL_FAULT_POINT");
    if (requested == nullptr || requested[0] == '\0') return;
    if (fault_point_from_name(requested) != point) return;

    std::fprintf(stderr,
                 "[manifest-kernel] fault injection: %s context=%.*s pid=%d\n",
                 fault_point_name(point),
                 static_cast<int>(context.size()),
                 context.data(),
                 static_cast<int>(::getpid()));
    std::fflush(stderr);
    ::_exit(137);
}

}  // namespace mk
