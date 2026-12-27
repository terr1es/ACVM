//===--- VM.cpp - Memory, scheduling and the interpreter loop ----------===//
#include "acvm/VM/VM.h"

#include "acvm/IR/Disassembler.h"
#include "acvm/Sema/Builtin.h"
#include "VMInternal.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
// POSIX. macOS needs these as much as Linux does: `dlopen` and friends are
// declared in <dlfcn.h> and `readlink` in <unistd.h> on both. The Apple branch
// used to include only <mach-o/dyld.h>, which happens to work when the SDK
// pulls the others in transitively and stops working when it does not.
#include <dlfcn.h>
#include <sys/mman.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif
#endif

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <atomic>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <memory>
#include <sstream>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace acvm {

/// The recursion limit generated code compares the frame count against.
///
/// A namespace-scope variable rather than a field read through the VM pointer: the compiled
/// tier has to load it on every function entry, and an offset into a class that is not
/// standard-layout is the kind of number that is right until a member is added. An address
/// baked in at compile time cannot drift.
///
/// One per process, not per VM: two VMs in one process would disagree, and nothing in this
/// program starts two.
std::size_t g_maxCallDepth = 10'000;
using namespace vminternal;
namespace {

constexpr std::uint64_t kPageShift = 16;
constexpr std::uint64_t kPageSize = std::uint64_t{1} << kPageShift;
constexpr std::uint64_t kPageMask = kPageSize - 1;

double halfToDouble(std::uint16_t bits) {
    const unsigned sign = (bits >> 15) & 1u;
    const unsigned exponent = (bits >> 10) & 0x1Fu;
    const unsigned mantissa = bits & 0x3FFu;

    double value = 0.0;
    if (exponent == 0) {
        value = std::ldexp(static_cast<double>(mantissa), -24);
    } else if (exponent == 31) {
        value = mantissa == 0 ? std::numeric_limits<double>::infinity()
                             : std::numeric_limits<double>::quiet_NaN();
    } else {
        value = std::ldexp(static_cast<double>(mantissa | 0x400u), static_cast<int>(exponent) - 25);
    }
    return sign != 0 ? -value : value;
}

std::uint16_t doubleToHalf(double value) {
    if (std::isnan(value)) {
        return 0x7E00;
    }
    const unsigned sign = std::signbit(value) ? 1u : 0u;
    if (std::isinf(value)) {
        return static_cast<std::uint16_t>((sign << 15) | 0x7C00);
    }
    double magnitude = std::fabs(value);
    if (magnitude == 0.0) {
        return static_cast<std::uint16_t>(sign << 15);
    }
    int exponent = 0;
    double fraction = std::frexp(magnitude, &exponent); // magnitude = fraction * 2^exponent
    exponent -= 1;
    if (exponent < -14) {
        const double scaled = magnitude * std::ldexp(1.0, 24);
        return static_cast<std::uint16_t>((sign << 15) | static_cast<unsigned>(std::lround(scaled)));
    }
    if (exponent > 15) {
        return static_cast<std::uint16_t>((sign << 15) | 0x7C00);
    }
    const unsigned mantissa =
        static_cast<unsigned>(std::lround((fraction * 2.0 - 1.0) * 1024.0));
    return static_cast<std::uint16_t>((sign << 15) | (static_cast<unsigned>(exponent + 15) << 10) |
                                      (mantissa & 0x3FFu));
}

} // namespace

//  The VM's address space is reserved, not faked.
//
//  ── what was here before, and why it had to go ───────────────────────────
//
//  Pages used to be independent 64 KB heap blocks held in a hash map: an address like
//  0x4000'1234 was a key, not a pointer, and `get()` translated it. That translation was
//  invisible to the interpreter and expensive everywhere else. Native libraries could not
//  be handed a VM pointer at all -- a `ptr` parameter without an element count is refused
//  by the compiler, and with one the array is copied in and out through a staging buffer.
//  Compiled code could not dereference a run-time address either, so every `LOAD` -- every
//  string index, every struct field through a pointer -- was a call into C++ that looked
//  the page up, built a `Value` and copied eight bytes.
//
//  Now the whole address range is reserved from the operating system once, and pages are
//  committed inside it on first touch. A VM address *is* a host address plus a fixed
//  offset, which makes raw pointers work, and makes an inline page test possible.
//
//  ── reserve, then commit ────────────────────────────────────────────────
//
//  Reserved memory costs no physical memory and no swap: it is an entry in the page tables
//  and nothing more. Committing a page is what makes it readable, and both kernels
//  guarantee committed anonymous memory reads as zeros -- which is why the explicit
//  `memset` per page is gone as well.
//
//  The budget still counts *committed* pages, so `kDefaultMemoryBytes` means what it did: a
//  program cannot touch more than that, and the rest of the reservation stays free.
//
//  ── falling back ────────────────────────────────────────────────────────
//
//  The reservation can fail -- an address already taken, a hardened runtime that refuses
//  fixed mappings. Then `base` stays null and every access takes the paged path this file
//  used before. Correctness does not depend on the reservation; only speed does. The mode
//  is reported by `contiguous()` so a test can assert which one it got rather than assume.
struct VM::PageStore {
    /// Where the reservation starts and how far it reaches.
    ///
    /// The low end is the first address the layout uses (`kGlobalBase`) and the high end
    /// is past `kArenaBase` plus the room its stride needs for 64 processes. One region
    /// covering every base keeps the test a single comparison.
    static constexpr std::uint64_t kRegionBase = VM::kGlobalBase;
    static constexpr std::uint64_t kRegionEnd = 0xC000'0000;
    static constexpr std::uint64_t kRegionBytes = kRegionEnd - kRegionBase;

    /// One byte per page rather than one bit: the check is `movzx` against zero instead of
    /// a shift, a mask and a test, and the whole map is 48 KB of contiguous memory that
    /// stays in cache. Indexed by page number, so `map[page] != 0` means committed.
    static constexpr std::uint64_t kPageSlots = kRegionBytes / kPageSize;

    /// Pages are handed out on first touch, so a program that walks a pointer across the
    /// address space would keep asking for 64 KB blocks until the machine swaps to death.
    /// Cap the total; the interpreter traps once this is crossed instead of taking the
    /// operating system down.
    static constexpr std::uint64_t kMaxPages = VM::kDefaultMemoryBytes / kPageSize;

    std::uint64_t maxPages = kMaxPages;
    std::uint64_t pageCount = 0;
    bool exhausted = false;
    /// Held only while committing a page, never while reading one.
    std::mutex commitLock;

    /// Committed-page map; non-null whenever `region` is. Sized once, never moved, so the
    /// address handed to generated code stays valid.
    std::uint8_t* map = nullptr;

    /// Handed out once the cap is hit, so a caller that ignores `exhausted` cannot
    /// dereference null; the run traps before it can matter.
    std::uint8_t scratch[kPageSize] = {};

    // ── the paged fallback ──
    std::unordered_map<std::uint64_t, std::unique_ptr<std::uint8_t[]>> pages;
    static constexpr unsigned kCacheEntries = 32;
    struct CacheEntry {
        std::uint64_t index = ~std::uint64_t{0};
        std::uint8_t* page = nullptr;
    };
    CacheEntry cache[kCacheEntries];

    /// The OS reservation. Null when the reservation failed.
    std::uint8_t* region = nullptr;

    /// What a VM address is offset by to become a host address.
    ///
    /// Not `region` itself: reserving at an exact address fails on Windows (probed --
    /// `VirtualAlloc` at 0x10000 returns ERROR_INVALID_ADDRESS even though the range is
    /// free, because the first 64 KB of a process is never mappable and the request is
    /// taken as overlapping it). Reserving *anywhere* succeeds, and the layout's constants
    /// do not require the mapping to sit at their values -- only that one fixed offset
    /// relates them. So the offset is recorded and every address is relative to it.
    std::int64_t bias = 0;

    PageStore() {
        // A way to run the fallback on a machine where the reservation works. The paged
        // path is what a hardened runtime or a taken address range gets, and it is not
        // otherwise reachable from a test -- so without this it only ever runs in the
        // report of a bug.
        if (std::getenv("ACVM_FORCE_PAGED_MEMORY") != nullptr) {
            return;
        }
        // 64 KB of headroom below the first page: page 0 of the layout starts at
        // kRegionBase, and the reservation is placed so that `bias + kRegionBase` is the
        // first byte of it.
        constexpr std::uint64_t kFirstPage = kRegionBase / kPageSize;
        constexpr std::uint64_t kFirstPageOffset = kFirstPage * kPageSize;
#if defined(_WIN32)
        void* reserved = ::VirtualAlloc(nullptr, kRegionBytes, MEM_RESERVE, PAGE_NOACCESS);
#else
        void* reserved = ::mmap(nullptr, kRegionBytes, PROT_NONE,
                                MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (reserved == MAP_FAILED) {
            reserved = nullptr;
        }
#endif
        if (reserved == nullptr) {
            return;
        }
        region = static_cast<std::uint8_t*>(reserved);
        // `bias + kRegionBase` must be `region`, so that page `kFirstPage` lands on the
        // first reserved byte and the reservation covers every page the layout names.
        bias = static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(region)) -
               static_cast<std::int64_t>(kFirstPageOffset);
        map = static_cast<std::uint8_t*>(std::calloc(kPageSlots, 1));
        if (map == nullptr) {
            releaseRegion();
        }
    }

    ~PageStore() {
        std::free(map);
        releaseRegion();
    }

    [[nodiscard]] bool contiguous() const { return region != nullptr; }

    void releaseRegion() {
        if (region == nullptr) {
            std::free(map);
            map = nullptr;
            return;
        }
#if defined(_WIN32)
        ::VirtualFree(region, 0, MEM_RELEASE);   // takes every committed page with it
#else
        ::munmap(region, kRegionBytes);
#endif
        std::free(map);
        map = nullptr;
        region = nullptr;
    }

    /// Host pointer for page `index`, committing it when `create` is set.
    ///
    /// Returns null for a read of a page that was never written, keeping the semantics the
    /// paged version had: untouched memory reads as zeros, and `readBytes` supplies them,
    /// rather than the read allocating a page.
    std::uint8_t* get(std::uint64_t index, bool create) {
        if (region != nullptr) {
            // Page 0 of the layout is below the reservation; nothing addresses it, and
            // treating it as out of range keeps every returned pointer inside the mapping.
            constexpr std::uint64_t kFirstPage = kRegionBase / kPageSize;
            if (index < kFirstPage || index >= kPageSlots) {
                return create ? scratch : nullptr;
            }
            std::uint8_t* address = region + (index - kFirstPage) * kPageSize;
            if (map[index] != 0) {
                return address;
            }
            if (!create) {
                return nullptr;
            }
            //  Everything below runs at most once per page, and now possibly from two threads
            //  at once: a parallel region gives each worker its own process, hence its own
            //  stack and arena, and pages are disjoint -- but `pageCount` is not, and neither
            //  is the "am I past the cap" decision. The lock is here rather than on `get`
            //  because the hit path above is the one that runs per access.
            const std::lock_guard<std::mutex> guard(commitLock);
            if (map[index] != 0) {
                //  Another thread committed it while this one waited, and the kernel's
                //  zero-fill is already done. Committing twice would be harmless but counting
                //  twice would not.
                return address;
            }
            if (pageCount >= maxPages) {
                exhausted = true;
                return scratch;
            }
#if defined(_WIN32)
            void* committed = ::VirtualAlloc(address, kPageSize, MEM_COMMIT, PAGE_READWRITE);
            if (committed == nullptr) {
                return scratch;
            }
#else
            if (::mprotect(address, kPageSize, PROT_READ | PROT_WRITE) != 0) {
                return scratch;
            }
#endif
            // The kernel zero-fills committed anonymous memory, so there is nothing to
            // clear here -- and nothing to cache, because `base + index * kPageSize` is
            // already the answer.
            map[index] = 1;
            ++pageCount;
            return address;
        }

        // ---- paged fallback: unchanged ----
        CacheEntry& entry = cache[index % kCacheEntries];
        if (entry.index == index) {
            if (entry.page != nullptr || !create) {
                return entry.page;
            }
        }
        const auto it = pages.find(index);
        if (it != pages.end()) {
            entry.index = index;
            entry.page = it->second.get();
            return entry.page;
        }
        if (!create) {
            entry.index = index;
            entry.page = nullptr;
            return nullptr;
        }
        if (pageCount >= maxPages) {
            exhausted = true;
            entry.index = ~std::uint64_t{0};
            return scratch;
        }
        auto block = std::make_unique<std::uint8_t[]>(kPageSize);
        std::memset(block.get(), 0, kPageSize);
        std::uint8_t* raw = block.get();
        pages.emplace(index, std::move(block));
        ++pageCount;
        entry.index = index;
        entry.page = raw;
        return raw;
    }
};

VM::VM(std::ostream& out, std::ostream& err)
    : m_out(out), m_err(err), m_memory(new PageStore()) {
    // Hand the address-space view to the JIT once, here. Both addresses are stable for the
    // VM's lifetime, which is what lets a compiled function keep them in its frame.
    if (m_memory->contiguous()) {
        m_jit.memory.base = memoryBase();
        m_jit.memory.commitMap = m_memory->map;
        m_jit.memory.commitMapSize = PageStore::kPageSlots;
    }
    m_jit.m_vm = this;

    if (std::getenv("ACVM_DEBUG_MEMORY") != nullptr) {
        // Whether the reservation succeeded decides what is fast, and it can differ
        // between machines -- an address already in use, a hardened runtime that refuses
        // fixed mappings. Saying so once is the difference between "the optimisation did
        // not help" and "the optimisation did not apply".
        std::fprintf(stderr, "[memory] %s, base offset %p, %llu page slots\n",
                     m_memory->contiguous() ? "contiguous reservation" : "paged fallback",
                     static_cast<const void*>(memoryBase()),
                     static_cast<unsigned long long>(PageStore::kPageSlots));
    }
}


//===----------------------------------------------------------------------===//
// Shared libraries
//===----------------------------------------------------------------------===//
//
// `library "x";` in a .ax file turns its bodyless functions into external ones.
// The .acvm records the library name and the symbol, and this is where they are
// resolved -- at run time, so adding a C function needs a new .dll/.so rather
// than a new compiler (docs/NATIVE.md).
//
// A module that uses no external functions never reaches this code, which is
// what keeps the common case self contained.

void* vmOpenLibrary(const std::string& name) {
#if defined(_WIN32)
    return reinterpret_cast<void*>(::LoadLibraryA(name.c_str()));
#else
    return ::dlopen(name.c_str(), RTLD_LAZY | RTLD_LOCAL);
#endif
}

