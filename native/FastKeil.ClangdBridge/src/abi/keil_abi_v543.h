#pragma once

#include <windows.h>
#include <cstddef>
#include <cstdint>
#include <list>
#include <map>
#include <string>
#include <vector>

namespace fk::abi::v543 {

// Callback invoked on UV4.exe (0x0071d840)
// msgId:
//   0x49 = syntax check results ready (param = TUData*, updates editor squiggles + skippedRanges + Error List)
//   0x4a = dependency updated (param = TUData*)
//   0x4b = syntax check skipped / unchanged (param = TUData*, refreshes Error List only)
//   0x4c = code completion / calltip ready (param = TUData*)
//   0x835 = status bar text (param = const char*)
using UvCallbackFn = int(__cdecl*)(int msgId, void* param);

// Passed via std::vector<UvUnsavedFile>* to GetCodeCompletion / CheckSyntax
struct UvUnsavedFile {
    const char* filename;    // +0x00 ANSI/GBK file path
    const char* contents;    // +0x04 In-memory buffer
    uint32_t    length;      // +0x08 Byte length
    uint8_t     padTrailing; // +0x0c Non-zero when UV4 truncates buffer at cursor for completion
    uint8_t     _pad[3];     // +0x0d..0x0f
};
static_assert(sizeof(UvUnsavedFile) == 0x10, "UvUnsavedFile must be 16 bytes");

// Passed via std::vector<UvDirtyUnsaved>* to createDirtyTransUnits (12 bytes = CXUnsavedFile)
struct UvDirtyUnsaved {
    const char* filename; // +0x00
    const char* contents; // +0x04
    uint32_t    length;   // +0x08
};
static_assert(sizeof(UvDirtyUnsaved) == 0x0c, "UvDirtyUnsaved must be 12 bytes");

// Stored in TUData::diagMap[filePath]
struct DiagItem {
    int32_t     severity       = 0;  // +0x00: 1=Warning, 2=Error, 3=Fatal, 4/5=IncludeChain
    int32_t     line           = -1; // +0x04: 1-based
    int32_t     column         = -1; // +0x08: 1-based
    int32_t     fixitStartLine = -1; // +0x0c
    int32_t     fixitStartCol  = -1; // +0x10
    int32_t     fixitEndLine   = -1; // +0x14
    int32_t     fixitEndCol    = -1; // +0x18
    std::string message;             // +0x1c (24 bytes)
    std::string filePath;            // +0x34 (24 bytes)
    std::string fixitText;           // +0x4c (24 bytes)
};
static_assert(offsetof(DiagItem, message)   == 0x1c, "DiagItem::message offset mismatch");
static_assert(offsetof(DiagItem, filePath)  == 0x34, "DiagItem::filePath offset mismatch");
static_assert(offsetof(DiagItem, fixitText) == 0x4c, "DiagItem::fixitText offset mismatch");
static_assert(sizeof(DiagItem) == 0x64, "DiagItem must be 100 bytes (0x64)");

// Stored in TUData::skippedRanges (inactive preprocessor regions)
struct SkippedRange {
    uint32_t startLine = 0; // +0x00 (1-based)
    uint32_t startCol  = 0; // +0x04 (1-based)
    uint32_t endLine   = 0; // +0x08 (1-based)
    uint32_t endCol    = 0; // +0x0c (1-based)
};
static_assert(sizeof(SkippedRange) == 0x10, "SkippedRange must be 16 bytes");

// Shared block returned by CreateTransUnit() directly to UV4.exe (original offset +0x100c)
struct TUData {
    UvCallbackFn callback          = nullptr; // +0x000
    HANDLE       hMutex            = nullptr; // +0x004
    std::string  filePath;                    // +0x008 (24B)
    std::string  prjPath;                     // +0x020 (24B)
    uint32_t     line              = 0;       // +0x038 (1-based)
    uint32_t     column            = 0;       // +0x03c (1-based)
    uint32_t     caretLine         = 0;       // +0x040
    uint32_t     caretCol          = 0;       // +0x044
    char         listSeparator     = ' ';     // +0x048
    char         _pad49[3]         = {};      // +0x049..0x04b
    uint32_t     compilerFlags     = 1;       // +0x04c bit0=invalid/disabled, bit1=C++
    const char*  defines           = nullptr; // +0x050 4-hex-len packed -D entries
    const char*  includePaths      = nullptr; // +0x054 4-hex-len packed -I entries
    const char*  preIncludes       = nullptr; // +0x058 4-hex-len packed -include entries
    const char*  extraFlags        = nullptr; // +0x05c AC6 whitespace/response-file flags
    UvUnsavedFile* unsavedPtr      = nullptr; // +0x060
    int32_t      unsavedCount      = 0;       // +0x064
    int32_t      actionKind        = 0;       // +0x068 1..3=completion, 4/5/10=calltip, 7/8=syntax
    std::string  calltipResult;               // +0x06c (24B)
    char         currentWord[512]  = {};      // +0x084 (0x200B)
    int32_t      calltipHighlightStart = -1;  // +0x284
    int32_t      calltipHighlightEnd   = -1;  // +0x288
    std::string  completionList;              // +0x28c (24B)
    std::map<std::string, std::vector<DiagItem>> diagMap;  // +0x2a4 (8B)
    std::map<std::string, std::vector<DiagItem>> diagMap2; // +0x2ac (8B)
    uint8_t      hasError          = 0;       // +0x2b4
    uint8_t      _pad2b5[3]        = {};      // +0x2b5..0x2b7
    void*        pDepsVector       = nullptr; // +0x2b8
    uint8_t      needReparse       = 1;       // +0x2bc
    char         triggerChar       = 0;       // +0x2bd '.', '>', '(', '\x05'
    uint8_t      _pad2be[2]        = {};      // +0x2be..0x2bf
    std::list<SkippedRange> skippedRanges;    // +0x2c0 (8B)
    uint8_t      sleepBeforeParse  = 0;       // +0x2c8
    uint8_t      _pad2c9[3]        = {};      // +0x2c9..0x2cb
};

static_assert(sizeof(std::string) == 24, "32-bit Release MSVC std::string must be 24 bytes");
static_assert(sizeof(std::vector<int>) == 12, "32-bit Release MSVC std::vector must be 12 bytes");
static_assert(sizeof(std::list<SkippedRange>) == 8, "32-bit Release MSVC std::list must be 8 bytes");
static_assert(sizeof(std::map<std::string, std::vector<DiagItem>>) == 8, "32-bit Release MSVC std::map must be 8 bytes");

static_assert(offsetof(TUData, callback)              == 0x000, "offset mismatch: callback");
static_assert(offsetof(TUData, hMutex)                == 0x004, "offset mismatch: hMutex");
static_assert(offsetof(TUData, filePath)              == 0x008, "offset mismatch: filePath");
static_assert(offsetof(TUData, prjPath)               == 0x020, "offset mismatch: prjPath");
static_assert(offsetof(TUData, line)                  == 0x038, "offset mismatch: line");
static_assert(offsetof(TUData, column)                == 0x03c, "offset mismatch: column");
static_assert(offsetof(TUData, caretLine)             == 0x040, "offset mismatch: caretLine");
static_assert(offsetof(TUData, caretCol)              == 0x044, "offset mismatch: caretCol");
static_assert(offsetof(TUData, listSeparator)         == 0x048, "offset mismatch: listSeparator");
static_assert(offsetof(TUData, compilerFlags)         == 0x04c, "offset mismatch: compilerFlags");
static_assert(offsetof(TUData, defines)               == 0x050, "offset mismatch: defines");
static_assert(offsetof(TUData, includePaths)          == 0x054, "offset mismatch: includePaths");
static_assert(offsetof(TUData, preIncludes)           == 0x058, "offset mismatch: preIncludes");
static_assert(offsetof(TUData, extraFlags)            == 0x05c, "offset mismatch: extraFlags");
static_assert(offsetof(TUData, unsavedPtr)            == 0x060, "offset mismatch: unsavedPtr");
static_assert(offsetof(TUData, unsavedCount)          == 0x064, "offset mismatch: unsavedCount");
static_assert(offsetof(TUData, actionKind)            == 0x068, "offset mismatch: actionKind");
static_assert(offsetof(TUData, calltipResult)         == 0x06c, "offset mismatch: calltipResult");
static_assert(offsetof(TUData, currentWord)           == 0x084, "offset mismatch: currentWord");
static_assert(offsetof(TUData, calltipHighlightStart) == 0x284, "offset mismatch: calltipHighlightStart");
static_assert(offsetof(TUData, calltipHighlightEnd)   == 0x288, "offset mismatch: calltipHighlightEnd");
static_assert(offsetof(TUData, completionList)        == 0x28c, "offset mismatch: completionList");
static_assert(offsetof(TUData, diagMap)               == 0x2a4, "offset mismatch: diagMap");
static_assert(offsetof(TUData, diagMap2)              == 0x2ac, "offset mismatch: diagMap2");
static_assert(offsetof(TUData, hasError)              == 0x2b4, "offset mismatch: hasError");
static_assert(offsetof(TUData, pDepsVector)           == 0x2b8, "offset mismatch: pDepsVector");
static_assert(offsetof(TUData, needReparse)           == 0x2bc, "offset mismatch: needReparse");
static_assert(offsetof(TUData, triggerChar)           == 0x2bd, "offset mismatch: triggerChar");
static_assert(offsetof(TUData, skippedRanges)         == 0x2c0, "offset mismatch: skippedRanges");
static_assert(offsetof(TUData, sleepBeforeParse)      == 0x2c8, "offset mismatch: sleepBeforeParse");
static_assert(sizeof(TUData)                          == 0x2cc, "TUData total size must be 0x2cc");

} // namespace fk::abi::v543
