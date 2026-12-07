#include "gsb/cp/object.hpp"

namespace gsb::cp {

const char* toString(EventType type) {
    switch (type) {
    case EventType::Added:
        return "Added";
    case EventType::Modified:
        return "Modified";
    case EventType::Deleted:
        return "Deleted";
    case EventType::Bookmark:
        return "Bookmark";
    }
    return "Unknown";
}

const char* toString(DeltaType type) {
    switch (type) {
    case DeltaType::Added:
        return "Added";
    case DeltaType::Updated:
        return "Updated";
    case DeltaType::Deleted:
        return "Deleted";
    case DeltaType::Sync:
        return "Sync";
    }
    return "Unknown";
}

} // namespace gsb::cp
