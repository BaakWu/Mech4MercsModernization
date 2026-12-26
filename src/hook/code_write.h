#pragma once
#include <windows.h>
#include <tlhelp32.h>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace mw4code {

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
        bool ok = Thread32First(snapshot, &entry) != FALSE;
        if (ok) {
            do {
                if (entry.th32OwnerProcessID != self || entry.th32ThreadID == self_tid) {
                    continue;
                }
                HANDLE thread = OpenThread(
                    THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION,
                    FALSE, entry.th32ThreadID);
                if (!thread) {
                    if (GetLastError() == ERROR_INVALID_PARAMETER) {
                        continue;  // exited since the snapshot
                    }
                    ok = false;
                    break;
                }
                if (GetProcessIdOfThread(thread) != self ||
                    SuspendThread(thread) == static_cast<DWORD>(-1)) {
                    CloseHandle(thread);
                    ok = false;
                    break;
                }
                CONTEXT context{};
                context.ContextFlags = CONTEXT_CONTROL;
                const bool have_context = GetThreadContext(thread, &context) != FALSE;
                if (!have_context || (avoid_address &&
                    context.Eip >= reinterpret_cast<uintptr_t>(avoid_address) &&
                    context.Eip < reinterpret_cast<uintptr_t>(avoid_address) + avoid_size)) {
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
            if (ok && GetLastError() != ERROR_NO_MORE_FILES) {
                ok = false;
            }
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

// Both proxies and the HUD worker must take the same lock before suspending
// any other thread. A static lock in this header would be separate per DLL.
inline bool Write(void* address, const void* data, size_t size, const void* expected = nullptr) {
    if (!address || !data || !size) return false;
    wchar_t name[64];
    swprintf_s(name, L"Local\\MW4Hook-Code-%lu", GetCurrentProcessId());
    HANDLE mutex = CreateMutexW(nullptr, FALSE, name);
    if (!mutex) return false;
    const DWORD wait = WaitForSingleObject(mutex, 2000);
    bool written = false;
    if (wait == WAIT_OBJECT_0) {
        for (int attempt = 0; attempt < 20; ++attempt) {
            SuspendedThreads suspended;
            if (!suspended.Suspend(address, size)) {
                Sleep(1);
                continue;
            }
            if (expected && memcmp(address, expected, size) != 0) break;
            DWORD old = 0;
            if (!VirtualProtect(address, size, PAGE_READWRITE, &old)) break;
            memcpy(address, data, size);
            VirtualProtect(address, size, old, &old);
            FlushInstructionCache(GetCurrentProcess(), address, size);
            written = true;
            break;
        }
    }
    if (wait == WAIT_OBJECT_0 || wait == WAIT_ABANDONED) ReleaseMutex(mutex);
    CloseHandle(mutex);
    return written;
}

}  // namespace mw4code
