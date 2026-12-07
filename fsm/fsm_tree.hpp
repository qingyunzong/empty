#ifndef FSM_FSM_TREE_HPP
#define FSM_FSM_TREE_HPP

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <vector>

namespace fsm {

// 页大小与单字节量化步长：BLCKSZ / 256 = 32 字节
inline constexpr std::size_t BLCKSZ = 8192;
inline constexpr std::size_t CATEGORY_STEP = BLCKSZ / 256;
inline constexpr std::uint8_t MAX_CATEGORY = 255;

// 跨页 256 叉树扇出，同时也是单个 FSM 页内的固定叶槽数
inline constexpr std::size_t FANOUT = 256;
// 完美二叉最大堆：256 个叶节点 + 255 个内部节点
inline constexpr std::size_t LEAF_SLOTS_PER_PAGE = FANOUT;
inline constexpr std::size_t INTERNAL_NODES_PER_PAGE =
    LEAF_SLOTS_PER_PAGE - 1; // 1 基内部节点下标 1..255
inline constexpr std::size_t NODES_PER_PAGE =
    2 * LEAF_SLOTS_PER_PAGE; // 1 基索引，下标 0 保留，共 512 槽
inline constexpr std::size_t LEAF_NODE_OFFSET = LEAF_SLOTS_PER_PAGE; // 256

// 三层 256 叉树：根页 1 + 中层页 256 + 底层页 65536
inline constexpr std::size_t MIDDLE_PAGE_COUNT = FANOUT;
inline constexpr std::size_t BOTTOM_PAGE_COUNT = FANOUT * FANOUT;
inline constexpr std::size_t MAX_HEAP_PAGES = FANOUT * FANOUT * FANOUT;

inline constexpr std::uint16_t FSM_PAGE_MAGIC = 0x4653; // "FS"

struct RepairCounters {
    std::uint64_t heap_violations = 0;    // 父小于子而被修正的内部节点
    std::uint64_t cursor_repairs = 0;     // 越界 next_slot 被重置
    std::uint64_t cross_page_repairs = 0; // 跨页父子不一致而被修正的叶槽
};

// 模拟 8KB 缓冲页中的 FSM 页：页头 + 紧凑数组表示的完全二叉最大堆。
// 节点区为 512 字节（1 基数组，下标 0 保留），其余对应真实页保留区域。
struct FsmPageHeader {
    std::uint16_t magic;
    std::uint8_t level;       // 0=底层叶页, 1=中层页, 2=顶层根页
    std::uint8_t flags;
    std::uint32_t node_count; // 紧凑数组节点总数
    std::uint32_t page_no;
    std::uint16_t leaf_count; // 本页有效叶槽数（末页可能不足 256）
    std::uint16_t next_slot;  // 每页独立的轮询游标
};

struct FsmPage {
    FsmPageHeader hdr{};
    std::array<std::uint8_t, NODES_PER_PAGE> nodes{};
};

static_assert(sizeof(FsmPageHeader) == 16, "FsmPageHeader must stay compact");

namespace detail {

inline constexpr std::size_t left_child(std::size_t node) noexcept {
    return 2 * node;
}

inline constexpr std::size_t parent_node(std::size_t node) noexcept {
    return node / 2;
}

inline FsmPage make_page(std::uint8_t level, std::uint32_t page_no,
                         std::uint16_t leaf_count) {
    FsmPage page{};
    page.hdr.magic = FSM_PAGE_MAGIC;
    page.hdr.level = level;
    page.hdr.node_count = static_cast<std::uint32_t>(NODES_PER_PAGE);
    page.hdr.page_no = page_no;
    page.hdr.leaf_count = leaf_count;
    page.hdr.next_slot = 0;
    return page;
}

inline std::uint8_t leaf_value(const FsmPage& page, std::size_t slot) noexcept {
    return page.nodes[LEAF_NODE_OFFSET + slot];
}

// 自底向上全量重建页内最大堆（Vacuum / 批量清零后使用）
inline void build_heap(FsmPage& page) noexcept {
    for (std::size_t k = 0; k < INTERNAL_NODES_PER_PAGE; ++k) {
        const std::size_t idx = INTERNAL_NODES_PER_PAGE - k;
        page.nodes[idx] = std::max(page.nodes[left_child(idx)],
                                   page.nodes[left_child(idx) + 1]);
    }
}

// 更新单个叶槽，仅沿祖先路径冒泡修正；中途某层最大值未变则提前停止。
// 返回该页根节点最大值是否变化——这是跨页传播的唯一触发条件。
inline bool set_leaf(FsmPage& page, std::size_t slot,
                     std::uint8_t value) noexcept {
    std::size_t node = LEAF_NODE_OFFSET + slot;
    if (page.nodes[node] == value) {
        return false;
    }
    const std::uint8_t old_root = page.nodes[1];
    page.nodes[node] = value;
    while (node > 1) {
        const std::size_t parent = parent_node(node);
        const std::size_t left = left_child(parent);
        const std::uint8_t wanted =
            std::max(page.nodes[left], page.nodes[left + 1]);
        if (page.nodes[parent] == wanted) {
            break; // 本层最大值未变，祖先必然不变
        }
        page.nodes[parent] = wanted;
        node = parent;
    }
    return page.nodes[1] != old_root;
}

// 从一个已知达标的节点下降到最左侧的达标叶槽
inline int descend_to_leaf(const FsmPage& page, std::size_t node,
                           std::uint8_t needed) noexcept {
    while (node < LEAF_NODE_OFFSET) { // 1 基下叶层为 [256, 511]
        const std::size_t left = left_child(node);
        if (page.nodes[left] >= needed) {
            node = left;
        } else {
            node = left + 1; // 父达标时右子节点必然达标
        }
    }
    return static_cast<int>(node - LEAF_NODE_OFFSET);
}

// 页内轮询检索：从 next_slot 向右找首个 avail >= needed 的叶槽；
// 右半区无达标项而根节点仍达标时回绕到槽 0。返回 -1 表示本页无空间。
inline int find_slot(FsmPage& page, std::uint8_t needed,
                     RepairCounters* counters = nullptr) {
    if (page.hdr.next_slot >= page.hdr.leaf_count) {
        // 越界游标局部自愈
        page.hdr.next_slot = 0;
        if (counters != nullptr) {
            ++counters->cursor_repairs;
        }
    }
    if (page.nodes[1] < needed) {
        return -1;
    }

    const std::size_t start = page.hdr.next_slot;
    const std::size_t leaf_count = page.hdr.leaf_count;

    // 阶段一（右半区）：先看游标叶槽自身；随后沿父链上爬，每经过一个
    // “当前节点是左孩子”的位置，其右兄弟子树就是下一段严格位于游标右侧
    // 的候选块。按从近到远（叶层到根层）的顺序取首个达标块并下降。
    int slot = -1;
    std::size_t node = LEAF_NODE_OFFSET + start;
    if (page.nodes[node] >= needed) {
        slot = static_cast<int>(start);
    }
    if (slot < 0) {
        while (node > 1) {
            const std::size_t par = parent_node(node);
            const std::size_t left = left_child(par);
            if (node == left) {
                const std::size_t right = left + 1;
                if (page.nodes[right] >= needed) {
                    slot = descend_to_leaf(page, right, needed);
                    break;
                }
            }
            node = par;
        }
    }

    // 阶段二：右半区无达标项而根最大值仍达标，回绕到槽 0 取最左达标叶
    if (slot < 0 && page.nodes[1] >= needed) {
        slot = descend_to_leaf(page, 1, needed);
        if (static_cast<std::size_t>(slot) >= leaf_count) {
            slot = -1;
        }
    }

    // 损坏兜底（仅在堆引导可疑时付出线性代价，健康路径保持 O(log N)）：
    //  - 候选叶不达标：内部节点被高报，堆引导误报；
    //  - 堆根达标却没拿到候选：内部节点被压低，堆引导漏报。
    const bool suspicious =
        slot < 0 ||
        leaf_value(page, static_cast<std::size_t>(slot)) < needed;
    if (suspicious) {
        int linear = -1;
        for (std::size_t s = start; s < leaf_count; ++s) {
            if (leaf_value(page, s) >= needed) {
                linear = static_cast<int>(s);
                break;
            }
        }
        if (linear < 0) {
            for (std::size_t s = 0; s < static_cast<std::size_t>(start);
                 ++s) {
                if (leaf_value(page, s) >= needed) {
                    linear = static_cast<int>(s);
                    break;
                }
            }
        }
        if (linear < 0) {
            return -1;
        }
        if (counters != nullptr) {
            ++counters->heap_violations; // 记录堆结构失配，供 verify 修复
        }
        slot = linear;
    }

    page.hdr.next_slot = static_cast<std::uint16_t>(
        (slot + 1) % static_cast<int>(page.hdr.leaf_count));
    return slot;
}

// 校验并修复单页：修正越界游标与所有父小于子的内部节点
inline void verify_and_repair_page(FsmPage& page,
                                   RepairCounters& counters) noexcept {
    if (page.hdr.next_slot >= page.hdr.leaf_count) {
        page.hdr.next_slot = 0;
        ++counters.cursor_repairs;
    }
    for (std::size_t k = 0; k < INTERNAL_NODES_PER_PAGE; ++k) {
        const std::size_t idx = INTERNAL_NODES_PER_PAGE - k;
        const std::uint8_t wanted =
            std::max(page.nodes[left_child(idx)],
                     page.nodes[left_child(idx) + 1]);
        if (page.nodes[idx] != wanted) {
            page.nodes[idx] = wanted;
            ++counters.heap_violations;
        }
    }
}

inline bool page_heap_valid(const FsmPage& page) noexcept {
    for (std::size_t node = 1; node <= INTERNAL_NODES_PER_PAGE; ++node) {
        const std::uint8_t wanted =
            std::max(page.nodes[left_child(node)],
                     page.nodes[left_child(node) + 1]);
        if (page.nodes[node] != wanted) {
            return false;
        }
    }
    return page.hdr.next_slot < page.hdr.leaf_count;
}

} // namespace detail

// 嵌入式三层 FSM 树内核：纯内存结构、不做磁盘 I/O，可直接嵌入缓冲层。
class FsmTree {
public:
    explicit FsmTree(std::size_t heap_pages)
        : heap_pages_(heap_pages),
          root_(detail::make_page(2, 0,
                                  static_cast<std::uint16_t>(
                                      active_middle_pages(heap_pages)))) {
        if (heap_pages > MAX_HEAP_PAGES) {
            throw std::out_of_range("FsmTree: heap page count exceeds 256^3");
        }
        middle_.resize(MIDDLE_PAGE_COUNT);
        bottom_.resize(BOTTOM_PAGE_COUNT);
    }

