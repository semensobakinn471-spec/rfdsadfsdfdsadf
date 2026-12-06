// fastRADAR 1.5 - батчинг меток радара (GTA SA 1.0 US, проверено по gta_sa.exe, md5 942379b1...)
//
//  * CRadar::DrawBlips = 0x588050 (перебирает массив меток 0xBA8714.., шаг 0x28)
//  * RenderWare вызывается через таблицу движка: engine = *(void**)0xC97B24
//      engine+0x20 = RwRenderStateSet(state, value)
//      engine+0x30 = RwIm2DRenderPrimitive(type, verts, n)
//      engine+0x34 = RwIm2DRenderIndexedPrimitive(type, verts, nv, idx, ni)
//    Пока идёт DrawBlips, вершины копятся в буферы по (текстура + blend),
//    в конце рисуются одним вызовом на группу.
//
// Перед установкой плагин сверяет байты DrawBlips. Не совпали - просто не включается.

#include <windows.h>
#include <cstdio>
#include <cstdarg>
#include <cstdint>
#include <cstring>
#include <vector>
#include "MinHook.h"

#pragma comment(lib, "user32.lib")

static const uintptr_t ADDR_DrawBlips  = 0x588050;
static const uintptr_t ADDR_EngineInst = 0xC97B24;   // RwEngineInstance*
static const BYTE SIG_DrawBlips[] = { 0x55,0x8B,0xEC,0x83,0xE4,0xF8,0x83,0xEC,0x48,0xDB,0x05,0x48,0x70,0xC1,0x00 };

enum { SLOT_STATESET = 0x20 / 4, SLOT_PRIM = 0x30 / 4, SLOT_IDXPRIM = 0x34 / 4 };

#pragma pack(push, 1)
struct Vtx { float x, y, z, rhw; DWORD color; float u, v; };   // RwIm2DVertex
#pragma pack(pop)
static_assert(sizeof(Vtx) == 28, "RwIm2DVertex must be 28 bytes");

enum { PT_TRILIST = 3, PT_TRISTRIP = 4, PT_TRIFAN = 5 };
enum { RS_RASTER = 1, RS_SRCBLEND = 10, RS_DESTBLEND = 11, RS_VERTEXALPHA = 12, RS_FILTER = 17 };
static const int TRACKED[] = { RS_RASTER, RS_SRCBLEND, RS_DESTBLEND, RS_VERTEXALPHA, RS_FILTER };
static const int NTRACKED = sizeof(TRACKED) / sizeof(TRACKED[0]);

typedef void (__cdecl *DrawBlips_t)();
typedef int  (__cdecl *Prim_t)(int, Vtx*, int);
typedef int  (__cdecl *IdxPrim_t)(int, Vtx*, int, unsigned short*, int);
typedef int  (__cdecl *StateSet_t)(int, void*);

static DrawBlips_t oDrawBlips;
static Prim_t      oPrim;
static IdxPrim_t   oIdxPrim;
static StateSet_t  oStateSet;

struct Group {
    void* st[NTRACKED];
    std::vector<Vtx> v;
    std::vector<unsigned short> idx;
};

static std::vector<Group> g_groups;
static void* g_state[32];
static bool  g_inRadar = false;
static bool  g_slotsHooked = false;
static volatile bool g_enabled = true;

static void Log(const char* fmt, ...) {
    FILE* f = fopen("fastRADAR.log", "a");
    if (!f) return;
    va_list a; va_start(a, fmt); vfprintf(f, fmt, a); va_end(a);
    fputc('\n', f); fclose(f);
}

static Group& GetGroup() {
    for (auto& g : g_groups) {
        bool same = true;
        for (int i = 0; i < NTRACKED; i++)
            if (g.st[i] != g_state[TRACKED[i]]) { same = false; break; }
        if (same) return g;
    }
    g_groups.emplace_back();
    Group& g = g_groups.back();
    for (int i = 0; i < NTRACKED; i++) g.st[i] = g_state[TRACKED[i]];
    return g;
}

static void AddTri(Group& g, unsigned base, unsigned a, unsigned b, unsigned c) {
    g.idx.push_back((unsigned short)(base + a));
    g.idx.push_back((unsigned short)(base + b));
    g.idx.push_back((unsigned short)(base + c));
}

static bool Enqueue(int type, Vtx* v, int nv, unsigned short* idx, int ni) {
    if (type != PT_TRILIST && type != PT_TRISTRIP && type != PT_TRIFAN) return false;
    if (!v || nv <= 0 || nv > 4096) return false;
    if (idx && ni <= 0) return false;
    Group& g = GetGroup();
    if (g.v.size() + nv > 60000) return false;
    unsigned base = (unsigned)g.v.size();
    g.v.insert(g.v.end(), v, v + nv);

    int n = idx ? ni : nv;
    auto at = [&](int i) -> unsigned { return idx ? idx[i] : (unsigned)i; };
    if (type == PT_TRILIST) {
        for (int i = 0; i + 2 < n; i += 3) AddTri(g, base, at(i), at(i + 1), at(i + 2));
    } else if (type == PT_TRISTRIP) {
        for (int i = 0; i + 2 < n; i++) {
            if (i & 1) AddTri(g, base, at(i + 1), at(i), at(i + 2));
            else       AddTri(g, base, at(i), at(i + 1), at(i + 2));
        }
    } else { // TRIFAN (так CSprite2d::Draw рисует квады)
        for (int i = 1; i + 1 < n; i++) AddTri(g, base, at(0), at(i), at(i + 1));
    }
    return true;
}

