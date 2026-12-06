#include "mft.h"

#include "util.h"

#include <winioctl.h>

#include <algorithm>
#include <cstring>
#include <vector>

#pragma warning(disable : 4324)  // structure was padded due to alignment specifier

namespace {

// Measured on an NVMe SSD: the volume delivers the MFT no faster with more than a
// handful of concurrent reads, slows down markedly beyond eight, and parsing costs a
// fraction of the reading. Hence few threads and large reads.
constexpr uint32_t kChunkBytes      = 4u << 20;  // MFT bytes read and parsed in one step
constexpr uint32_t kReadSlack       = 1u << 16;  // room for rounding a read up to whole sectors
constexpr uint32_t kNameSlab        = 1u << 18;  // name characters handed to a worker at a time
constexpr uint32_t kFixupStride     = 512;       // block size the update sequence array protects
constexpr uint32_t kFirstUserRecord = 16;        // lower record numbers are NTFS's own files
constexpr uint64_t kRecordMask      = 0x0000FFFFFFFFFFFFull;  // record number in a file reference
constexpr unsigned kMaxThreads      = 32;
constexpr DWORD    kShareAll        = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;

constexpr uint32_t kFileSignature = 0x454C4946;  // "FILE"
constexpr uint16_t kRecordInUse = 0x0001, kRecordIsDirectory = 0x0002;

constexpr uint32_t kAttrStandardInformation = 0x10;
constexpr uint32_t kAttrFileName = 0x30;
constexpr uint32_t kAttrData = 0x80;
constexpr uint32_t kAttrReparsePoint = 0xC0;
constexpr uint32_t kAttrEnd = 0xFFFFFFFF;

constexpr uint16_t kAttrCompressed = 0x0001, kAttrSparse = 0x8000;
constexpr uint8_t  kNamespaceDos = 2;  // the 8.3 alias of a name that is listed separately
constexpr uint32_t kReparseNameSurrogate = 0x20000000;
constexpr uint32_t kHasExtendedAttributes = 0x00040000;

template <class T>
T rd(const uint8_t* p) {
    T v;
    memcpy(&v, p, sizeof(T));
    return v;
}

enum : uint8_t {
    RS_USED    = 0x01,  // an in-use base record
    RS_VISITED = 0x02,  // already placed in the tree as a directory
};

// What the tree needs to know about one MFT record, indexed by record number.
struct Rec {
    uint64_t size;
    uint64_t alloc;
    uint32_t mtime;
    uint16_t seq;
    uint8_t  flags;  // NodeFlags
    uint8_t  state;  // RS_*
};
static_assert(sizeof(Rec) == 24, "Rec is allocated per MFT record");

// One name of a file, that is, one entry in a directory.
struct Link {
    uint32_t rec;
    uint32_t parent;
    uint32_t name;  // offset into Tree::names
    uint16_t nameLen;
    uint16_t parentSeq;
};

// The size of a file whose data attribute did not fit in its base record.
struct Extra {
    uint32_t rec;
    uint64_t size;
    uint64_t alloc;
};

// A contiguous piece of the MFT on the volume, in bytes.
struct Extent {
    uint64_t mftOffset;
    uint64_t volumeOffset;
    uint64_t bytes;
};

struct Tally {
    uint64_t files = 0, dirs = 0, bytes = 0;
};

// One handle serves every reader, so it is opened for overlapped I/O.
HANDLE openVolume(const std::wstring& path) {
    return CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                       OPEN_EXISTING, FILE_FLAG_NO_BUFFERING | FILE_FLAG_OVERLAPPED, nullptr);
}

// Reads from the volume and waits for the result. `event` belongs to the calling thread.
bool readAt(HANDLE volume, HANDLE event, uint64_t offset, void* buf, uint32_t bytes) {
    OVERLAPPED ov{};
    ov.Offset = static_cast<DWORD>(offset);
    ov.OffsetHigh = static_cast<DWORD>(offset >> 32);
    ov.hEvent = event;
    if (!ReadFile(volume, buf, bytes, nullptr, &ov) && GetLastError() != ERROR_IO_PENDING)
        return false;
    DWORD got = 0;
    return GetOverlappedResult(volume, &ov, &got, TRUE) && got == bytes;
}

