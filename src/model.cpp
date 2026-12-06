#include "model.h"

#include <algorithm>
#include <vector>

namespace {

// Ties fall back to the name offset, which follows enumeration order, so the result is
// deterministic.
struct ByAlloc {
    bool operator()(const Node& a, const Node& b) const {
        if (a.alloc != b.alloc) return a.alloc > b.alloc;
        if (a.size != b.size) return a.size > b.size;
        return a.name < b.name;
    }
};

struct BySize {
    bool operator()(const Node& a, const Node& b) const {
        if (a.size != b.size) return a.size > b.size;
        if (a.alloc != b.alloc) return a.alloc > b.alloc;
        return a.name < b.name;
    }
};

template <class Less>
bool sortRange(Node* c, uint32_t n, Less less) {
    if (std::is_sorted(c, c + n, less)) return false;
    std::sort(c, c + n, less);
    return true;
}

}  // namespace

bool Tree::reserve() {
    release();
    nodes = static_cast<Node*>(
        VirtualAlloc(nullptr, kMaxNodes * sizeof(Node), MEM_RESERVE, PAGE_NOACCESS));
    names = static_cast<wchar_t*>(
        VirtualAlloc(nullptr, kMaxNameChars * sizeof(wchar_t), MEM_RESERVE, PAGE_NOACCESS));
    if (!nodes || !names) {
        release();
        return false;
    }
    return true;
}

void Tree::release() {
    if (nodes) VirtualFree(nodes, 0, MEM_RELEASE);
    if (names) VirtualFree(names, 0, MEM_RELEASE);
    nodes = nullptr;
    names = nullptr;
}

std::wstring Tree::path(uint32_t id) const {
    std::vector<uint32_t> chain;
    for (uint32_t i = id; i != 0 && i != NONE; i = nodes[i].parent) chain.push_back(i);

    std::wstring p = rootPath;
    for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
        const Node& n = nodes[*it];
        if (p.empty() || p.back() != L'\\') p.push_back(L'\\');
        p.append(names + n.name, n.nameLen);
    }
    return p;
}

void Tree::sortChildren(uint32_t dir) {
    const uint32_t n = nodes[dir].childCount;
    if (n < 2) return;

    const uint32_t first = nodes[dir].firstChild;
    Node* c = nodes + first;
    const bool moved = byLogical ? sortRange(c, n, BySize()) : sortRange(c, n, ByAlloc());
    if (!moved) return;

    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t cc = c[i].childCount;
        if (!cc) continue;
        Node* g = nodes + c[i].firstChild;
        const uint32_t id = first + i;
        for (uint32_t j = 0; j < cc; ++j) g[j].parent = id;
    }
}

void Tree::finalizeDir(uint32_t dir) {
    Node& d = nodes[dir];
    const Node* c = nodes + d.firstChild;
    const uint32_t n = d.childCount;

    uint64_t size = 0, alloc = 0;
    uint32_t files = 0, dirs = 0;
    for (uint32_t i = 0; i < n; ++i) {
        size += c[i].size;
        alloc += c[i].alloc;
        if (c[i].flags & NF_DIR) {
            dirs += 1 + c[i].dirs;
            files += c[i].files;
        } else {
            ++files;
        }
    }
    d.size = size;
    d.alloc = alloc;
    d.files = files;
    d.dirs = dirs;

    sortChildren(dir);
}

void Tree::resort(bool logical) {
    byLogical = logical;
    if (!nodes) return;

    // Top-down: sorting a directory fixes the parent links of its grandchildren, so each
    // child is visited under its new id.
    std::vector<uint32_t> stack;
    stack.push_back(0);
    while (!stack.empty()) {
        const uint32_t d = stack.back();
        stack.pop_back();
        sortChildren(d);
        const uint32_t first = nodes[d].firstChild;
        const uint32_t n = nodes[d].childCount;
        for (uint32_t i = 0; i < n; ++i) {
            if (nodes[first + i].childCount) stack.push_back(first + i);
        }
    }
}

uint64_t Tree::verify(uint64_t* visited) const {
    uint64_t bad = 0, seen = 0;
    if (!nodes) return 1;
    if (nodes[0].parent != NONE || !nodes[0].isDir()) ++bad;

    std::vector<uint32_t> stack;
    stack.push_back(0);
    while (!stack.empty()) {
        const uint32_t d = stack.back();
        stack.pop_back();
        ++seen;

        const Node& dn = nodes[d];
        const uint32_t first = dn.firstChild;
        const uint32_t n = dn.childCount;

        uint64_t size = 0, alloc = 0, files = 0, dirs = 0;
        for (uint32_t i = 0; i < n; ++i) {
            const Node& c = nodes[first + i];
            if (c.parent != d) ++bad;
            if (c.nameLen == 0) ++bad;
            if (i > 0 && metric(nodes[first + i - 1]) < metric(c)) ++bad;
            size += c.size;
            alloc += c.alloc;
            if (c.isDir()) {
                dirs += 1ull + c.dirs;
                files += c.files;
                stack.push_back(first + i);
            } else {
                ++files;
                ++seen;
                if (c.childCount) ++bad;
            }
        }
        if (size != dn.size || alloc != dn.alloc || files != dn.files || dirs != dn.dirs) ++bad;
    }
    if (visited) *visited = seen;
    return bad;
}
