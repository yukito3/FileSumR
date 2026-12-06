#pragma once

#include "model.h"

#include <atomic>
#include <memory>

enum class MftResult {
    Done,         // the tree is complete
    Unavailable,  // not NTFS, or no right to read the volume; the tree was not touched
    Failed,       // cancelled, or the MFT could not be read; the tree is unusable
};

// Where the time of one MftScan::run() went, in seconds. Steps that did not run stay 0.
struct MftTimes {
    double inspect = 0;  // finding the volume of the root directory and its NTFS layout
    double open    = 0;  // opening the volume
    double locate  = 0;  // finding where the MFT lies on the volume
    double read    = 0;  // reading and parsing the MFT
    double build   = 0;  // building the tree, then summing and sorting it
    double close   = 0;  // closing the volume and freeing the working memory
};

// Scans an NTFS volume by reading its master file table (MFT) straight from the disk
// instead of opening every directory. A few gigabytes of sequential reads replace
// hundreds of thousands of directory opens, but reading a volume takes administrator
// rights.
//
// The result is the tree a directory walk would produce: every name of a file is an entry
// of its own (hard links count once per name), links are listed but not followed, and
// NTFS's own metadata files are left out.
class MftScan {
public:
    MftScan();
    ~MftScan();
    MftScan(const MftScan&) = delete;
    MftScan& operator=(const MftScan&) = delete;

    // Fills `tree`, whose root node must already exist, with the directory `root`, which
    // need not be the root of its volume. Blocks until done.
    MftResult run(const std::wstring& root, Tree& tree, unsigned threads,
                  const std::atomic<bool>& cancel);

    // Adds what has been read so far. Safe to call at any time, also while run() is in
    // progress on another thread.
    void addProgress(ScanProgress& p) const;

    // How long the steps of the last run() took. Valid once run() has returned.
    const MftTimes& times() const;

private:
    struct Impl;

    std::unique_ptr<Impl> impl_;
};