    // 空闲字节 -> 单字节类别（按 BLCKSZ/256 步长向下取整）
    static std::uint8_t free_bytes_to_category(std::size_t free_bytes) noexcept {
        if (free_bytes >= BLCKSZ) {
            return MAX_CATEGORY;
        }
        return static_cast<std::uint8_t>(free_bytes / CATEGORY_STEP);
    }

    // 类别 -> 该类别保证的最小空闲字节数
    static std::size_t category_to_free_bytes(std::uint8_t category) noexcept {
        return static_cast<std::size_t>(category) * CATEGORY_STEP;
    }

    std::size_t size() const noexcept { return heap_pages_; }
    static constexpr std::size_t capacity() noexcept { return MAX_HEAP_PAGES; }
    std::uint8_t max_available() const noexcept { return root_.nodes[1]; }
    const RepairCounters& repairs() const noexcept { return repairs_; }

    bool set_free_bytes(std::size_t heap_page, std::size_t free_bytes) {
        return set_category(heap_page, free_bytes_to_category(free_bytes));
    }

    // 更新某个堆页的空闲类别，仅在本 FSM 页根值变化时才向上级树页传播
    bool set_category(std::size_t heap_page, std::uint8_t category) {
        if (heap_page >= heap_pages_) {
            return false;
        }
        const std::size_t bottom_idx = heap_page / FANOUT;
        const std::size_t leaf_slot = heap_page % FANOUT;
        FsmPage& bottom = ensure_bottom(bottom_idx);

        if (!detail::set_leaf(bottom, leaf_slot, category)) {
            return true; // 页根最大值未变，不向上传播
        }

        const std::size_t middle_idx = bottom_idx / FANOUT;
        const std::size_t middle_slot = bottom_idx % FANOUT;
        FsmPage& middle = ensure_middle(middle_idx);
        if (detail::set_leaf(middle, middle_slot, bottom.nodes[1])) {
            detail::set_leaf(root_, middle_idx, middle.nodes[1]);
        }
        return true;
    }

