#include "alerteng/alert_engine.hpp"

#include <algorithm>

namespace alerteng {

namespace {

void appendReceiver(std::vector<std::string>& receivers, const std::string& receiver) {
    if (receiver.empty()) {
        return;
    }
    if (std::find(receivers.begin(), receivers.end(), receiver) == receivers.end()) {
        receivers.push_back(receiver);
    }
}

// Depth-first resolution following Alertmanager semantics. `inherited` is the
// receiver group inherited from the nearest ancestor that named one. Returns
// true when a child of `route` matched the labels.
bool walk(const Route& route, const Labels& labels, const std::string& inherited,
          std::vector<std::string>& receivers) {
    bool matched_child = false;
    bool path_terminated = false;
    for (const Route& child : route.children) {
        if (!matchAll(child.matchers, labels)) {
            continue;
        }
        matched_child = true;
        std::string child_inherited = inherited;
        if (!child.receiver.empty()) {
            child_inherited = child.receiver;
        }

        bool deeper_match = walk(child, labels, child_inherited, receivers);
        if (!deeper_match) {
            // The child ends a matching path: emit to its effective receiver.
            appendReceiver(receivers, child_inherited);
            if (!child.continue_matching) {
                path_terminated = true;
            }
        } else if (child.continue_matching) {
            // A continuing node with deeper matches also fans out to its own
            // receiver group in addition to the subtree receivers.
            appendReceiver(receivers, child_inherited);
        }
        if (!child.continue_matching) {
            // First matching non-continue child wins; stop sibling evaluation.
            return true;
        }
    }
    if (!matched_child) {
        // Nothing below matched, so this node is the path terminus.
        appendReceiver(receivers, inherited);
        return false;
    }
    return path_terminated;
}

}  // namespace

std::vector<std::string> resolveRoute(const Route& root, const Labels& labels) {
    std::vector<std::string> receivers;
    walk(root, labels, root.receiver, receivers);
    return receivers;
}

}  // namespace alerteng
