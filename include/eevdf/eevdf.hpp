#pragma once
#ifndef EEVDF_EEVDF_HPP
#define EEVDF_EEVDF_HPP

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace eevdf {

using DurationNs = std::int64_t;
using VirtualTicks = std::int64_t;
using Weight = std::int64_t;
using TaskId = std::uint64_t;
using WideInt = __int128_t;

inline constexpr int kVirtualShift = 20;
inline constexpr VirtualTicks kVirtualScale = VirtualTicks{1} << kVirtualShift;
inline constexpr Weight kLinuxNiceZeroWeight = 1024;

struct TreeKey {
    VirtualTicks vruntime = 0;
    TaskId id = 0;

    bool operator<(const TreeKey& other) const {
        if (vruntime != other.vruntime) {
            return vruntime < other.vruntime;
        }
        return id < other.id;
    }

    bool operator==(const TreeKey& other) const {
        return vruntime == other.vruntime && id == other.id;
    }
};

struct Candidate {
    VirtualTicks deadline = 0;
    TaskId task_id = 0;
    bool valid = false;
};

inline Candidate best_candidate(const Candidate& left, const Candidate& right) {
    if (!left.valid) {
        return right;
    }
    if (!right.valid) {
        return left;
    }
    if (left.deadline != right.deadline) {
        return left.deadline < right.deadline ? left : right;
    }
    return left.task_id < right.task_id ? left : right;
}

struct TreeEntryView {
    TreeKey key;
    VirtualTicks deadline;
    Candidate subtree_minimum;
};

class EevdfTree {
private:
    struct Node {
        TreeKey key;
        VirtualTicks deadline;
        Candidate min_deadline;
        Node* left = nullptr;
        Node* right = nullptr;
        Node* parent = nullptr;
        bool red = true;

        Node(TreeKey key_value, VirtualTicks deadline_value)
            : key(std::move(key_value)),
              deadline(deadline_value),
              min_deadline{deadline_value, key.id, true} {}
    };

    Node* nil_ = nullptr;
    Node* root_ = nullptr;
    std::size_t size_ = 0;

    static Node* make_sentinel() {
        Node* sentinel = new Node(TreeKey{}, VirtualTicks{0});
        sentinel->red = false;
        sentinel->left = nullptr;
        sentinel->right = nullptr;
        sentinel->parent = nullptr;
        return sentinel;
    }

    static bool is_red(const Node* node) {
        return node != nullptr && node->red;
    }

    void pull(Node* node) {
        Candidate self{node->deadline, node->key.id, true};
        Candidate left_minimum{};
        Candidate right_minimum{};
        if (node->left != nil_) {
            left_minimum = node->left->min_deadline;
        }
        if (node->right != nil_) {
            right_minimum = node->right->min_deadline;
        }
        node->min_deadline = best_candidate(self, best_candidate(left_minimum, right_minimum));
    }

    void pull_path(Node* node) {
        for (Node* current = node; current != nullptr && current != nil_;
             current = current->parent) {
            pull(current);
        }
    }

    void pull_ancestors(Node* node) {
        pull_path(node);
    }

    Node* minimum_node(Node* node) const {
        while (node->left != nil_) {
            node = node->left;
        }
        return node;
    }

    const Node* maximum_node(const Node* node) const {
        while (node->right != nil_) {
            node = node->right;
        }
        return node;
    }

    Node* find_node(const TreeKey& key) const {
        Node* current = root_;
        while (current != nil_) {
            if (key < current->key) {
                current = current->left;
            } else if (current->key < key) {
                current = current->right;
            } else {
                return current;
            }
        }
        return nullptr;
    }

    void rotate_left(Node* x) {
        Node* y = x->right;
        x->right = y->left;
        if (y->left != nil_) {
            y->left->parent = x;
        }

        y->parent = x->parent;
        if (x->parent == nil_) {
            root_ = y;
        } else if (x == x->parent->left) {
            x->parent->left = y;
        } else {
            x->parent->right = y;
        }

        y->left = x;
        x->parent = y;
        pull(x);
        pull(y);
    }

    void rotate_right(Node* y) {
        Node* x = y->left;
        y->left = x->right;
        if (x->right != nil_) {
            x->right->parent = y;
        }

        x->parent = y->parent;
        if (y->parent == nil_) {
            root_ = x;
        } else if (y == y->parent->left) {
            y->parent->left = x;
        } else {
            y->parent->right = x;
        }

        x->right = y;
        y->parent = x;
        pull(y);
        pull(x);
    }

    void transplant(Node* old_node, Node* replacement) {
        if (old_node->parent == nil_) {
            root_ = replacement;
        } else if (old_node == old_node->parent->left) {
            old_node->parent->left = replacement;
        } else {
            old_node->parent->right = replacement;
        }
        if (replacement != nil_) {
            replacement->parent = old_node->parent;
        }
    }

    void insert_fixup(Node* z) {
        while (z != root_ && z->parent != nil_ && z->parent->red) {
            Node* parent = z->parent;
            Node* grandparent = parent->parent;

            if (parent == grandparent->left) {
                Node* uncle = grandparent->right;
                if (is_red(uncle)) {
                    parent->red = false;
                    uncle->red = false;
                    grandparent->red = true;
                    z = grandparent;
                } else {
                    if (z == parent->right) {
                        z = parent;
                        rotate_left(z);
                        parent = z->parent;
                        grandparent = parent->parent;
                    }
                    parent->red = false;
                    grandparent->red = true;
                    rotate_right(grandparent);
                }
            } else {
                Node* uncle = grandparent->left;
                if (is_red(uncle)) {
                    parent->red = false;
                    uncle->red = false;
                    grandparent->red = true;
                    z = grandparent;
                } else {
                    if (z == parent->left) {
                        z = parent;
                        rotate_right(z);
                        parent = z->parent;
                        grandparent = parent->parent;
                    }
                    parent->red = false;
                    grandparent->red = true;
                    rotate_left(grandparent);
                }
            }
        }
        root_->red = false;
    }

    void erase_fixup(Node* x, Node* x_parent, bool x_on_left) {
        while (x != root_ && !is_red(x)) {
            Node* parent = (x != nil_) ? x->parent : x_parent;
            if (parent == nil_ || parent == nullptr) {
                break;
            }

            bool on_left = (x != nil_) ? (x == parent->left) : x_on_left;
            if (on_left) {
                Node* sibling = parent->right;
                if (is_red(sibling)) {
                    sibling->red = false;
                    parent->red = true;
                    rotate_left(parent);
                    sibling = parent->right;
                }

                if (!is_red(sibling->left) && !is_red(sibling->right)) {
                    sibling->red = true;
                    x = parent;
                    x_parent = x->parent;
                    x_on_left = (x_parent != nil_ && x == x_parent->left);
                } else {
                    if (!is_red(sibling->right)) {
                        sibling->red = true;
                        sibling->left->red = false;
                        rotate_right(sibling);
                        sibling = parent->right;
                    }
                    sibling->red = parent->red;
                    parent->red = false;
                    sibling->right->red = false;
                    rotate_left(parent);
                    x = root_;
                }
            } else {
                Node* sibling = parent->left;
                if (is_red(sibling)) {
                    sibling->red = false;
                    parent->red = true;
                    rotate_right(parent);
                    sibling = parent->left;
                }

                if (!is_red(sibling->left) && !is_red(sibling->right)) {
                    sibling->red = true;
                    x = parent;
                    x_parent = x->parent;
                    x_on_left = (x_parent != nil_ && x == x_parent->left);
                } else {
                    if (!is_red(sibling->left)) {
                        sibling->red = true;
                        sibling->right->red = false;
                        rotate_left(sibling);
                        sibling = parent->left;
                    }
                    sibling->red = parent->red;
                    parent->red = false;
                    sibling->left->red = false;
                    rotate_right(parent);
                    x = root_;
                }
            }
        }
        if (x != nil_) {
            x->red = false;
        }
    }

    void clear_nodes(Node* node) {
        if (node == nil_ || node == nullptr) {
            return;
        }
        clear_nodes(node->left);
        clear_nodes(node->right);
        delete node;
    }

    std::size_t count_nodes(const Node* node) const {
        if (node == nil_ || node == nullptr) {
            return 0;
        }
        return 1 + count_nodes(node->left) + count_nodes(node->right);
    }

    int black_height(const Node* node) const {
        if (node == nil_ || node == nullptr) {
            return 1;
        }
        int left_height = black_height(node->left);
        int right_height = black_height(node->right);
        if (left_height != right_height || left_height < 0) {
            return -1;
        }
        return left_height + (node->red ? 0 : 1);
    }

    std::optional<std::string> check_node(const Node* node,
                                        const Node* expected_parent) const {
        if (node == nil_ || node == nullptr) {
            return std::nullopt;
        }
        if (node->parent != expected_parent) {
            return std::string("red-black tree parent pointer mismatch");
        }

        if (node->left != nil_) {
            if (node->left->parent != node || !(node->left->key < node->key)) {
                return std::string("red-black tree left BST edge mismatch");
            }
            if (auto error = check_node(node->left, node); error.has_value()) {
                return error;
            }
        }
        if (node->right != nil_) {
            if (node->right->parent != node || !(node->key < node->right->key)) {
                return std::string("red-black tree right BST edge mismatch");
            }
            if (auto error = check_node(node->right, node); error.has_value()) {
                return error;
            }
        }

        if (node->red && (is_red(node->left) || is_red(node->right))) {
            return std::string("red-black tree consecutive red nodes");
        }
        if (black_height(node->left) != black_height(node->right) ||
            black_height(node->left) < 0) {
            return std::string("red-black tree black-height mismatch");
        }

        Candidate self{node->deadline, node->key.id, true};
        Candidate left_minimum =
            (node->left != nil_) ? node->left->min_deadline : Candidate{};
        Candidate right_minimum =
            (node->right != nil_) ? node->right->min_deadline : Candidate{};
        Candidate expected = best_candidate(self, best_candidate(left_minimum, right_minimum));
        if (!node->min_deadline.valid ||
            node->min_deadline.deadline != expected.deadline ||
            node->min_deadline.task_id != expected.task_id) {
            return std::string("augmented subtree minimum deadline mismatch");
        }
        return std::nullopt;
    }

public:
    EevdfTree() : nil_(make_sentinel()), root_(nil_) {}

    ~EevdfTree() {
        clear_nodes(root_);
        delete nil_;
    }

    EevdfTree(const EevdfTree&) = delete;
    EevdfTree& operator=(const EevdfTree&) = delete;

    bool insert(TreeKey key, VirtualTicks deadline) {
        Node* parent = nil_;
        Node* current = root_;
        while (current != nil_) {
            parent = current;
            if (key < current->key) {
                current = current->left;
            } else if (current->key < key) {
                current = current->right;
            } else {
                return false;
            }
        }

        Node* node = new Node(std::move(key), deadline);
        node->left = nil_;
        node->right = nil_;
        node->parent = parent;
        node->red = true;

        if (parent == nil_) {
            root_ = node;
        } else if (node->key < parent->key) {
            parent->left = node;
        } else {
            parent->right = node;
        }

        pull_ancestors(parent);
        insert_fixup(node);
        if (root_ != nil_) {
            root_->red = false;
        }
        ++size_;
        return true;
    }

    bool erase(const TreeKey& key) {
        Node* z = find_node(key);
        if (z == nullptr || z == nil_) {
            return false;
        }

        if (z->left != nil_ && z->right != nil_) {
            Node* successor = minimum_node(z->right);
            z->key = successor->key;
            z->deadline = successor->deadline;
            z->min_deadline = Candidate{z->deadline, z->key.id, true};
            z = successor;
        }

        Node* replacement = (z->left != nil_) ? z->left : z->right;
        Node* parent = z->parent;
        bool was_black = !z->red;
        bool removed_on_left = (parent != nil_ && z == parent->left);

        transplant(z, replacement);
        delete z;
        --size_;

        if (replacement != nil_) {
            pull_path(replacement);
        } else if (parent != nil_) {
            pull_path(parent);
        }

        if (was_black) {
            erase_fixup(replacement, parent, removed_on_left);
        }
        if (root_ != nil_) {
            root_->red = false;
        }
        return true;
    }

    void clear() {
        clear_nodes(root_);
        root_ = nil_;
        size_ = 0;
    }

    std::size_t size() const {
        return size_;
    }

    Candidate earliest_eligible(VirtualTicks eligibility_limit) const {
        Candidate best{};
        const Node* node = root_;
        while (node != nil_) {
            if (node->key.vruntime > eligibility_limit) {
                node = node->left;
                continue;
            }

            if (node->left != nil_) {
                best = best_candidate(best, node->left->min_deadline);
            }
            Candidate self{node->deadline, node->key.id, true};
            best = best_candidate(best, self);
            node = node->right;
        }
        return best;
    }

    VirtualTicks maximum_vruntime() const {
        if (root_ == nil_) {
            return 0;
        }
        return maximum_node(root_)->key.vruntime;
    }

    bool validate(std::string* error = nullptr) const {
        auto error_message = check_node(root_, nil_);
        if (error_message.has_value()) {
            if (error != nullptr) {
                *error = *error_message;
            }
            return false;
        }
        if (size_ != count_nodes(root_)) {
            if (error != nullptr) {
                *error = "red-black tree size mismatch";
            }
            return false;
        }
        return true;
    }

    template <class Function>
    void for_each(Function function) const {
        std::vector<const Node*> stack;
        stack.push_back(root_);
        while (!stack.empty()) {
            const Node* node = stack.back();
            stack.pop_back();
            if (node == nil_ || node == nullptr) {
                continue;
            }
            function(TreeEntryView{node->key, node->deadline, node->min_deadline});
            stack.push_back(node->left);
            stack.push_back(node->right);
        }
    }
};

struct SchedulerConfig {
    DurationNs default_slice_ns = 4'000'000;
    DurationNs min_slice_ns = 100'000;
    DurationNs max_slice_ns = 100'000'000;
    int lag_limit_multiplier = 2;
    VirtualTicks rebase_high_water = VirtualTicks{1} << 62;
    VirtualTicks rebase_step = VirtualTicks{1} << 60;
};

struct TaskSpec {
    TaskId id = 0;
    Weight weight = 1;
    DurationNs slice_ns = 0;
};

struct TaskSnapshot {
    TaskId id = 0;
    Weight weight = 1;
    int nice = 0;
    DurationNs slice_ns = 0;
    VirtualTicks vruntime = 0;
    VirtualTicks deadline = 0;
    VirtualTicks virtual_time = 0;
    VirtualTicks lag = 0;
    VirtualTicks saved_lag = 0;
    VirtualTicks lag_limit = 0;
    DurationNs cpu_ns = 0;
    std::uint64_t slices_completed = 0;
    std::uint64_t wake_count = 0;
    bool sleeping = false;
};

class Scheduler {
private:
    struct Task {
        TaskId id = 0;
        Weight weight = 1;
        int nice = 0;
        DurationNs slice_ns = 4'000'000;
        VirtualTicks vruntime = 0;
        VirtualTicks deadline = 0;
        VirtualTicks saved_lag = 0;
        DurationNs cpu_ns = 0;
        DurationNs used_slice_ns = 0;
        std::uint64_t slices_completed = 0;
        std::uint64_t wake_count = 0;
        bool sleeping = false;
    };

    SchedulerConfig config_;
    EevdfTree tree_;
    std::map<TaskId, std::unique_ptr<Task>> tasks_;
    TaskId next_id_ = 1;

    WideInt sum_weighted_vruntime_ = 0;
    WideInt total_weight_ = 0;
    VirtualTicks virtual_time_ = 0;

    static VirtualTicks checked_virtual(WideInt value) {
        if (value < std::numeric_limits<VirtualTicks>::min() ||
            value > std::numeric_limits<VirtualTicks>::max()) {
            throw std::overflow_error("EEVDF virtual time overflow");
        }
        return static_cast<VirtualTicks>(value);
    }

    static VirtualTicks checked_add_virtual(VirtualTicks left, VirtualTicks right) {
        return checked_virtual(static_cast<WideInt>(left) + static_cast<WideInt>(right));
    }

    static VirtualTicks checked_sub_virtual(VirtualTicks left, VirtualTicks right) {
        return checked_virtual(static_cast<WideInt>(left) - static_cast<WideInt>(right));
    }

    static DurationNs checked_add_duration(DurationNs left, DurationNs right) {
        WideInt result = static_cast<WideInt>(left) + static_cast<WideInt>(right);
        if (result < std::numeric_limits<DurationNs>::min() ||
            result > std::numeric_limits<DurationNs>::max()) {
            throw std::overflow_error("EEVDF duration overflow");
        }
        return static_cast<DurationNs>(result);
    }

    WideInt virtual_quantum_wide(DurationNs slice_ns, Weight weight) const {
        WideInt scaled = static_cast<WideInt>(slice_ns) * static_cast<WideInt>(kVirtualScale);
        WideInt denominator = static_cast<WideInt>(weight);
        WideInt rounded_half = denominator / 2;
        return (scaled + rounded_half) / denominator;
    }

    VirtualTicks virtual_quantum(DurationNs slice_ns, Weight weight) const {
        return checked_virtual(virtual_quantum_wide(slice_ns, weight));
    }

    VirtualTicks lag_limit(const Task& task) const {
        WideInt limit = virtual_quantum_wide(task.slice_ns, task.weight) *
                        static_cast<WideInt>(config_.lag_limit_multiplier);
        if (limit > std::numeric_limits<VirtualTicks>::max()) {
            return std::numeric_limits<VirtualTicks>::max();
        }
        if (limit < 0) {
            return 0;
        }
        return static_cast<VirtualTicks>(limit);
    }

    static VirtualTicks clamp_virtual(WideInt value, VirtualTicks low, VirtualTicks high) {
        if (value < static_cast<WideInt>(low)) {
            return low;
        }
        if (value > static_cast<WideInt>(high)) {
            return high;
        }
        return static_cast<VirtualTicks>(value);
    }

    Task& require_task(TaskId id) {
        auto iterator = tasks_.find(id);
        if (iterator == tasks_.end()) {
            throw std::out_of_range("EEVDF unknown task id");
        }
        return *iterator->second;
    }

    const Task& require_task(TaskId id) const {
        auto iterator = tasks_.find(id);
        if (iterator == tasks_.end()) {
            throw std::out_of_range("EEVDF unknown task id");
        }
        return *iterator->second;
    }

    void update_virtual_time() {
        if (total_weight_ <= 0) {
            virtual_time_ = 0;
            return;
        }
        WideInt quotient = sum_weighted_vruntime_ / total_weight_;
        WideInt remainder = sum_weighted_vruntime_ % total_weight_;
        if (remainder < 0) {
            --quotient;
        }
        virtual_time_ = checked_virtual(quotient);
    }

    void rebase() {
        VirtualTicks shift = config_.rebase_step;
        virtual_time_ = checked_sub_virtual(virtual_time_, shift);
        sum_weighted_vruntime_ -= static_cast<WideInt>(shift) * total_weight_;
        tree_.clear();

        for (auto& entry : tasks_) {
            Task& task = *entry.second;
            if (task.sleeping) {
                continue;
            }
            task.vruntime = checked_sub_virtual(task.vruntime, shift);
            task.deadline = checked_sub_virtual(task.deadline, shift);
            tree_.insert(TreeKey{task.vruntime, task.id}, task.deadline);
        }
    }

    void maybe_rebase() {
        if (virtual_time_ >= config_.rebase_high_water ||
            tree_.maximum_vruntime() >= config_.rebase_high_water) {
            rebase();
        }
    }

    void insert_ready(Task& task) {
        tree_.insert(TreeKey{task.vruntime, task.id}, task.deadline);
    }

    void erase_ready(Task& task) {
        tree_.erase(TreeKey{task.vruntime, task.id});
    }

    void refresh_deadline(Task& task) {
        erase_ready(task);
        task.deadline = checked_add_virtual(
            task.vruntime, virtual_quantum(task.slice_ns, task.weight));
        insert_ready(task);
    }

    TaskSnapshot make_snapshot(const Task& task) const {
        TaskSnapshot snapshot;
        snapshot.id = task.id;
        snapshot.weight = task.weight;
        snapshot.nice = task.nice;
        snapshot.slice_ns = task.slice_ns;
        snapshot.vruntime = task.vruntime;
        snapshot.deadline = task.deadline;
        snapshot.virtual_time = virtual_time_;
        snapshot.lag = checked_virtual(
            static_cast<WideInt>(virtual_time_) - static_cast<WideInt>(task.vruntime));
        snapshot.saved_lag = task.saved_lag;
        snapshot.lag_limit = lag_limit(task);
        snapshot.cpu_ns = task.cpu_ns;
        snapshot.slices_completed = task.slices_completed;
        snapshot.wake_count = task.wake_count;
        snapshot.sleeping = task.sleeping;
        return snapshot;
    }

public:
    explicit Scheduler(SchedulerConfig config = SchedulerConfig{})
        : config_(std::move(config)) {
        if (config_.default_slice_ns <= 0 || config_.min_slice_ns <= 0 ||
            config_.min_slice_ns > config_.default_slice_ns ||
            config_.default_slice_ns > config_.max_slice_ns) {
            throw std::invalid_argument("invalid EEVDF slice configuration");
        }
        if (config_.lag_limit_multiplier <= 0) {
            throw std::invalid_argument("EEVDF lag limit multiplier must be positive");
        }
        if (config_.rebase_step <= 0 ||
            config_.rebase_high_water <= config_.rebase_step) {
            throw std::invalid_argument("invalid EEVDF rebase configuration");
        }
    }

    static Weight weight_for_nice(int nice) {
        static const Weight weights[40] = {
            88761, 71755, 56483, 46273, 36291,
            29154, 23254, 18705, 14949, 11916,
            9548,  7620,  6100,  4904,  3906,
            3121,  2501,  1991,  1586,  1277,
            1024,  820,   655,   526,   423,
            335,   272,   215,   172,   137,
            110,   87,    70,    56,    45,
            36,    29,    23,    18,    15
        };
        if (nice < -20 || nice > 19) {
            throw std::invalid_argument("Linux nice value must be in [-20, 19]");
        }
        return weights[static_cast<std::size_t>(nice + 20)];
    }

    TaskId add_task(const TaskSpec& spec = TaskSpec{}) {
        DurationNs slice_ns = spec.slice_ns == 0 ? config_.default_slice_ns : spec.slice_ns;
        if (spec.weight <= 0) {
            throw std::invalid_argument("EEVDF task weight must be positive");
        }
        if (slice_ns < config_.min_slice_ns || slice_ns > config_.max_slice_ns) {
            throw std::invalid_argument("EEVDF slice is outside configured range");
        }

        TaskId id = spec.id;
        if (id == 0) {
            id = next_id_++;
        } else {
            if (tasks_.find(id) != tasks_.end()) {
                throw std::invalid_argument("EEVDF duplicate task id");
            }
            if (id == std::numeric_limits<TaskId>::max()) {
                throw std::overflow_error("EEVDF task id overflow");
            }
            next_id_ = std::max(next_id_, id + 1);
        }

        auto task = std::make_unique<Task>();
        task->id = id;
        task->weight = spec.weight;
        task->slice_ns = slice_ns;
        task->vruntime = virtual_time_;
        task->deadline = checked_add_virtual(
            task->vruntime, virtual_quantum(slice_ns, task->weight));

        Task& stored = *task;
        tasks_.emplace(id, std::move(task));
        insert_ready(stored);
        sum_weighted_vruntime_ += static_cast<WideInt>(stored.weight) * stored.vruntime;
        total_weight_ += static_cast<WideInt>(stored.weight);
        update_virtual_time();
        maybe_rebase();
        return id;
    }

    void remove_task(TaskId id) {
        auto iterator = tasks_.find(id);
        if (iterator == tasks_.end()) {
            throw std::out_of_range("EEVDF unknown task id");
        }

        Task& task = *iterator->second;
        if (!task.sleeping) {
            erase_ready(task);
            sum_weighted_vruntime_ -= static_cast<WideInt>(task.weight) * task.vruntime;
            total_weight_ -= static_cast<WideInt>(task.weight);
        }
        tasks_.erase(iterator);

        if (total_weight_ <= 0) {
            tree_.clear();
            sum_weighted_vruntime_ = 0;
            total_weight_ = 0;
            virtual_time_ = 0;
        } else {
            update_virtual_time();
        }
    }

    void block_task(TaskId id) {
        Task& task = require_task(id);
        if (task.sleeping) {
            throw std::runtime_error("EEVDF task is already sleeping");
        }

        WideInt current_lag =
            static_cast<WideInt>(virtual_time_) - static_cast<WideInt>(task.vruntime);
        VirtualTicks limit = lag_limit(task);
        task.saved_lag = clamp_virtual(current_lag, -limit, limit);

        erase_ready(task);
        sum_weighted_vruntime_ -= static_cast<WideInt>(task.weight) * task.vruntime;
        total_weight_ -= static_cast<WideInt>(task.weight);

        task.sleeping = true;
        task.used_slice_ns = 0;
        update_virtual_time();
    }

    void wake_task(TaskId id) {
        Task& task = require_task(id);
        if (!task.sleeping) {
            throw std::runtime_error("EEVDF task is not sleeping");
        }

        WideInt restored_vruntime =
            static_cast<WideInt>(virtual_time_) - static_cast<WideInt>(task.saved_lag);
        task.vruntime = checked_virtual(restored_vruntime);
        task.used_slice_ns = 0;
        task.sleeping = false;
        ++task.wake_count;
        task.deadline = checked_add_virtual(
            task.vruntime, virtual_quantum(task.slice_ns, task.weight));

        insert_ready(task);
        sum_weighted_vruntime_ += static_cast<WideInt>(task.weight) * task.vruntime;
        total_weight_ += static_cast<WideInt>(task.weight);
        update_virtual_time();
        maybe_rebase();
    }

    void sleep_task(TaskId id) {
        block_task(id);
    }

    void set_weight(TaskId id, Weight weight) {
        if (weight <= 0) {
            throw std::invalid_argument("EEVDF weight must be positive");
        }
        Task& task = require_task(id);
        if (!task.sleeping) {
            erase_ready(task);
            sum_weighted_vruntime_ +=
                (static_cast<WideInt>(weight) - static_cast<WideInt>(task.weight)) *
                static_cast<WideInt>(task.vruntime);
            total_weight_ += static_cast<WideInt>(weight) - static_cast<WideInt>(task.weight);
        }

        task.weight = weight;
        task.deadline = checked_add_virtual(
            task.vruntime, virtual_quantum(task.slice_ns, task.weight));

        if (!task.sleeping) {
            insert_ready(task);
            update_virtual_time();
            maybe_rebase();
        }
    }

    void set_nice(TaskId id, int nice) {
        Task& task = require_task(id);
        task.nice = nice;
        set_weight(id, weight_for_nice(nice));
    }

    void set_slice(TaskId id, DurationNs slice_ns) {
        if (slice_ns < config_.min_slice_ns || slice_ns > config_.max_slice_ns) {
            throw std::invalid_argument("EEVDF slice is outside configured range");
        }
        Task& task = require_task(id);
        task.slice_ns = slice_ns;
        task.used_slice_ns = 0;
        task.deadline = checked_add_virtual(
            task.vruntime, virtual_quantum(task.slice_ns, task.weight));
        if (!task.sleeping) {
            erase_ready(task);
            insert_ready(task);
        }
    }

    std::optional<TaskId> select() const {
        Candidate candidate = tree_.earliest_eligible(virtual_time_);
        if (!candidate.valid) {
            return std::nullopt;
        }
        return candidate.task_id;
    }

    void charge(TaskId id, DurationNs delta_ns) {
        Task& task = require_task(id);
        if (task.sleeping) {
            throw std::runtime_error("EEVDF cannot charge a sleeping task");
        }
        if (delta_ns < 0) {
            throw std::invalid_argument("EEVDF execution duration must be nonnegative");
        }
        if (delta_ns == 0) {
            return;
        }

        maybe_rebase();
        VirtualTicks advance = virtual_quantum(delta_ns, task.weight);
        erase_ready(task);
        task.vruntime = checked_add_virtual(task.vruntime, advance);
        task.cpu_ns = checked_add_duration(task.cpu_ns, delta_ns);
        sum_weighted_vruntime_ += static_cast<WideInt>(task.weight) * advance;
        insert_ready(task);
        update_virtual_time();
        maybe_rebase();
    }

    void run_for(TaskId id, DurationNs duration_ns) {
        Task& task = require_task(id);
        if (task.sleeping) {
            throw std::runtime_error("EEVDF cannot run a sleeping task");
        }
        if (duration_ns < 0) {
            throw std::invalid_argument("EEVDF run duration must be nonnegative");
        }

        DurationNs remaining = duration_ns;
        while (remaining > 0) {
            DurationNs slice_remaining = task.slice_ns - task.used_slice_ns;
            if (slice_remaining <= 0) {
                task.used_slice_ns = 0;
                slice_remaining = task.slice_ns;
            }
            DurationNs chunk = std::min(remaining, slice_remaining);
            charge(id, chunk);
            task.used_slice_ns += chunk;
            remaining -= chunk;

            if (task.used_slice_ns >= task.slice_ns) {
                task.used_slice_ns = 0;
                ++task.slices_completed;
                refresh_deadline(task);
            }
        }
    }

    void maintain_virtual_time() {
        maybe_rebase();
    }

    TaskSnapshot snapshot(TaskId id) const {
        return make_snapshot(require_task(id));
    }

    std::vector<TaskSnapshot> snapshots() const {
        std::vector<TaskSnapshot> result;
        result.reserve(tasks_.size());
        for (const auto& entry : tasks_) {
            result.push_back(make_snapshot(*entry.second));
        }
        return result;
    }

    VirtualTicks virtual_time() const {
        return virtual_time_;
    }

    WideInt weighted_vruntime_sum() const {
        return sum_weighted_vruntime_;
    }

    WideInt total_weight() const {
        return total_weight_;
    }

    WideInt rounded_weighted_lag_sum() const {
        WideInt result = 0;
        for (const auto& entry : tasks_) {
            const Task& task = *entry.second;
            if (!task.sleeping) {
                result += static_cast<WideInt>(task.weight) *
                          (static_cast<WideInt>(virtual_time_) -
                           static_cast<WideInt>(task.vruntime));
            }
        }
        return result;
    }

    std::size_t task_count() const {
        return tasks_.size();
    }

    std::size_t runnable_count() const {
        return tree_.size();
    }

    void validate() const {
        std::string tree_error;
        if (!tree_.validate(&tree_error)) {
            throw std::runtime_error("EEVDF tree invariant violated: " + tree_error);
        }

        WideInt expected_sum = 0;
        WideInt expected_weight = 0;
        std::size_t runnable_count = 0;
        for (const auto& entry : tasks_) {
            const Task& task = *entry.second;
            if (!task.sleeping) {
                expected_sum += static_cast<WideInt>(task.weight) * task.vruntime;
                expected_weight += static_cast<WideInt>(task.weight);
                ++runnable_count;
            }
        }

        if (expected_sum != sum_weighted_vruntime_ ||
            expected_weight != total_weight_ ||
            runnable_count != tree_.size()) {
            throw std::runtime_error("EEVDF weighted accounting invariant violated");
        }

        tree_.for_each([&](const TreeEntryView& view) {
            auto iterator = tasks_.find(view.key.id);
            if (iterator == tasks_.end()) {
                throw std::runtime_error("EEVDF tree contains unknown task");
            }
            const Task& task = *iterator->second;
            if (task.sleeping || task.vruntime != view.key.vruntime ||
                task.deadline != view.deadline) {
                throw std::runtime_error("EEVDF tree entry does not match task state");
            }
        });

        if (total_weight_ > 0) {
            WideInt quotient = sum_weighted_vruntime_ / total_weight_;
            WideInt remainder = sum_weighted_vruntime_ % total_weight_;
            if (remainder < 0) {
                --quotient;
            }
            if (checked_virtual(quotient) != virtual_time_) {
                throw std::runtime_error("EEVDF virtual time is not the weighted average");
            }
        } else if (virtual_time_ != 0) {
            throw std::runtime_error("EEVDF empty runqueue virtual time must be zero");
        }
    }
};

} // namespace eevdf

#endif // EEVDF_EEVDF_HPP