    // 分配查询：沿三层游标下降，返回满足类别的堆页号，无空间返回 -1
    int search_alloc(std::uint8_t needed_category) {
        constexpr int max_retries = 6;
        for (int attempt = 0; attempt < max_retries; ++attempt) {
            const int middle_slot =
                detail::find_slot(root_, needed_category, &repairs_);
            if (middle_slot < 0) {
                return -1;
            }
            FsmPage* middle = middle_[static_cast<std::size_t>(middle_slot)].get();
            if (middle == nullptr) {
                if (needed_category == 0) {
                    heal_root_leaf(static_cast<std::size_t>(middle_slot));
                    continue;
                }
                return -1;
            }

            const int bottom_slot =
                detail::find_slot(*middle, needed_category, &repairs_);
            if (bottom_slot < 0) {
                heal_middle_leaf(static_cast<std::size_t>(middle_slot),
                                 static_cast<std::size_t>(middle_slot) *
                                     FANOUT);
                continue;
            }

            const std::size_t bottom_idx =
                static_cast<std::size_t>(middle_slot) * FANOUT +
                static_cast<std::size_t>(bottom_slot);
            FsmPage* bottom = bottom_[bottom_idx].get();
            if (bottom == nullptr) {
                if (needed_category == 0) {
                    heal_middle_leaf(static_cast<std::size_t>(middle_slot),
                                     bottom_idx);
                    continue;
                }
                return -1;
            }

            const int page_slot =
                detail::find_slot(*bottom, needed_category, &repairs_);
            if (page_slot < 0) {
                heal_middle_leaf(static_cast<std::size_t>(middle_slot),
                                 bottom_idx);
                continue;
            }

            const std::size_t heap_page =
                bottom_idx * FANOUT + static_cast<std::size_t>(page_slot);
            if (heap_page >= heap_pages_) {
                // 末页部分填充时可能命中未使用槽，回绕到本页槽 0 重试
                bottom->hdr.next_slot = 0;
                continue;
            }
            return static_cast<int>(heap_page);
        }
        return -1;
    }

