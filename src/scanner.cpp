#include "scanner.h"

#include "mft.h"
#include "nt.h"
#include "util.h"

#include <winioctl.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <new>
#include <vector>

#pragma warning(disable : 4324)  // structure was padded due to alignment specifier

namespace {

constexpr uint32_t kNodeSlab   = 16384;      // nodes handed to a worker at a time
constexpr uint32_t kNameSlab   = 1u << 18;   // name characters handed to a worker at a time
constexpr ULONG    kDirBufSize = 64 * 1024;  // one NtQueryDirectoryFile batch
constexpr unsigned kMftThreads = 6;          // more readers do not get the MFT off a volume faster
constexpr DWORD    kShareAll   = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;

// A directory handle kept open until every child directory has been opened relative
// to it.
struct DirRef {
    HANDLE        h;
    volatile LONG refs;
};

struct Task {
    DirRef*  parent;  // null for the root
    uint32_t node;
};

// Handles are closed right here, on the worker. Handing them to a separate thread
// brings the result sooner only by postponing the work, and every directory left open
// meanwhile costs several KB of kernel memory.
void releaseDir(DirRef* r) {
    if (InterlockedDecrement(&r->refs) == 0) {
        NtClose(r->h);
        delete r;
    }
}

bool incursSeekPenalty(const std::wstring& root) {
    wchar_t mount[MAX_PATH];
    if (!GetVolumePathNameW(root.c_str(), mount, MAX_PATH)) return false;
    wchar_t volume[64];
    if (!GetVolumeNameForVolumeMountPointW(mount, volume, 64)) return false;
    size_t len = wcslen(volume);
    if (len && volume[len - 1] == L'\\') volume[len - 1] = 0;

    HANDLE h = CreateFileW(volume, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;

    STORAGE_PROPERTY_QUERY query{};
    query.PropertyId = StorageDeviceSeekPenaltyProperty;
    query.QueryType = PropertyStandardQuery;
    DEVICE_SEEK_PENALTY_DESCRIPTOR desc{};
    DWORD got = 0;
    const BOOL ok = DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof(query),
                                    &desc, sizeof(desc), &got, nullptr);
    CloseHandle(h);
    return ok && got >= sizeof(desc) && desc.IncursSeekPenalty;
}

// Whether `root` is the root directory of a volume. `mount` receives its mount point,
// with a trailing backslash.
bool isVolumeRoot(const std::wstring& root, std::wstring& mount) {
    wchar_t buf[MAX_PATH];
    if (!GetVolumePathNameW(root.c_str(), buf, MAX_PATH)) return false;

    std::wstring a = root;
    mount = buf;
    if (a.empty() || a.back() != L'\\') a.push_back(L'\\');
    if (mount.empty() || mount.back() != L'\\') mount.push_back(L'\\');
    return CompareStringOrdinal(a.c_str(), -1, mount.c_str(), -1, TRUE) == CSTR_EQUAL;
}

uint64_t usedBytes(const std::wstring& mount) {
    ULARGE_INTEGER total{}, free{};
    if (!GetDiskFreeSpaceExW(mount.c_str(), nullptr, &total, &free)) return 0;
    return total.QuadPart > free.QuadPart ? total.QuadPart - free.QuadPart : 0;
}

unsigned defaultThreads(const std::wstring& root) {
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    unsigned n = si.dwNumberOfProcessors ? si.dwNumberOfProcessors : 1;
    // Many threads only make a spinning disk seek more.
    if (incursSeekPenalty(root)) n = std::min(n, 4u);
    return n;
}

template <class T>
void bump(std::atomic<T>& counter, T by) {
    counter.store(counter.load(std::memory_order_relaxed) + by, std::memory_order_relaxed);
}

}  // namespace

struct Scanner::Impl {
    struct alignas(64) Worker {
        Impl*             core   = nullptr;
        HANDLE            thread = nullptr;
        uint8_t*          buf    = nullptr;
        std::vector<Task> local;    // private LIFO stack
        std::vector<Node> scratch;  // children of the directory being listed
        uint32_t          nodeCur = 0, nodeEnd = 0;
        uint32_t          nameCur = 0, nameEnd = 0;
        // Written by this worker only; read by the UI for progress.
        std::atomic<uint64_t> files{0};
        std::atomic<uint64_t> dirs{0};
        std::atomic<uint64_t> bytes{0};
        std::atomic<uint32_t> errors{0};
    };

