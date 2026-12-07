// Zero-dependency test harness for the nested userns / idmapped mount engine.
#include "usns/idmap.hpp"

#include <cstdio>
#include <sstream>
#include <string>
#include <vector>

namespace {

int g_failures = 0;
int g_checks = 0;

void record(bool ok, const char* expr, const char* file, int line) {
    ++g_checks;
    if (!ok) {
        ++g_failures;
        std::printf("  FAIL %s:%d: %s\n", file, line, expr);
    }
}

}  // namespace

#define CHECK(cond) record((cond), #cond, __FILE__, __LINE__)

#define CHECK_EQ(a, b)                                                         \
    do {                                                                       \
        auto _va = (a);                                                        \
        auto _vb = (b);                                                        \
        record(_va == _vb, #a " == " #b, __FILE__, __LINE__);                 \
    } while (0)

using namespace usns;

static void test_three_level_nesting() {
    UserNamespace root("init");
    UserNamespace tenant("tenant", &root);
    UserNamespace inner("inner", &tenant);

    CHECK_EQ(tenant.write_uid_map({{0, 1000, 100}, {500, 2000, 50}}),
             WriteError::Ok);
    CHECK_EQ(tenant.write_gid_map({{0, 1000, 100}, {500, 2000, 50}}),
             WriteError::Ok);
    // inner lower ids are numbers in the tenant namespace and must fall in
    // the tenant's ns-side ranges (0..99 and 500..549).
    CHECK_EQ(inner.write_uid_map({{0, 0, 20}, {100, 500, 10}}),
             WriteError::Ok);
    CHECK_EQ(inner.write_gid_map({{0, 0, 20}, {100, 500, 10}}),
             WriteError::Ok);

    // inner 0 -> tenant 0 -> root 1000.
    CHECK_EQ(inner.make_kuid(0), KUid::make(1000));
    CHECK_EQ(inner.make_kgid(0), KGid::make(1000));
    // inner 19 -> tenant 19 -> root 1019.
    CHECK_EQ(inner.make_kuid(19), KUid::make(1019));
    // inner 100 -> tenant 500 -> root 2000.
    CHECK_EQ(inner.make_kuid(100), KUid::make(2000));
    CHECK_EQ(inner.make_kuid(109), KUid::make(2009));

    // Reverse projection from kernel ids back into the deepest namespace.
    CHECK_EQ(inner.from_kuid(KUid::make(1000)), KUid::make(0));
    CHECK_EQ(inner.from_kuid(KUid::make(1019)), KUid::make(19));
    CHECK_EQ(inner.from_kuid(KUid::make(2000)), KUid::make(100));
    CHECK_EQ(inner.from_kgid(KGid::make(2009)), KGid::make(109));

    // Tenant level sees the same ids without the inner translation.
    CHECK_EQ(tenant.make_kuid(0), KUid::make(1000));
    CHECK_EQ(tenant.from_kuid(KUid::make(2049)), KUid::make(549));

    // Round trip across all three levels.
    for (uint32_t id : {0u, 1u, 19u, 100u, 105u, 109u}) {
        KUid k = inner.make_kuid(id);
        CHECK(k.valid());
        CHECK_EQ(inner.from_kuid(k), KUid::make(id));
    }

    // The root namespace is an identity map over the full 32-bit space.
    CHECK_EQ(root.make_kuid(424242u), KUid::make(424242u));
    CHECK_EQ(root.from_kuid(KUid::make(424242u)), KUid::make(424242u));
}

static void test_write_validation() {
    UserNamespace root("init");

    // Zero-length line and empty map.
    {
        UserNamespace ns("ns", &root);
        CHECK_EQ(ns.write_uid_map({{0, 0, 0}}), WriteError::EmptyMap);
    }
    {
        UserNamespace ns("ns", &root);
        CHECK_EQ(ns.write_uid_map({}), WriteError::EmptyMap);
    }

    // 32-bit unsigned overflow on both sides of the triple.
    {
        UserNamespace ns("ns", &root);
        CHECK_EQ(ns.write_uid_map({{0xFFFFFFF0u, 0u, 32u}}),
                 WriteError::RangeOverflow);
    }
    {
        UserNamespace ns("ns", &root);
        CHECK_EQ(ns.write_uid_map({{0u, 0xFFFFFFF0u, 32u}}),
                 WriteError::RangeOverflow);
    }
    {
        // Any interval ending past 2^32-1 is out of range; a full-width
        // range starting exactly at 0 is the largest legal one.
        UserNamespace bad("bad", &root);
        CHECK_EQ(bad.write_uid_map({{2u, 0u, 0xFFFFFFFFu}}),
                 WriteError::RangeOverflow);
        UserNamespace ok("ok", &root);
        CHECK_EQ(ok.write_uid_map({{0u, 0u, 0xFFFFFFFFu}}),
                 WriteError::Ok);
    }

    // Source (ns_id) overlap and target (lower_id) overlap.
    {
        UserNamespace ns("ns", &root);
        CHECK_EQ(ns.write_uid_map({{0, 100, 10}, {9, 200, 5}}),
                 WriteError::SourceOverlap);
    }
    {
        UserNamespace ns("ns", &root);
        CHECK_EQ(ns.write_uid_map({{0, 100, 10}, {50, 105, 5}}),
                 WriteError::TargetOverlap);
    }
    {
        // Adjacent, non-overlapping ranges are legal.
        UserNamespace ns("ns", &root);
        CHECK_EQ(ns.write_uid_map({{0, 100, 10}, {10, 200, 5}}),
                 WriteError::Ok);
    }

    // Nested range inheritance: a child only maps ids its parent exposes.
    {
        UserNamespace tenant("tenant", &root);
        CHECK_EQ(tenant.write_uid_map({{0, 1000, 100}}), WriteError::Ok);
        {
            UserNamespace inner("inner", &tenant);
            // lower id 50 sits inside the parent range -> accepted.
            CHECK_EQ(inner.write_uid_map({{0, 50, 10}}), WriteError::Ok);
        }
        {
            UserNamespace inner("inner", &tenant);
            // Parent only exposes 0..99, so lower id 500 is unreachable.
            CHECK_EQ(inner.write_uid_map({{0, 500, 2}}),
                 WriteError::OutOfParentRange);
        }
        {
            UserNamespace inner("inner", &tenant);
            // An interval crossing the parent boundary is rejected.
            CHECK_EQ(inner.write_uid_map({{0, 95, 10}}),
                     WriteError::OutOfParentRange);
        }
        {
            UserNamespace inner("inner", &tenant);
            CHECK_EQ(inner.write_uid_map({{0, 0, 100}}), WriteError::Ok);
        }
    }

    // Write-once semantics: second map write and second deny fail.
    {
        UserNamespace ns("ns", &root);
        CHECK_EQ(ns.write_uid_map({{0, 0, 1}}), WriteError::Ok);
        CHECK_EQ(ns.write_uid_map({{1, 1, 1}}), WriteError::AlreadyWritten);
        CHECK_EQ(ns.deny_setgroups(), WriteError::Ok);
        CHECK_EQ(ns.deny_setgroups(), WriteError::AlreadyWritten);
    }

    // The 340-entry cap.
    {
        UserNamespace ns("ns", &root);
        std::vector<MapEntry> entries;
        for (uint32_t i = 0; i < 341; ++i) {
            entries.push_back({i * 2, i * 2, 1});
        }
        CHECK_EQ(ns.write_uid_map(entries), WriteError::TooManyEntries);
        UserNamespace capped("capped", &root);
        entries.pop_back();
        CHECK_EQ(capped.write_uid_map(entries), WriteError::Ok);
    }
}

static void test_setgroups_and_unprivileged() {
    UserNamespace root("init");
    UserNamespace::CreatorCreds unpriv{1000, 1000, false};

    {
        UserNamespace ns("ns", &root, unpriv);
        // Mapping a non-self gid without setgroups=deny is rejected.
        CHECK_EQ(ns.write_gid_map({{0, 1000, 1}, {1, 1001, 1}}),
                 WriteError::SetgroupsRequired);
        // Even a single foreign gid is rejected first for lack of the deny.
        CHECK_EQ(ns.write_gid_map({{0, 1001, 1}}),
                 WriteError::SetgroupsRequired);
        // The self-only single mapping is the kernel default allowance.
        CHECK_EQ(ns.write_gid_map({{1000, 1000, 1}}), WriteError::Ok);
    }

    {
        UserNamespace ns("ns", &root, unpriv);
        CHECK_EQ(ns.deny_setgroups(), WriteError::Ok);
        // After deny, the setgroups gate passes but an unprivileged owner
        // may still only map its own gid.
        CHECK_EQ(ns.write_gid_map({{0, 1000, 1}, {1, 1001, 1}}),
                 WriteError::NotOwnId);
        CHECK_EQ(ns.write_gid_map({{1000, 1000, 1}}), WriteError::Ok);
    }

    {
        UserNamespace ns("ns", &root, unpriv);
        // UID maps face the same single-self-entry restriction.
        CHECK_EQ(ns.write_uid_map({{0, 1000, 2}}), WriteError::NotOwnId);
        CHECK_EQ(ns.write_uid_map({{0, 999, 1}}), WriteError::NotOwnId);
        CHECK_EQ(ns.write_uid_map({{1000, 1000, 1}}), WriteError::Ok);
    }

    {
        // A privileged creator is not subject to either restriction.
        UserNamespace ns("ns", &root,
                         UserNamespace::CreatorCreds{0, 0, true});
        CHECK_EQ(ns.write_uid_map({{0, 0, 1000}}), WriteError::Ok);
        CHECK_EQ(ns.write_gid_map({{0, 0, 1000}}), WriteError::Ok);
    }
}

static void test_overflow_fold() {
    UserNamespace root("init");
    UserNamespace tenant("tenant", &root);
    CHECK_EQ(tenant.write_uid_map({{0, 1000, 10}}), WriteError::Ok);
    CHECK_EQ(tenant.write_gid_map({{0, 1000, 10}}), WriteError::Ok);

    // Unmapped local ids fail at the first namespace level.
    KUid unmapped = tenant.make_kuid(500);
    CHECK(!unmapped.valid());
    CHECK_EQ(unmapped.displayed(), OVERFLOW_UID);

    KGid gunmapped = tenant.make_kgid(500);
    CHECK(!gunmapped.valid());
    CHECK_EQ(gunmapped.displayed(), OVERFLOW_GID);

    // Reverse direction: a kernel id outside the map folds too.
    KUid back = tenant.from_kuid(KUid::make(4242));
    CHECK(!back.valid());
    CHECK_EQ(back.displayed(), OVERFLOW_UID);

    // An already-invalid id stays invalid and never gains a mapping.
    CHECK(!tenant.from_kuid(KUid::invalid()).valid());

    // A genuinely mapped id whose numeric value is 65534 stays distinct
    // from the overflow fold.
    UserNamespace other("other", &root);
    CHECK_EQ(other.write_uid_map({{0, 65534, 1}}), WriteError::Ok);
    KUid real = other.make_kuid(0);
    CHECK(real.valid());
    CHECK_EQ(real.value(), 65534u);
    CHECK_EQ(real.displayed(), 65534u);

    // The ostream renders the invalid state explicitly.
    std::ostringstream os;
    os << unmapped;
    CHECK(os.str().find("65534") != std::string::npos);
}

static void test_idmapped_mount_and_dac() {
    UserNamespace root("init");

    // Two tenants get disjoint host blocks; the filesystem stores host ids.
    UserNamespace tenant_a("a", &root);
    UserNamespace tenant_b("b", &root);
    CHECK_EQ(tenant_a.write_uid_map({{0, 10000, 100}}), WriteError::Ok);
    CHECK_EQ(tenant_a.write_gid_map({{0, 10000, 100}}), WriteError::Ok);
    CHECK_EQ(tenant_b.write_uid_map({{0, 20000, 100}}), WriteError::Ok);
    CHECK_EQ(tenant_b.write_gid_map({{0, 20000, 100}}), WriteError::Ok);

    // Shared volume filesystems are owned in the initial namespace.
    IdmappedMount mount_a(&tenant_a, &root);
    IdmappedMount mount_b(&tenant_b, &root);
    CHECK(mount_a.is_idmapped());

    // Inode owned by host uid 10000 (tenant A root) projects to vfsuid 0 in
    // tenant A, but to an unmapped/overflow id in tenant B.
    InodeCred inode{KUid::make(10000), KGid::make(10000), 0640};

    KUid vfs_a = mount_a.i_uid_to_vfsuid(inode.uid);
    CHECK_EQ(vfs_a, KUid::make(0));
    KUid vfs_b = mount_b.i_uid_to_vfsuid(inode.uid);
    CHECK(!vfs_b.valid());
    CHECK_EQ(vfs_b.displayed(), OVERFLOW_UID);

    // Reverse write-back of tenant A root lands on the original host id.
    KUid stored = mount_a.vfsuid_to_i_uid(KUid::make(0));
    CHECK_EQ(stored, KUid::make(10000));

    // Full round trip of a non-root id.
    KUid round = mount_a.vfsuid_to_i_uid(
        mount_a.i_uid_to_vfsuid(KUid::make(10050)));
    CHECK_EQ(round, KUid::make(10050));

    // Tenant A root: owner bits grant rw, exec is denied.
    ProcCreds a_root{KUid::make(0), KGid::make(0), {}, false, false};
    CHECK(may_access(mount_a, inode, a_root, MAY_READ | MAY_WRITE));
    CHECK(!may_access(mount_a, inode, a_root, MAY_EXEC));

    // A tenant A non-owner falls through to "other" (0) on mode 0640.
    ProcCreds a_user{KUid::make(50), KGid::make(50), {}, false, false};
    CHECK(!may_access(mount_a, inode, a_user, MAY_READ));
    CHECK(!may_access(mount_a, inode, a_user, MAY_WRITE));

    // With world-readable bits the same non-owner gets read but not write.
    InodeCred world{KUid::make(10000), KGid::make(10000), 0644};
    CHECK(may_access(mount_a, world, a_user, MAY_READ));
    CHECK(!may_access(mount_a, world, a_user, MAY_WRITE));

    // Tenant B sees the owner folded to 65534: it can never match, so even
    // its "root" is governed by the other bits and cannot write.
    ProcCreds b_root{KUid::make(0), KGid::make(0), {}, false, false};
    CHECK(!may_access(mount_b, inode, b_root, MAY_WRITE));
    CHECK(!may_access(mount_b, inode, b_root, MAY_READ | MAY_WRITE));

    // Group path: a group member gets the group nibble (r only on 0640).
    ProcCreds a_grp{KUid::make(99), KGid::make(0), {}, false, false};
    CHECK(may_access(mount_a, inode, a_grp, MAY_READ));
    CHECK(!may_access(mount_a, inode, a_grp, MAY_WRITE));

    // Supplementary groups count for the group class decision.
    ProcCreds a_supp{KUid::make(99), KGid::make(77),
                     {KGid::make(0)}, false, false};
    CHECK(may_access(mount_a, inode, a_supp, MAY_READ));

    // Namespace-scoped capabilities override the bits entirely.
    ProcCreds a_cap{KUid::make(50), KGid::make(50), {}, true, false};
    CHECK(may_access(mount_a, inode, a_cap, MAY_READ | MAY_WRITE |
                                        MAY_EXEC));

    // CAP_DAC_READ_SEARCH only covers read and exec, never writes.
    ProcCreds a_rs{KUid::make(50), KGid::make(50), {}, false, true};
    CHECK(may_access(mount_a, inode, a_rs, MAY_READ | MAY_EXEC));
    CHECK(!may_access(mount_a, inode, a_rs, MAY_WRITE));

    // A non-idmapped (same-namespace) mount is an identity projection.
    IdmappedMount plain(&root, &root);
    CHECK(!plain.is_idmapped());
    CHECK_EQ(plain.i_uid_to_vfsuid(KUid::make(10000)), KUid::make(10000));
    CHECK(may_access(plain, inode,
                     ProcCreds{KUid::make(10000), KGid::make(10000), {},
                               false, false},
                     MAY_READ | MAY_WRITE));

    // stat-style paired projection helper.
    auto pair = i_uidgid_to_vfs(mount_a, inode);
    CHECK_EQ(pair.first, KUid::make(0));
    CHECK_EQ(pair.second, KGid::make(0));

    // A filesystem living in a non-root user namespace: the on-disk id is a
    // local fs id, so write-back must traverse fs_userns as well.
    UserNamespace fsns("fsns", &root);
    CHECK_EQ(fsns.write_uid_map({{0, 30000, 100}}), WriteError::Ok);
    CHECK_EQ(fsns.write_gid_map({{0, 30000, 100}}), WriteError::Ok);
    IdmappedMount deep(&tenant_a, &fsns);
    // vfsuid 0 (tenant A) -> kuid 10000 -> fsns local: 10000 is not in the
    // 30000..30099 window, so the write-back is rejected rather than aliased.
    KUid denied = deep.vfsuid_to_i_uid(KUid::make(0));
    CHECK(!denied.valid());
    CHECK_EQ(denied.displayed(), OVERFLOW_UID);

    // Build a tenant whose block overlaps the fs window to prove round trip.
    UserNamespace tenant_c("c", &root);
    CHECK_EQ(tenant_c.write_uid_map({{0, 30050, 10}}), WriteError::Ok);
    CHECK_EQ(tenant_c.write_gid_map({{0, 30050, 10}}), WriteError::Ok);
    IdmappedMount deep_ok(&tenant_c, &fsns);
    KUid disk = deep_ok.vfsuid_to_i_uid(KUid::make(0));
    CHECK(disk.valid());
    CHECK_EQ(disk.value(), 50u);  // fsns local id for kuid 30050
    KUid back_up = deep_ok.i_uid_to_vfsuid(KUid::make(30050));
    CHECK_EQ(back_up, KUid::make(0));
}

int main() {
    test_three_level_nesting();
    test_write_validation();
    test_setgroups_and_unprivileged();
    test_overflow_fold();
    test_idmapped_mount_and_dac();

    std::printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
