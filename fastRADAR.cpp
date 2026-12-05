// fastRADAR 1.4.1 - батчинг отрисовки меток радара (GTA SA 1.0 US / SA:MP 0.3.7)
// Сборка: MSVC x86 + MinHook (см. build.bat).
//
// Идея: пока выполняется CRadar::DrawBlips, перехватываем RwIm2DRenderPrimitive /
// RwIm2DRenderIndexedPrimitive, складываем вершины в буферы по ключу
// (текстура + blend-состояния), а в конце DrawBlips рисуем каждую группу ОДНИМ вызовом.
//
// !!! АДРЕСА НИЖЕ НУЖНО ПРОВЕРИТЬ в вашем gta_sa.exe (1.0 US, compact/hoodlum) !!!
// Я писал их по памяти. Если сигнатура функции по адресу не совпадает, плагин не должен включаться.

#include <windows.h>
#include <cstdio>
#include <cstdint>
#include <vector>
#include "MinHook.h"
#pragma comment(lib, "user32.lib")
// ---------- адреса GTA SA 1.0 US (ПРОВЕРИТЬ) ----------
static const uintptr_t ADDR_DrawBlips         = 0x588050; // CRadar::DrawBlips
static const uintptr_t ADDR_Im2DRenderPrim    = 0x7EAD30; // RwIm2DRenderPrimitive
static const uintptr_t ADDR_Im2DRenderIdxPrim = 0x7EB0A0; // RwIm2DRenderIndexedPrimitive
static const uintptr_t ADDR_RwRenderStateSet  = 0x7FC2D0; // RwRenderStateSet

#pragma pack(push, 1)
struct Vtx { float x, y, z, rhw; DWORD color; float u, v; }; // RwIm2DVertex
#pragma pack(pop)
static_assert(sizeof(Vtx) == 28, "RwIm2DVertex must be 28 bytes");

enum { PT_TRILIST = 3, PT_TRISTRIP = 4, PT_TRIFAN = 5 };
// RwRenderState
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
static void*  g_state[32];
static bool   g_inRadar = false;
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

// Кладёт примитив в буфер группы. Возвращает false, если тип не поддерживается.
static bool Enqueue(int type, Vtx* v, int nv, unsigned short* idx, int ni) {
    if (type != PT_TRILIST && type != PT_TRISTRIP && type != PT_TRIFAN) return false;
    if (nv <= 0 || nv > 4096) return false;
    Group& g = GetGroup();
    if (g.v.size() + nv > 60000) return false; // переполнение 16-бит индексов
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
    } else { // TRIFAN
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

// ---------- хуки ----------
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

static void __cdecl hDrawBlips() {
    if (!g_enabled) { oDrawBlips(); return; }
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

// Переключение: Ctrl+F9.
// Команду /fradar в чате SA:MP нужно вешать через смещения samp.dll конкретной версии
// (AddClientCommand), без них надёжно не сделать.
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
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(h);
        if (MH_Initialize() != MH_OK) { Log("MH_Initialize failed"); return TRUE; }
        bool ok =
            MH_CreateHook((LPVOID)ADDR_RwRenderStateSet,  (LPVOID)hStateSet,  (LPVOID*)&oStateSet)  == MH_OK &&
            MH_CreateHook((LPVOID)ADDR_Im2DRenderPrim,    (LPVOID)hPrim,      (LPVOID*)&oPrim)      == MH_OK &&
            MH_CreateHook((LPVOID)ADDR_Im2DRenderIdxPrim, (LPVOID)hIdxPrim,   (LPVOID*)&oIdxPrim)   == MH_OK &&
            MH_CreateHook((LPVOID)ADDR_DrawBlips,         (LPVOID)hDrawBlips, (LPVOID*)&oDrawBlips) == MH_OK &&
            MH_EnableHook(MH_ALL_HOOKS) == MH_OK;
        if (!ok) { Log("hook install failed (wrong exe version?)"); g_enabled = false; }
        else CreateThread(nullptr, 0, KeyThread, nullptr, 0, nullptr);
    }
    return TRUE;
}
