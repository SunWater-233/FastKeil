// A private Source Browser provider. Only the test bridge is built with its hash.
#include <cstring>

#define API extern "C" __declspec(dllexport)

namespace {
int state;
}

API int __cdecl InitDll(int mode, const char* key, const char*, const char*) {
    state = mode == 1 && key && std::strcmp(key, "test") == 0 ? 1 : 0;
    return state;
}
API int __cdecl FuncAvail(int feature) { return state && feature == 2; }
API void __cdecl openPrj(void*, int mode, const char*, const void*, bool rebuild) {
    if (mode == 12 && rebuild) state |= 2;
}
API void __cdecl populatePrj(const char*, const void*) { state |= 4; }
API void __cdecl refreshIndexer(const char*, const void*, int mode, bool now) {
    if (mode == 13 && now) state |= 8;
}
API void __cdecl updateDep(const char*) { state |= 16; }
API int __cdecl createDirtyTransUnits(const char*, const void*, const void*) { return state; }
API void* __cdecl getIndexCont(const char*) { return state == 31 ? &state : nullptr; }
API void* __cdecl getBrowseInfo(int kind, const char*, const char*, int line, int col, const char* symbol) {
    return kind == 3 && line == 17 && col == 8 && std::strcmp(symbol, "foo") == 0 ? &state : nullptr;
}
API void __cdecl Remove(const char*) { state |= 32; }
API void __cdecl closePrj(const char*) { state = 0; }
