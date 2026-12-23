#include "hook.h"

#include <algorithm>
#include <cstring>

namespace mw4hook {
namespace {

bool EqualModuleName(const char* a, const char* b) {
    if (!a || !b) {
        return false;
    }
    return _stricmp(a, b) == 0;
}

bool IsReadableMemory(const void* address) {
    MEMORY_BASIC_INFORMATION info{};
    if (VirtualQuery(address, &info, sizeof(info)) != sizeof(info)) {
        return false;
    }
    if (info.State != MEM_COMMIT) {
        return false;
    }
    if (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) {
        return false;
    }
    return true;
}

// Range starting at RVA lies in committed, writable image memory where a
// real IAT can live. The PECompact-packed image's section headers do not
// describe its unpacked writable regions, so use the committed page
// protection; the import descriptor/INT validation still anchors this to a
// real import table (issue #205).
bool GetIatRange(HMODULE module, DWORD rva, DWORD* remaining) {
    auto* base = reinterpret_cast<unsigned char*>(module);
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
    const DWORD image_size = nt->OptionalHeader.SizeOfImage;
    if (rva == 0 || rva >= image_size || sizeof(DWORD) > image_size - rva) {
        return false;
    }
    MEMORY_BASIC_INFORMATION info{};
    if (VirtualQuery(base + rva, &info, sizeof(info)) != sizeof(info) ||
        info.State != MEM_COMMIT || (info.Protect & (PAGE_NOACCESS | PAGE_GUARD))) {
        return false;
    }
    const DWORD prot = info.Protect & 0xFF;
    const bool readable = prot == PAGE_READONLY || prot == PAGE_READWRITE ||
                          prot == PAGE_WRITECOPY || prot == PAGE_EXECUTE_READ ||
                          prot == PAGE_EXECUTE_READWRITE || prot == PAGE_EXECUTE_WRITECOPY;
    if (!readable) {
        return false;
    }
    const uintptr_t start = reinterpret_cast<uintptr_t>(base + rva);
    const uintptr_t end = reinterpret_cast<uintptr_t>(info.BaseAddress) + info.RegionSize;
    const uintptr_t image_end = reinterpret_cast<uintptr_t>(base) + image_size;
    const uintptr_t limit = end < image_end ? end : image_end;
    if (limit <= start + sizeof(DWORD)) {
        return false;
    }
    *remaining = static_cast<DWORD>(limit - start);
    return true;
}

bool InImageRange(HMODULE module, DWORD rva, DWORD size) {
    auto* base = reinterpret_cast<unsigned char*>(module);
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
    return rva != 0 && rva < nt->OptionalHeader.SizeOfImage &&
           size <= nt->OptionalHeader.SizeOfImage - rva;
}

bool ValidImportName(HMODULE module, DWORD rva) {
    if (!InImageRange(module, rva, 3)) {
        return false;
    }
    auto* base = reinterpret_cast<unsigned char*>(module);
    const char* name = reinterpret_cast<const char*>(base + rva);
    __try {
        for (int i = 0; i < 512; ++i) {
            if (name[i] == '\0') {
                return true;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return false;
}

// Counts entries in the Import Name Table (OriginalFirstThunk). Each entry is
// an ordinal or an RVA to a valid IMAGE_IMPORT_BY_NAME. Returns false when the
// INT is malformed, which makes us skip the descriptor rather than guess.
bool CountThunks(HMODULE module, DWORD rva, size_t* count) {
    if (!InImageRange(module, rva, sizeof(DWORD))) {
        return false;
    }
    auto* base = reinterpret_cast<unsigned char*>(module);
    auto* thunk = reinterpret_cast<const DWORD*>(base + rva);
    size_t n = 0;
    while (n < 4096) {
        const DWORD value = thunk[n];
        if (value == 0) {
            *count = n;
            return n > 0;
        }
        if (!(value & IMAGE_ORDINAL_FLAG32)) {
            if (!InImageRange(module, value, 3) || !ValidImportName(module, value + 2)) {
                return false;
            }
        }
        ++n;
    }
    return false;
}

}  // namespace

// Replace one imported function pointer in a module's import address table by
// matching the already-resolved function address. The descriptor must be a
// real import entry for |dll_name|: its name and INT are validated in the
// image, FirstThunk must lie in a writable section, and only those slots are
// scanned (no heuristic pointer tables; issue #205).
bool PatchIatByAddress(HMODULE module, const char* dll_name,
                       HMODULE target_module, void* target, void* detour,
                       void** original) {
    if (!module || !dll_name || !target_module || !target || !detour) {
        return false;
    }

    auto* base = reinterpret_cast<unsigned char*>(module);
    __try {
        auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE) {
            return false;
        }
        auto* nt = reinterpret_cast<IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE) {
            return false;
        }
        const IMAGE_DATA_DIRECTORY& dir =
            nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
        if (dir.VirtualAddress == 0) {
            return false;
        }

        auto* desc =
            reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress);
        const size_t desc_limit = 4096;
        const size_t max_desc = dir.Size >= sizeof(IMAGE_IMPORT_DESCRIPTOR)
                                    ? ((dir.Size / sizeof(IMAGE_IMPORT_DESCRIPTOR)) < desc_limit
                                           ? (dir.Size / sizeof(IMAGE_IMPORT_DESCRIPTOR))
                                           : desc_limit)
                                    : desc_limit;
        bool patched = false;
        for (size_t d = 0; d < max_desc && desc->Name != 0; ++d, ++desc) {
            if (!InImageRange(module, desc->Name, 1)) {
                continue;
            }
            const char* imported_dll = reinterpret_cast<const char*>(base + desc->Name);
            if (!EqualModuleName(imported_dll, dll_name)) {
                continue;
            }
            if (!desc->FirstThunk) {
                continue;
            }
            DWORD remaining = 0;
            if (!GetIatRange(module, desc->FirstThunk, &remaining) ||
                !IsReadableMemory(base + desc->FirstThunk)) {
                continue;
            }
            size_t max_slots = remaining / sizeof(void*);
            if (max_slots > 1024) {
                max_slots = 1024;
            }
            size_t name_count = 0;
            if (desc->OriginalFirstThunk) {
                DWORD int_rva = desc->OriginalFirstThunk;
                if (!CountThunks(module, int_rva, &name_count)) {
                    // Some packed images store OriginalFirstThunk as a VA.
                    const uintptr_t base_addr = reinterpret_cast<uintptr_t>(base);
                    const uintptr_t value = int_rva;
                    if (value >= base_addr && value < base_addr + nt->OptionalHeader.SizeOfImage) {
                        int_rva = static_cast<DWORD>(value - base_addr);
                        if (!CountThunks(module, int_rva, &name_count)) {
                            name_count = 0;
                        }
                    }
                }
                if (name_count && name_count < max_slots) {
                    max_slots = name_count;
                }
            }
            auto* slot = reinterpret_cast<void**>(base + desc->FirstThunk);
            // Validate the whole array up to its terminator when the INT was
            // not usable: every non-null slot must be a code address, and the
            // array must be terminated within the writable image range.
            size_t slots = max_slots;
            if (!name_count) {
                bool valid = false;
                for (size_t i = 0; i < max_slots; ++i) {
                    if (!slot[i]) {
                        valid = i > 0;
                        slots = i;
                        break;
                    }
                    MEMORY_BASIC_INFORMATION info{};
                    if (VirtualQuery(slot[i], &info, sizeof(info)) != sizeof(info) ||
                        info.State != MEM_COMMIT ||
                        !(info.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ |
                                          PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY))) {
                        break;
                    }
                }
                if (!valid) {
                    continue;
                }
            }
            for (size_t i = 0; i < slots; ++i) {
                void* value = slot[i];
                if (!value) {
                    break;
                }
                if (value != target) {
                    continue;
                }
                DWORD old_protect = 0;
                if (!VirtualProtect(&slot[i], sizeof(void*), PAGE_READWRITE, &old_protect)) {
                    continue;
                }
                if (original && !*original) {
                    *original = value;
                }
                slot[i] = detour;
                VirtualProtect(&slot[i], sizeof(void*), old_protect, &old_protect);
                patched = true;
            }
        }
        return patched;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

}  // namespace mw4hook
