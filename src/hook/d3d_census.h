// Development-only DirectDraw / Direct3D 7 API census (issue #70); see
// d3d_census.cpp.
#pragma once

#include <windows.h>

struct IDirectDrawSurface7;

namespace mw4census {

using LogFn = void (*)(const char* fmt, ...);

// Order matches the interface table in d3d_census.cpp.
enum class Kind {
    DirectDraw7 = 0,
    Surface7 = 1,
    Direct3D7 = 2,
    Device7 = 3,
    VertexBuffer7 = 4,
    Clipper = 5,
    Palette = 6,
    GammaControl = 7,
    DirectDraw1 = 8,
    Surface1 = 9,
    Surface2 = 10,
};

void Init(LogFn log, HMODULE self);
bool Enabled();
// Puts a counting thunk in each slot of |object|'s vtable that does not hold
// one. Call it after this hook has set its own slots in that vtable, so the
// game's calls to them are counted too.
void Interface(Kind kind, void* object);
void NoteQueryInterface(const char* who, const GUID& iid);
// A device created on |target| (CLSID Data1 tells the device type), so draw
// calls can be attributed to it.
void NoteDevice(void* device, DWORD clsid, ::IDirectDrawSurface7* target);
// Once per presented frame; shell_mode as ShellModeFromHook (1 shell,
// 0 mission, -1 unknown).
void Present(int shell_mode);
void Finish();

}  // namespace mw4census