void* vmMainModule() {
#if defined(_WIN32)
    return reinterpret_cast<void*>(::GetModuleHandleW(nullptr));
#else
    // On ELF the main program is addressable as a library handle, but only its exported
    // symbols are reachable -- which is exactly the set a static build would have to
    // export anyway.
    return ::dlopen(nullptr, RTLD_LAZY | RTLD_LOCAL);
#endif
}

void* vmLookupSymbol(void* handle, const std::string& symbol) {
    if (handle == nullptr) {
        return nullptr;
    }
#if defined(_WIN32)
    return reinterpret_cast<void*>(::GetProcAddress(reinterpret_cast<HMODULE>(handle), symbol.c_str()));
#else
    return ::dlsym(handle, symbol.c_str());
#endif
}

void vmCloseLibrary(void* handle) {
    if (handle == nullptr) {
        return;
    }
#if defined(_WIN32)
    ::FreeLibrary(reinterpret_cast<HMODULE>(handle));
#else
    ::dlclose(handle);
#endif
}

std::string vmExecutablePath() {
#if defined(_WIN32)
    char buffer[MAX_PATH];
    const DWORD length = ::GetModuleFileNameA(nullptr, buffer, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) {
        return {};
    }
    return std::string(buffer, static_cast<std::size_t>(length));
#elif defined(__APPLE__)
    char buffer[4096];
    std::uint32_t size = sizeof(buffer);
    if (_NSGetExecutablePath(buffer, &size) != 0) {
        return {};
    }
    return std::string(buffer);
#else
    char buffer[4096];
    const ssize_t length = ::readlink("/proc/self/exe", buffer, sizeof(buffer) - 1);
    if (length <= 0) {
        return {};
    }
    return std::string(buffer, static_cast<std::size_t>(length));
#endif
}

namespace {

std::string loaderError() {
#if defined(_WIN32)
    return "the loader rejected it (error " + std::to_string(::GetLastError()) + ")";
#else
    const char* detail = ::dlerror();
    return detail != nullptr ? std::string(detail) : std::string("unknown loader error");
#endif
}

bool endsWith(const std::string& text, std::string_view suffix) {
    return text.size() >= suffix.size() &&
           text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}

} // namespace

/// Platform specific file names: `ext` means ext.dll on Windows, libext.so on
/// Linux, libext.dylib on macOS.
///
/// Public because there is a second caller: the debugger loads `adb` by name, and it
/// used to spell the names itself -- "adb.dll" twice and "libadb.so" once. That list was
/// wrong on two counts. It hardcoded `.dll` into the `ACVM_LIB_DIR` path, so a Linux tree
/// looked for `adb.dll` there; and it named `libadb.so`, which the build does not produce,
/// because the modules set `PREFIX ""` and come out as `adb.so`. One naming rule, in one
/// place, is what stops that from happening again.
std::vector<std::string> libraryFileNames(const std::string& name) {
    // Each suffix is checked against the length first: `name.size() - 6` on a
    // short name wraps around, and `std::string::compare` with an out of range
    // position throws -- which used to abort the process for a five character
    // library name such as `library "abcde";`.
    const auto hasSuffix = [&name](std::string_view suffix) {
        return name.size() >= suffix.size() &&
               name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0;
    };
    if (hasSuffix(".dll") || hasSuffix(".so") || hasSuffix(".dylib")) {
        return {name};
    }
    std::vector<std::string> candidates;
#if defined(_WIN32)
    candidates.push_back(name + ".dll");
#elif defined(__APPLE__)
    candidates.push_back("lib" + name + ".dylib");
    candidates.push_back(name + ".dylib");
#else
    candidates.push_back("lib" + name + ".so");
    candidates.push_back(name + ".so");
#endif
    return candidates;
}

VM::~VM() {
    for (void* handle : m_libraryHandles) {
        if (handle != nullptr) {
            // 卸载之前先问库要不要收拾自己。
            //
            // 这不是礼貌，是必需：`parallel` 会缓存一个常驻线程池，worker 在
            // `SleepConditionVariableCS` / `Sleep` 里长眠。`FreeLibrary` 之后它们
            // 的代码页被解除映射，下一次醒来返回时 PC 就指向已释放的地址 ——
            // 实测崩溃报 `access=execute`、目标落在 MEM_FREE 区、地址形如
            // 0x7FF9...（系统 DLL 的基址段）。每十几次运行出一次。
            //
            // 钩子是可选的：库没导出就跳过，普通库不受影响。
            using ShutdownFn = void (*)();
            auto shutdown = reinterpret_cast<ShutdownFn>(
                vmLookupSymbol(handle, "acvm_stdlib_shutdown"));
            if (shutdown != nullptr) {
                shutdown();
            }
        }
        vmCloseLibrary(handle);
    }
}

void* VM::resolveExternal(const Function& function, std::size_t functionIndex,
                          std::string& error) {
    if (m_module == nullptr) {
        error = "internal error: no module loaded";
        return nullptr;
    }

    // Cache first: a resolved symbol never changes while the module is loaded.
    //
    // The two vectors are kept the same length; reading one while the other is
    // shorter is how the first version of this cache segfaulted. The size check
    // is on the resolved flags because that is the vector being indexed.
    if (functionIndex < m_externalResolved.size() && m_externalResolved[functionIndex]) {
        return m_externalSymbols[functionIndex];
    }
    const int library = function.externalLibrary;
    if (library < 0 || static_cast<std::size_t>(library) >= m_module->externalLibraries.size()) {
        error = "internal error: bad external library index";
        return nullptr;
    }

    if (m_libraryHandles.size() < m_module->externalLibraries.size()) {
        m_libraryHandles.resize(m_module->externalLibraries.size(), nullptr);
    }

    const std::string& declared = m_module->externalLibraries[static_cast<std::size_t>(library)];
    std::string lastDetail;

    if (m_libraryHandles[static_cast<std::size_t>(library)] == nullptr) {
        for (const std::string& candidate : libraryFileNames(declared)) {
            // Explicit directories first (module directory, then the
            // toolchain's), then the platform loader path.
            bool opened = false;
            for (const std::string& directory : m_libraryPath) {
                void* handle = vmOpenLibrary(directory + "/" + candidate);
                if (handle != nullptr) {
                    m_libraryHandles[static_cast<std::size_t>(library)] = handle;
                    opened = true;
                    break;
                }
            }
            if (opened) {
                break;
            }
            void* handle = vmOpenLibrary(candidate);
            if (handle != nullptr) {
                m_libraryHandles[static_cast<std::size_t>(library)] = handle;
                break;
            }
            lastDetail = loaderError();
        }
    }

    void* handle = m_libraryHandles[static_cast<std::size_t>(library)];
    void* symbol = handle != nullptr ? vmLookupSymbol(handle, function.externalSymbol) : nullptr;

    // A statically linked build has no such shared object to open: the standard library is
    // part of the executable and exported from it. Looking there before reporting a
    // deployment error keeps one resolution path for both builds -- the same lookup, one
    // module earlier -- rather than a second strategy that only the static build takes.
    if (symbol == nullptr) {
        symbol = vmLookupSymbol(vmMainModule(), function.externalSymbol);
    }

    if (symbol == nullptr) {
        if (handle == nullptr) {
            error = "cannot load library '" + declared + "' (" + lastDetail +
                    "); build it next to the module or add it to the loader search path";
        } else {
            error = "library '" + declared + "' does not export '" + function.externalSymbol +
                    "'; it must have C linkage (extern \"C\")";
        }
        return nullptr;
    }

    // Remember it. Failures are not cached: a missing symbol is a deployment
    // error the caller reports, and re-attempting it keeps that path simple.
    if (m_module != nullptr && functionIndex < m_module->functions.size()) {
        if (m_externalResolved.size() < m_module->functions.size()) {
            m_externalSymbols.resize(m_module->functions.size(), nullptr);
            m_externalResolved.resize(m_module->functions.size(), 0);
        }
        m_externalSymbols[functionIndex] = symbol;
        m_externalResolved[functionIndex] = 1;
    }
    return symbol;
}

//===----------------------------------------------------------------------===//
// Debugger attachment
//===----------------------------------------------------------------------===//

void VM::setDebugHooks(const DebugHooks* hooks) {
    if (hooks == nullptr || hooks->apiVersion != kDebugApiVersion) {
        m_debugHooks = DebugHooks{};
        m_debugAttached = false;
        m_debugAborted = false;
        return;
    }
    m_debugHooks = *hooks;
    m_debugAttached = true;
    m_debugAborted = false;
    // The step callback reports `instructionsRetired`, so the counter has to be live from
    // the moment the debugger can see an instruction.
    m_countInstructions = true;
    refreshDebugInfo();
}

const LocalInfo* VM::debugLocalAt(const VM& vm, std::int32_t functionIndex,
                                  std::int32_t localIndex) {
    if (vm.m_module == nullptr || functionIndex < 0 || localIndex < 0) {
        return nullptr;
    }
    if (static_cast<std::size_t>(functionIndex) >= vm.m_module->functions.size()) {
        return nullptr;
    }
    const Function& function = vm.m_module->functions[static_cast<std::size_t>(functionIndex)];
    if (static_cast<std::size_t>(localIndex) >= function.locals.size()) {
        return nullptr;
    }
    return &function.locals[static_cast<std::size_t>(localIndex)];
}

void VM::refreshDebugInfo() {
    // Rebuilt whenever the module changes, because every callback closes over
    // `this` and resolves against `m_module`.
    m_debugInfo = DebugInfo{};
    m_debugInfo.apiVersion = kDebugApiVersion;
    m_debugInfo.host = this;
    m_debugInfo.functionCount = [](void* host) -> std::int32_t {
        const VM* vm = static_cast<const VM*>(host);
        return vm->m_module == nullptr ? 0
                                       : static_cast<std::int32_t>(vm->m_module->functions.size());
    };
    m_debugInfo.functionName = [](void* host, std::int32_t index) -> const char* {
        VM* vm = static_cast<VM*>(host);
        if (vm->m_module == nullptr || index < 0 ||
            static_cast<std::size_t>(index) >= vm->m_module->functions.size()) {
            return "";
        }
        return vm->m_module->functions[static_cast<std::size_t>(index)].name.c_str();
    };
    m_debugInfo.functionHasCode = [](void* host, std::int32_t index) -> std::int32_t {
        const VM* vm = static_cast<const VM*>(host);
        if (vm->m_module == nullptr || index < 0 ||
            static_cast<std::size_t>(index) >= vm->m_module->functions.size()) {
            return 0;
        }
        return vm->m_module->functions[static_cast<std::size_t>(index)].code.empty() ? 0 : 1;
    };
    m_debugInfo.instructionCount = [](void* host, std::int32_t index) -> std::int32_t {
        const VM* vm = static_cast<const VM*>(host);
        if (vm->m_module == nullptr || index < 0 ||
            static_cast<std::size_t>(index) >= vm->m_module->functions.size()) {
            return 0;
        }
        return static_cast<std::int32_t>(
            vm->m_module->functions[static_cast<std::size_t>(index)].code.size());
    };
    m_debugInfo.opcodeName = [](void* host, std::int32_t opcode) -> const char* {
        VM* vm = static_cast<VM*>(host);
        // `opCodeName` returns a view into a static table, but the ABI is
        // `const char*`, so a wrapper keeps the lifetime obvious.
        const std::string_view name = opCodeName(static_cast<OpCode>(opcode));
        vm->m_debugScratch.assign(name);
        return vm->m_debugScratch.c_str();
    };
    m_debugInfo.instructionText = [](void* host, std::int32_t index, std::int32_t ip) -> const char* {
        VM* vm = static_cast<VM*>(host);
        if (vm->m_module == nullptr || index < 0 || ip < 0 ||
            static_cast<std::size_t>(index) >= vm->m_module->functions.size()) {
            return "";
        }
        const Function& function = vm->m_module->functions[static_cast<std::size_t>(index)];
        if (static_cast<std::size_t>(ip) >= function.code.size()) {
            return "";
        }
        std::ostringstream text;
        formatInstruction(*vm->m_module, function, static_cast<std::size_t>(ip), text);
        vm->m_debugScratch = text.str();
        return vm->m_debugScratch.c_str();
    };
    m_debugInfo.sourceFile = [](void* host, std::int32_t index, std::int32_t ip) -> const char* {
        VM* vm = static_cast<VM*>(host);
        if (vm->m_module == nullptr || index < 0 || ip < 0 ||
            static_cast<std::size_t>(index) >= vm->m_module->functions.size()) {
            return "";
        }
        const Function& function = vm->m_module->functions[static_cast<std::size_t>(index)];
        const SourceLine at = function.lineAt(static_cast<std::size_t>(ip));
        if (!at.isValid() || at.file >= vm->m_module->sourceFiles.size()) {
            return "";
        }
        return vm->m_module->sourceFiles[at.file].c_str();
    };
    m_debugInfo.sourceLine = [](void* host, std::int32_t index, std::int32_t ip) -> std::int32_t {
        const VM* vm = static_cast<const VM*>(host);
        if (vm->m_module == nullptr || index < 0 || ip < 0 ||
            static_cast<std::size_t>(index) >= vm->m_module->functions.size()) {
            return 0;
        }
        const Function& function = vm->m_module->functions[static_cast<std::size_t>(index)];
        const SourceLine at = function.lineAt(static_cast<std::size_t>(ip));
        return at.isValid() ? static_cast<std::int32_t>(at.line) : 0;
    };
    m_debugInfo.entryFunctionName = [](void* host) -> const char* {
        VM* vm = static_cast<VM*>(host);
        if (vm->m_module == nullptr || vm->m_module->entryPoint < 0 ||
            static_cast<std::size_t>(vm->m_module->entryPoint) >=
                vm->m_module->functions.size()) {
            return "";
        }
        return vm->m_module->functions[static_cast<std::size_t>(vm->m_module->entryPoint)]
            .name.c_str();
    };

    // ── v2: named locals and frame memory ───────────────────────────────────
    m_debugInfo.localCount = [](void* host, std::int32_t functionIndex) -> std::int32_t {
        const VM* vm = static_cast<const VM*>(host);
        if (vm->m_module == nullptr || functionIndex < 0 ||
            static_cast<std::size_t>(functionIndex) >= vm->m_module->functions.size()) {
            return 0;
        }
        return static_cast<std::int32_t>(
            vm->m_module->functions[static_cast<std::size_t>(functionIndex)].locals.size());
    };
    m_debugInfo.localName = [](void* host, std::int32_t functionIndex,
                                           std::int32_t localIndex) -> const char* {
        const LocalInfo* local =
            VM::debugLocalAt(*static_cast<const VM*>(host), functionIndex, localIndex);
        return local == nullptr ? "" : local->name.c_str();
    };
    m_debugInfo.localOffset = [](void* host, std::int32_t functionIndex,
                                             std::int32_t localIndex) -> std::uint32_t {
        const LocalInfo* local =
            VM::debugLocalAt(*static_cast<const VM*>(host), functionIndex, localIndex);
        return local == nullptr ? 0 : local->offset;
    };
    m_debugInfo.localSize = [](void* host, std::int32_t functionIndex,
                                           std::int32_t localIndex) -> std::uint32_t {
        const LocalInfo* local =
            VM::debugLocalAt(*static_cast<const VM*>(host), functionIndex, localIndex);
        return local == nullptr ? 0 : local->size;
    };
    m_debugInfo.localKind = [](void* host, std::int32_t functionIndex,
                                           std::int32_t localIndex) -> std::int32_t {
        const LocalInfo* local =
            VM::debugLocalAt(*static_cast<const VM*>(host), functionIndex, localIndex);
        return local == nullptr ? 0 : static_cast<std::int32_t>(local->kind);
    };
    m_debugInfo.localBits = [](void* host, std::int32_t functionIndex,
                                           std::int32_t localIndex) -> std::int32_t {
        const LocalInfo* local =
            VM::debugLocalAt(*static_cast<const VM*>(host), functionIndex, localIndex);
        return local == nullptr ? 0 : static_cast<std::int32_t>(local->bits);
    };
    m_debugInfo.localIsUnsigned = [](void* host, std::int32_t functionIndex,
                                                 std::int32_t localIndex) -> std::int32_t {
        const LocalInfo* local =
            VM::debugLocalAt(*static_cast<const VM*>(host), functionIndex, localIndex);
        return local == nullptr ? 0 : static_cast<std::int32_t>(local->isUnsigned);
    };
    m_debugInfo.localIsParam = [](void* host, std::int32_t functionIndex,
                                              std::int32_t localIndex) -> std::int32_t {
        const LocalInfo* local =
            VM::debugLocalAt(*static_cast<const VM*>(host), functionIndex, localIndex);
        return local == nullptr ? 0 : static_cast<std::int32_t>(local->isParam);
    };
    m_debugInfo.frameCount = [](void* host) -> std::int32_t {
        const VM* vm = static_cast<const VM*>(host);
        if (vm->m_debugProcess == nullptr) {
            return 0;
        }
        return static_cast<std::int32_t>(vm->m_debugProcess->frames.count);
    };
    m_debugInfo.readFrame = [](void* host, std::int32_t frameFromTop, std::uint32_t offset,
                               std::uint32_t size, void* out) -> std::int32_t {
        VM* vm = static_cast<VM*>(host);
        if (vm->m_debugProcess == nullptr || out == nullptr || frameFromTop < 0) {
            return 0;
        }
        Process& process = *vm->m_debugProcess;
        if (process.frames.count == 0 ||
            static_cast<std::size_t>(frameFromTop) >= process.frames.count) {
            return 0;
        }
        const Frame& frame =
            process.frames[process.frames.count - 1 - static_cast<std::size_t>(frameFromTop)];
        if (frame.function == nullptr) {
            return 0;
        }
        const std::uint64_t limit = std::max<std::uint64_t>(frame.function->frameSize, 8);
        if (offset > limit || size > limit - offset) {
            return 0;
        }
        if (size == 0) {
            return 1;
        }
        return vm->readBytes(frame.base + offset, out, size) ? 1 : 0;
    };
}