    // 表尾截断：把 [new_heap_pages, old) 的叶槽批量清零并向上收敛
    void truncate(std::size_t new_heap_pages) {
        if (new_heap_pages >= heap_pages_) {
            heap_pages_ = std::min(new_heap_pages, MAX_HEAP_PAGES);
            return;
        }

        const std::size_t old_pages = heap_pages_;
        const std::size_t first_bottom = new_heap_pages / FANOUT;
        const std::size_t last_bottom = (old_pages - 1) / FANOUT;

        for (std::size_t idx = first_bottom; idx <= last_bottom; ++idx) {
            FsmPage* page = bottom_[idx].get();
            if (page == nullptr) {
                continue; // 惰性页本就全零，无需处理
            }
            const std::size_t first = idx * FANOUT;
            const std::size_t lo = (first < new_heap_pages)
                                       ? (new_heap_pages - first)
                                       : 0;
            const std::size_t hi = std::min(FANOUT, old_pages - first);
            bool root_changed = false;
            for (std::size_t slot = lo; slot < hi; ++slot) {
                if (detail::set_leaf(*page, slot, 0)) {
                    root_changed = true;
                }
            }
            if (root_changed) {
                const std::size_t middle_idx = idx / FANOUT;
                FsmPage& middle = ensure_middle(middle_idx);
                if (detail::set_leaf(middle, idx % FANOUT,
                                     page->nodes[1])) {
                    detail::set_leaf(root_, middle_idx, middle.nodes[1]);
                }
            }
            // 截断后末页有效叶槽收缩；整页失效则释放并同步父页
            const std::uint16_t keep = bottom_leaf_count(idx);
            if (keep == 0) {
                bottom_[idx].reset();
                const std::size_t middle_idx = idx / FANOUT;
                FsmPage& middle = ensure_middle(middle_idx);
                if (detail::set_leaf(middle, idx % FANOUT, 0)) {
                    detail::set_leaf(root_, middle_idx, middle.nodes[1]);
                }
            }
            // 仍存活的收缩页：收窄有效叶槽，并把越界游标拉回合法区间
            if (bottom_[idx] && page->hdr.leaf_count != keep) {
                page->hdr.leaf_count = keep;
                if (page->hdr.next_slot >= keep) {
                    page->hdr.next_slot = 0;
                }
            }
        }
        heap_pages_ = new_heap_pages;

        // 同步收窄根页与存活中层页的有效叶槽范围与越界游标
        root_.hdr.leaf_count =
            static_cast<std::uint16_t>(active_middle_pages(new_heap_pages));
        if (root_.hdr.next_slot >= root_.hdr.leaf_count) {
            root_.hdr.next_slot = 0;
        }
        for (std::size_t m = 0; m < middle_.size(); ++m) {
            if (!middle_[m]) {
                continue;
            }
            const std::uint16_t count = middle_leaf_count(m);
            if (count == 0) {
                middle_[m].reset(); // 该中层页不再覆盖任何堆页
                detail::set_leaf(root_, m, 0);
                continue;
            }
            middle_[m]->hdr.leaf_count = count;
            if (middle_[m]->hdr.next_slot >= count) {
                middle_[m]->hdr.next_slot = 0;
            }
        }
    }

