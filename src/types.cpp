#include "amqplite/types.hpp"

#include <type_traits>

namespace amqplite {

FieldTablePtr make_table() { return std::make_shared<FieldTable>(); }

namespace {

FieldValue clone_value(const FieldValue& v);

FieldTablePtr clone_table(const FieldTable& t) {
    auto out = make_table();
    for (const auto& [key, value] : t) {
        out->set(key, clone_value(value));
    }
    return out;
}

FieldValue clone_value(const FieldValue& v) {
    return std::visit(
        [](const auto& x) -> FieldValue {
            using T = std::decay_t<decltype(x)>;
            if constexpr (std::is_same_v<T, FieldTablePtr>) {
                return x ? FieldTablePtr(x->clone()) : x;
            } else if constexpr (std::is_same_v<T,
                                               std::shared_ptr<FieldArray>>) {
                auto arr = std::make_shared<FieldArray>();
                if (x) {
                    arr->items.reserve(x->items.size());
                    for (const auto& item : x->items) {
                        arr->items.push_back(clone_value(item));
                    }
                }
                return arr;
            } else {
                return x;
            }
        },
        v);
}

}  // namespace

FieldTablePtr FieldTable::clone() const { return clone_table(*this); }

bool field_equal(const FieldValue& a, const FieldValue& b) {
    return FieldTable::EqualValue(a, b);
}

bool FieldTable::EqualValue(const FieldValue& a, const FieldValue& b) {
    if (a.index() != b.index()) return false;
    return std::visit(
        [](const auto& x, const auto& y) -> bool {
            using T = std::decay_t<decltype(x)>;
            using U = std::decay_t<decltype(y)>;
            if constexpr (!std::is_same_v<T, U>) {
                return false;
            } else if constexpr (std::is_same_v<T, FieldTablePtr>) {
                if (!x || !y) return !x && !y;
                return Equal(*x, *y);
            } else if constexpr (std::is_same_v<T,
                                               std::shared_ptr<FieldArray>>) {
                if (!x || !y) return !x && !y;
                if (x->items.size() != y->items.size()) return false;
                for (std::size_t i = 0; i < x->items.size(); ++i) {
                    if (!EqualValue(x->items[i], y->items[i])) return false;
                }
                return true;
            } else {
                return x == y;
            }
        },
        a, b);
}

bool FieldTable::Equal(const FieldTable& a, const FieldTable& b) {
    if (a.entries_.size() != b.entries_.size()) return false;
    auto ia = a.entries_.begin();
    auto ib = b.entries_.begin();
    for (; ia != a.entries_.end(); ++ia, ++ib) {
        if (ia->first != ib->first) return false;
        if (!EqualValue(ia->second, ib->second)) return false;
    }
    return true;
}

}  // namespace amqplite