//===----------------------------------------------------------------------===//
// Memory
//===----------------------------------------------------------------------===//

bool VM::memoryExhausted() const { return m_memory->exhausted; }

bool VM::memoryIsContiguous() const { return m_memory->contiguous(); }

const std::uint8_t* VM::memoryBase() const {
    if (!m_memory->contiguous()) {
        return nullptr;
    }
    return reinterpret_cast<const std::uint8_t*>(
        static_cast<std::uintptr_t>(m_memory->bias));
}

const std::uint8_t* VM::memoryCommitMap() const { return m_memory->map; }

std::uint64_t VM::memoryCommitMapSize() const { return PageStore::kPageSlots; }

void VM::setMemoryLimit(std::uint64_t bytes) {
    const std::uint64_t pages = bytes / kPageSize;
    m_memory->maxPages = pages == 0 ? 1 : (pages > PageStore::kMaxPages ? PageStore::kMaxPages : pages);

    //  The stack bound follows the budget, in the same call.
    //
    //  These two were separate numbers that happened to agree: the budget was a constant and the
    //  stack bound was half of it. Making the budget a setting without moving the bound would
    //  reintroduce the exact bug the halving fixed -- lower the budget to 8 MB in a test and a
    //  program that recurses gets "touched more than 8 MB of memory" instead of being told it
    //  recursed, because the stack bound was still 128 MB.
    //
    //  Clamped to at least one page, so a caller asking for nothing does not create a stack that
    //  cannot hold a frame -- the first call would then trap as a stack exhaustion, which is a
    //  confusing answer to "I set the memory limit very low".
    m_maxMemoryBytes = m_memory->maxPages * kPageSize;
    m_maxStackBytes = m_maxMemoryBytes / 2;
    if (m_maxStackBytes < kPageSize) {
        m_maxStackBytes = kPageSize;
    }

    //  The compiled tier bakes the *address* of this string, so it lives in a fixed buffer whose
    //  contents are rewritten here. Rewriting rather than reallocating is what makes that safe:
    //  code generated after this point reads the new text through the same address, and code
    //  generated before it cannot exist because `setMemoryLimit` runs before `run`.
    jitbridge::setMemoryBudgetMessage(m_maxMemoryBytes);
}


bool VM::readBytes(std::uint64_t addr, void* dst, std::size_t len) const {

    auto* out = static_cast<std::uint8_t*>(dst);

    // Fast path: the access fits inside one page, which is the common case.
    const std::uint64_t firstOffset = addr & kPageMask;
    if (firstOffset + len <= kPageSize) {
        const std::uint8_t* page = m_memory->get(addr >> kPageShift, false);
        if (m_memory->exhausted) {
            return false;
        }
        if (page != nullptr) {
            std::memcpy(out, page + firstOffset, len);
        } else {
            std::memset(out, 0, len);
        }
        return true;
    }

    while (len > 0) {
        const std::uint64_t pageIndex = addr >> kPageShift;
        const std::uint64_t offset = addr & kPageMask;
        const std::size_t chunk =
            static_cast<std::size_t>(std::min<std::uint64_t>(len, kPageSize - offset));
        const std::uint8_t* page = m_memory->get(pageIndex, false);
        if (m_memory->exhausted) {
            return false;
        }
        if (page != nullptr) {
            std::memcpy(out, page + offset, chunk);
        } else {
            std::memset(out, 0, chunk);
        }
        addr += chunk;
        out += chunk;
        len -= chunk;
    }
    return true;
}

bool VM::writeBytes(std::uint64_t addr, const void* src, std::size_t len) {
    const auto* in = static_cast<const std::uint8_t*>(src);

    const std::uint64_t firstOffset = addr & kPageMask;
    if (firstOffset + len <= kPageSize) {
        std::uint8_t* page = m_memory->get(addr >> kPageShift, true);
        std::memcpy(page + firstOffset, in, len);
        return !m_memory->exhausted;
    }

    while (len > 0) {
        const std::uint64_t pageIndex = addr >> kPageShift;
        const std::uint64_t offset = addr & kPageMask;
        const std::size_t chunk =
            static_cast<std::size_t>(std::min<std::uint64_t>(len, kPageSize - offset));
        std::uint8_t* page = m_memory->get(pageIndex, true);
        if (m_memory->exhausted) {
            return false;
        }
        std::memcpy(page + offset, in, chunk);
        addr += chunk;
        in += chunk;
        len -= chunk;
    }
    return true;
}

thread_local VM::PageCache VM::m_cachedPage;
thread_local VM::PinnedPages VM::m_pinned;

std::int32_t* VM::residentInt32(std::uint64_t addr) {
    if (m_memory == nullptr) {
        return nullptr;
    }
    const std::uint64_t offset = addr & kPageMask;
    if (offset + 4 > kPageSize) {
        return nullptr;   // straddles a page: let the general path copy it in two pieces
    }
    if ((offset & 3) != 0) {
        // A misaligned slot. Frame layout aligns an `int` to four bytes so this does not arise
        // from a well-typed program, but the pointer this returns is dereferenced as
        // `std::int32_t*`, and on a target that faults on misaligned access that would be a
        // crash rather than a wrong answer. The general path uses `memcpy` and has no such
        // requirement, so refusing here costs nothing.
        return nullptr;
    }
    const std::uint64_t pageIndex = addr >> kPageShift;
    if (m_cachedPage.store != m_memory || pageIndex != m_cachedPage.index) {
        m_cachedPage.store = m_memory;
        m_cachedPage.index = pageIndex;
        m_cachedPage.page = reinterpret_cast<std::int32_t*>(m_memory->get(pageIndex, false));
    }
    if (m_cachedPage.page == nullptr) {
        return nullptr;   // never written, so it reads as zero -- general path knows that
    }
    return m_cachedPage.page + static_cast<std::ptrdiff_t>(offset >> 2);
}

const std::int32_t* VM::residentInt32(std::uint64_t addr) const {
    return const_cast<VM*>(this)->residentInt32(addr);
}

bool VM::copyBytes(std::uint64_t dst, std::uint64_t src, std::size_t len) {    // Copies page by page instead of staging the whole range in a `std::vector<uint8_t>`.
    //
    // The staged version allocated on every `MEM_COPY`, and `MEM_COPY` is how a struct or an
    // array is assigned -- so `a = b` for two 40 byte structs was two allocations, one read
    // pass and one write pass. This is one pass, and the chunk boundary respects both pages so
    // neither side ever straddles one.
    //
    // Overlap is handled rather than assumed away: `dst` above `src` with the ranges
    // intersecting is copied from the end, which is what `memmove` does and what a page-wise
    // forward copy would get wrong.
    if (len == 0 || dst == src) {
        return true;
    }
    const bool backwards = dst > src && (dst - src) < static_cast<std::uint64_t>(len);
    if (backwards) {
        while (len > 0) {
            const std::uint64_t dstEnd = dst + len - 1;
            const std::uint64_t srcEnd = src + len - 1;
            const std::uint64_t dstOffset = dstEnd & kPageMask;
            const std::uint64_t srcOffset = srcEnd & kPageMask;
            const std::size_t chunk = static_cast<std::size_t>(
                std::min<std::uint64_t>(len, std::min(dstOffset, srcOffset) + 1));
            std::uint8_t* to = m_memory->get(dstEnd >> kPageShift, true);
            const std::uint8_t* from = m_memory->get(srcEnd >> kPageShift, false);
            if (to == nullptr) {
                return false;
            }
            std::uint8_t* toStart = to + (dstOffset + 1 - chunk);
            if (from == nullptr) {
                std::memset(toStart, 0, chunk);
            } else {
                std::memmove(toStart, from + (srcOffset + 1 - chunk), chunk);
            }
            len -= chunk;
        }
        return true;
    }
    while (len > 0) {
        const std::uint64_t dstOffset = dst & kPageMask;
        const std::uint64_t srcOffset = src & kPageMask;
        const std::size_t chunk = static_cast<std::size_t>(std::min<std::uint64_t>(
            len, std::min(kPageSize - dstOffset, kPageSize - srcOffset)));
        std::uint8_t* to = m_memory->get(dst >> kPageShift, true);
        const std::uint8_t* from = m_memory->get(src >> kPageShift, false);
        if (to == nullptr) {
            return false;
        }
        if (from == nullptr) {
            // An untouched page reads as zero, so the copy is a zero fill.
            std::memset(to + dstOffset, 0, chunk);
        } else {
            std::memcpy(to + dstOffset, from + srcOffset, chunk);
        }
        dst += chunk;
        src += chunk;
        len -= chunk;
    }
    return true;
}

bool VM::equalBytes(std::uint64_t lhs, std::uint64_t rhs, std::size_t len) const {
    if (len == 0 || lhs == rhs) {
        return true;
    }
    while (len > 0) {
        const std::uint64_t lhsOffset = lhs & kPageMask;
        const std::uint64_t rhsOffset = rhs & kPageMask;
        const std::size_t chunk = static_cast<std::size_t>(std::min<std::uint64_t>(
            len, std::min(kPageSize - lhsOffset, kPageSize - rhsOffset)));
        const std::uint8_t* a = m_memory->get(lhs >> kPageShift, false);
        const std::uint8_t* b = m_memory->get(rhs >> kPageShift, false);
        if (a == nullptr && b == nullptr) {
            lhs += chunk;
            rhs += chunk;
            len -= chunk;
            continue;
        }
        // Compare without materialising a missing page: read it as zeros, byte by byte only
        // in this corner. A page that does not exist is all zeros, so a non-zero byte on the
        // other side decides the answer immediately.
        if (a == nullptr || b == nullptr) {
            const std::uint8_t* present = a == nullptr ? b : a;
            for (std::size_t i = 0; i < chunk; ++i) {
                if (present[i] != 0) {
                    return false;
                }
            }
        } else if (std::memcmp(a + lhsOffset, b + rhsOffset, chunk) != 0) {
            return false;
        }
        lhs += chunk;
        rhs += chunk;
        len -= chunk;
    }
    return true;
}

bool VM::zeroBytes(std::uint64_t addr, std::size_t len) {
    // Zeroing does not need data, so it does not need a buffer to copy from. The version this
    // replaces built a `std::vector<uint8_t>` of zeros first -- a heap allocation and a free
    // for every frame a call created, to `memset` eight bytes.
    //
    // Measured: an empty function called 20 000 000 times took 2.26 s, and removing this
    // allocation alone took it to 1.48 s. Thirty-four percent of every call in the program was
    // an allocator round trip spent preparing to write zeros.
    //
    // It also writes a page at a time rather than 64 bytes at a time, so a large frame costs
    // one page lookup per page instead of one per chunk.
    while (len > 0) {
        const std::uint64_t pageIndex = addr >> kPageShift;
        const std::uint64_t offset = addr & kPageMask;
        const std::size_t chunk =
            static_cast<std::size_t>(std::min<std::uint64_t>(len, kPageSize - offset));
        std::uint8_t* page = m_memory->get(pageIndex, true);
        if (page == nullptr) {
            return false;
        }
        std::memset(page + offset, 0, chunk);
        addr += chunk;
        len -= chunk;
    }
    return true;
}