    Tree*        tree = nullptr;
    std::wstring root;
    std::wstring rootOpenPath;
    HWND         notify = nullptr;
    UINT         msg    = 0;

    std::unique_ptr<Worker[]> workers;
    unsigned                  count = 0;

    SRWLOCK            lock = SRWLOCK_INIT;
    CONDITION_VARIABLE cv   = CONDITION_VARIABLE_INIT;
    std::vector<Task>  shared;        // guarded by lock
    bool               done = false;  // guarded by lock

    std::atomic<int>      idle{0};
    std::atomic<bool>     cancel{false};
    std::atomic<uint64_t> nodeTop{1};  // node 0 is the root
    std::atomic<uint64_t> nameTop{0};

    LARGE_INTEGER t0{}, freq{};
    double        elapsedFinal = 0;

    // Set when the scan should read the MFT; `driver` then tries that and, if the volume
    // cannot be read that way, starts the directory walk in its place.
    std::unique_ptr<MftScan> mft;
    HANDLE                   driver = nullptr;
    unsigned                 mftThreads = 1;
    bool                     mftOnly = false;  // no falling back to the walk
    bool                     usedMft = false;
    bool                     failed = false;

    ~Impl() {
        if (driver) CloseHandle(driver);
        for (unsigned i = 0; i < count; ++i) {
            if (workers[i].thread) CloseHandle(workers[i].thread);
            if (workers[i].buf) VirtualFree(workers[i].buf, 0, MEM_RELEASE);
        }
    }

    static DWORD WINAPI threadProc(void* p) {
        Worker* w = static_cast<Worker*>(p);
        w->core->run(*w);
        return 0;
    }

    static DWORD WINAPI driverProc(void* p) {
        static_cast<Impl*>(p)->drive();
        return 0;
    }

    void drive() {
        const MftResult result = mft->run(root, *tree, mftThreads, cancel);
        const bool      cancelled = cancel.load(std::memory_order_relaxed);
        if (result == MftResult::Done) {
            usedMft = true;
            finish();
            return;
        }

        // Start over from an empty root.
        Node& top = tree->nodes[0];
        top = Node{};
        top.flags = NF_DIR;
        top.parent = NONE;
        if (cancelled) {
            // It was the MFT scan that got stopped, unless it never came to one.
            usedMft = result == MftResult::Failed;
            finish();
        } else if (mftOnly || !startWorkers()) {
            failed = true;
            finish();
        }
    }

