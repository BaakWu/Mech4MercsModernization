// Pattern scanning and small inline detours for the unpacked 3.1c image.
//
// Every patch site is located by a byte pattern that was verified to be
// unique in the supported 51.03.01.0030 build. If a pattern is missing or not
// unique, nothing is patched and the feature stays off.
#include "hook.h"

#include <tlhelp32.h>

#include <cstdlib>
#include <cstring>

namespace mw4hook {
namespace {

bool ParsePattern(const char* text, unsigned char* bytes, bool* mask, size_t* len) {
    size_t n = 0;
    for (const char* p = text; *p;) {
        while (*p == ' ') {
            ++p;
        }
        if (!*p) {
            break;
        }
        if (n >= 128) {
            return false;
        }
        if (p[0] == '?' && p[1] == '?') {
            mask[n] = false;
            bytes[n++] = 0;
            p += 2;
            continue;
        }
        char hex[3] = {p[0], p[1], 0};
        bytes[n] = static_cast<unsigned char>(strtoul(hex, nullptr, 16));
        mask[n++] = true;
        p += 2;
    }
    *len = n;
    return n > 0;
}

bool TextSection(unsigned char** start, size_t* size) {
    auto* base = reinterpret_cast<unsigned char*>(GetModuleHandleW(nullptr));
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
    auto* section = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++section) {
        if (section->Characteristics & IMAGE_SCN_MEM_EXECUTE) {
            *start = base + section->VirtualAddress;
            *size = section->Misc.VirtualSize;
            return true;
        }
    }
    return false;
}

}  // namespace