const MemType& VM::memType(int index) const {
    static const MemType fallback{};
    if (m_module == nullptr || index < 0 ||
        static_cast<std::size_t>(index) >= m_module->memTypes.size()) {
        return fallback;
    }
    return m_module->memTypes[static_cast<std::size_t>(index)];
}

bool VM::loadScalar(std::uint64_t addr, int typeIndex, Value& out) const {
    const MemType& type = memType(typeIndex);
    switch (type.kind) {
    case MemType::Kind::Int:
    case MemType::Kind::Bool:
    case MemType::Kind::Char: {
        if (type.size == 0 || type.size > 16) {
            return false;
        }
        // Sizes 1/2/4/8 cover every scalar the front end emits; reading them
        // with one memcpy instead of a byte loop is worth a lot in a hot loop.
        unsigned __int128 raw = 0;
        switch (type.size) {
        case 1: {
            std::uint8_t value = 0;
            readBytes(addr, &value, 1);
            raw = value;
            break;
        }
        case 2: {
            std::uint16_t value = 0;
            readBytes(addr, &value, 2);
            raw = value;
            break;
        }
        case 4: {
            std::uint32_t value = 0;
            readBytes(addr, &value, 4);
            raw = value;
            break;
        }
        case 8: {
            std::uint64_t value = 0;
            readBytes(addr, &value, 8);
            raw = value;
            break;
        }
        default: {
            std::uint8_t buffer[16] = {};
            readBytes(addr, buffer, type.size);
            for (int i = static_cast<int>(type.size) - 1; i >= 0; --i) {
                raw = (raw << 8) | buffer[i];
            }
            break;
        }
        }
        const unsigned bits = type.bits == 0 ? static_cast<unsigned>(type.size * 8) : type.bits;
        raw &= maskFor(bits);
        Int128 value = static_cast<Int128>(raw);
        if (!type.isUnsigned && bits < 128) {
            if ((raw & (static_cast<unsigned __int128>(1) << (bits - 1))) != 0) {
                value = static_cast<Int128>(raw | ~maskFor(bits));
            }
        }
        out = Value::fromInt(value);
        return true;
    }
    case MemType::Kind::Float: {
        if (type.size == 8) {
            double value = 0;
            readBytes(addr, &value, sizeof(value));
            out = Value::fromFloat(value);
            return true;
        }
        if (type.size == 4) {
            float value = 0;
            readBytes(addr, &value, sizeof(value));
            out = Value::fromFloat(static_cast<double>(value));
            return true;
        }
        if (type.size == 2) {
            std::uint16_t bits = 0;
            readBytes(addr, &bits, sizeof(bits));
            out = Value::fromFloat(halfToDouble(bits));
            return true;
        }
        return false;
    }
    case MemType::Kind::Ptr: {
        std::uint64_t value = 0;
        readBytes(addr, &value, sizeof(value));
        out = Value::fromPtr(value);
        return true;
    }
    }
    return false;
}

bool VM::storeScalar(std::uint64_t addr, int typeIndex, const Value& value) {
    const MemType& type = memType(typeIndex);
    switch (type.kind) {
    case MemType::Kind::Int:
    case MemType::Kind::Bool:
    case MemType::Kind::Char: {
        if (type.size == 0 || type.size > 16) {
            return false;
        }
        const unsigned bits = type.bits == 0 ? static_cast<unsigned>(type.size * 8) : type.bits;
        unsigned __int128 raw = static_cast<unsigned __int128>(value.asInt());
        raw &= maskFor(bits);
        switch (type.size) {
        case 1: {
            const std::uint8_t narrowed = static_cast<std::uint8_t>(raw);
            writeBytes(addr, &narrowed, 1);
            return true;
        }
        case 2: {
            const std::uint16_t narrowed = static_cast<std::uint16_t>(raw);
            writeBytes(addr, &narrowed, 2);
            return true;
        }
        case 4: {
            const std::uint32_t narrowed = static_cast<std::uint32_t>(raw);
            writeBytes(addr, &narrowed, 4);
            return true;
        }
        case 8: {
            const std::uint64_t narrowed = static_cast<std::uint64_t>(raw);
            writeBytes(addr, &narrowed, 8);
            return true;
        }
        default: {
            std::uint8_t buffer[16] = {};
            for (unsigned i = 0; i < type.size; ++i) {
                buffer[i] = static_cast<std::uint8_t>((raw >> (8 * i)) & 0xFF);
            }
            writeBytes(addr, buffer, type.size);
            return true;
        }
        }
    }
    case MemType::Kind::Float: {
        const double number = value.asFloat();
        if (type.size == 8) {
            writeBytes(addr, &number, sizeof(number));
            return true;
        }
        if (type.size == 4) {
            const float narrowed = static_cast<float>(number);
            writeBytes(addr, &narrowed, sizeof(narrowed));
            return true;
        }
        if (type.size == 2) {
            const std::uint16_t bits = doubleToHalf(number);
            writeBytes(addr, &bits, sizeof(bits));
            return true;
        }
        return false;
    }
    case MemType::Kind::Ptr: {
        const std::uint64_t pointer = value.asPtr();
        writeBytes(addr, &pointer, sizeof(pointer));
        return true;
    }
    }
    return false;
}

//===----------------------------------------------------------------------===//
// Allocation
//===----------------------------------------------------------------------===//

std::uint64_t VM::heapAlloc(std::uint64_t size, bool zeroed) {
    if (size == 0) {
        size = 1;
    }
    size = (size + 7) / 8 * 8;

    /// The heap may not reach the arena.
    ///
    /// Both live in one reserved region and the heap is a bump pointer, so without this a
    /// large allocation was *handed out* across `kArenaBase` and two live objects shared
    /// addresses -- silently, because the reservation is sparse and both writes land in
    /// freshly committed pages. Probed: two 600 MB allocations both succeeded and the second
    /// pointed into the arena. Returning 0 is what lets `alloc` say so and `tryAlloc` answer.
    if (static_cast<std::uint64_t>(kArenaBase) - m_heapTop < size) {
        return 0;
    }

    for (HeapBlock& block : m_heapBlocks) {
        if (block.free && block.size >= size) {
            block.free = false;
            if (zeroed) {
                zeroBytes(block.addr, block.size);
            }
            return block.addr;
        }
    }

    const std::uint64_t addr = m_heapTop;
    m_heapTop += size;
    m_heapTop = (m_heapTop + 15) / 16 * 16;
    m_heapBlocks.push_back(HeapBlock{addr, size, false});
    if (zeroed) {
        zeroBytes(addr, size);
    }
    return addr;
}

void VM::heapFree(std::uint64_t addr) {
    if (addr == 0) {
        return;
    }
    for (HeapBlock& block : m_heapBlocks) {
        if (!block.free && addr >= block.addr && addr < block.addr + block.size) {
            block.free = true;
            break;
        }
    }
    // Coalesce adjacent free blocks.
    std::sort(m_heapBlocks.begin(), m_heapBlocks.end(),
              [](const HeapBlock& lhs, const HeapBlock& rhs) { return lhs.addr < rhs.addr; });
    for (std::size_t i = 0; i + 1 < m_heapBlocks.size();) {
        if (m_heapBlocks[i].free && m_heapBlocks[i + 1].free &&
            m_heapBlocks[i].addr + m_heapBlocks[i].size == m_heapBlocks[i + 1].addr) {
            m_heapBlocks[i].size += m_heapBlocks[i + 1].size;
            m_heapBlocks.erase(m_heapBlocks.begin() + static_cast<std::ptrdiff_t>(i + 1));
            continue;
        }
        ++i;
    }
}

std::uint64_t VM::arenaAlloc(Process& process, std::uint64_t size, std::uint64_t align) {
    if (align < 1) {
        align = 1;
    }
    process.arenaOffset = (process.arenaOffset + align - 1) / align * align;
    const std::uint64_t addr = process.arenaBase + process.arenaOffset;
    process.arenaOffset += size;
    if (process.arenaOffset > (std::uint64_t{16} << 20)) {
        return 0; // arena exhausted
    }
    return addr;
}

//===----------------------------------------------------------------------===//
// Strings
//===----------------------------------------------------------------------===//

namespace {

/// Bytes compared per `readBytes` call. Big enough that a short string is one call,
/// small enough to sit on the stack.
constexpr std::size_t kCompareChunk = 256;

}  // namespace

int VM::compareStrings(Value lhs, Value rhs) const {
    const auto descriptorOf = [this](Value value, std::uint64_t& data, std::uint64_t& length) {
        data = 0;
        length = 0;
        if (value.tag() != Value::Tag::Addr && value.tag() != Value::Tag::Ptr) {
            return false;
        }
        const std::uint64_t descriptor = value.asPtr();
        if (!readBytes(descriptor, &data, 8) || !readBytes(descriptor + 8, &length, 8)) {
            return false;
        }
        return true;
    };

    std::uint64_t leftData = 0;
    std::uint64_t leftLength = 0;
    std::uint64_t rightData = 0;
    std::uint64_t rightLength = 0;
    if (!descriptorOf(lhs, leftData, leftLength) ||
        !descriptorOf(rhs, rightData, rightLength)) {
        return 0;   // neither is a string: treat as equal, matching readString's {}
    }
    if (leftLength == 0 || leftData == 0) {
        return (rightLength == 0 || rightData == 0) ? 0 : -1;
    }
    if (rightLength == 0 || rightData == 0) {
        return 1;
    }

    const std::size_t shared = static_cast<std::size_t>(
        leftLength < rightLength ? leftLength : rightLength);
    std::uint8_t leftChunk[kCompareChunk];
    std::uint8_t rightChunk[kCompareChunk];
    std::size_t done = 0;
    while (done < shared) {
        const std::size_t take =
            std::min(kCompareChunk, shared - done);
        if (!readBytes(leftData + done, leftChunk, take) ||
            !readBytes(rightData + done, rightChunk, take)) {
            return 0;
        }
        const int order = std::memcmp(leftChunk, rightChunk, take);
        if (order != 0) {
            return order < 0 ? -1 : 1;
        }
        done += take;
    }
    // Every shared byte matched, so the shorter one sorts first.
    if (leftLength == rightLength) {
        return 0;
    }
    return leftLength < rightLength ? -1 : 1;
}

bool VM::equalStrings(Value lhs, Value rhs) const {
    const auto descriptorOf = [this](Value value, std::uint64_t& data, std::uint64_t& length) {
        data = 0;
        length = 0;
        if (value.tag() != Value::Tag::Addr && value.tag() != Value::Tag::Ptr) {
            return false;
        }
        const std::uint64_t descriptor = value.asPtr();
        if (!readBytes(descriptor, &data, 8) || !readBytes(descriptor + 8, &length, 8)) {
            return false;
        }
        return true;
    };

    std::uint64_t leftData = 0;
    std::uint64_t leftLength = 0;
    std::uint64_t rightData = 0;
    std::uint64_t rightLength = 0;
    if (!descriptorOf(lhs, leftData, leftLength) ||
        !descriptorOf(rhs, rightData, rightLength)) {
        return true;
    }
    const bool leftEmpty = leftLength == 0 || leftData == 0;
    const bool rightEmpty = rightLength == 0 || rightData == 0;
    if (leftEmpty || rightEmpty) {
        return leftEmpty && rightEmpty;
    }
    if (leftLength != rightLength) {
        return false;
    }

    // Same length: compare the whole thing in chunks. A length mismatch is already
    // decided above, so there is nothing left to compare after the loop.
    std::uint8_t leftChunk[kCompareChunk];
    std::uint8_t rightChunk[kCompareChunk];
    std::size_t done = 0;
    const std::size_t total = static_cast<std::size_t>(leftLength);
    while (done < total) {
        const std::size_t take = std::min(kCompareChunk, total - done);
        if (!readBytes(leftData + done, leftChunk, take) ||
            !readBytes(rightData + done, rightChunk, take)) {
            return false;
        }
        if (std::memcmp(leftChunk, rightChunk, take) != 0) {
            return false;
        }
        done += take;
    }
    return true;
}

std::string VM::readString(Value value) const {
    // A string is always addressed, never held inline, and two tag kinds can
    // carry that address: `Addr` for a descriptor that lives in a local or
    // global slot, and `Ptr` for the result of a call returning an aggregate --
    // the epilogue hands back the destination pointer it wrote to. Accepting
    // only `Addr` made `print(join(...))` print nothing at all, because the
    // argument silently read as the empty string.
    if (value.tag() != Value::Tag::Addr && value.tag() != Value::Tag::Ptr) {
        return {};
    }
    const std::uint64_t descriptor = value.asPtr();
    std::uint64_t data = 0;
    std::uint64_t length = 0;
    readBytes(descriptor, &data, 8);
    readBytes(descriptor + 8, &length, 8);
    if (length == 0 || data == 0) {
        return {};
    }
    std::string result(static_cast<std::size_t>(length), '\0');
    readBytes(data, result.data(), static_cast<std::size_t>(length));
    return result;
}

std::uint64_t VM::makeStringInArena(Process& process, const std::string& text) {
    const std::uint64_t descriptor = arenaAlloc(process, 16 + text.size() + 1, 8);
    if (descriptor == 0) {
        return 0;
    }
    const std::uint64_t data = descriptor + 16;
    const std::uint64_t length = text.size();
    writeBytes(descriptor, &data, 8);
    writeBytes(descriptor + 8, &length, 8);
    if (!text.empty()) {
        writeBytes(data, text.data(), text.size());
    }
    return descriptor;
}

std::uint64_t VM::makeStringOnHeap(const std::string& text) {
    const std::uint64_t descriptor = heapAlloc(16 + text.size() + 1, false);
    const std::uint64_t data = descriptor + 16;
    const std::uint64_t length = text.size();
    writeBytes(descriptor, &data, 8);
    writeBytes(descriptor + 8, &length, 8);
    if (!text.empty()) {
        writeBytes(data, text.data(), text.size());
    }
    return descriptor;
}

//===----------------------------------------------------------------------===//
// Setup and scheduling
//===----------------------------------------------------------------------===//

bool VM::prepare(const Module& module, std::string& error) {
    m_module = &module;
    // Before anything runs: a debugger resolves function names through this table.
    refreshDebugInfo();
    m_heapTop = kHeapBase;
    m_heapBlocks.clear();
    m_stringAddresses.assign(module.strings.size(), 0);
    m_eventWasTrue.assign(module.events.size(), false);
    m_budget = 4000ull * 1000ull * 1000ull;
    m_instructions = 0;
    for (std::uint64_t& count : m_opcodeCounts) {
        count = 0;
    }

    zeroBytes(kGlobalBase, std::max<std::uint32_t>(module.globalDataSize, 8));

    std::uint64_t cursor = kStringBase;
    for (std::size_t i = 0; i < module.strings.size(); ++i) {
        const std::string& text = module.strings[i];
        const std::uint64_t descriptor = cursor;
        const std::uint64_t data = descriptor + 16;
        const std::uint64_t length = text.size();
        writeBytes(descriptor, &data, 8);
        writeBytes(descriptor + 8, &length, 8);
        if (!text.empty()) {
            writeBytes(data, text.data(), text.size());
        }
        m_stringAddresses[i] = descriptor;
        cursor = (data + length + 8) / 8 * 8;
    }

    (void)error;
    return true;
}

