#pragma once

#include "mft.h"
#include "model.h"

#include <memory>

enum class ScanMode {
    Auto,  // read the MFT when the root is a whole volume and that is possible, else walk
    Walk,  // always walk the directories
    Mft,   // read the MFT, or fail
};

// Multithreaded directory scanner built on the NT native API.
//
// Each directory is opened relative to its parent's handle and listed with
// NtQueryDirectoryFile, which returns size, allocated size, attributes and timestamps
// for a whole batch of entries per system call. Workers keep a private LIFO stack and
// hand off half of it whenever another worker is idle. Totals are rolled up and children
// sorted as each directory completes, so the tree is ready the moment the scan ends.
//
// A whole NTFS volume is scanned through its master file table instead (see MftScan)
// when the process is allowed to read the volume.
class Scanner {
public:
    Scanner();
    ~Scanner();
    Scanner(const Scanner&) = delete;
    Scanner& operator=(const Scanner&) = delete;

    // `root` must be an absolute directory path. When the scan ends, `msg` is posted to
    // `notify` (if not null); call join() before touching tree(). `threads` = 0 picks a
    // default for the volume.
    bool start(const std::wstring& root, bool byLogical, HWND notify, UINT msg,
               unsigned threads = 0, ScanMode mode = ScanMode::Auto);
    void cancel();
    void join();
    bool running() const { return running_; }

    ScanProgress progress() const;
    double       elapsed() const;  // seconds
    unsigned     threads() const { return threads_; }
    // Whether the last finished scan read the MFT instead of walking the directories.
    bool usedMft() const { return usedMft_; }
    // How long the steps of reading the MFT took in the last finished scan.
    const MftTimes& mftTimes() const { return mftTimes_; }
    // Used bytes of the volume when the root is a volume root, otherwise 0.
    uint64_t volumeUsed() const { return volumeUsed_; }

    Tree& tree() { return tree_; }

private:
    struct Impl;

    Tree                  tree_;
    std::unique_ptr<Impl> impl_;
    ScanProgress          final_;
    MftTimes              mftTimes_;
    double                elapsed_    = 0;
    uint64_t              volumeUsed_ = 0;
    unsigned              threads_    = 0;
    bool                  usedMft_    = false;
    bool                  running_    = false;
};