unsigned char* FindUnique(const char* name, const char* pattern) {
    unsigned char bytes[128];
    bool mask[128];
    size_t len = 0;
    unsigned char* start = nullptr;
    size_t size = 0;
    if (!ParsePattern(pattern, bytes, mask, &len) || !TextSection(&start, &size)) {
        return nullptr;
    }
    unsigned char* found = nullptr;
    int count = 0;
    __try {
        for (size_t i = 0; i + len <= size; ++i) {
            if (start[i] != bytes[0]) {
                continue;
            }
            size_t j = 1;
            while (j < len && (!mask[j] || start[i + j] == bytes[j])) {
                ++j;
            }
            if (j == len) {
                found = start + i;
                if (++count > 1) {
                    break;
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
    if (count != 1) {
        Log("pattern %s: %d match(es); feature disabled\n", name, count);
        return nullptr;
    }
    Log("pattern %s at %p\n", name, found);
    return found;
}

// Suspends every other thread in the process so a multi-byte code edit can
// never race an instruction fetch. The caller must only do process-local,
// lock-free work (VirtualProtect/memcpy/FlushInstructionCache) while it is
// active. If a thread cannot be opened/suspended, no threads stay suspended.
class SuspendedThreads {
public:
    SuspendedThreads() = default;
    ~SuspendedThreads() { Resume(); }
    SuspendedThreads(const SuspendedThreads&) = delete;
    SuspendedThreads& operator=(const SuspendedThreads&) = delete;

    bool Suspend(void* avoid_address, size_t avoid_size) {
        const DWORD self = GetCurrentProcessId();
        const DWORD self_tid = GetCurrentThreadId();
        HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snapshot == INVALID_HANDLE_VALUE) {
            return false;
        }
        THREADENTRY32 entry{};
        entry.dwSize = sizeof(entry);
        bool ok = true;
        if (Thread32First(snapshot, &entry)) {
            do {
                if (entry.th32OwnerProcessID != self || entry.th32ThreadID == self_tid) {
                    continue;
                }
                HANDLE thread = OpenThread(
                    THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION,
                    FALSE, entry.th32ThreadID);
                if (!thread) {
                    continue;  // a thread that exited during the snapshot
                }
                if (SuspendThread(thread) == static_cast<DWORD>(-1)) {
                    CloseHandle(thread);
                    continue;
                }
                CONTEXT context{};
                context.ContextFlags = CONTEXT_CONTROL;
                const bool have_context = GetThreadContext(thread, &context) != FALSE;
                if (have_context && avoid_address &&
                    context.Eip >= reinterpret_cast<uintptr_t>(avoid_address) &&
                    context.Eip < reinterpret_cast<uintptr_t>(avoid_address) + avoid_size) {
                    ResumeThread(thread);
                    CloseHandle(thread);
                    ok = false;
                    break;
                }
                if (count_ >= kMaxThreads) {
                    ResumeThread(thread);
                    CloseHandle(thread);
                    ok = false;
                    break;
                }
                threads_[count_++] = thread;
            } while (Thread32Next(snapshot, &entry));
        }
        CloseHandle(snapshot);
        if (!ok) {
            Resume();
        }
        return ok;
    }

    void Resume() {
        while (count_ > 0) {
            HANDLE thread = threads_[--count_];
            ResumeThread(thread);
            CloseHandle(thread);
        }
    }

private:
    static constexpr int kMaxThreads = 512;
    HANDLE threads_[kMaxThreads] = {};
    int count_ = 0;
};

// Replaces |size| bytes at |address|. With all other threads suspended the
// page is made writable (not executable-writable) for the copy and restored
// afterwards, so no RWX page is created and no thread can observe a torn
// instruction. If suspension cannot be used, small edits fall back to an
// atomic 64-bit exchange on a briefly-RWX page.
bool PatchBytes(void* address, const void* data, size_t size) {
    if (!address || !data || size == 0) {
        return false;
    }
    for (int attempt = 0; attempt < 20; ++attempt) {
        SuspendedThreads suspended;
        if (!suspended.Suspend(address, size)) {
            if (attempt < 19) {
                Sleep(1);
                continue;
            }
            break;
        }
        DWORD old = 0;
        if (!VirtualProtect(address, size, PAGE_READWRITE, &old)) {
            return false;
        }
        memcpy(address, data, size);
        VirtualProtect(address, size, old, &old);
        FlushInstructionCache(GetCurrentProcess(), address, size);
        return true;
    }
    if (size <= 8) {
        DWORD old = 0;
        if (!VirtualProtect(address, 8, PAGE_EXECUTE_READWRITE, &old)) {
            return false;
        }
        unsigned char patch[8];
        memcpy(patch, address, 8);
        memcpy(patch, data, size);
        LONGLONG replacement;
        memcpy(&replacement, patch, 8);
        LONGLONG original = *reinterpret_cast<volatile LONGLONG*>(address);
        for (int attempt = 0; attempt < 64; ++attempt) {
            const LONGLONG previous = InterlockedCompareExchange64(
                reinterpret_cast<volatile LONGLONG*>(address), replacement, original);
            if (previous == original) {
                VirtualProtect(address, 8, old, &old);
                FlushInstructionCache(GetCurrentProcess(), address, 8);
                return true;
            }
            original = previous;
            memcpy(patch, &original, 8);
            memcpy(patch, data, size);
            memcpy(&replacement, patch, 8);
        }
        VirtualProtect(address, 8, old, &old);
        return false;
    }
    DWORD old = 0;
    if (!VirtualProtect(address, size, PAGE_EXECUTE_READWRITE, &old)) {
        return false;
    }
    memcpy(address, data, size);
    VirtualProtect(address, size, old, &old);
    FlushInstructionCache(GetCurrentProcess(), address, size);
    return true;
}

bool WriteCode(void* address, const void* data, size_t size) {
    return PatchBytes(address, data, size);
}

// Replace the first |stolen| bytes of |target| with a jump to |hook|. The
// stolen instructions must be position independent (callers pass patterns
// that guarantee this). Returns a trampoline that runs them and continues at
// target + stolen. The trampoline is written read-write and then made RX;
// the target is patched under suspended threads.
void* InstallDetour(unsigned char* target, size_t stolen, void* hook, void** trampoline_out) {
    if (!target || !hook || !trampoline_out || stolen < 5 || stolen > 16) {
        return nullptr;
    }
    unsigned char original[8];
    memcpy(original, target, sizeof(original));
    auto* trampoline = static_cast<unsigned char*>(
        VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!trampoline) {
        return nullptr;
    }
    memcpy(trampoline, target, stolen);
    trampoline[stolen] = 0xE9;
    *reinterpret_cast<LONG*>(trampoline + stolen + 1) =
        static_cast<LONG>((target + stolen) - (trampoline + stolen + 5));
    DWORD old = 0;
    if (!VirtualProtect(trampoline, 64, PAGE_EXECUTE_READ, &old)) {
        VirtualFree(trampoline, 0, MEM_RELEASE);
        return nullptr;
    }
    FlushInstructionCache(GetCurrentProcess(), trampoline, 64);

    unsigned char patch[8];
    memcpy(patch, original, sizeof(patch));
    patch[0] = 0xE9;
    *reinterpret_cast<LONG*>(patch + 1) =
        static_cast<LONG>(static_cast<unsigned char*>(hook) - (target + 5));

    // Publish before the jump goes live; another thread may call through the
    // hook as soon as the target bytes change.
    *reinterpret_cast<void* volatile*>(trampoline_out) = trampoline;
    MemoryBarrier();

    bool patched = false;
    for (int attempt = 0; attempt < 20 && !patched; ++attempt) {
        SuspendedThreads suspended;
        if (suspended.Suspend(target, 8)) {
            if (memcmp(target, original, sizeof(original)) != 0) {
                break;  // changed underneath us
            }
            DWORD target_old = 0;
            if (!VirtualProtect(target, 8, PAGE_READWRITE, &target_old)) {
                break;
            }
            memcpy(target, patch, 8);
            VirtualProtect(target, 8, target_old, &target_old);
            FlushInstructionCache(GetCurrentProcess(), target, 8);
            patched = true;
            break;
        }
        Sleep(1);
    }
    if (!patched) {
        // Fallback: atomic 8-byte exchange on a briefly executable-writable
        // page, only if the target still has the snapshot we trampolined.
        const LONGLONG snapshot = *reinterpret_cast<const LONGLONG*>(original);
        LONGLONG replacement;
        memcpy(&replacement, patch, 8);
        DWORD target_old = 0;
        if (VirtualProtect(target, 8, PAGE_EXECUTE_READWRITE, &target_old)) {
            const LONGLONG previous = InterlockedCompareExchange64(
                reinterpret_cast<volatile LONGLONG*>(target), replacement, snapshot);
            VirtualProtect(target, 8, target_old, &target_old);
            if (previous == snapshot) {
                FlushInstructionCache(GetCurrentProcess(), target, 8);
                patched = true;
            }
        }
    }
    if (!patched) {
        *reinterpret_cast<void* volatile*>(trampoline_out) = nullptr;
        VirtualFree(trampoline, 0, MEM_RELEASE);
        return nullptr;
    }
    return trampoline;
}

}  // namespace mw4hook
