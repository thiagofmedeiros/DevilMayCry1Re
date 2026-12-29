// The window library sends one black OpenGL frame when it creates the window. Overlays such as RivaTuner
// Statistics Server take the first frame a program shows as its graphics API and then ignore the Direct3D 11
// picture. HoldGlSwaps(true) makes the program's own calls to SwapBuffers do nothing until HoldGlSwaps(false).
#include "gs_pcsx2.h"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstring>

namespace
{
    BOOL WINAPI noSwap(HDC) { return TRUE; }

    // Where this program keeps the address of the imported function.
    void **importSlot(const char *dll, const char *function)
    {
        auto *base = reinterpret_cast<uint8_t *>(GetModuleHandleW(nullptr));
        const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
        const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS *>(base + dos->e_lfanew);
        const IMAGE_DATA_DIRECTORY &dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
        if (dir.VirtualAddress == 0u)
            return nullptr;
        for (auto *d = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR *>(base + dir.VirtualAddress); d->Name != 0u; ++d)
        {
            if (_stricmp(reinterpret_cast<const char *>(base + d->Name), dll) != 0 || d->OriginalFirstThunk == 0u)
                continue;
            const auto *names = reinterpret_cast<const IMAGE_THUNK_DATA *>(base + d->OriginalFirstThunk);
            auto *slots = reinterpret_cast<IMAGE_THUNK_DATA *>(base + d->FirstThunk);
            for (; names->u1.AddressOfData != 0u; ++names, ++slots)
                if (!IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal) &&
                    std::strcmp(reinterpret_cast<const IMAGE_IMPORT_BY_NAME *>(base + names->u1.AddressOfData)->Name, function) == 0)
                    return reinterpret_cast<void **>(&slots->u1.Function);
        }
        return nullptr;
    }
}

void gspcsx2::HoldGlSwaps(bool hold)
{
    static void **const slot = importSlot("gdi32.dll", "SwapBuffers");
    static void *const original = slot ? *slot : nullptr;
    DWORD access = 0;
    if (!slot || !VirtualProtect(slot, sizeof(*slot), PAGE_READWRITE, &access))
        return;
    *slot = hold ? reinterpret_cast<void *>(&noSwap) : original;
    VirtualProtect(slot, sizeof(*slot), access, &access);
}
#else
void gspcsx2::HoldGlSwaps(bool) {}
#endif