    // Vacuum 全量自底向上重建：对每个堆页调用 category_provider(heap_page)
    template <typename Provider>
    void rebuild_with(Provider&& category_provider) {
        for (auto& ptr : middle_) {
            ptr.reset();
        }
        for (auto& ptr : bottom_) {
            ptr.reset();
        }
        root_ = detail::make_page(
            2, 0,
            static_cast<std::uint16_t>(active_middle_pages(heap_pages_)));
        repairs_ = RepairCounters{};

        if (heap_pages_ == 0) {
            return;
        }
        const std::size_t bottom_count =
            (heap_pages_ + FANOUT - 1) / FANOUT;
        for (std::size_t b = 0; b < bottom_count; ++b) {
            FsmPage& bottom = ensure_bottom(b);
            const std::size_t begin = b * FANOUT;
            const std::size_t end = std::min(begin + FANOUT, heap_pages_);
            for (std::size_t hp = begin; hp < end; ++hp) {
                bottom.nodes[LEAF_NODE_OFFSET + (hp - begin)] =
                    static_cast<std::uint8_t>(category_provider(hp));
            }
            detail::build_heap(bottom);

            const std::size_t middle_idx = b / FANOUT;
            FsmPage& middle = ensure_middle(middle_idx);
            middle.hdr.leaf_count = middle_leaf_count(middle_idx);
            middle.nodes[LEAF_NODE_OFFSET + (b % FANOUT)] = bottom.nodes[1];
        }

        for (auto& ptr : middle_) {
            if (ptr) {
                detail::build_heap(*ptr);
            }
        }
        for (std::size_t m = 0; m < middle_.size(); ++m) {
            root_.nodes[LEAF_NODE_OFFSET + m] =
                middle_[m] ? middle_[m]->nodes[1] : std::uint8_t{0};
        }
        detail::build_heap(root_);
    }

    // 向量便捷重载
    void rebuild(const std::vector<std::uint8_t>& categories) {
        rebuild_with([&](std::size_t hp) -> std::uint8_t {
            return hp < categories.size() ? categories[hp] : std::uint8_t{0};
        });
    }

    // 全树校验并局部自愈：逐页修堆、再按子页真实根值纠正跨页父子关系
    RepairCounters verify_and_repair() {
        RepairCounters counters;

        for (auto& ptr : bottom_) {
            if (ptr) {
                detail::verify_and_repair_page(*ptr, counters);
            }
        }

        for (std::size_t m = 0; m < middle_.size(); ++m) {
            if (!middle_[m]) {
                continue; // 保持惰性分配：缺失中层页即为全零
            }
            FsmPage& middle = *middle_[m];
            for (std::size_t slot = 0; slot < FANOUT; ++slot) {
                const std::size_t bottom_idx = m * FANOUT + slot;
                const std::uint8_t actual =
                    bottom_[bottom_idx] ? bottom_[bottom_idx]->nodes[1]
                                        : std::uint8_t{0};
                if (detail::set_leaf(middle, slot, actual)) {
                    ++counters.cross_page_repairs;
                }
            }
            detail::verify_and_repair_page(middle, counters);
        }

        for (std::size_t slot = 0; slot < FANOUT; ++slot) {
            const std::uint8_t actual =
                middle_[slot] ? middle_[slot]->nodes[1] : std::uint8_t{0};
            if (detail::set_leaf(root_, slot, actual)) {
                ++counters.cross_page_repairs;
            }
        }
        detail::verify_and_repair_page(root_, counters);

        repairs_.heap_violations += counters.heap_violations;
        repairs_.cursor_repairs += counters.cursor_repairs;
        repairs_.cross_page_repairs += counters.cross_page_repairs;
        return counters;
    }

    // ---- 诊断 / 测试辅助 ----
    const FsmPage& root_page() const noexcept { return root_; }

    const FsmPage* middle_page(std::size_t idx) const {
        return idx < middle_.size() ? middle_[idx].get() : nullptr;
    }

    const FsmPage* bottom_page(std::size_t idx) const {
        return idx < bottom_.size() ? bottom_[idx].get() : nullptr;
    }

