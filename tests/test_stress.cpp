#include <algorithm>
#include <map>
#include <random>
#include <vector>

#include "bcfs/node_store.h"

#include "test_framework.h"

using namespace bcfs;

namespace {

// Reference interval map over disjoint per-(inode,snapshot) segments.
struct Seg {
    uint64_t lo;
    uint64_t hi;
    BKeyFlags flags;
    uint64_t phys;
};

class ReferenceModel {
public:
    void write(uint64_t inode, uint32_t snap, uint64_t lo, uint64_t hi,
               BKeyFlags flags, uint64_t phys) {
        std::vector<Seg>& segs = data_[{inode, snap}];
        std::vector<Seg> next;
        for (const Seg& s : segs) {
            if (s.hi <= lo || s.lo >= hi) {
                next.push_back(s);
            } else {
                if (s.lo < lo)
                    next.push_back(Seg{s.lo, lo, s.flags, s.phys});
                if (s.hi > hi)
                    next.push_back(
                        Seg{hi, s.hi, s.flags,
                            s.flags == BKeyFlags::kData
                                ? s.phys + (hi - s.lo)
                                : 0});
            }
        }
        next.push_back(Seg{lo, hi, flags, phys});
        std::sort(next.begin(), next.end(),
                  [](const Seg& a, const Seg& b) { return a.hi < b.hi; });
        // Coalesce adjacent compatible segments.
        std::vector<Seg> merged;
        for (const Seg& s : next) {
            if (!merged.empty() && merged.back().hi == s.lo &&
                merged.back().flags == s.flags &&
                (s.flags == BKeyFlags::kWhiteout ||
                 merged.back().phys +
                         (merged.back().hi - merged.back().lo) ==
                     s.phys)) {
                merged.back().hi = s.hi;
            } else {
                merged.push_back(s);
            }
        }
        data_[{inode, snap}] = std::move(merged);
    }

    [[nodiscard]] std::vector<Seg> get(uint64_t inode, uint32_t snap) const {
        auto it = data_.find({inode, snap});
        return it == data_.end() ? std::vector<Seg>{} : it->second;
    }

private:
    std::map<std::pair<uint64_t, uint32_t>, std::vector<Seg>> data_;
};

}  // namespace

TEST_CASE(stress_random_matches_reference_model) {
    for (uint64_t seed : {0xabcdefULL, 0x123456789ULL, 0xdeadbeefULL,
                          0x555555555ULL}) {
        NodeStore store;
        BTree tree(&store);
        ReferenceModel ref;
        std::mt19937_64 rng(seed);
        std::uniform_int_distribution<uint64_t> inode_dist(1, 3);
        std::uniform_int_distribution<uint64_t> off_dist(0, 300);
        std::uniform_int_distribution<uint64_t> len_dist(1, 50);

        uint64_t seq = 0;
        for (int iter = 0; iter < 1500; ++iter) {
            uint64_t inode = inode_dist(rng);
            uint32_t snap = static_cast<uint32_t>(1 + (rng() % 2));
            uint64_t lo = off_dist(rng);
            uint64_t hi = lo + len_dist(rng);
            bool hole = rng() % 5 == 0;
            uint64_t phys = 7000 + seq * 3u;
            if (hole) {
                tree.punch_whiteout(++seq, inode, snap, lo, hi);
                ref.write(inode, snap, lo, hi, BKeyFlags::kWhiteout, 0);
            } else {
                tree.insert_extent(++seq, inode, snap, lo, hi, phys,
                                   hi - lo);
                ref.write(inode, snap, lo, hi, BKeyFlags::kData, phys);
            }
        }

        for (uint64_t inode = 1; inode <= 3; ++inode) {
            for (uint32_t snap = 1; snap <= 2; ++snap) {
                std::vector<BKey> got = tree.enumerate(inode, snap);
                std::vector<Seg> want = ref.get(inode, snap);
                CHECK_EQ(got.size(), want.size());
                for (std::size_t i = 0; i < want.size(); ++i) {
                    CHECK_EQ(got[i].offset_start, want[i].lo);
                    CHECK_EQ(got[i].key.offset_end, want[i].hi);
                    CHECK(got[i].is_whiteout() ==
                          (want[i].flags == BKeyFlags::kWhiteout));
                    if (!got[i].is_whiteout()) {
                        CHECK_EQ(got[i].phys_addr, want[i].phys);
                        CHECK_EQ(got[i].phys_len,
                                 want[i].hi - want[i].lo);
                    }
                }
            }
        }
        CHECK(tree.node_count() > 5);  // splits definitely happened
    }
}
