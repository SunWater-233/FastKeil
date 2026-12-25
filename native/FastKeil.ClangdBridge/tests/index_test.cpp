#include <cstdio>
#include <cstdlib>

extern "C" {
int __cdecl InitDll(int, const char*, const char*, const char*);
int __cdecl FuncAvail(int);
void __cdecl openPrj(void*, int, const char*, const void*, bool);
void __cdecl populatePrj(const char*, const void*);
void __cdecl refreshIndexer(const char*, const void*, int, bool);
void __cdecl updateDep(const char*);
int __cdecl createDirtyTransUnits(const char*, const void*, const void*);
void* __cdecl getIndexCont(const char*);
void* __cdecl getBrowseInfo(int, const char*, const char*, int, int, const char*);
void __cdecl Remove(const char*);
void __cdecl closePrj(const char*);
}

#define CHECK(expr) do { if (!(expr)) { \
    std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #expr); std::_Exit(1); \
} } while (false)

int main(int argc, char**) {
    const char* project = "test.uvprojx";
    CHECK(InitDll(1, "test", nullptr, nullptr));
    CHECK(FuncAvail(1));
    openPrj(nullptr, 12, project, nullptr, true);
    populatePrj(project, nullptr);
    refreshIndexer(project, nullptr, 13, true);
    updateDep("main.c");
    auto browse = getBrowseInfo(3, project, "main.c", 17, 8, "foo");
    if (argc == 1) {
        CHECK(FuncAvail(2));
        CHECK(createDirtyTransUnits(project, nullptr, nullptr) == 31);
        CHECK(browse && browse == getIndexCont(project));
        Remove("main.c");
        CHECK(createDirtyTransUnits(project, nullptr, nullptr) == 63);
    } else {
        CHECK(!FuncAvail(2) && !browse && !getIndexCont(project));
        CHECK(!createDirtyTransUnits(project, nullptr, nullptr));
    }
    closePrj(project);
    CHECK(!getIndexCont(project));
    CHECK(InitDll(2, nullptr, nullptr, nullptr));
    return 0;
}