    std::uint8_t category_at(std::size_t heap_page) const noexcept {
        const std::size_t bottom_idx = heap_page / FANOUT;
        const std::size_t slot = heap_page % FANOUT;
        if (!bottom_[bottom_idx]) {
            return 0;
        }
        return detail::leaf_value(*bottom_[bottom_idx], slot);
    }

    // 检查整棵树：每个已分配页堆性质合法、游标合法、跨页父子一致
    bool invariants_hold() const noexcept {
        for (const auto& ptr : bottom_) {
            if (ptr && !detail::page_heap_valid(*ptr)) {
                return false;
            }
        }
        for (std::size_t m = 0; m < middle_.size(); ++m) {
            const auto& middle = middle_[m];
            if (!middle) {
                continue;
            }
            if (!detail::page_heap_valid(*middle)) {
                return false;
            }
            for (std::size_t slot = 0; slot < FANOUT; ++slot) {
                const auto& bottom = bottom_[m * FANOUT + slot];
                const std::uint8_t actual =
                    bottom ? bottom->nodes[1] : std::uint8_t{0};
                if (detail::leaf_value(*middle, slot) != actual) {
                    return false;
                }
            }
        }
        if (!detail::page_heap_valid(root_)) {
            return false;
        }
        for (std::size_t slot = 0; slot < FANOUT; ++slot) {
            const std::uint8_t actual =
                middle_[slot] ? middle_[slot]->nodes[1] : std::uint8_t{0};
            if (detail::leaf_value(root_, slot) != actual) {
                return false;
            }
        }
        return true;
    }

private:
    // 以底层页真实根值刷新中层页的一个叶槽
    void heal_middle_leaf(std::size_t middle_idx, std::size_t bottom_idx) {
        FsmPage& middle = ensure_middle(middle_idx);
        const std::size_t slot = bottom_idx % FANOUT;
        std::uint8_t actual = 0;
        if (bottom_[bottom_idx]) {
            actual = bottom_[bottom_idx]->nodes[1];
        }
        if (detail::set_leaf(middle, slot, actual)) {
            ++repairs_.cross_page_repairs;
            detail::set_leaf(root_, middle_idx, middle.nodes[1]);
        }
    }

    // 以中层页真实根值刷新根页的一个叶槽
    void heal_root_leaf(std::size_t middle_idx) {
        std::uint8_t actual = 0;
        if (middle_[middle_idx]) {
            actual = middle_[middle_idx]->nodes[1];
        }
        if (detail::set_leaf(root_, middle_idx, actual)) {
            ++repairs_.cross_page_repairs;
        }
    }

    std::uint16_t bottom_leaf_count(std::size_t bottom_idx) const noexcept {
        const std::size_t first = bottom_idx * FANOUT;
        const std::size_t remain =
            (first < heap_pages_) ? (heap_pages_ - first) : 0;
        return static_cast<std::uint16_t>(std::min(remain, FANOUT));
    }

    static std::size_t active_middle_pages(std::size_t heap_pages) noexcept {
        if (heap_pages == 0) {
            return 1; // 保留根页可轮询的合法范围
        }
        return (heap_pages + FANOUT * FANOUT - 1) / (FANOUT * FANOUT);
    }

    std::uint16_t middle_leaf_count(std::size_t middle_idx) const noexcept {
        const std::size_t first_heap = middle_idx * FANOUT * FANOUT;
        if (first_heap >= heap_pages_) {
            return 0;
        }
        const std::size_t bottoms =
            (heap_pages_ - first_heap + FANOUT - 1) / FANOUT;
        return static_cast<std::uint16_t>(std::min(bottoms, FANOUT));
    }

    FsmPage& ensure_middle(std::size_t middle_idx) {
        auto& slot = middle_[middle_idx];
        if (!slot) {
            slot = std::make_unique<FsmPage>(detail::make_page(
                1, static_cast<std::uint32_t>(middle_idx),
                middle_leaf_count(middle_idx)));
        }
        return *slot;
    }

    FsmPage& ensure_bottom(std::size_t bottom_idx) {
        auto& slot = bottom_[bottom_idx];
        if (!slot) {
            slot = std::make_unique<FsmPage>(detail::make_page(
                0, static_cast<std::uint32_t>(bottom_idx),
                bottom_leaf_count(bottom_idx)));
        }
        return *slot;
    }

    std::size_t heap_pages_;
    RepairCounters repairs_;
    FsmPage root_;
    std::vector<std::unique_ptr<FsmPage>> middle_;
    std::vector<std::unique_ptr<FsmPage>> bottom_;
};

} // namespace fsm

#endif