// Every 512-byte block of a record ends in a check value; the bytes that belong there are
// kept in the record header. Puts them back, or returns false for a torn record.
bool applyFixups(uint8_t* r, uint32_t recordSize) {
    const uint32_t usaOffset = rd<uint16_t>(r + 4);
    const uint32_t usaCount = rd<uint16_t>(r + 6);
    if (usaCount < 2 || usaOffset + usaCount * 2 > recordSize ||
        (usaCount - 1) * kFixupStride > recordSize)
        return false;

    const uint16_t check = rd<uint16_t>(r + usaOffset);
    for (uint32_t k = 1; k < usaCount; ++k) {
        uint8_t* tail = r + k * kFixupStride - 2;
        if (rd<uint16_t>(tail) != check) return false;
        memcpy(tail, r + usaOffset + k * 2, 2);
    }
    return true;
}

// Reads one run of clusters from the mapping pairs of a non-resident attribute. `lcn`
// carries the start of the previous run in and the start of this one out. Returns false
// at the end of the list, for a hole, and for malformed data.
bool nextRun(const uint8_t*& p, const uint8_t* end, uint64_t& clusters, int64_t& lcn) {
    if (p >= end || *p == 0) return false;
    const unsigned lenBytes = *p & 0x0F, lcnBytes = *p >> 4;
    ++p;
    if (lenBytes == 0 || lenBytes > 8 || lcnBytes == 0 || lcnBytes > 8 ||
        lenBytes + lcnBytes > static_cast<size_t>(end - p))
        return false;

    clusters = 0;
    memcpy(&clusters, p, lenBytes);
    p += lenBytes;

    uint64_t raw = 0;
    memcpy(&raw, p, lcnBytes);
    p += lcnBytes;
    const unsigned shift = 64 - lcnBytes * 8;
    lcn += static_cast<int64_t>(raw << shift) >> shift;  // the offset is signed
    return lcn >= 0 && clusters > 0;
}

