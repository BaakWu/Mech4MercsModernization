// GameOS error reporting (issue #47).
//
// 1. Null current heap. `operator new` in 3.1c (0x0040F3E0) is
//    gos_Malloc(size, -1): -1 means "the current heap", the top of the heap
//    stack that gos_PushCurrentHeap / gos_PopCurrentHeap (0x006FB3C0 /
//    0x006FB400) maintain. The bottom of that stack is null, and gos_Malloc
//    (0x006FA790) checks a 0 heap argument (it substitutes "Client Default")
//    but not the -1 substitution:
//
//      006FAA11  mov eax,[ebp+0C]          ; heap argument
//      006FAA14  cmp eax,-1
//      006FAA17  jne 006FAA24
//      006FAA19  mov edx,[0123123C]        ; current heap (may be null)
//      006FAA1F  mov [ebp+0C],edx
//      006FAA22  jmp 006FAA30              ; <- no null check
//      006FAA24  cmp eax,edi               ; edi = 0
//      006FAA26  jne 006FAA30
//      006FAA28  mov eax,[01231240]        ; "Client Default" heap
//      006FAA2D  mov [ebp+0C],eax
//      006FAA30  ...                       ; 006FABAA: mov cl,[heap+94h]
//
//    A `new` while no heap is pushed then faults at 0x006FABAA reading
//    [0+94h]. GameOS' error handler does exactly that when an error is
//    raised outside a pushed scope: its "GetProcessorDetails" step allocates
//    a 12-byte object, faults, and the player sees "Nested exception! -
//    Cause: 'GetProcessorDetails' ... at 0x6fabaa" instead of the real error.
//    The patch loads the current heap into eax and falls through to the
//    existing heap == 0 test, so a null current heap uses the default heap
//    (bytes 8B 15 <cur> 89 55 0C EB 0C -> A1 <cur> 89 45 0C 90 90 90). Only
//    a call that would have faulted changes; a block's header records its
//    heap, so freeing it is unchanged. [gameos] heap_fallback=0 turns it off.
//
// 2. The first error is kept. GameOS' error handler (0x006FF600,
//    __stdcall (flags, text)) receives the message of every STOP / assert /
//    exception. The hook writes it to mw4hook-<pid>.log before the dialog,
//    so the original error survives even if the handler itself fails.
#include "hook.h"

#include <cstring>
#include <intrin.h>