void VM::resetProcess(Process& process, std::uint64_t stackBase, std::uint64_t stackBytes,
                      std::uint64_t arenaBase) {
    process.frames.clear();
    // The frame array is allocated once, at full depth, and never grows. A `std::vector` would
    // reallocate as the stack grew, and a reallocation moves the array -- which generated code
    // is addressing by pointer. 240 KB per process buys a call stack whose address does not
    // move, which is the precondition for inlining a frame push.
    //  As long as this run allows, not as long as the ceiling. The difference is 240 KB
    //  against 1.5 MB per process, and a program with an event handler that creates a process
    //  per trigger pays that allocation on every trigger: sizing it at the ceiling made
    //  `jit_event_check` go from 0.94 s to 18 s, interpreted, with the instruction count
    //  unchanged -- an allocation cost, not a dispatch cost.
    //
    //  `maxCallDepth()` cannot change after the run starts (`setMaxCallDepth` is called from
    //  the driver before `run`), so the array cannot become too short. The `push_back`
    //  assertion still names `kMaxCallDepth` because that is the ceiling the array is bounded
    //  by; the depth check in both tiers is what keeps a push from reaching it.
    if (process.frames.slots == nullptr) {
        process.frameStorage = std::make_unique<Frame[]>(maxCallDepth());
        process.frames.slots = process.frameStorage.get();
    }
    process.stack.clear();
    process.stack.reserve(4096);
    process.arenaMarks.clear();
    process.stackBase = stackBase;
    process.stackTop = stackBase;
    process.stackLimit = stackBase + stackBytes;
    process.stackCommitted = stackBase;
    process.arenaBase = arenaBase;
    process.arenaOffset = 0;
    process.frameFloor = 0;
    process.finished = false;
}

bool VM::startProcess(Process& process, const Function* entry, std::uint64_t stackBase,
                      std::uint64_t stackBytes, std::uint64_t arenaBase) {
    resetProcess(process, stackBase, stackBytes, arenaBase);
    const std::uint64_t frameSize = std::max<std::uint64_t>(entry->frameSize, 8);
    zeroBytes(process.stackTop, frameSize);
    process.frames.push_back(Frame::of(entry, process.stackTop));
    process.stackTop += frameSize;
    return true;
}

struct VM::WorkerPool::State {
    std::mutex lock;
    std::condition_variable wake;
    std::condition_variable finished;
    std::vector<std::thread> threads;
    /// Which round a worker last served. A worker sleeps until this differs from its own copy,
    /// which is why there is no per-job signalling to get wrong.
    /// Atomic because a worker reads it while spinning without the lock. Everything else here
    /// is lock-protected; these two are the ones a waking thread has to see early.
    std::atomic<std::uint64_t> round{0};
    std::atomic<bool> stopping{false};
    std::size_t active = 0;
    std::size_t pending = 0;
    /// The job for the current round. Only read while holding `lock`, and only after `round`
    /// changed, so a worker never sees one round's job in another.
    const std::function<void(std::size_t)>* job = nullptr;
};

VM::WorkerPool::~WorkerPool() {
    if (!m_state) {
        return;
    }
    {
        const std::lock_guard<std::mutex> guard(m_state->lock);
        m_state->stopping.store(true, std::memory_order_relaxed);
        m_state->round.fetch_add(1, std::memory_order_relaxed);
    }
    m_state->wake.notify_all();
    for (std::thread& thread : m_state->threads) {
        if (thread.joinable()) {
            thread.join();
        }
    }
}

void VM::WorkerPool::start(std::size_t count) {
    m_state = std::make_unique<State>();
    m_state->active = count;
    for (std::size_t i = 0; i < count; ++i) {
        m_state->threads.emplace_back([this, i] {
            State& state = *m_state;
            std::uint64_t served = 0;
            for (;;) {
                const std::function<void(std::size_t)>* work = nullptr;
                {
                    std::unique_lock<std::mutex> guard(state.lock);
                    state.wake.wait(guard, [&] {
                        return state.stopping.load(std::memory_order_relaxed) ||
                               state.round.load(std::memory_order_relaxed) != served;
                    });
                    if (state.stopping.load(std::memory_order_relaxed)) {
                        return;
                    }
                    served = state.round.load(std::memory_order_relaxed);
                    //  A round with fewer workers than the pool leaves the rest of the pool
                    //  asleep until the next dispatch, which costs nothing and keeps the index
                    //  a worker reports equal to the chunk it should take.
                    if (i >= state.active) {
                        continue;
                    }
                    work = state.job;
                }
                //  The job is only valid for this round, and the round cannot end until every
                //  selected worker has finished, so no lock is needed to call it.
                (*work)(i);
                {
                    const std::lock_guard<std::mutex> guard(state.lock);
                    state.pending -= 1;
                    if (state.pending == 0) {
                        state.finished.notify_one();
                    }
                }
            }
        });
    }
}

void VM::WorkerPool::run(std::size_t workers, const std::function<void(std::size_t)>& job) {
    if (workers == 0) {
        return;
    }
    if (!m_state) {
        start(std::min<std::size_t>(
            std::max(1u, std::thread::hardware_concurrency()), kMaxWorkers));
    }
    std::unique_lock<std::mutex> guard(m_state->lock);
    m_state->job = &job;
    m_state->active = std::min<std::size_t>(workers, m_state->threads.size());
    m_state->pending = m_state->active;
    m_state->round.fetch_add(1, std::memory_order_relaxed);
    guard.unlock();
    m_state->wake.notify_all();
    guard.lock();
    m_state->finished.wait(guard, [&] { return m_state->pending == 0; });
    m_state->job = nullptr;
}

/// True while this thread is running a parallel region's job.
///
/// A body that calls `parallelFor` would otherwise dispatch to the pool it is already inside:
/// every worker would be waiting for a round that only they could finish, which does not fail,
/// it hangs. Nested regions therefore run their body inline -- correct, and a nested region is
/// a mistake in the program anyway.
thread_local bool g_insideParallelJob = false;

// Defined below; declared here because a parallel region installs this thread's floor.
static std::uint64_t nativeStackFloor();

std::int64_t VM::runParallelFor(std::int64_t lo, std::int64_t hi, int bodyIndex,
                                Process& caller, std::string& error) {
    if (m_module == nullptr) {
        error = "'parallelFor' needs a loaded module";
        return 0;
    }
    if (bodyIndex < 0 || static_cast<std::size_t>(bodyIndex) >= m_module->functions.size()) {
        error = "'parallelFor' was given a function value that is not one";
        return 0;
    }
    const Function& body = m_module->functions[static_cast<std::size_t>(bodyIndex)];
    if (body.params.empty()) {
        error = "'parallelFor' needs a body that takes one integer, and '" + body.name +
                "' takes none";
        return 0;
    }
    if (hi <= lo) {
        return 0;
    }

    //  Compile the body -- and, through the inline call path, everything it calls -- before a
    //  single worker exists.
    //
    //  This is the whole of the thread-safety argument for the compile cache. `JitCache` keeps
    //  `m_entries`, `m_slots` and `m_blocks`, none of it guarded, because until now nothing
    //  could ask two questions at once. Doing the asking here means the workers only ever read
    //  a cache that is already finished with, which is a much smaller thing to guarantee than
    //  a lock on a path that runs per call.
    //
    //  A function the compile refuses is fine: `callFromSlots` falls back to the interpreter,
    //  and the interpreter touches no cache state that a second thread also writes.
    (void)m_jit.entryFor(*m_module, static_cast<std::size_t>(bodyIndex), m_jitRefusal);

    //  Signed throughout. Casting the bounds to unsigned would wrap a negative `lo` to
    //  something near 2^64, and `end = min(hi, begin + chunk)` would then be below `begin` --
    //  an empty loop that returns 0 for a range that was not empty. Measured: [-3, 3) summed
    //  to 5 instead of 19.
    const std::int64_t total = hi - lo;

    //  Nested regions resolve before a single worker exists -- before the slot `Process`es are
    //  even allocated. They are addressed by index, so allocating them here would `resetProcess`
    //  over the frame this call is running in. See the block's own comment.
    if (g_insideParallelJob) {
        //  Serial, on the caller's own process, without touching the pool.
        //
        //  Two reasons it has to be the caller's. The pool is busy -- this thread is one of its
        //  workers -- so dispatching to it would either deadlock or oversubscribe. And a nested
        //  call must not allocate worker slots: they are addressed by index (`kWorkerStackBase +
        //  i * kStackStride`), so a nested `slots[0]` would be the same memory this very frame
        //  is running in, and `resetProcess` would zero it from underneath.
        std::int64_t sum = 0;
        for (std::int64_t i = lo; i < hi; ++i) {
            std::int64_t result = 0;
            if (!JitBridge::callFromSlots(*this, &caller, bodyIndex, 1, &i,
                                          JitBridge::kDeriveMask, &result, &error, 0)) {
                return sum;
            }
            sum += result;
        }
        return sum;
    }

    std::size_t workers = std::max(1u, std::thread::hardware_concurrency());
    workers = std::min<std::size_t>(workers, kMaxWorkers);
    workers = std::min<std::size_t>(workers, total);

    struct Slot {
        Process process;
        std::string error;
        std::int64_t sum = 0;
        bool failed = false;
    };
    //  One `Process` per worker, allocated up front on this thread: `Process` owns a frame
    //  array and a value stack, and neither may be created while another worker runs.
    std::vector<std::unique_ptr<Slot>> slots;
    slots.reserve(workers);
    for (std::size_t i = 0; i < workers; ++i) {
        slots.push_back(std::make_unique<Slot>());
        resetProcess(slots.back()->process, kWorkerStackBase + i * kStackStride, kStackStride,
                     kWorkerArenaBase + i * kArenaStride);
    }

    //  Chunks are claimed, not assigned.
    //
    //  Static division of the range was the first version, on the argument that neighbouring
    //  indices then touch neighbouring memory and the division happens once. Both true, and
    //  both outweighed: the cost of an index is the body's, and nothing in the signature says
    //  the body's cost is constant in `i`. Measured on a body whose work grows with the index
    //  -- `rounds = 20 + i / 1000 * 20`, 64 000 items -- static chunks gave **3.12x** on twelve
    //  cores against **4.6x** for the same total work spread evenly, because the last worker
    //  inherited the dense end and the other eleven sat idle. A claim costs one `lock xadd` per
    //  chunk, and there are eight chunks per worker, so the contention is 96 atomic adds for a
    //  region worth tens of milliseconds.
    //
    //  Eight per worker rather than one: fewer chunks means coarser balance, more means more
    //  atomics. Eight was chosen so the worst case -- one item at the end costing as much as a
    //  whole chunk -- costs an eighth of the region rather than a whole share.
    const std::int64_t pieces = static_cast<std::int64_t>(workers) * 8;
    const std::int64_t chunk = std::max<std::int64_t>(1, (total + pieces - 1) / pieces);
    std::atomic<std::int64_t> claim{lo};
    std::atomic<bool> stopped{false};

    if (!m_pool) {
        m_pool = std::make_unique<WorkerPool>();
    }
    //  One dispatch to a pool that is already alive. Creating twelve threads would cost close
    //  to a millisecond before the first index is computed, which is more than a small region
    //  is worth -- the same arithmetic `stdlib/parallel.c` recorded when its first version
    //  came out slower than single-threaded.
    m_pool->run(workers, [&](std::size_t t) {
        g_insideParallelJob = true;
        Slot& slot = *slots[t];
        //  This thread's own native stack floor, on this worker's own process. Generated
        //  prologues read it from the process, which is what makes a compiled call inside a
        //  body check the right stack -- one shared value made every such call read as an
        //  overflow, because a worker's stack is not the one the program started on.
        slot.process.nativeStackFloor = nativeStackFloor();
        for (;;) {
            const std::int64_t begin = claim.fetch_add(chunk, std::memory_order_relaxed);
            if (begin >= hi) {
                return;
            }
            const std::int64_t end = std::min(hi, begin + chunk);
            for (std::int64_t i = begin; i < end; ++i) {
                if (stopped.load(std::memory_order_relaxed)) {
                    //  A trap in another worker ends the region. The loop stops between two
                    //  items, never inside one, so the process's stacks stay consistent.
                    return;
                }
                const std::int64_t argument = i;
                std::int64_t result = 0;
                //  `kDeriveMask` rather than a hand-computed mask: the body's parameter types
                //  decide which arguments need a pointer tag, and they are the same types a
                //  direct call site would read them from.
                if (!JitBridge::callFromSlots(*this, &slot.process, bodyIndex, 1, &argument,
                                              JitBridge::kDeriveMask, &result, &slot.error,
                                              0)) {
                    slot.failed = true;
                    stopped.store(true, std::memory_order_relaxed);
                    return;
                }
                slot.sum += result;
            }
        }
    });
    g_insideParallelJob = false;

    std::int64_t sum = 0;
    for (const std::unique_ptr<Slot>& slot : slots) {
        if (slot->failed) {
            //  The first failure names itself; a second would only be a different sentence
            //  about the same region.
            if (error.empty()) {
                error = std::move(slot->error);
            }
            continue;
        }
        sum += slot->sum;
    }
    return sum;
}