    // Starts the directory walk. The worker that completes the root calls finish().
    bool startWorkers() {
        for (unsigned i = 0; i < count; ++i) {
            Worker& w = workers[i];
            w.core = this;
            w.buf = static_cast<uint8_t*>(
                VirtualAlloc(nullptr, kDirBufSize, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
            if (!w.buf) return false;
            w.local.reserve(256);
            w.scratch.reserve(1024);
        }

        shared.push_back(Task{nullptr, 0});
        unsigned started = 0;
        for (unsigned i = 0; i < count; ++i) {
            workers[i].thread = CreateThread(nullptr, 0, threadProc, &workers[i], 0, nullptr);
            if (workers[i].thread) ++started;
        }
        return started > 0;
    }

    void fail() { cancel.store(true, std::memory_order_relaxed); }

    uint32_t allocNodes(Worker& w, uint32_t n) {
        if (n <= w.nodeEnd - w.nodeCur) {
            const uint32_t id = w.nodeCur;
            w.nodeCur += n;
            return id;
        }
        // Large directories get an exact block so the current slab is not thrown away.
        const bool     dedicated = n >= kNodeSlab / 2;
        const uint32_t take = dedicated ? n : kNodeSlab;
        const uint64_t base = nodeTop.fetch_add(take, std::memory_order_relaxed);
        if (base + take > Tree::kMaxNodes ||
            !VirtualAlloc(tree->nodes + base, static_cast<size_t>(take) * sizeof(Node),
                          MEM_COMMIT, PAGE_READWRITE)) {
            fail();
            return NONE;
        }
        if (!dedicated) {
            w.nodeCur = static_cast<uint32_t>(base) + n;
            w.nodeEnd = static_cast<uint32_t>(base) + take;
        }
        return static_cast<uint32_t>(base);
    }

    wchar_t* allocName(Worker& w, uint32_t len, uint32_t& off) {
        if (len > w.nameEnd - w.nameCur) {
            const uint64_t base = nameTop.fetch_add(kNameSlab, std::memory_order_relaxed);
            if (base + kNameSlab > Tree::kMaxNameChars ||
                !VirtualAlloc(tree->names + base,
                              static_cast<size_t>(kNameSlab) * sizeof(wchar_t), MEM_COMMIT,
                              PAGE_READWRITE)) {
                fail();
                return nullptr;
            }
            w.nameCur = static_cast<uint32_t>(base);
            w.nameEnd = w.nameCur + kNameSlab;
        }
        off = w.nameCur;
        w.nameCur += len;
        return tree->names + off;
    }

    void run(Worker& w) {
        for (;;) {
            Task t;
            if (!w.local.empty()) {
                t = w.local.back();
                w.local.pop_back();
            } else if (!takeShared(t)) {
                break;
            }
            process(w, t);
            if (w.local.size() > 1 && idle.load(std::memory_order_relaxed) > 0) share(w);
        }
    }

    bool takeShared(Task& t) {
        AcquireSRWLockExclusive(&lock);
        for (;;) {
            if (!shared.empty()) {
                t = shared.back();
                shared.pop_back();
                break;
            }
            if (done) {
                ReleaseSRWLockExclusive(&lock);
                return false;
            }
            idle.fetch_add(1, std::memory_order_relaxed);
            SleepConditionVariableSRW(&cv, &lock, INFINITE, 0);
            idle.fetch_sub(1, std::memory_order_relaxed);
        }
        ReleaseSRWLockExclusive(&lock);
        return true;
    }

    // Hands the oldest half of the private stack (the shallowest directories, usually
    // the largest subtrees) to idle workers.
    void share(Worker& w) {
        const size_t n = w.local.size() / 2;
        AcquireSRWLockExclusive(&lock);
        shared.insert(shared.end(), w.local.begin(), w.local.begin() + n);
        ReleaseSRWLockExclusive(&lock);
        w.local.erase(w.local.begin(), w.local.begin() + n);
        if (n == 1)
            WakeConditionVariable(&cv);
        else
            WakeAllConditionVariable(&cv);
    }

    void process(Worker& w, Task t) {
        Node* const nodes = tree->nodes;
        const bool  stop = cancel.load(std::memory_order_relaxed);

        HANDLE h = nullptr;
        bool   opened = false;
        if (!stop) {
            if (t.parent) {
                const Node&     n = nodes[t.node];
                NtUnicodeString us;
                us.Length = us.MaximumLength = static_cast<USHORT>(n.nameLen * sizeof(wchar_t));
                us.Buffer = tree->names + n.name;
                NtObjectAttributes oa{};
                oa.Length = static_cast<ULONG>(sizeof(oa));
                oa.RootDirectory = t.parent->h;
                oa.ObjectName = &us;
                oa.Attributes = NT_OBJ_CASE_INSENSITIVE;
                NtIoStatusBlock iosb{};
                // FILE_OPEN_REPARSE_POINT: never follow a link, even if the directory
                // was swapped for one after it was listed.
                const LONG st = NtOpenFile(
                    &h, FILE_LIST_DIRECTORY | SYNCHRONIZE, &oa, &iosb, kShareAll,
                    NT_FILE_DIRECTORY_FILE | NT_FILE_SYNCHRONOUS_IO_NONALERT |
                        NT_FILE_OPEN_FOR_BACKUP_INTENT | NT_FILE_OPEN_REPARSE_POINT);
                opened = st >= 0;
            } else {
                h = CreateFileW(rootOpenPath.c_str(), FILE_LIST_DIRECTORY, kShareAll, nullptr,
                                OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
                opened = h != INVALID_HANDLE_VALUE;
            }
        }
        if (t.parent) releaseDir(t.parent);

        uint32_t pending = 0;
        if (opened) {
            pending = enumerate(w, h, t.node);
        } else if (!stop) {
            nodes[t.node].flags |= NF_DENIED;
            bump(w.errors, 1u);
        }
        if (pending == 0) complete(t.node);
    }

    // Lists one directory, stores its children and queues its subdirectories. Returns
    // the number of subdirectories queued; takes ownership of `h`.
    uint32_t enumerate(Worker& w, HANDLE h, uint32_t dirId) {
        Node* const        nodes = tree->nodes;
        std::vector<Node>& sc = w.scratch;
        sc.clear();

        uint64_t nFiles = 0, nBytes = 0, nDirs = 0;
        uint32_t nSub = 0;
        bool     bad = false;

        for (bool more = true; more;) {
            NtIoStatusBlock iosb{};
            const LONG      st = NtQueryDirectoryFile(
                h, nullptr, nullptr, nullptr, &iosb, w.buf, kDirBufSize,
                NT_FILE_FULL_DIRECTORY_INFORMATION, FALSE, nullptr, FALSE);
            // An empty root directory reports NO_SUCH_FILE on the first call.
            if (st == NT_STATUS_NO_MORE_FILES || st == NT_STATUS_NO_SUCH_FILE) break;
            if (st < 0 || iosb.Information < offsetof(NtFileFullDirInformation, FileName)) {
                bad = true;
                break;
            }

            const uint8_t* p = w.buf;
            for (;;) {
                const auto*    e = reinterpret_cast<const NtFileFullDirInformation*>(p);
                const uint32_t len = e->FileNameLength / sizeof(wchar_t);
                const wchar_t* nm = e->FileName;
                const ULONG    attr = e->FileAttributes;
                const bool     isDir = (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
                const bool     dots =
                    isDir && nm[0] == L'.' && (len == 1 || (len == 2 && nm[1] == L'.'));

                if (!dots && len > 0 && len <= 0x7FFF) {
                    uint32_t off = 0;
                    wchar_t* dst = allocName(w, len, off);
                    if (!dst) {
                        bad = true;
                        more = false;
                        break;
                    }
                    memcpy(dst, nm, len * sizeof(wchar_t));

                    const bool link = (attr & FILE_ATTRIBUTE_REPARSE_POINT) &&
                                      (e->EaSize & NT_REPARSE_NAME_SURROGATE);
                    Node& n = sc.emplace_back();
                    n.name = off;
                    n.nameLen = static_cast<uint16_t>(len);
                    n.parent = dirId;
                    n.mtime = toUnixSeconds(e->LastWriteTime.QuadPart);
                    n.flags = attributeFlags(attr);
                    if (link) n.flags |= NF_LINK;
                    if (isDir) {
                        n.flags |= NF_DIR;
                        ++nDirs;
                        if (!link) ++nSub;
                    } else {
                        n.size = static_cast<uint64_t>(e->EndOfFile.QuadPart);
                        n.alloc = static_cast<uint64_t>(e->AllocationSize.QuadPart);
                        ++nFiles;
                        nBytes += n.alloc;
                    }
                }

                if (!e->NextEntryOffset) break;
                p += e->NextEntryOffset;
            }
            if (cancel.load(std::memory_order_relaxed)) break;
        }

        uint32_t kids = static_cast<uint32_t>(sc.size());
        uint32_t first = 0;
        if (kids) {
            first = allocNodes(w, kids);
            if (first == NONE) {
                first = 0;
                kids = 0;
                nSub = 0;
                bad = true;
            } else {
                memcpy(nodes + first, sc.data(), static_cast<size_t>(kids) * sizeof(Node));
            }
        }

        DirRef* ref = nullptr;
        if (nSub) {
            ref = new (std::nothrow) DirRef{h, static_cast<LONG>(nSub)};
            if (!ref) {
                nSub = 0;
                bad = true;
            }
        }
        if (!ref) NtClose(h);

        Node& d = nodes[dirId];
        d.firstChild = first;
        d.childCount = kids;
        // Until this directory is finalized, `dirs` counts the subdirectories that are
        // still being scanned.
        d.dirs = nSub;
        if (bad) {
            d.flags |= NF_DENIED;
            bump(w.errors, 1u);
        }
        bump(w.files, nFiles);
        bump(w.dirs, nDirs);
        bump(w.bytes, nBytes);

        if (ref) {
            const Node* c = nodes + first;
            for (uint32_t i = 0; i < kids; ++i) {
                if ((c[i].flags & (NF_DIR | NF_LINK)) == NF_DIR)
                    w.local.push_back(Task{ref, first + i});
            }
        }
        return nSub;
    }

    // Finalizes `dir` and every ancestor whose last pending subdirectory this was.
    void complete(uint32_t dir) {
        Node* const nodes = tree->nodes;
        for (;;) {
            tree->finalizeDir(dir);
            const uint32_t parent = nodes[dir].parent;
            if (parent == NONE) {
                finish();
                return;
            }
            if (InterlockedDecrement(reinterpret_cast<volatile LONG*>(&nodes[parent].dirs)) != 0)
                return;
            dir = parent;
        }
    }

    void finish() {
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        elapsedFinal = static_cast<double>(now.QuadPart - t0.QuadPart) /
                       static_cast<double>(freq.QuadPart);
        tree->incomplete = failed || cancel.load(std::memory_order_relaxed);

        AcquireSRWLockExclusive(&lock);
        done = true;
        ReleaseSRWLockExclusive(&lock);
        WakeAllConditionVariable(&cv);

        if (notify) PostMessageW(notify, msg, 0, 0);
    }
};

Scanner::Scanner() = default;

Scanner::~Scanner() {
    cancel();
    join();
}

bool Scanner::start(const std::wstring& root, bool byLogical, HWND notify, UINT msg,
                    unsigned threads, ScanMode mode) {
    if (running_) return false;
    impl_.reset();

    if (!tree_.reserve()) return false;
    if (!VirtualAlloc(tree_.nodes, sizeof(Node), MEM_COMMIT, PAGE_READWRITE)) {
        tree_.release();
        return false;
    }
    tree_.rootPath = root;
    tree_.byLogical = byLogical;
    tree_.incomplete = false;
    tree_.nodes[0].flags = NF_DIR;
    tree_.nodes[0].parent = NONE;

    std::wstring mount;
    const bool   wholeVolume = isVolumeRoot(root, mount);
    final_ = ScanProgress();
    mftTimes_ = MftTimes{};
    elapsed_ = 0;
    usedMft_ = false;
    volumeUsed_ = wholeVolume ? usedBytes(mount) : 0;

    const unsigned n = std::clamp(threads ? threads : defaultThreads(root), 1u, 64u);

    impl_ = std::make_unique<Impl>();
    Impl& s = *impl_;
    s.tree = &tree_;
    s.root = root;
    s.rootOpenPath = extendedPath(root);
    s.notify = notify;
    s.msg = msg;
    s.workers.reset(new Impl::Worker[n]);
    s.count = n;
    s.mftThreads = threads ? n : std::min(n, kMftThreads);
    s.mftOnly = mode == ScanMode::Mft;

    // Reading the whole MFT only pays off when most of the volume is wanted. Whether the
    // volume can be read that way is found out on the driver thread, which keeps the
    // caller (the UI) free of any disk access.
    if (mode == ScanMode::Mft || (mode == ScanMode::Auto && wholeVolume))
        s.mft = std::make_unique<MftScan>();

    QueryPerformanceFrequency(&s.freq);
    QueryPerformanceCounter(&s.t0);

    bool started = false;
    if (s.mft) {
        s.driver = CreateThread(nullptr, 0, Impl::driverProc, &s, 0, nullptr);
        started = s.driver != nullptr;
        if (!started) s.mft.reset();
    }
    if (!started && !s.mftOnly) started = s.startWorkers();
    if (!started) {
        impl_.reset();
        tree_.release();
        return false;
    }

    threads_ = n;
    running_ = true;
    return true;
}

void Scanner::cancel() {
    if (impl_) impl_->cancel.store(true, std::memory_order_relaxed);
}

void Scanner::join() {
    if (!impl_) return;
    Impl& s = *impl_;
    // The driver may still be starting the workers, so it goes first.
    if (s.driver) WaitForSingleObject(s.driver, INFINITE);
    for (unsigned i = 0; i < s.count; ++i) {
        if (s.workers[i].thread) WaitForSingleObject(s.workers[i].thread, INFINITE);
    }
    final_ = progress();
    elapsed_ = s.elapsedFinal;
    mftTimes_ = s.mft ? s.mft->times() : MftTimes{};
    usedMft_ = s.usedMft;
    if (usedMft_) threads_ = s.mftThreads;
    impl_.reset();
    running_ = false;
}

ScanProgress Scanner::progress() const {
    if (!impl_) return final_;
    ScanProgress p;
    for (unsigned i = 0; i < impl_->count; ++i) {
        const Impl::Worker& w = impl_->workers[i];
        p.files += w.files.load(std::memory_order_relaxed);
        p.dirs += w.dirs.load(std::memory_order_relaxed);
        p.bytes += w.bytes.load(std::memory_order_relaxed);
        p.errors += w.errors.load(std::memory_order_relaxed);
    }
    if (impl_->mft) impl_->mft->addProgress(p);
    return p;
}

double Scanner::elapsed() const {
    if (!impl_) return elapsed_;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return static_cast<double>(now.QuadPart - impl_->t0.QuadPart) /
           static_cast<double>(impl_->freq.QuadPart);
}
