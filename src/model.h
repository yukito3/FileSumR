#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdint>
#include <string>
#include <string_view>

constexpr uint32_t NONE = 0xFFFFFFFFu;

enum NodeFlags : uint8_t {
    NF_DIR        = 0x01,
    NF_LINK       = 0x02,  // junction / symbolic link: listed but never followed
    NF_DENIED     = 0x04,  // directory could not be opened or fully enumerated
    NF_HIDDEN     = 0x08,
    NF_SYSTEM     = 0x10,
    NF_COMPRESSED = 0x20,
    NF_OFFLINE    = 0x40,  // cloud placeholder (data not stored locally)
};

// One file or directory. Kept at 48 bytes so a million entries cost 48 MB.
struct Node {
    uint64_t size;        // logical bytes (directories: subtree total)
    uint64_t alloc;       // allocated bytes (directories: subtree total)
    uint32_t name;        // offset into Tree::names, in wchar_t units
    uint32_t parent;      // NONE for the root
    uint32_t firstChild;  // children occupy [firstChild, firstChild + childCount)
    uint32_t childCount;
    uint32_t files;       // directories: files in subtree
    uint32_t dirs;        // directories: directories in subtree
    uint32_t mtime;       // last write time, unix seconds
    uint16_t nameLen;
    uint8_t  flags;
    uint8_t  reserved;

    bool isDir() const { return (flags & NF_DIR) != 0; }
};
static_assert(sizeof(Node) == 48, "Node must stay 48 bytes");

// Running totals of a scan.
struct ScanProgress {
    uint64_t files  = 0;
    uint64_t dirs   = 0;
    uint64_t bytes  = 0;  // allocated bytes
    uint32_t errors = 0;  // directories that could not be read
};

// FILETIME (100 ns units since 1601) to unix seconds, as stored in Node::mtime.
inline uint32_t toUnixSeconds(int64_t fileTime) {
    constexpr int64_t kEpoch = 116444736000000000LL;
    if (fileTime <= kEpoch) return 0;
    const uint64_t s = static_cast<uint64_t>(fileTime - kEpoch) / 10000000ull;
    return s > 0xFFFFFFFFull ? 0xFFFFFFFFu : static_cast<uint32_t>(s);
}

// FILE_ATTRIBUTE_* bits to the NodeFlags that mirror them.
inline uint8_t attributeFlags(uint32_t attrs) {
    constexpr uint32_t kRecallOnOpen = 0x00040000, kRecallOnDataAccess = 0x00400000;
    uint8_t f = 0;
    if (attrs & FILE_ATTRIBUTE_HIDDEN) f |= NF_HIDDEN;
    if (attrs & FILE_ATTRIBUTE_SYSTEM) f |= NF_SYSTEM;
    if (attrs & FILE_ATTRIBUTE_COMPRESSED) f |= NF_COMPRESSED;
    if (attrs & (FILE_ATTRIBUTE_OFFLINE | kRecallOnOpen | kRecallOnDataAccess)) f |= NF_OFFLINE;
    return f;
}

// The scanned tree. Nodes and names live in two large reserved address ranges that are
// committed on demand, so ids stay valid while the scan grows them and the whole tree is
// released with two VirtualFree calls.
//
// Children of a directory are contiguous and physically sorted by the active metric
// (descending), so the default view and the treemap never need to sort.
struct Tree {
    static constexpr uint64_t kMaxNodes     = 1ull << 29;
    static constexpr uint64_t kMaxNameChars = 0xFFFF0000ull;

    Node*        nodes = nullptr;
    wchar_t*     names = nullptr;
    std::wstring rootPath;
    bool         byLogical  = false;  // metric: logical size instead of allocated size
    bool         incomplete = false;  // scan was cancelled or ran out of memory

    Tree() = default;
    ~Tree() { release(); }
    Tree(const Tree&) = delete;
    Tree& operator=(const Tree&) = delete;

    bool reserve();
    void release();
    bool valid() const { return nodes != nullptr; }

    uint64_t metric(const Node& n) const { return byLogical ? n.size : n.alloc; }

    std::wstring_view name(uint32_t id) const {
        if (id == 0) return rootPath;
        const Node& n = nodes[id];
        return std::wstring_view(names + n.name, n.nameLen);
    }
    std::wstring path(uint32_t id) const;

    // Sums the children of `dir` into it, then sorts them.
    void finalizeDir(uint32_t dir);
    // Sorts the children of `dir` by the active metric and repairs the parent links of
    // the grandchildren, whose parents just moved.
    void sortChildren(uint32_t dir);
    // Re-sorts the whole tree for a different metric. Invalidates all node ids.
    void resort(bool logical);
    // Checks structural invariants; returns the number of violations found.
    uint64_t verify(uint64_t* visited) const;
};