// Find the bottom of *this* thread's stack, with the margin already subtracted.
//
// `VirtualQuery` on the address of a local reports the allocation that contains it, and for a
// thread stack that allocation is the whole reserved region -- so `AllocationBase` is the
// lowest address the stack may grow to. Asking about the stack's *current* extent would report
// only what is committed so far, which moves as the stack grows and would make the limit shrink
// underneath a deep recursion.
//
// The margin covers what a single frame needs plus the interpreter's own frames: generated code
// checks on entry and then subtracts its frame, so the check has to be far enough above the
// floor that one more prologue, one `emitTrapBlock` and the C++ frames that report the trap all
// fit. 256 KB is a quarter of the default stack and about 500 VM frames.
//
// A function rather than a block inside `run`, because it has to be *this thread's* stack:
// `run` installs the value for the thread that called it, and each worker installs its own on
// the way into a job. It used to be computed once, in `run`, and read by every thread --
// which meant a worker's prologue compared its own `rsp` against the main thread's floor. A
// 1 MB worker stack sits far below a 64 MB main stack, so every compiled function called from
// a `parallelFor` body looked like a stack overflow. Measured:
//
//     parallelFor(0, 1000, body)  with a body that calls a compilable function
//     interpreter: 1000
//     --jit:       runtime error: call depth exceeded: the native stack is exhausted
//
// which is the message above being reached on the first call, not the thousandth.
static std::uint64_t nativeStackFloor() {
#if defined(_WIN32)
    MEMORY_BASIC_INFORMATION info{};
    const void* here = static_cast<const void*>(&info);
    if (VirtualQuery(here, &info, sizeof(info)) != 0 && info.AllocationBase != nullptr) {
        constexpr std::uint64_t kMargin = 256 * 1024;
        return reinterpret_cast<std::uint64_t>(info.AllocationBase) + kMargin;
    }
#endif
    return 0;
}

bool VM::run(const Module& module, std::string& error) {
    error.clear();
    if (!prepare(module, error)) {
        return false;
    }

    // Once for the thread that runs the program. Everything a worker does installs its own --
    // see `WorkerPool::start`.
    m_nativeStackLimit = nativeStackFloor();


    // The debugger learns the program here, before the global initialiser runs:
    // a breakpoint inside a global's initialiser is unusual but legal, and it
    // should behave like any other.
    if (m_debugAttached && m_debugHooks.onStart != nullptr) {
        m_debugHooks.onStart(m_debugHooks.user, &m_debugInfo);
    }

    if (module.initFunction >= 0) {
        if (!runFunctionToCompletion(module.initFunction, error)) {
            return false;
        }
    }

    m_processes.clear();
    m_externalSymbols.clear();
    m_externalResolved.clear();

    m_processes.emplace_back();
    Process& main = m_processes.back();
    main.isMain = true;
    if (module.entryPoint < 0 ||
        static_cast<std::size_t>(module.entryPoint) >= module.functions.size()) {
        error = "no 'main' function";
        return false;
    }
    //  `main` and the declared processes divide one region evenly. The slot size is therefore a
    //  property of the module, not a constant, which is what `Process::stackLimit` carries into
    //  both tiers.
    //  Capped at half the *live* page budget, not just divided by the slot count.
    //
    //  A bound at or above the budget can never be the thing that fires: the process would
    //  exhaust the page cap first, and the message would say "touched more than N MB of memory"
    //  -- true, and useless, because it does not say the program recursed. Measured at 512 MB:
    //  a 4 000-deep recursion with 8 KB frames, which used to trap, simply ran, and a shape that
    //  used to be diagnosable became a memory report.
    //
    //  Half, not all, so that both are reachable: a program that recurses itself to the stack
    //  bound still has half the budget for its heap and arena, and a program that allocates its
    //  way past the budget still says so. The two limits then describe different mistakes --
    //  which is the only reason to have two.
    //
    //  The slot decides the *layout*; this decides the bound. Nothing lives in the unused part
    //  of a slot, so giving `main` 128 MB of a 512 MB slot costs nothing.
    const std::uint64_t stackBytes =
        std::min(stackBytesFor(module.processes.size() + 1), maxStackBytes());
    startProcess(main, &module.functions[static_cast<std::size_t>(module.entryPoint)], kStackBase,
                 stackBytes, kArenaBase);

    for (std::size_t i = 0; i < module.processes.size(); ++i) {
        const int index = module.processes[i];
        if (index < 0 || static_cast<std::size_t>(index) >= module.functions.size()) {
            continue;
        }
        m_processes.emplace_back();
        Process& process = m_processes.back();
        startProcess(process, &module.functions[static_cast<std::size_t>(index)],
                     kStackBase + (i + 1) * stackBytes, stackBytes,
                     kArenaBase + (i + 1) * kArenaStride);
    }

    while (true) {
        bool anyRunnable = false;
        for (Process& process : m_processes) {
            if (process.finished) {
                continue;
            }
            anyRunnable = true;
            if (!runQuantum(process, error)) {
                // The trap message is already in `error`; the debugger gets it
                // verbatim so it can show exactly what the VM would have printed.
                if (m_debugAttached && m_debugHooks.onTrap != nullptr) {
                    m_debugHooks.onTrap(m_debugHooks.user, error.c_str());
                }
                return false;
            }
            if (process.isMain && process.finished) {
                if (m_debugAttached && m_debugHooks.onFinish != nullptr) {
                    m_debugHooks.onFinish(m_debugHooks.user);
                }
                return true;
            }
        }
        if (!anyRunnable) {
            if (m_debugAttached && m_debugHooks.onFinish != nullptr) {
                m_debugHooks.onFinish(m_debugHooks.user);
            }
            return true;
        }
    }
}

bool VM::runQuantum(Process& process, std::string& error) {
    // First quantum, entry function. The interpreter reaches compiled code only through
    // CALL, so without this the function a program *starts* in was never compiled -- and
    // that is where a tutorial, a test or a small tool puts its whole program. Measured
    // on a 20 000 000 iteration loop: 3.75 s in `main` against 0.84 s in a function
    // `main` calls, for byte-identical work.
    //
    // Guarded by ip == 0 so a process resumed after a mid-function yield is not
    // re-entered from the top, and by `jitEntrySpent` so a yield cannot make the next
    // quantum start the function over.
    //
    // Not when the program has other processes, though. A compiled function cannot yield
    // (it owns its own return, so it has nowhere to hand control back from), and the entry
    // function is the one place where that changes the outcome rather than the
    // granularity: `main` would run to completion inside a single quantum, `run()` would
    // return the moment it finished, and a worker process would never run at all --
    // measured as `counter` 6 interpreted against 0 compiled. A compiled *callee* only
    // delays the other processes until it returns, which the quantum boundary still
    // bounds, so those stay compiled.
    if (!process.jitEntrySpent && m_module != nullptr && process.frames.size() == 1 &&
        process.frames.front().ip == 0 && m_processes.size() <= 1) {
        process.jitEntrySpent = true;
        const Function* entry = process.frames.front().function;
        const std::size_t index =
            static_cast<std::size_t>(entry - m_module->functions.data());
        // A refusal is not an error: it means "leave this function interpreted", and the
        // reason goes to `m_jitRefusal` so `--stats` can report why the entry function,
        // of all things, is running interpreted.
        if (JitFunction native = m_jit.entryFor(*m_module, index, m_jitRefusal)) {
            const std::int64_t outcome =
                native(this, &process, process.frames.front().base, &error, nullptr);
            if (outcome == 0) {
                return false;          // trap; the message is already in `error`
            }
            if (outcome == 2) {
                // Yielded at a safe point with the frame intact. The next quantum
                // continues in the interpreter from `frames.back().ip`, which the
                // safe point wrote before returning.
                return true;
            }
            // Normal return: the generated epilogue popped the frame, exactly as `Ret`
            // does, so an empty frame stack is "finished".
            if (process.frames.empty()) {
                process.finished = true;
            }
            return true;
        }
    }

    while (true) {
        const Step result = step(process, error);
        if (result == Step::Trap) {
            return false;
        }
        if (result == Step::Finished) {
            process.finished = true;
            return true;
        }
        if (result == Step::SafePoint) {
            if (!evaluateEvents(process, error)) {
                return false;
            }
            return true;
        }
    }
}

bool VM::runFunctionToCompletion(int functionIndex, std::string& error) {
    if (m_module == nullptr || functionIndex < 0 ||
        static_cast<std::size_t>(functionIndex) >= m_module->functions.size()) {
        error = "invalid function index";
        return false;
    }
    Process scratch;
    //  Slot 2 of the scratch region: `parallelFor`'s body can run inside an event handler, which
    //  is slot 1, so these cannot share.
    const std::uint64_t scratchStack = kScratchStackBase + 2 * kStackStride;
    const std::uint64_t scratchArena = kScratchArenaBase + 2 * kArenaStride;
    startProcess(scratch, &m_module->functions[static_cast<std::size_t>(functionIndex)],
                 scratchStack, kStackStride, scratchArena);

    while (!scratch.finished) {
        const Step result = step(scratch, error);
        if (result == Step::Trap) {
            return false;
        }
        if (result == Step::Finished) {
            scratch.finished = true;
        }
    }
    return true;
}

bool VM::evaluateEvents(Process& current, std::string& error) {
    if (m_module == nullptr || m_insideEvent || m_module->events.empty()) {
        return true;
    }
    m_insideEvent = true;

    for (std::size_t i = 0; i < m_module->events.size(); ++i) {
        const int conditionIndex = i < m_module->eventConditions.size()
                                       ? m_module->eventConditions[i]
                                       : -1;
        const int handlerIndex = m_module->events[i];
        bool triggered = false;

        if (conditionIndex >= 0) {
            Process scratch;
            const std::uint64_t scratchStack = kScratchStackBase + 1 * kStackStride;
            const std::uint64_t scratchArena = kScratchArenaBase + 1 * kArenaStride;
            startProcess(scratch,
                         &m_module->functions[static_cast<std::size_t>(conditionIndex)],
                         scratchStack, kStackStride, scratchArena);
            while (!scratch.finished) {
                const Step result = step(scratch, error);
                if (result == Step::Trap) {
                    m_insideEvent = false;
                    return false;
                }
                if (result == Step::Finished) {
                    scratch.finished = true;
                }
            }
            if (!scratch.stack.empty()) {
                triggered = scratch.stack.back().asInt() != 0;
            }
        }

        const bool wasTrue = m_eventWasTrue[i];
        m_eventWasTrue[i] = triggered;
        if (triggered && !wasTrue && handlerIndex >= 0) {
            Process scratch;
            const std::uint64_t scratchStack = kScratchStackBase + 0 * kStackStride;
            const std::uint64_t scratchArena = kScratchArenaBase + 0 * kArenaStride;
            startProcess(scratch, &m_module->functions[static_cast<std::size_t>(handlerIndex)],
                         scratchStack, kStackStride, scratchArena);
            while (!scratch.finished) {
                const Step result = step(scratch, error);
                if (result == Step::Trap) {
                    m_insideEvent = false;
                    return false;
                }
                if (result == Step::Finished) {
                    scratch.finished = true;
                }
            }
        }
    }

    (void)current;
    m_insideEvent = false;
    return true;
}

bool VM::trap(std::string& error, TrapKind kind, const std::string& detail) {
    error = trapKindName(kind);
    if (!detail.empty()) {
        error += ": " + detail;
    }
    return false;
}

} // namespace acvm