// Asks the file system where the MFT lies.
bool queryMftExtents(const std::wstring& volumePath, uint32_t bytesPerCluster,
                     std::vector<Extent>& out) {
    HANDLE h = CreateFileW((volumePath + L"\\$MFT").c_str(), FILE_READ_ATTRIBUTES, kShareAll,
                           nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;

    std::vector<uint8_t>      buf(64 * 1024);
    STARTING_VCN_INPUT_BUFFER in{};
    bool                      ok = false;
    for (;;) {
        DWORD      got = 0;
        const BOOL last = DeviceIoControl(h, FSCTL_GET_RETRIEVAL_POINTERS, &in, sizeof(in),
                                          buf.data(), static_cast<DWORD>(buf.size()), &got,
                                          nullptr);
        if (!last && GetLastError() != ERROR_MORE_DATA) break;

        const auto* rp = reinterpret_cast<const RETRIEVAL_POINTERS_BUFFER*>(buf.data());
        if (rp->ExtentCount == 0) break;
        uint64_t vcn = static_cast<uint64_t>(rp->StartingVcn.QuadPart);
        bool     bad = false;
        for (DWORD i = 0; i < rp->ExtentCount; ++i) {
            const uint64_t next = static_cast<uint64_t>(rp->Extents[i].NextVcn.QuadPart);
            const int64_t  lcn = rp->Extents[i].Lcn.QuadPart;
            if (lcn < 0 || next <= vcn) {
                bad = true;
                break;
            }
            out.push_back(Extent{vcn * bytesPerCluster,
                                 static_cast<uint64_t>(lcn) * bytesPerCluster,
                                 (next - vcn) * bytesPerCluster});
            vcn = next;
        }
        if (bad) break;
        if (last) {
            ok = true;
            break;
        }
        in.StartingVcn.QuadPart = static_cast<LONGLONG>(vcn);
    }
    CloseHandle(h);
    return ok;
}

// Finds the MFT from its own first record. Enough unless the MFT is so fragmented that
// the list of its pieces continues in further records.
bool readMftExtents(HANDLE volume, HANDLE event, const NTFS_VOLUME_DATA_BUFFER& v,
                    std::vector<Extent>& out) {
    const uint32_t recordSize = v.BytesPerFileRecordSegment;
    const uint32_t readBytes =
        (recordSize + v.BytesPerSector - 1) / v.BytesPerSector * v.BytesPerSector;
    auto* r = static_cast<uint8_t*>(
        VirtualAlloc(nullptr, readBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!r) return false;

    bool ok = false;
    if (readAt(volume, event, static_cast<uint64_t>(v.MftStartLcn.QuadPart) * v.BytesPerCluster,
               r, readBytes) &&
        rd<uint32_t>(r) == kFileSignature && applyFixups(r, recordSize)) {
        const uint32_t used = std::min(rd<uint32_t>(r + 0x18), recordSize);
        uint32_t       off = rd<uint16_t>(r + 0x14);
        while (off + 16 <= used) {
            const uint8_t* a = r + off;
            const uint32_t type = rd<uint32_t>(a);
            const uint32_t len = rd<uint32_t>(a + 4);
            if (type == kAttrEnd || len < 16 || len > used - off) break;
            if (type == kAttrData && a[8] != 0 && a[9] == 0 && len >= 0x40 &&
                rd<uint64_t>(a + 0x10) == 0) {
                const uint8_t* p = a + std::min<uint32_t>(rd<uint16_t>(a + 0x20), len);
                uint64_t       clusters = 0, offset = 0;
                int64_t        lcn = 0;
                while (nextRun(p, a + len, clusters, lcn)) {
                    const uint64_t bytes = clusters * v.BytesPerCluster;
                    out.push_back(Extent{offset, static_cast<uint64_t>(lcn) * v.BytesPerCluster,
                                         bytes});
                    offset += bytes;
                }
                ok = !out.empty();
                break;
            }
            off += len;
        }
    }
    VirtualFree(r, 0, MEM_RELEASE);
    return ok;
}

template <class T>
void bump(std::atomic<T>& counter, T by) {
    counter.store(counter.load(std::memory_order_relaxed) + by, std::memory_order_relaxed);
}

// Measures the time from construction to each lap() call.
class Stopwatch {
public:
    Stopwatch() {
        QueryPerformanceFrequency(&freq_);
        QueryPerformanceCounter(&last_);
    }
    // Seconds since construction or the previous lap.
    double lap() {
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        const double s = static_cast<double>(now.QuadPart - last_.QuadPart) /
                         static_cast<double>(freq_.QuadPart);
        last_ = now;
        return s;
    }

private:
    LARGE_INTEGER freq_{}, last_{};
};

}  // namespace

struct MftScan::Impl {
    struct alignas(64) Worker {
        Impl*              core = nullptr;
        HANDLE             thread = nullptr;
        HANDLE             event = nullptr;  // signals the end of this worker's read
        uint8_t*           buf = nullptr;    // one chunk of the MFT, then a scratch sector
        std::vector<Link>  links;
        std::vector<Extra> extras;
        uint32_t           nameCur = 0, nameEnd = 0;
        // Written by this worker only; read by the UI for progress.
        std::atomic<uint64_t> files{0};
        std::atomic<uint64_t> dirs{0};
        std::atomic<uint64_t> bytes{0};
    };

    enum class Phase { Parse, Finalize };

    // Opened once and shared by all readers.
    HANDLE              volume = INVALID_HANDLE_VALUE;
    uint32_t            bytesPerSector = 0;
    uint32_t            bytesPerCluster = 0;
    uint32_t            recordSize = 0;
    uint64_t            mftBytes = 0;
    uint32_t            recordCount = 0;
    uint32_t            rootRecord = 0;
    std::vector<Extent> extents;  // sorted by mftOffset, without gaps

    Tree*                    tree = nullptr;
    const std::atomic<bool>* cancel = nullptr;
    Worker                   workers[kMaxThreads];
    unsigned                 count = 0;
    Phase                    phase = Phase::Parse;

    Rec*                  recs = nullptr;
    uint32_t              chunkCount = 0;
    std::atomic<uint32_t> nextChunk{0};
    std::atomic<uint64_t> nameTop{0};
    std::atomic<bool>     failed{false};

    std::vector<uint32_t> seeds;  // directories with nothing left to wait for
    std::atomic<size_t>   nextSeed{0};

    MftTimes  times;
    Stopwatch watch;  // restarted by run(); open() and scan() take their laps

    bool cancelled() const { return cancel->load(std::memory_order_relaxed); }

    static DWORD WINAPI threadProc(void* p) {
        Worker* w = static_cast<Worker*>(p);
        if (w->core->phase == Phase::Parse)
            w->core->parseLoop(*w);
        else
            w->core->finalizeLoop();
        return 0;
    }

    // Runs one phase on every worker and waits for all of them.
    bool runPhase(Phase p) {
        phase = p;
        unsigned started = 0;
        for (unsigned i = 0; i < count; ++i) {
            workers[i].core = this;
            workers[i].thread = CreateThread(nullptr, 0, threadProc, &workers[i], 0, nullptr);
            if (workers[i].thread) ++started;
        }
        for (unsigned i = 0; i < count; ++i) {
            if (!workers[i].thread) continue;
            WaitForSingleObject(workers[i].thread, INFINITE);
            CloseHandle(workers[i].thread);
            workers[i].thread = nullptr;
        }
        return started > 0;
    }

    // ---------------------------------------------------------------------------------
    // Reading

    bool readMft(Worker& w, uint64_t offset, uint32_t bytes, uint8_t* buf) const {
        auto it = std::upper_bound(
            extents.begin(), extents.end(), offset,
            [](uint64_t value, const Extent& e) { return value < e.mftOffset; });
        if (it == extents.begin()) return false;
        --it;
        while (bytes) {
            if (it == extents.end() || offset < it->mftOffset) return false;
            const uint64_t within = offset - it->mftOffset;
            if (within >= it->bytes) return false;
            const uint32_t part =
                static_cast<uint32_t>(std::min<uint64_t>(bytes, it->bytes - within));
            // A volume is read in whole sectors; the buffer has room for the excess.
            const uint32_t whole = (part + bytesPerSector - 1) / bytesPerSector * bytesPerSector;
            if (!readAt(volume, w.event, it->volumeOffset + within, buf, whole)) return false;
            buf += part;
            offset += part;
            bytes -= part;
            ++it;
        }
        return true;
    }

    void parseLoop(Worker& w) {
        w.event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        w.buf = static_cast<uint8_t*>(VirtualAlloc(nullptr, kChunkBytes + kReadSlack,
                                                   MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        if (!w.event || !w.buf) failed.store(true, std::memory_order_relaxed);

        while (!failed.load(std::memory_order_relaxed) && !cancelled()) {
            const uint32_t chunk = nextChunk.fetch_add(1, std::memory_order_relaxed);
            if (chunk >= chunkCount) break;

            const uint64_t offset = static_cast<uint64_t>(chunk) * kChunkBytes;
            const uint32_t bytes =
                static_cast<uint32_t>(std::min<uint64_t>(kChunkBytes, mftBytes - offset));
            if (!readMft(w, offset, bytes, w.buf)) {
                failed.store(true, std::memory_order_relaxed);
                break;
            }

            const uint32_t first = static_cast<uint32_t>(offset / recordSize);
            const uint32_t n = bytes / recordSize;
            Tally          t;
            for (uint32_t i = 0; i < n; ++i) parseRecord(w, w.buf + i * recordSize, first + i, t);
            bump(w.files, t.files);
            bump(w.dirs, t.dirs);
            bump(w.bytes, t.bytes);
        }

        if (w.buf) VirtualFree(w.buf, 0, MEM_RELEASE);
        if (w.event) CloseHandle(w.event);
        w.buf = nullptr;
        w.event = nullptr;
    }

    wchar_t* allocName(Worker& w, uint32_t len, uint32_t& off) {
        if (len > w.nameEnd - w.nameCur) {
            const uint64_t base = nameTop.fetch_add(kNameSlab, std::memory_order_relaxed);
            if (base + kNameSlab > Tree::kMaxNameChars ||
                !VirtualAlloc(tree->names + base,
                              static_cast<size_t>(kNameSlab) * sizeof(wchar_t), MEM_COMMIT,
                              PAGE_READWRITE)) {
                failed.store(true, std::memory_order_relaxed);
                return nullptr;
            }
            w.nameCur = static_cast<uint32_t>(base);
            w.nameEnd = w.nameCur + kNameSlab;
        }
        off = w.nameCur;
        w.nameCur += len;
        return tree->names + off;
    }

    // The reparse tag of a link whose target is too long to be stored in the record: it
    // is the first thing in the cluster the attribute points to. Leaves `tag` alone when
    // it cannot be read.
    void readReparseTag(Worker& w, const uint8_t* attr, uint32_t len, uint32_t& tag) const {
        if (len < 0x40 || bytesPerSector > kReadSlack) return;
        const uint8_t* p = attr + std::min<uint32_t>(rd<uint16_t>(attr + 0x20), len);
        uint64_t       clusters = 0;
        int64_t        lcn = 0;
        if (!nextRun(p, attr + len, clusters, lcn)) return;

        // The scratch sector sits behind the chunk that is being parsed.
        uint8_t* sector = w.buf + kChunkBytes;
        if (readAt(volume, w.event, static_cast<uint64_t>(lcn) * bytesPerCluster, sector,
                   bytesPerSector))
            tag = rd<uint32_t>(sector);
    }

    void parseRecord(Worker& w, uint8_t* r, uint32_t index, Tally& t) {
        if (rd<uint32_t>(r) != kFileSignature) return;
        const uint16_t recordFlags = rd<uint16_t>(r + 0x16);
        if (!(recordFlags & kRecordInUse)) return;
        if (!applyFixups(r, recordSize)) return;

        // A file with many attributes continues in extension records, which name the
        // base record they belong to.
        const uint64_t base = rd<uint64_t>(r + 0x20) & kRecordMask;
        const bool     extension = base != 0;
        if (extension && base >= recordCount) return;
        const uint32_t owner = extension ? static_cast<uint32_t>(base) : index;

        Rec  rec{};
        bool hasData = false;

        const uint32_t used = std::min(rd<uint32_t>(r + 0x18), recordSize);
        uint32_t       off = rd<uint16_t>(r + 0x14);
        while (off + 16 <= used) {
            const uint8_t* a = r + off;
            const uint32_t type = rd<uint32_t>(a);
            if (type == kAttrEnd) break;
            const uint32_t len = rd<uint32_t>(a + 4);
            if (len < 16 || len > used - off) break;
            const bool nonResident = a[8] != 0;

            // Resident attributes carry their value inside the record.
            const uint8_t* value = nullptr;
            uint32_t       valueLen = 0;
            if (!nonResident && len >= 0x18) {
                const uint32_t valueOff = rd<uint16_t>(a + 0x14);
                valueLen = rd<uint32_t>(a + 0x10);
                if (valueOff <= len && valueLen <= len - valueOff) value = a + valueOff;
            }

            switch (type) {
            case kAttrStandardInformation:
                if (value && valueLen >= 0x24 && !extension) {
                    rec.mtime = toUnixSeconds(rd<int64_t>(value + 0x08));
                    // On disk, 0x40000 marks a file that has extended attributes. It is not
                    // the "recall on open" flag that shares its value.
                    rec.flags |= attributeFlags(rd<uint32_t>(value + 0x20) & ~kHasExtendedAttributes);
                }
                break;

            case kAttrFileName:
                if (value && valueLen >= 0x42) {
                    const uint32_t nameLen = value[0x40];
                    const uint64_t parent = rd<uint64_t>(value) & kRecordMask;
                    if (value[0x41] != kNamespaceDos && nameLen > 0 &&
                        0x42 + nameLen * 2 <= valueLen && parent < recordCount) {
                        uint32_t nameOff = 0;
                        wchar_t* dst = allocName(w, nameLen, nameOff);
                        if (!dst) return;
                        memcpy(dst, value + 0x42, nameLen * sizeof(wchar_t));
                        w.links.push_back(Link{owner, static_cast<uint32_t>(parent), nameOff,
                                               static_cast<uint16_t>(nameLen),
                                               static_cast<uint16_t>(rd<uint64_t>(value) >> 48)});
                    }
                }
                break;

            case kAttrData:
                if (a[9] != 0) break;  // a named stream, not the file's contents
                if (value) {
                    rec.size = valueLen;
                    rec.alloc = (static_cast<uint64_t>(valueLen) + 7) & ~7ull;
                    hasData = true;
                } else if (nonResident && len >= 0x40 && rd<uint64_t>(a + 0x10) == 0) {
                    // Only the piece that starts the file states the sizes.
                    rec.size = rd<uint64_t>(a + 0x30);
                    rec.alloc = rd<uint64_t>(a + 0x28);
                    // Compressed and sparse files state separately what they really occupy.
                    if ((rd<uint16_t>(a + 0x0C) & (kAttrCompressed | kAttrSparse)) &&
                        len >= 0x48 && rd<uint16_t>(a + 0x20) >= 0x48)
                        rec.alloc = rd<uint64_t>(a + 0x40);
                    hasData = true;
                }
                break;

            case kAttrReparsePoint:
                if (!extension) {
                    uint32_t tag = 0;
                    if (value && valueLen >= 4)
                        tag = rd<uint32_t>(value);
                    // A long target does not fit in the record. A link is a directory or
                    // an empty file, so nothing else is worth a trip to the disk for its
                    // tag; that spares the many cloud placeholders.
                    else if (nonResident && ((recordFlags & kRecordIsDirectory) || !hasData ||
                                             rec.size == 0))
                        readReparseTag(w, a, len, tag);
                    if (tag & kReparseNameSurrogate) rec.flags |= NF_LINK;
                }
                break;
            }
            off += len;
        }

        if (extension) {
            if (hasData) w.extras.push_back(Extra{owner, rec.size, rec.alloc});
            return;
        }

        rec.seq = rd<uint16_t>(r + 0x10);
        rec.state = RS_USED;
        if (recordFlags & kRecordIsDirectory) {
            rec.flags |= NF_DIR;
            rec.size = rec.alloc = 0;
            ++t.dirs;
        } else {
            ++t.files;
            t.bytes += rec.alloc;
        }
        recs[index] = rec;
    }

    // ---------------------------------------------------------------------------------
    // Building the tree

    // Whether a name is an entry of a directory that is itself in use.
    bool isEntry(const Link& l) const {
        if (l.rec < kFirstUserRecord || l.rec == l.parent) return false;
        const Rec& parent = recs[l.parent];
        return (recs[l.rec].state & RS_USED) && (parent.state & RS_USED) &&
               (parent.flags & NF_DIR) && parent.seq == l.parentSeq;
    }

    bool build() {
        Node* const nodes = tree->nodes;

        for (unsigned i = 0; i < count; ++i) {
            for (const Extra& e : workers[i].extras) {
                Rec& r = recs[e.rec];
                if ((r.state & RS_USED) && !(r.flags & NF_DIR)) {
                    r.size = e.size;
                    r.alloc = e.alloc;
                }
            }
        }

        // Group the names by parent directory with a counting sort: pos[r] first counts
        // the entries of directory r, then becomes where its group starts, and after the
        // names are dealt out, where it ends, which is where the group of r + 1 starts.
        auto* pos = static_cast<uint32_t*>(
            VirtualAlloc(nullptr, static_cast<size_t>(recordCount) * sizeof(uint32_t),
                         MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        if (!pos) return false;

        uint64_t total = 0;
        for (unsigned i = 0; i < count; ++i) {
            for (const Link& l : workers[i].links) {
                if (isEntry(l)) {
                    ++pos[l.parent];
                    ++total;
                }
            }
        }

        Link* group = nullptr;
        bool  ok = total + 1 <= Tree::kMaxNodes;
        if (ok) {
            group = static_cast<Link*>(
                VirtualAlloc(nullptr, static_cast<size_t>(total + 1) * sizeof(Link),
                             MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
            ok = group && VirtualAlloc(nodes, static_cast<size_t>(total + 1) * sizeof(Node),
                                       MEM_COMMIT, PAGE_READWRITE);
        }
        if (ok) {
            uint32_t next = 0;
            for (uint32_t r = 0; r < recordCount; ++r) {
                const uint32_t n = pos[r];
                pos[r] = next;
                next += n;
            }
            for (unsigned i = 0; i < count; ++i) {
                for (const Link& l : workers[i].links) {
                    if (isEntry(l)) group[pos[l.parent]++] = l;
                }
            }
            placeNodes(pos, group);
        }

        if (group) VirtualFree(group, 0, MEM_RELEASE);
        VirtualFree(pos, 0, MEM_RELEASE);
        if (!ok || cancelled()) return false;

        // Sum and sort from the leaves up. A directory is ready once all of its
        // subdirectories are done; until then Node::dirs counts those still pending.
        nextSeed.store(0, std::memory_order_relaxed);
        return runPhase(Phase::Finalize);
    }

    // Lays the nodes out breadth first, which keeps the children of a directory together.
    void placeNodes(const uint32_t* pos, const Link* group) {
        struct Dir {
            uint32_t rec;
            uint32_t node;
        };
        Node* const      nodes = tree->nodes;
        std::vector<Dir> dirs;
        dirs.push_back(Dir{rootRecord, 0});
        recs[rootRecord].state |= RS_VISITED;

        uint32_t next = 1;
        for (size_t at = 0; at < dirs.size(); ++at) {
            const Dir      d = dirs[at];
            const uint32_t begin = d.rec ? pos[d.rec - 1] : 0, end = pos[d.rec];
            Node&          dir = nodes[d.node];
            dir.firstChild = end > begin ? next : 0;
            dir.childCount = end - begin;

            for (uint32_t i = begin; i < end; ++i, ++next) {
                const Link& l = group[i];
                Rec&        r = recs[l.rec];
                Node&       n = nodes[next];
                n = Node{};
                n.name = l.name;
                n.nameLen = l.nameLen;
                n.parent = d.node;
                n.mtime = r.mtime;
                n.flags = r.flags;
                if (!(r.flags & NF_DIR)) {
                    n.size = r.size;
                    n.alloc = r.alloc;
                } else if (pos[l.rec] > pos[l.rec - 1] && !(r.flags & NF_LINK) &&
                           !(r.state & RS_VISITED)) {
                    r.state |= RS_VISITED;
                    ++dir.dirs;
                    dirs.push_back(Dir{l.rec, next});
                }
            }
        }

        seeds.clear();
        for (const Dir& d : dirs) {
            if (nodes[d.node].dirs == 0) seeds.push_back(d.node);
        }
    }

    void finalizeLoop() {
        Node* const nodes = tree->nodes;
        for (;;) {
            const size_t i = nextSeed.fetch_add(1, std::memory_order_relaxed);
            if (i >= seeds.size()) return;
            // Finish this directory and every ancestor it was the last one to hold up.
            for (uint32_t dir = seeds[i];;) {
                tree->finalizeDir(dir);
                const uint32_t parent = nodes[dir].parent;
                if (parent == NONE ||
                    InterlockedDecrement(reinterpret_cast<volatile LONG*>(&nodes[parent].dirs)) != 0)
                    break;
                dir = parent;
            }
        }
    }

    // Finds the volume and its MFT. Fails when the volume is not NTFS or may not be read.
    bool open(const std::wstring& root) {
        // The directory to report on. If `root` is a link, this is where it leads.
        HANDLE dir = CreateFileW(extendedPath(root).c_str(), FILE_READ_ATTRIBUTES, kShareAll,
                                 nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        if (dir == INVALID_HANDLE_VALUE) return false;

        BY_HANDLE_FILE_INFORMATION info{};
        NTFS_VOLUME_DATA_BUFFER    v{};
        DWORD                      got = 0;
        // "\\?\Volume{...}\..." of the volume the directory really is on.
        std::wstring volumePath(32768, L'\0');
        const DWORD  len = GetFinalPathNameByHandleW(
            dir, volumePath.data(), static_cast<DWORD>(volumePath.size()), VOLUME_NAME_GUID);
        bool ok = GetFileInformationByHandle(dir, &info) &&
                  (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
                  DeviceIoControl(dir, FSCTL_GET_NTFS_VOLUME_DATA, nullptr, 0, &v, sizeof(v), &got,
                                  nullptr);
        CloseHandle(dir);

        volumePath.resize(len < volumePath.size() ? len : 0);
        const size_t brace = volumePath.find(L'}');
        if (!ok || brace == std::wstring::npos) return false;
        volumePath.resize(brace + 1);

        bytesPerSector = v.BytesPerSector;
        bytesPerCluster = v.BytesPerCluster;
        recordSize = v.BytesPerFileRecordSegment;
        const uint64_t records =
            recordSize ? static_cast<uint64_t>(v.MftValidDataLength.QuadPart) / recordSize : 0;
        const uint64_t record =
            ((static_cast<uint64_t>(info.nFileIndexHigh) << 32) | info.nFileIndexLow) & kRecordMask;
        if (bytesPerSector == 0 || bytesPerCluster == 0 || recordSize < kFixupStride ||
            kChunkBytes % recordSize != 0 || kChunkBytes % bytesPerSector != 0 ||
            records <= kFirstUserRecord || records > 0xFFFFFFFFull || record >= records)
            return false;
        recordCount = static_cast<uint32_t>(records);
        mftBytes = records * recordSize;
        rootRecord = static_cast<uint32_t>(record);
        times.inspect = watch.lap();

        // Fails without administrator rights.
        volume = openVolume(volumePath);
        times.open = watch.lap();
        if (volume == INVALID_HANDLE_VALUE) return false;

        if (!queryMftExtents(volumePath, bytesPerCluster, extents)) {
            extents.clear();
            HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            ok = event && readMftExtents(volume, event, v, extents);
            if (event) CloseHandle(event);
            if (!ok) return false;
        }
        times.locate = watch.lap();

        // The pieces must cover the MFT from its start without a gap.
        uint64_t covered = 0;
        for (const Extent& e : extents) {
            if (e.mftOffset != covered) break;
            covered += e.bytes;
        }
        return covered >= mftBytes;
    }

    bool scan(unsigned threads) {
        count = std::clamp(threads, 1u, kMaxThreads);
        recs = static_cast<Rec*>(VirtualAlloc(nullptr, static_cast<size_t>(recordCount) * sizeof(Rec),
                                              MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        if (!recs) return false;

        chunkCount = static_cast<uint32_t>((mftBytes + kChunkBytes - 1) / kChunkBytes);
        const bool parsed =
            runPhase(Phase::Parse) && !failed.load(std::memory_order_relaxed) && !cancelled();
        times.read = watch.lap();
        if (!parsed) return false;
        const bool built = build();
        times.build = watch.lap();
        return built;
    }

    void release() {
        if (volume != INVALID_HANDLE_VALUE) CloseHandle(volume);
        volume = INVALID_HANDLE_VALUE;
        if (recs) VirtualFree(recs, 0, MEM_RELEASE);
        recs = nullptr;
        for (Worker& w : workers) {
            std::vector<Link>().swap(w.links);
            std::vector<Extra>().swap(w.extras);
        }
        std::vector<uint32_t>().swap(seeds);
    }
};

MftScan::MftScan() : impl_(std::make_unique<Impl>()) {}
MftScan::~MftScan() = default;

MftResult MftScan::run(const std::wstring& root, Tree& tree, unsigned threads,
                       const std::atomic<bool>& cancel) {
    Impl& s = *impl_;
    s.tree = &tree;
    s.cancel = &cancel;
    s.times = MftTimes{};
    s.watch = Stopwatch{};

    MftResult result = MftResult::Unavailable;
    if (s.open(root)) result = s.scan(threads) ? MftResult::Done : MftResult::Failed;
    s.release();
    s.times.close = s.watch.lap();
    if (result != MftResult::Done) {
        for (Impl::Worker& w : s.workers) {
            w.files.store(0, std::memory_order_relaxed);
            w.dirs.store(0, std::memory_order_relaxed);
            w.bytes.store(0, std::memory_order_relaxed);
        }
    }
    return result;
}

void MftScan::addProgress(ScanProgress& p) const {
    for (const Impl::Worker& w : impl_->workers) {
        p.files += w.files.load(std::memory_order_relaxed);
        p.dirs += w.dirs.load(std::memory_order_relaxed);
        p.bytes += w.bytes.load(std::memory_order_relaxed);
    }
}

const MftTimes& MftScan::times() const { return impl_->times; }