static void Flush() {
    void* saved[NTRACKED];
    for (int i = 0; i < NTRACKED; i++) saved[i] = g_state[TRACKED[i]];
    for (auto& g : g_groups) {
        if (g.idx.empty()) continue;
        for (int i = 0; i < NTRACKED; i++) oStateSet(TRACKED[i], g.st[i]);
        oIdxPrim(PT_TRILIST, g.v.data(), (int)g.v.size(), g.idx.data(), (int)g.idx.size());
    }
    g_groups.clear();
    for (int i = 0; i < NTRACKED; i++) oStateSet(TRACKED[i], saved[i]);
}

static int __cdecl hStateSet(int state, void* value) {
    if (state >= 0 && state < 32) g_state[state] = value;
    return oStateSet(state, value);
}
static int __cdecl hPrim(int type, Vtx* v, int nv) {
    if (g_enabled && g_inRadar && Enqueue(type, v, nv, nullptr, 0)) return 1;
    return oPrim(type, v, nv);
}
static int __cdecl hIdxPrim(int type, Vtx* v, int nv, unsigned short* idx, int ni) {
    if (g_enabled && g_inRadar && Enqueue(type, v, nv, idx, ni)) return 1;
    return oIdxPrim(type, v, nv, idx, ni);
}

static bool HookSlots() {
    uintptr_t* eng = *(uintptr_t**)ADDR_EngineInst;
    if (!eng || IsBadReadPtr(eng, 0x40)) return false;
    if (!eng[SLOT_STATESET] || !eng[SLOT_PRIM] || !eng[SLOT_IDXPRIM]) return false;
    DWORD old;
    if (!VirtualProtect(eng, 0x40, PAGE_READWRITE, &old)) return false;
    oStateSet = (StateSet_t)eng[SLOT_STATESET];
    oPrim     = (Prim_t)    eng[SLOT_PRIM];
    oIdxPrim  = (IdxPrim_t) eng[SLOT_IDXPRIM];
    eng[SLOT_STATESET] = (uintptr_t)hStateSet;
    eng[SLOT_PRIM]     = (uintptr_t)hPrim;
    eng[SLOT_IDXPRIM]  = (uintptr_t)hIdxPrim;
    VirtualProtect(eng, 0x40, old, &old);
    return true;
}

static void __cdecl hDrawBlips() {
    if (!g_enabled) { oDrawBlips(); return; }
    if (!g_slotsHooked) {
        if (HookSlots()) { g_slotsHooked = true; Log("engine slots hooked"); }
        else { g_enabled = false; Log("engine slots not ready, plugin disabled"); oDrawBlips(); return; }
        for (int i = 0; i < 32; i++) g_state[i] = nullptr;
    }
    __try {
        g_inRadar = true;
        oDrawBlips();
        g_inRadar = false;
        Flush();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_inRadar = false;
        g_groups.clear();
        g_enabled = false;
        Log("exception 0x%08X in DrawBlips, plugin disabled", GetExceptionCode());
    }
}

// Переключение: Ctrl+F9
static DWORD WINAPI KeyThread(LPVOID) {
    bool prev = false;
    for (;;) {
        bool now = (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_F9) & 0x8000);
        if (now && !prev) { g_enabled = !g_enabled; Log("toggled: %d", (int)g_enabled); }
        prev = now;
        Sleep(50);
    }
}

BOOL APIENTRY DllMain(HMODULE h, DWORD reason, LPVOID) {
    if (reason != DLL_PROCESS_ATTACH) return TRUE;
    DisableThreadLibraryCalls(h);

    if (memcmp((void*)ADDR_DrawBlips, SIG_DrawBlips, sizeof(SIG_DrawBlips)) != 0) {
        char exe[MAX_PATH] = {0}; GetModuleFileNameA(nullptr, exe, MAX_PATH);
        char hex[128] = {0};
        if (!IsBadReadPtr((void*)ADDR_DrawBlips, 24))
            for (int i = 0; i < 24; i++) sprintf(hex + i * 3, "%02X ", ((BYTE*)ADDR_DrawBlips)[i]);
        Log("mismatch: exe=%s bytes=%s", exe, hex);
                return TRUE;
    }
    if (MH_Initialize() != MH_OK) { Log("MH_Initialize failed"); return TRUE; }
    if (MH_CreateHook((LPVOID)ADDR_DrawBlips, (LPVOID)hDrawBlips, (LPVOID*)&oDrawBlips) != MH_OK ||
        MH_EnableHook((LPVOID)ADDR_DrawBlips) != MH_OK) {
        Log("hook install failed");
        return TRUE;
    }
    Log("fastRADAR 1.5 loaded");
    CreateThread(nullptr, 0, KeyThread, nullptr, 0, nullptr);
    return TRUE;
}