namespace acvm {

//===--- bridge for generated code ---------------------------------------===//
//
// The three operations the JIT is allowed. Each one mirrors an interpreter path exactly;
// if these disagree with VMStep.cpp the differential test reports it as a difference in
// program output, which is the point.

//  The layout generated code depends on: `frames` first in `Process`, and `FrameStackView`
//  two plain fields. `framesOffset()` proves the first half at run time -- if `frames` ever
//  moves, it returns something other than 0 and the caller falls back rather than writing the
//  frame stack at the wrong address.

std::size_t VM::JitBridge::framesOffset() {
    static const std::size_t offset = [] {
        Process probe;
        return static_cast<std::size_t>(
            reinterpret_cast<const char*>(&probe.frames) -
            reinterpret_cast<const char*>(&probe));
    }();
    return offset;
}

std::size_t VM::JitBridge::maxCallDepthOffset() {
    static const std::size_t offset = [] {
        //  A real object rather than a cast: `std::size_t` is not standard-layout over a
        //  member pointer, and the offset of a private member is only reachable from inside
        //  the class -- which this is.
        std::ostringstream sink;
        VM probe(sink, sink);
        return static_cast<std::size_t>(
            reinterpret_cast<const char*>(&probe.m_maxCallDepth) -
            reinterpret_cast<const char*>(&probe));
    }();
    return offset;
}

std::size_t VM::JitBridge::stackCommittedOffset() {
    static const std::size_t offset = [] {
        Process probe;
        return static_cast<std::size_t>(
            reinterpret_cast<const char*>(&probe.stackCommitted) -
            reinterpret_cast<const char*>(&probe));
    }();
    return offset;
}

std::size_t VM::JitBridge::stackBaseOffset() {
    static const std::size_t offset = [] {
        Process probe;
        return static_cast<std::size_t>(
            reinterpret_cast<const char*>(&probe.stackBase) -
            reinterpret_cast<const char*>(&probe));
    }();
    return offset;
}

std::size_t VM::JitBridge::stackLimitOffset() {
    static const std::size_t offset = [] {
        Process probe;
        return static_cast<std::size_t>(
            reinterpret_cast<const char*>(&probe.stackLimit) -
            reinterpret_cast<const char*>(&probe));
    }();
    return offset;
}

std::size_t VM::JitBridge::nativeStackFloorOffset() {
    // Not `offsetof`: `Process` is not standard-layout (it holds vectors and a unique_ptr), so
    // the cast through a probe object is the only way to get a number the compiler agrees with.
    static const std::size_t offset = [] {
        Process probe;
        return static_cast<std::size_t>(
            reinterpret_cast<const char*>(&probe.nativeStackFloor) -
            reinterpret_cast<const char*>(&probe));
    }();
    return offset;
}

std::size_t VM::JitBridge::stackTopOffset() {
    // Not `offsetof`: `Process` holds a `unique_ptr` and two `vector`s, so it is not
    // standard-layout and `offsetof` on it is only conditionally supported. Measuring a real
    // object is portable and costs one subtraction at start-up.
    static const std::size_t offset = [] {
        Process probe;
        return static_cast<std::size_t>(
            reinterpret_cast<const char*>(&probe.stackTop) -
            reinterpret_cast<const char*>(&probe));
    }();
    return offset;
}

void* VM::JitBridge::frameHost(VM& vm, std::uint64_t frameBase, std::uint64_t frameSize) {
    if (vm.m_memory == nullptr) {
        return nullptr;
    }
    // Every page the frame touches has to exist, not just the first and the last: the caller
    // zeroes the whole frame in one `memset`, and a hole in the middle faults the process
    // rather than trapping. Committing the ends and assuming the middle followed is what made
    // an 80 KB frame crash -- the loop costs nothing when the frame is one page, which is
    // every frame without a large local array.
    const std::uint64_t firstPage = frameBase >> kPageShift;
    std::uint8_t* page = vm.m_memory->get(firstPage, true);
    if (page == nullptr) {
        return nullptr;
    }
    if (frameSize != 0) {
        const std::uint64_t lastPage = (frameBase + frameSize - 1) >> kPageShift;
        for (std::uint64_t index = firstPage + 1; index <= lastPage; ++index) {
            if (vm.m_memory->get(index, true) == nullptr) {
                return nullptr;
            }
        }
    }
    //  The page budget is a separate answer from "the commit failed".
    //
    //  `get` hands out a scratch page once the 256 MB cap is hit rather than returning null, on
    //  the argument that the interpreter traps on `memoryExhausted()` before the substitution
    //  can matter. That argument does not hold here: the compiled call sequence *writes through*
    //  what this returns -- it zeroes the frame and then fills it with arguments -- and the body
    //  it jumps into addresses locals as `memory.base + frameBase + offset`, which is not the
    //  scratch page at all. The result was an access violation with no message, and it was
    //  reachable as soon as a program's stack limit was larger than the page budget.
    //
    //  Measured: a 32 KB frame 8 192 deep is 256 MB, which is exactly the cap; `--jit` exited
    //  with 0xC0000005 and printed nothing, while the interpreter said "the program touched
    //  more than 256 MB of memory".
    if (vm.m_memory->exhausted) {
        return nullptr;
    }
    if (vm.m_memory->contiguous()) {
        return reinterpret_cast<std::uint8_t*>(
                   static_cast<std::uintptr_t>(vm.m_memory->bias)) + frameBase;
    }
    return page + (frameBase & kPageMask);
}

bool VM::JitBridge::runBuiltin(VM& vm, void* process, int builtin, int operandType,
                              const std::int64_t* args, int argc, std::int64_t* out,
                              std::string* error) {
    auto& p = *static_cast<Process*>(process);

    //  Retag each argument the way the interpreter's own operand would have been tagged.
    //
    //  A compiled slot is eight bytes with no tag, so this cannot be a cast: an address
    //  tagged as integer reads back as the empty string (`readString` accepts `Addr` and
    //  `Ptr` only), and a double tagged as integer is a reinterpretation of its mantissa.
    //  Each builtin below states what its operands are; anything not listed does not reach
    //  here because `builtinEffect` refused it at compile time.
    const auto rawValue = [&](int index) -> Value {
        const std::int64_t raw = args[index];
        switch (static_cast<Builtin>(builtin)) {
        case Builtin::Free:
            return Value::fromPtr(static_cast<std::uint64_t>(raw));
        case Builtin::Ftoa: {
            double number = 0.0;
            std::memcpy(&number, &raw, sizeof(number));
            return Value::fromFloat(number);
        }
        case Builtin::Print:
        case Builtin::EPrint:
        case Builtin::Log:
        case Builtin::Assert:
            //  The operand is the one whose type the call site recorded. A string arrives
            //  as an `Addr`; a float's bits have to be put back together -- `assert(d > 0.0)`
            //  compiled to a raw slot would otherwise test the mantissa as an integer.
            //  `assert` was lowered after the output builtins and carries the memtype for
            //  the same reason they do: a compiled slot has no tag.
            if (operandType < 0) {
                return Value::fromAddr(static_cast<std::uint64_t>(raw));
            }
            if (vm.m_module != nullptr &&
                operandType < static_cast<int>(vm.m_module->memTypes.size())) {
                const MemType& type =
                    vm.m_module->memTypes[static_cast<std::size_t>(operandType)];
                if (type.isFloat()) {
                    double number = 0.0;
                    std::memcpy(&number, &raw, sizeof(number));
                    return Value::fromFloat(number);
                }
            }
            return Value::fromInt(static_cast<Int128>(raw));
        default:
            return Value::fromInt(static_cast<Int128>(raw));
        }
    };

    const std::size_t before = p.stack.size();
    for (int i = 0; i < argc; ++i) {
        p.stack.push_back(rawValue(i));
    }

    Instruction inst;
    inst.op = OpCode::Builtin;
    inst.a = builtin;
    inst.b = operandType;
    Step step = Step::Continue;
    if (!vm.executeBuiltin(p, inst, *error, step)) {
        //  A trap: leave the stack as the interpreter would, so a debugger attached at this
        //  point sees the operands the failing instruction was given.
        return false;
    }
    if (p.stack.size() > before) {
        //  A result, in the slot the first argument came from. Anything that yields instead
        //  (a read that finishes the process) does not produce one and is not lowered.
        if (out != nullptr) {
            //  Eight bytes, whatever the tag: an integer or an address is its value, a double
            //  is its bit pattern, because that is what a compiled slot holds and what the
            //  next instruction will treat it as.
            const Value result = p.stack.back();
            if (result.tag() == Value::Tag::Float) {
                const double number = result.asFloat();
                std::int64_t bits = 0;
                std::memcpy(&bits, &number, sizeof(bits));
                *out = bits;
            } else {
                *out = static_cast<std::int64_t>(result.asPtr());
            }
        }
        p.stack.pop_back();
    }
    return step == Step::Continue;
}

int VM::JitBridge::compareStringsAt(VM& vm, std::uint64_t leftAddress,
                                   std::uint64_t rightAddress) {
    //  The descriptors are already addresses, so the `Value` wraps them as `Addr` and
    //  `compareStrings` does the read it would do for the interpreter's own operands. Doing
    //  it this way rather than reimplementing the comparison keeps one definition of string
    //  ordering -- `Map<string, int>` sorts by exactly what `<=` means.
    const Value left = Value::fromPtr(leftAddress);
    const Value right = Value::fromPtr(rightAddress);
    return vm.compareStrings(left, right);
}

bool VM::JitBridge::loadSlot(VM& vm, std::uint64_t address, int typeIndex,
                             std::int64_t& out) {
    Value value;
    if (!vm.loadScalar(address, typeIndex, value)) {
        return false;
    }
    if (value.tag() == Value::Tag::Float) {
        return false;
    }
    // A pointer-typed load has to be read as a pointer: the payload is the same 64 bits,
    // but a Value tagged Ptr and one tagged Int are not interchangeable, and reading a
    // string's address as an integer gives a number that no longer works as an address.
    out = vm.memType(typeIndex).isPtr()
              ? static_cast<std::int64_t>(value.asPtr())
              : static_cast<std::int64_t>(value.asInt());
    return true;
}

bool VM::JitBridge::storeSlot(VM& vm, std::uint64_t address, int typeIndex,
                              std::int64_t value) {
    return vm.storeScalar(address, typeIndex,
                          vm.memType(typeIndex).isPtr()
                              ? Value::fromPtr(static_cast<std::uint64_t>(value))
                              : Value::fromInt(static_cast<Int128>(value)));
}

bool VM::JitBridge::loadThroughPointer(VM& vm, std::uint64_t address, int typeIndex,
                                       std::int64_t& out) {
    if (address == 0) {
        return false;
    }
    const MemType& type = vm.memType(typeIndex);
    if (type.isFloat() && type.bits == 64) {
        // The eight bytes of the value, not a number derived from it.
        //
        // This used to return false for every float -- a refusal, which the generated
        // code turns into a failure exit and the interpreter then re-runs from the
        // start of the function. Reading one `double` member therefore executed the
        // enclosing function twice, and the second run's output was appended to the
        // first: `union_check` printed 27 passes, then started over and printed 30.
        //
        // Copying matches `storeThroughPointer` and `callFromSlots`: a slot is eight
        // bytes and `bits == size * 8` means the bytes are the value.
        std::uint64_t raw = 0;
        if (!vm.readBytes(address, &raw, sizeof(raw))) {
            return false;
        }
        out = static_cast<std::int64_t>(raw);
        return true;
    }
    // The bytes, widened here rather than through `loadScalar`.
    //
    // `loadScalar` builds a `Value` -- a tag, a union and a branch on the tag -- then
    // this reads it back out. For a scalar of a known width that round trip is most of
    // the call: a byte load is a `readBytes` and a sign extension, and the `Value` in
    // between never carried anything else. The generated code calls this for every
    // string index and every struct field reached through a pointer.
    const unsigned bytes = type.size;
    if (bytes == 8) {
        std::uint64_t raw = 0;
        if (!vm.readBytes(address, &raw, sizeof(raw))) {
            return false;
        }
        out = static_cast<std::int64_t>(raw);
        return true;
    }
    if (bytes == 4) {
        std::uint32_t raw = 0;
        if (!vm.readBytes(address, &raw, sizeof(raw))) {
            return false;
        }
        out = type.isUnsigned ? static_cast<std::int64_t>(raw)
                              : static_cast<std::int64_t>(static_cast<std::int32_t>(raw));
        return true;
    }
    if (bytes == 2) {
        std::uint16_t raw = 0;
        if (!vm.readBytes(address, &raw, sizeof(raw))) {
            return false;
        }
        out = type.isUnsigned ? static_cast<std::int64_t>(raw)
                              : static_cast<std::int64_t>(static_cast<std::int16_t>(raw));
        return true;
    }
    if (bytes == 1) {
        std::uint8_t raw = 0;
        if (!vm.readBytes(address, &raw, sizeof(raw))) {
            return false;
        }
        out = type.isUnsigned ? static_cast<std::int64_t>(raw)
                              : static_cast<std::int64_t>(static_cast<std::int8_t>(raw));
        return true;
    }
    Value value;
    if (!vm.loadScalar(address, typeIndex, value)) {
        return false;
    }
    out = type.isPtr() ? static_cast<std::int64_t>(value.asPtr())
                       : static_cast<std::int64_t>(value.asInt());
    return true;
}

bool VM::JitBridge::storeThroughPointer(VM& vm, std::uint64_t address, int typeIndex,
                                        std::int64_t value) {
    if (address == 0) {
        return false;
    }
    const MemType& type = vm.memType(typeIndex);
    if (type.isFloat() && type.bits == 64) {
        // The caller passes the eight bytes of the value, not a number to convert.
        //
        // `storeScalar` reads a `Value` and calls `asFloat()`, which for an integer-tagged
        // value converts -- so routing a double through that path stores the *pattern read
        // as an integer* as a double. Assigning 1.0 to a union's double member then read
        // back as 4.6e18, which is the bit pattern of 1.0 reinterpreted.
        //
        // Writing the bytes directly is also what makes `bits == size * 8` and `isFloat`
        // interchangeable here: the two tiers agree because both copy, and neither
        // converts.
        return vm.writeBytes(address, &value, sizeof(value));
    }
    // Likewise the store: a scalar of a known width is its low `size` bytes, and
    // `storeScalar` would build a `Value` to decide that.
    if (type.isPtr() || type.isInteger()) {
        switch (type.size) {
        case 1: { const std::uint8_t v = static_cast<std::uint8_t>(value);
                  return vm.writeBytes(address, &v, sizeof(v)); }
        case 2: { const std::uint16_t v = static_cast<std::uint16_t>(value);
                  return vm.writeBytes(address, &v, sizeof(v)); }
        case 4: { const std::uint32_t v = static_cast<std::uint32_t>(value);
                  return vm.writeBytes(address, &v, sizeof(v)); }
        case 8: { return vm.writeBytes(address, &value, sizeof(value)); }
        default: break;
        }
    }
    return vm.storeScalar(address, typeIndex,
                          type.isPtr() ? Value::fromPtr(static_cast<std::uint64_t>(value))
                                       : Value::fromInt(static_cast<Int128>(value)));
}

bool VM::JitBridge::readRaw64(VM& vm, std::uint64_t address, std::int64_t& out) {
    std::uint64_t raw = 0;
    if (!vm.readBytes(address, &raw, sizeof(raw))) {
        return false;
    }
    out = static_cast<std::int64_t>(raw);
    return true;
}

bool VM::JitBridge::constantString(VM& vm, int index, std::int64_t& out) {
    // `prepare()` materialised every string literal once, at `kStringBase`, and nothing
    // ever moves or frees one -- the same property that makes pinning frame pages sound.
    // So this is a lookup rather than an allocation, and the address it returns stays
    // valid for the life of the process.
    //
    // The interpreter's CONST_STR pushes exactly this address, tagged as a pointer. Using
    // one helper for both is what keeps the compiled path from inventing its own notion of
    // where a literal lives, which is the mistake that made a compiled callee read an
    // empty string earlier.
    const std::size_t slot = static_cast<std::size_t>(index);
    if (index < 0 || slot >= vm.m_stringAddresses.size()) {
        return false;
    }
    out = static_cast<std::int64_t>(vm.m_stringAddresses[slot]);
    return true;
}

void VM::JitBridge::zeroThroughPointer(VM& vm, std::uint64_t address,
                                       std::uint64_t size) {
    // MEM_ZERO, verbatim: the null check lives in the generated code (so it can branch to
    // the trap exit) and this only writes. The interpreter ignores the result of
    // `zeroBytes` here too, because an address that fails to resolve was already caught by
    // the null check or is inside a page the process owns.
    vm.zeroBytes(address, static_cast<std::size_t>(size));
}

void VM::JitBridge::copyThroughPointers(VM& vm, std::uint64_t destination,
                                        std::uint64_t source, std::uint64_t size) {
    // MEM_COPY. Straight `readBytes`/`writeBytes` rather than `std::memcpy`: a VM address
    // is not a host pointer, and the page table has to be walked -- which is exactly the
    // thing that would go wrong if this reimplemented the copy instead of calling in.
    std::vector<std::uint8_t> buffer(static_cast<std::size_t>(size));
    if (!vm.readBytes(source, buffer.data(), buffer.size())) {
        return;
    }
    vm.writeBytes(destination, buffer.data(), buffer.size());
}

int VM::JitBridge::pinFramePages(VM& vm, std::uint64_t frameBase,
                                 std::uint64_t frameSize, void** out, int maxPages) {
    if (vm.m_memory == nullptr) {
        return 0;
    }
    const std::uint64_t firstPage = frameBase >> kPageShift;
    const std::uint64_t lastByte = frameBase + (frameSize == 0 ? 1 : frameSize) - 1;
    const std::uint64_t lastPage = lastByte >> kPageShift;
    const std::uint64_t count = lastPage - firstPage + 1;
    if (count > static_cast<std::uint64_t>(maxPages)) {
        return 0;
    }
    if (count <= 8) {
        PinnedPages& cached = vm.m_pinned;
        if (cached.base == frameBase && cached.size == frameSize && cached.count != 0) {
            for (std::uint64_t i = 0; i < count; ++i) {
                out[i] = cached.pages[i];
            }
            return static_cast<int>(count);
        }
        for (std::uint64_t i = 0; i < count; ++i) {
            std::uint8_t* page = vm.m_memory->get(firstPage + i, true);
            if (page == nullptr) {
                return 0;
            }
            out[i] = page;
            cached.pages[i] = page;
        }
        cached.base = frameBase;
        cached.size = frameSize;
        cached.count = static_cast<int>(count);
        return static_cast<int>(count);
    }
    for (std::uint64_t i = 0; i < count; ++i) {
        // `true`: a frame slot may be written before it is read, so the page has to exist.
        std::uint8_t* page = vm.m_memory->get(firstPage + i, true);
        if (page == nullptr) {
            return 0;
        }
        out[i] = page;
    }
    return static_cast<int>(count);
}

bool VM::JitBridge::callFromSlots(VM& vm, void* process, int functionIndex, int argc,
                                  const std::int64_t* args, std::uint32_t pointerMask,
                                  std::int64_t* out, std::string* error,
                                  std::uint64_t aggregateDestination) {
    auto& p = *static_cast<Process*>(process);
    if (vm.m_module == nullptr || functionIndex < 0 ||
        static_cast<std::size_t>(functionIndex) >= vm.m_module->functions.size()) {
        if (error != nullptr) {
            *error = "invalid call target";
        }
        return false;
    }
    const Function& callee = vm.m_module->functions[static_cast<std::size_t>(functionIndex)];

    //  An indirect call site cannot name the callee, so it cannot say which arguments need a
    //  pointer tag. Derive it here from the parameters, which is exactly where a direct call
    //  site gets its mask from -- so the two agree by construction rather than by convention.
    if (pointerMask == kDeriveMask) {
        pointerMask = 0;
        for (std::size_t i = 0; i < callee.params.size() && i < 8; ++i) {
            const ParamInfo& param = callee.params[i];
            const std::size_t memType = static_cast<std::size_t>(param.memType);
            const bool isPtr = param.memType >= 0 &&
                               memType < vm.m_module->memTypes.size() &&
                               vm.m_module->memTypes[memType].isPtr();
            if (param.aggregate || isPtr) {
                pointerMask |= 1u << i;
            }
        }
    }

    const std::uint64_t frameBase = p.stackTop;
    const std::uint64_t frameSize = std::max<std::uint64_t>(callee.frameSize, 8);
    const std::uint64_t previousTop = p.stackTop;
    if (p.frames.size() >= vm.maxCallDepth()) {
        if (error != nullptr) {
            *error = "call depth exceeded (" + std::to_string(vm.maxCallDepth()) +
                     " frames) in '" + callee.name + "' (unbounded recursion?)";
        }
        return false;
    }

    // Resolve the frame's page once, here, and use it for everything that follows.
    //
    // `zeroBytes` and `storeScalar` each look the page up for themselves -- correctly, because
    // neither knows it is writing a frame -- and this is three or four lookups of one page per
    // call. A frame that fits in a single page is the overwhelmingly common case (anything
    // without a large local array), and then the base address is a pointer the caller already
    // has to compute anyway.
    CallSetup setup;
    setup.frameBase = frameBase;
    // The caller's own native slot, so a compiled callee can deliver its result without going
    // through the interpreter's value stack. See the note on `CallSetup::resultSlot` for why
    // the callee also stops popping its own frame when this is set.
    //
    // Set even when the callee returns nothing. The two things it decides -- where the result
    // goes and who pops the frame -- have to agree, and tying both to `returnsValue` broke that
    // for `void` functions: the epilogue took the general path and popped, then this side
    // popped again, and the frame stack drained into `call depth exceeded`.
    setup.resultSlot = out;
    const std::uint64_t pageOffset = frameBase & kPageMask;
    if (pageOffset + frameSize <= kPageSize) {
        setup.firstPage = vm.m_memory->get(frameBase >> kPageShift, true);
    }
    if (setup.firstPage != nullptr) {
        std::memset(static_cast<std::uint8_t*>(setup.firstPage) + pageOffset, 0,
                    static_cast<std::size_t>(frameSize));
    } else if (!vm.zeroBytes(frameBase, frameSize)) {
        if (error != nullptr) {
            *error = "cannot allocate the frame of '" + callee.name + "'";
        }
        return false;
    }
    p.stackTop += frameSize;

    // A struct result is written by the callee through an address the caller supplies, and
    // the callee reads that address from offset 0 of its own frame. Written after the
    // zeroing, or it would be cleared with everything else.
    //
    // The interpreter's CALL writes the same thing at the same offset. This is the compiled
    // path's copy of that step -- the only part of the aggregate convention that needs the
    // frame's address, which is precisely what the caller does not have.
    if (aggregateDestination != 0) {
        vm.writeBytes(frameBase, &aggregateDestination, sizeof(aggregateDestination));
    }

    const auto framePointer = [&]() -> std::uint8_t* {
        return static_cast<std::uint8_t*>(setup.firstPage) + pageOffset;
    };
    for (int i = 0; i < argc && static_cast<std::size_t>(i) < callee.params.size(); ++i) {
        const ParamInfo& param = callee.params[static_cast<std::size_t>(i)];
        const std::int64_t raw = args[i];
        if (param.aggregate) {
            // The slot holds the address of the descriptor, so its bytes have to be copied
            // into the callee's frame -- storing the address leaves the callee reading an
            // empty string.
            std::uint8_t buffer[64];
            const std::uint64_t from = static_cast<std::uint64_t>(raw);
            if (param.size <= sizeof(buffer)) {
                vm.readBytes(from, buffer, param.size);
                vm.writeBytes(frameBase + param.offset, buffer, param.size);
            } else {
                std::vector<std::uint8_t> large(param.size);
                vm.readBytes(from, large.data(), param.size);
                vm.writeBytes(frameBase + param.offset, large.data(), param.size);
            }
        } else if (setup.firstPage != nullptr &&
                   static_cast<std::uint64_t>(param.offset) + param.size <= frameSize) {
            // A scalar in a frame that has one page: write the bytes straight in. `storeScalar`
            // would mask to the declared width and then copy, which for a type whose `bits`
            // and `size` agree is the same thing as writing the low `size` bytes.
            //
            // The low bytes are the value because this is little-endian. That is not a new
            // assumption: this whole path only runs from generated x86-64 code.
            const MemType& type = vm.memType(param.memType);
            const std::uint8_t* source = reinterpret_cast<const std::uint8_t*>(&raw);
            std::uint8_t* destination = framePointer() + param.offset;
            // A float is plain too, and has to be listed: the generated code hands
            // over the eight bytes of the value, while `storeScalar` converts
            // through `Value::asFloat()`. Omitting it here sent a `double` through
            // the converting path as if its bit pattern were an integer -- `maxOf` on
            // two doubles returned 4.886e18 for an input of 2.5, which is exactly the
            // pattern 2.5 reads as. Any `bits == size * 8` type is a byte copy.
            const bool plain = (type.kind == MemType::Kind::Int ||
                                type.kind == MemType::Kind::Bool ||
                                type.kind == MemType::Kind::Char ||
                                type.kind == MemType::Kind::Float) &&
                               (type.size == 1 || type.size == 2 || type.size == 4 ||
                                type.size == 8) &&
                               type.bits == type.size * 8;
            if (plain) {
                std::memcpy(destination, source, type.size);
            } else {
                const bool isPtr = (pointerMask & (1u << i)) != 0;
                const Value value = isPtr ? Value::fromPtr(static_cast<std::uint64_t>(raw))
                                          : Value::fromInt(static_cast<Int128>(raw));
                vm.storeScalar(frameBase + param.offset, param.memType, value);
            }
        } else {
            const bool isPtr = (pointerMask & (1u << i)) != 0;
            const Value value = isPtr ? Value::fromPtr(static_cast<std::uint64_t>(raw))
                                      : Value::fromInt(static_cast<Int128>(raw));
            vm.storeScalar(frameBase + param.offset, param.memType, value);
        }
    }

    // The frame base is where `stackTop` was before this frame grew, which is why it is
    // computed here rather than assumed from the callee's size alone.
    const std::uint64_t pushedBase = p.stackTop - frameSize;
    p.frames.push_back(Frame::of(&callee, pushedBase));

    // Whether the callee's own code delivered the result into `out`. Only a normal return
    // (`outcome == 1`) does: a bail (`outcome == 3`) stops somewhere in the body and the
    // interpreter finishes it, leaving the value on the value stack like any interpreted call.
    bool deliveredIntoSlot = false;
    if (JitFunction native = vm.m_jit.entryFor(*vm.m_module,
                                               static_cast<std::size_t>(functionIndex),
                                               vm.m_jitRefusal)) {
        // `setup` was built above, for this frame, and its page is the one the frame was
        // zeroed through.
        const std::int64_t outcome = native(&vm, &p, pushedBase, error, &setup);
        if (outcome == 0) {
            // Unwind what was set up, so the caller's failure path sees the stack it had.
            p.stackTop = previousTop;
            return false;
        }
        if (outcome == 1) {
            // Normal return: the value is already in the caller's slot, and the frame is
            // still on the frame stack because `emitReturn` left it for this side to pop --
            // only the caller can tell a normal return from a bail.
            deliveredIntoSlot = true;
            p.frames.pop_back();
            p.stackTop = previousTop;
            return true;
        }
        if (outcome == 3) {
            // The body stopped at an instruction only the interpreter can run. The frame is
            // still on the frame stack and its resume ip was written, so finish it here.
            const std::size_t baseDepth = p.frames.size();
            const std::size_t previousFloor = p.frameFloor;
            p.frameFloor = baseDepth;
            vm.m_floorDepth.fetch_add(1, std::memory_order_relaxed);
            while (p.frames.size() >= baseDepth && !p.finished) {
                const Step result = vm.step(p, *error);
                if (result == Step::Trap) {
                    p.frameFloor = previousFloor;
                    vm.m_floorDepth.fetch_sub(1, std::memory_order_relaxed);
                    p.stackTop = previousTop;
                    return false;
                }
                if (result == Step::Finished) {
                    break;
                }
            }
            p.frameFloor = previousFloor;
            vm.m_floorDepth.fetch_sub(1, std::memory_order_relaxed);
        }
    } else {
        const std::size_t baseDepth = p.frames.size();
        const std::size_t previousFloor = p.frameFloor;
        p.frameFloor = baseDepth;
        vm.m_floorDepth.fetch_add(1, std::memory_order_relaxed);
        while (p.frames.size() >= baseDepth && !p.finished) {
            const Step result = vm.step(p, *error);
            if (result == Step::Trap) {
                p.frameFloor = previousFloor;
                vm.m_floorDepth.fetch_sub(1, std::memory_order_relaxed);
                p.stackTop = previousTop;
                return false;
            }
            if (result == Step::Finished) {
                break;
            }
        }
        p.frameFloor = previousFloor;
        vm.m_floorDepth.fetch_sub(1, std::memory_order_relaxed);
    }

    // The callee's epilogue left its result on the value stack, whichever way it ran. Move it
    // into the caller's native slot: the caller's expression stack shrinks by `argc` and grows
    // by one, and `out` is the slot where the first argument was, so nothing has to move.
    //
    // Only when the callee was interpreted. A compiled callee already wrote `out` through the
    // `CallSetup::resultSlot` this function handed it, and reading the value stack here would
    // find whatever that body left there -- nothing, for a function that returned through the
    // slot.
    //
    // The value is moved by type, not always as an integer. `asInt()` on a `double` result
    // yields the bit pattern, which the caller then treats as the number: `2.5` printed as
    // `1e-323`. The compiled path has always tagged this (`kind == 2` in `emitReturn`); this
    // was the interpreter path's copy of the same rule, and it did not.
    if (callee.returnsValue && !deliveredIntoSlot) {
        if (p.stack.empty()) {
            if (error != nullptr) {
                *error = "missing return value in '" + callee.name + "'";
            }
            p.stackTop = previousTop;
            return false;
        }
        const Value result = p.stack.back();
        p.stack.pop_back();
        const bool isFloatResult =
            callee.returnMemType >= 0 &&
            static_cast<std::size_t>(callee.returnMemType) < vm.m_module->memTypes.size() &&
            vm.m_module->memTypes[static_cast<std::size_t>(callee.returnMemType)].isFloat();
        if (isFloatResult) {
            const double number = result.asFloat();
            std::memcpy(out, &number, sizeof(number));
        } else {
            *out = static_cast<std::int64_t>(result.asInt());
        }
    }
    return true;
}



int VM::JitBridge::safePoint(VM& vm, void* process, std::uint64_t nextIp,
                             std::string* error) {
    auto& p = *static_cast<Process*>(process);
    if (!p.frames.empty()) {
        // The interpreter resumes at the *next* instruction, because its own SAFE_POINT
        // handler has already advanced past itself when it writes ip back.
        p.frames.back().ip = static_cast<std::size_t>(nextIp);
    }

    // The event phase is unconditional, exactly as it is for the interpreter. Doing it
    // only at a yield made a compiled function miss every safe point it could not yield
    // at -- which is all of them in a single-process program -- so an `event` condition
    // saw a different history depending on whether `--jit` was on.
    if (error != nullptr) {
        if (!vm.evaluateEvents(p, *error)) {
            return 2;
        }
    }

    // Nothing to switch to, so nothing to yield for. This is what keeps a single-process
    // program at full speed while still letting a scheduler with several processes run.
    if (vm.m_processes.size() <= 1) {
        return 0;
    }
    return 1;
}

void VM::JitBridge::bailToInterpreter(void* process, std::uint64_t ip) {
    auto& p = *static_cast<Process*>(process);
    if (!p.frames.empty()) {
        p.frames.back().ip = static_cast<std::size_t>(ip);
    }
}

bool VM::JitBridge::consumeBudget(VM& vm, std::uint64_t amount) {
    if (vm.m_budget <= amount) {
        vm.m_budget = 0;
        return true;
    }
    vm.m_budget -= amount;
    return false;
}


void VM::JitBridge::returnToCaller(void* process, bool hasResult, std::int64_t result,
                                   int kind) {
    auto& p = *static_cast<Process*>(process);
    if (p.frames.empty()) {
        return;
    }
    const std::uint64_t callerBase = p.frames.back().base;
    p.frames.pop_back();
    p.stackTop = callerBase;
    if (hasResult) {
        // Tagged by what the value is, not by how it is stored. An untagged double is
        // indistinguishable from an integer here, and a caller that reads it as one
        // converts the bit pattern into a number.
        if (kind == 2) {
            double number = 0.0;
            std::memcpy(&number, &result, sizeof(number));
            p.stack.push_back(Value::fromFloat(number));
        } else if (kind == 1) {
            p.stack.push_back(Value::fromPtr(static_cast<std::uint64_t>(result)));
        } else {
            p.stack.push_back(Value::fromInt(static_cast<Int128>(result)));
        }
    }
}

} // namespace acvm

namespace acvm {

std::uint64_t VM::jitEntryCount(std::size_t functionIndex) const {
    const std::uint64_t* counter = m_jit.counterSlot(functionIndex);
    return counter != nullptr ? *counter : 0;
}

} // namespace acvm