namespace mw4hook {
namespace {

using ErrorHandler_t = int(__stdcall*)(int flags, const char* text);
ErrorHandler_t g_error_handler = nullptr;  // trampoline
volatile LONG g_errors = 0;

// GameOS sends its non-fatal warnings through the same handler (flags 0x182,
// the same as a STOP from a failed DirectX call; DirectInput warnings repeat
// every frame), so each distinct text is logged once.
constexpr int kSeen = 256;
DWORD g_seen[kSeen];
volatile LONG g_seen_count = 0;

bool FirstTime(const char* text) {
    DWORD hash = 2166136261u;  // FNV-1a
    __try {
        for (const char* p = text; p && *p; ++p) {
            hash = (hash ^ static_cast<unsigned char>(*p)) * 16777619u;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    const LONG count = g_seen_count < kSeen ? g_seen_count : kSeen;
    for (LONG i = 0; i < count; ++i) {
        if (g_seen[i] == hash) {
            return false;
        }
    }
    const LONG slot = InterlockedIncrement(&g_seen_count) - 1;
    if (slot < kSeen) {
        g_seen[slot] = hash;
    }
    return true;
}

int __stdcall Hook_ErrorHandler(int flags, const char* text) {
    const LONG n = InterlockedIncrement(&g_errors);
    if (!FirstTime(text)) {
        return g_error_handler(flags, text);
    }
    char line[1200];
    size_t len = 0;
    __try {
        for (const char* p = text; p && *p && len + 1 < sizeof(line); ++p) {
            char c = *p;
            if (c == '\r') {
                continue;
            }
            if (c == '\n') {
                if (len + 3 >= sizeof(line)) {
                    break;
                }
                line[len++] = ' ';
                line[len++] = '|';
                c = ' ';
            }
            line[len++] = c;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    line[len] = '\0';
    Log("gameos: error #%ld (flags 0x%X): %s\n", n, static_cast<unsigned>(flags), line);
    if (GetConfig().debug_script_diag && (flags & 0x200)) {
        LogScriptState("error");
    }
    return g_error_handler(flags, text);
}

// Diagnostic ([debug] script_diag=1): at a GameOS script error (and at each
// MechBay_main.script load), log the gosScript parser state (source pointer,
// line number, current file) and the registered $$ variable entries that
// match the callback handlers the scripts use. 3.1c has no ASLR: image base
// 0x400000, and the globals below are the ones read by gosScript's parser
// (see the 3.1c disassembly around 0x6CC780 and 0x6CE32E).
namespace {
template <typename T>
T ReadVa(uintptr_t va, T fallback) {
    T value = fallback;
    __try {
        value = *reinterpret_cast<const T*>(va);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        value = fallback;
    }
    return value;
}

// Copy bytes from |ptr| into |out| as printable text with escapes.
void SafeText(const void* ptr, size_t max, char* out, size_t out_size, bool stop_nul) {
    if (!out || out_size < 2) {
        return;
    }
    out[0] = '\0';
    if (!ptr) {
        return;
    }
    __try {
        const unsigned char* p = static_cast<const unsigned char*>(ptr);
        size_t n = 0;
        for (size_t i = 0; i < max && n + 5 < out_size; ++i) {
            const unsigned char c = p[i];
            if (stop_nul && c == 0) {
                break;
            }
            if (c == '\r') {
                out[n++] = '\\';
                out[n++] = 'r';
            } else if (c == '\n') {
                out[n++] = '\\';
                out[n++] = 'n';
            } else if (c == '\t') {
                out[n++] = '\\';
                out[n++] = 't';
            } else if (c >= 0x20 && c < 0x7f) {
                out[n++] = static_cast<char>(c);
            } else {
                static const char hex[] = "0123456789abcdef";
                out[n++] = '\\';
                out[n++] = 'x';
                out[n++] = hex[c >> 4];
                out[n++] = hex[c & 15];
            }
        }
        out[n] = '\0';
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out[0] = '\0';
    }
}

bool ContainsNoCase(const char* text, const char* needle) {
    if (!text || !needle) {
        return false;
    }
    const size_t n = strlen(needle);
    for (const char* p = text; *p; ++p) {
        if (_strnicmp(p, needle, n) == 0) {
            return true;
        }
    }
    return false;
}
}  // namespace
}  // namespace

void LogScriptLocation(const char* where) {
    const uintptr_t base = 0x00400000;
    const char* ptr = ReadVa<const char*>(base + 0x0E11BB0, nullptr);
    const char* file = ReadVa<const char*>(base + 0x0E11BB4, nullptr);
    const unsigned line = ReadVa<unsigned>(base + 0x0E11BBC, 0);
    const void* script = ReadVa<const void*>(base + 0x0E11BC0, nullptr);
    const void* list = ReadVa<const void*>(base + 0x0E11C44, nullptr);
    char fileName[160] = {};
    SafeText(file, 120, fileName, sizeof(fileName), true);
    char at[140] = {};
    SafeText(ptr, 100, at, sizeof(at), true);
    Log("scriptdiag[%s]: file=%p(%s) line=%u script=%p list=%p ptr=%p at=%s\n",
        where, static_cast<const void*>(file), fileName, line, script, list,
        static_cast<const void*>(ptr), at);
}

void LogScriptState(const char* where) {
    const uintptr_t base = 0x00400000;
    const char* ptr = ReadVa<const char*>(base + 0x0E11BB0, nullptr);
    const char* file = ReadVa<const char*>(base + 0x0E11BB4, nullptr);
    const void* maybe_line = ReadVa<const void*>(base + 0x0E11BB8, nullptr);
    const unsigned line = ReadVa<unsigned>(base + 0x0E11BBC, 0);
    const void* script = ReadVa<const void*>(base + 0x0E11BC0, nullptr);
    const void* script2 = ReadVa<const void*>(base + 0x0E11BC4, nullptr);
    const void* var = ReadVa<const void*>(base + 0x0E11BA8, nullptr);
    const void* list = ReadVa<const void*>(base + 0x0E11C44, nullptr);

    char fileName[160] = {};
    SafeText(file, 120, fileName, sizeof(fileName), true);
    char around[260] = {};
    SafeText(ptr ? ptr - 24 : nullptr, 140, around, sizeof(around), false);
    char at[140] = {};
    SafeText(ptr, 100, at, sizeof(at), true);
    Log("scriptdiag[%s]: ptr=%p file=%p(%s) bb8=%p line=%u script=%p,%p var=%p list=%p\n",
        where, static_cast<const void*>(ptr), static_cast<const void*>(file), fileName,
        maybe_line, line, script, script2, var, list);
    Log("scriptdiag[%s]: at=%s\n", where, at);
    Log("scriptdiag[%s]: around=%s\n", where, around);

    if (!list) {
        Log("scriptdiag[%s]: no $$ variable list\n", where);
        return;
    }
    const bool dump_all = where && strcmp(where, "error") == 0;
    size_t entries = 0;
    size_t matches = 0;
    const unsigned char* e = static_cast<const unsigned char*>(list);
    for (size_t i = 0; i < 8192 && e; ++i) {
        ++entries;
        const void* next = nullptr;
        unsigned char len = 0;
        unsigned char type = 0;
        unsigned short word = 0;
        const void* mod = nullptr;
        const void* value = nullptr;
        __try {
            next = *reinterpret_cast<const void* const*>(e);
            len = e[4];
            type = e[5];
            word = *reinterpret_cast<const unsigned short*>(e + 6);
            mod = *reinterpret_cast<const void* const*>(e + 8);
            value = *reinterpret_cast<const void* const*>(e + 0xc);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            Log("scriptdiag[%s]: list read failed at entry %zu ptr=%p\n", where, i,
                static_cast<const void*>(e));
            break;
        }
        char name[72] = {};
        SafeText(e + 0x10, 48, name, sizeof(name), true);
        if (dump_all || ContainsNoCase(name, "callbackhandler") || i < 4) {
            Log("scriptdiag[%s]: $$[%zu] ptr=%p next=%p len=%u type=0x%02X word=0x%04X mod=%p val=%p name=%s\n",
                where, i, static_cast<const void*>(e), next, len, type, word, mod, value, name);
        }
        if (ContainsNoCase(name, "ml_callbackhandler")) {
            ++matches;
        }
        if (!next) {
            break;
        }
        e = static_cast<const unsigned char*>(next);
    }
    Log("scriptdiag[%s]: $$ list entries=%zu ml_callbackhandler=%zu\n", where, entries, matches);
}

namespace {

bool PatchNullCurrentHeap() {
    unsigned char* site = FindUnique(
        "gos_malloc_current_heap",
        "8B 45 0C 83 F8 FF 75 0B 8B 15 ?? ?? ?? ?? 89 55 0C EB 0C 3B C7 75 08 A1 ?? ?? ?? ?? "
        "89 45 0C");
    if (!site) {
        return false;
    }
    unsigned char code[11] = {0xA1, 0, 0, 0, 0, 0x89, 0x45, 0x0C, 0x90, 0x90, 0x90};
    memcpy(code + 1, site + 10, 4);  // address of the current-heap global
    return WriteCode(site + 8, code, sizeof(code));
}

using Unregister_t = void(__stdcall*)(const char*, int);
Unregister_t g_unregister_a = nullptr;
Unregister_t g_unregister_b = nullptr;

void __stdcall Hook_UnregisterA(const char* name, int mod) {
    if (GetConfig().debug_script_diag) {
        Log("scriptdiag: unregisterA name=%s mod=%d ret=%p\n", name ? name : "?", mod,
            _ReturnAddress());
        LogScriptLocation("unregisterA");
    }
    if (g_unregister_a) {
        g_unregister_a(name, mod);
    }
}

void __stdcall Hook_UnregisterB(const char* name, int mod) {
    if (GetConfig().debug_script_diag) {
        Log("scriptdiag: unregisterB name=%s mod=%d ret=%p\n", name ? name : "?", mod,
            _ReturnAddress());
        LogScriptLocation("unregisterB");
    }
    if (g_unregister_b) {
        g_unregister_b(name, mod);
    }
}

bool g_installed = false;

}  // namespace

bool InstallGameOsHooks() {
    if (g_installed) {
        return true;
    }
    unsigned char* handler = FindUnique(
        "gos_error_handler",
        "55 8B EC 81 EC E0 01 00 00 A0 ?? ?? ?? ?? 53 56 57 84 C0 C7 45 D8 00 00 00 00 0F 85");
    if (!handler) {
        return false;  // not unpacked yet (or not this build); retry
    }
    g_installed = true;
    // push ebp; mov ebp,esp; sub esp,1E0h: 9 bytes, position independent.
    InstallDetour(handler, 9, reinterpret_cast<void*>(&Hook_ErrorHandler),
                  reinterpret_cast<void**>(&g_error_handler));
    Log("gameos: error text logging %s\n", g_error_handler ? "ok" : "FAILED");
    if (GetConfig().gameos_heap_fallback) {
        const bool ok = PatchNullCurrentHeap();
        Log("gameos: null current heap -> default heap %s\n", ok ? "ok" : "not patched");
    } else {
        Log("gameos: heap fallback off ([gameos] heap_fallback=0)\n");
    }
    if (GetConfig().debug_script_diag) {
        auto* unreg_a = FindUnique("script_unregister_a",
            "55 8B EC 81 EC 00 01 00 00 53 56 57 83 C9 FF BF ?? ?? ?? ?? "
            "33 C0 F2 AE F7 D1 2B F9 8D 95 00 FF FF FF 8B C1 8B F7");
        auto* unreg_b = FindUnique("script_unregister_b",
            "81 EC 00 01 00 00 83 C9 FF 33 C0 8D 54 24 00 53 55 56 57 "
            "BF ?? ?? ?? ?? F2 AE F7 D1 2B F9 8B C1 8B F7 C1 E9 02 8B FA");
        const bool ok_a = unreg_a && InstallDetour(unreg_a, 9,
            reinterpret_cast<void*>(&Hook_UnregisterA), reinterpret_cast<void**>(&g_unregister_a));
        const bool ok_b = unreg_b && InstallDetour(unreg_b, 6,
            reinterpret_cast<void*>(&Hook_UnregisterB), reinterpret_cast<void**>(&g_unregister_b));
        Log("scriptdiag: unregister hooks %s / %s\n", ok_a ? "ok" : "failed",
            ok_b ? "ok" : "failed");
    }
    return true;
}

}  // namespace mw4hook
