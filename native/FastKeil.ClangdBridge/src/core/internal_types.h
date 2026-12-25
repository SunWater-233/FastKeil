#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace fk {

// Version-agnostic copy of an unsaved editor buffer supplied by Keil UV4.exe.
struct UnsavedFileCopy {
    std::wstring pathW;
    std::string uri;
    std::string rawBytes;
    bool padTrailing = false;
};

// Version-agnostic snapshot of compiler arguments for a translation unit.
struct TuArgs {
    std::wstring filePathW;
    std::wstring prjPathW;
    uint32_t compilerFlags = 0; // bit0=invalid/disabled, bit1=C++
    std::string defines;        // 4-hex-len packed -D entries
    std::string includePaths;   // 4-hex-len packed -I entries
    std::string preIncludes;    // 4-hex-len packed -include entries
    std::string extraFlags;     // AC6 whitespace/response-file flags
    bool valid = false;
};

// Version-agnostic snapshot taken right before scheduling code completion or signature help.
struct TuCompletionSnapshot {
    TuArgs args;
    uint32_t line = 0;          // 1-based
    uint32_t column = 0;        // 1-based byte column
    uint32_t caretLine = 0;
    uint32_t caretCol = 0;
    int32_t actionKind = 0;     // 1..3=completion, 4/5/10=calltip, 7/8=syntax
    char triggerChar = 0;
    char listSeparator = ' ';
    std::string currentWord;
};

// Version-agnostic snapshot taken right before scheduling syntax checking.
struct TuSyntaxSnapshot {
    TuArgs args;
    bool needReparse = false;
};

// Version-agnostic diagnostic entry produced by syntax_service for the active ABI adapter.
struct InternalDiag {
    int32_t severity = 0;       // 1=Warning, 2=Error, 3=Fatal
    int32_t line = -1;          // 1-based
    int32_t column = -1;        // 1-based
    int32_t fixitStartLine = -1;
    int32_t fixitStartCol = -1;
    int32_t fixitEndLine = -1;
    int32_t fixitEndCol = -1;
    std::string messageAcp;     // ANSI/GBK message for Keil Error List
    std::string filePathAcp;    // ANSI/GBK file path
    std::string fixitTextAcp;
};

struct CompletionOutcome {
    bool ok = false;
    std::string completionList;
    bool updateTriggerChar = false;
    char newTriggerChar = 0;
};

struct SignatureOutcome {
    bool ok = false;
    std::string calltip;
    int32_t highlightStart = -1;
    int32_t highlightEnd = -1;
};

struct SyntaxOutcome {
    bool ok = false;
    std::vector<InternalDiag> diagnostics;
};

// Opaque handle owning a version-specific Keil TU block.
// BridgeEngine never dereferences or depends on any Keil binary struct layout.
class IKeilTuHandle {
public:
    virtual ~IKeilTuHandle() = default;

    // Raw pointer returned directly to UV4.exe by CreateTransUnit().
    virtual void* RawAbiPtr() = 0;

    // Reset TU fields when UV4.exe calls CreateTransUnit() for a new action.
    virtual void ResetForAction(int actionKind, const char* filePathAcp, const char* prjPathAcp) = 0;

    // Snapshot input fields under the TU mutex before scheduling completion/calltip.
    virtual TuCompletionSnapshot SnapshotForCompletion() = 0;

    // Snapshot input fields under the TU mutex before scheduling syntax checking.
    virtual TuSyntaxSnapshot SnapshotForSyntax() = 0;

    // Publish completion list and invoke UV4.exe's completion callback outside the TU mutex.
    virtual void PublishCompletion(const CompletionOutcome& outcome) = 0;

    // Publish signature help / calltip and invoke UV4.exe's completion callback outside the TU mutex.
    virtual void PublishSignatureHelp(const SignatureOutcome& outcome) = 0;

    // Publish diagnostics and invoke UV4.exe's syntax callback outside the TU mutex.
    virtual void PublishDiagnostics(const SyntaxOutcome& outcome) = 0;

    // Notify UV4.exe that completion finished without updating the list (e.g. error or no-op).
    virtual void NotifyCompletionDone(bool failed) = 0;
};

// Version-specific Keil ABI adapter (e.g., MDK 5.43, future MDK 5.33, or safe unsupported fallback).
class IKeilAbiAdapter {
public:
    virtual ~IKeilAbiAdapter() = default;

    virtual const char* ProfileName() const = 0;
    virtual bool IsSupported() const { return true; }

    // Allocate a new TU handle with the target Keil version's binary layout.
    virtual std::shared_ptr<IKeilTuHandle> CreateTuHandle() = 0;

    // Unpack UV4.exe's unsaved file vector pointer into version-agnostic copies.
    virtual std::vector<UnsavedFileCopy> UnpackUnsavedFiles(const void* rawUnsavedVec) const = 0;

    // Unpack UV4.exe's project file list vector pointer into normalized wide paths.
    virtual std::vector<std::wstring> UnpackProjectFileList(const void* rawFileListVec) const = 0;

    // Safely invoke UV4.exe's status bar callback (e.g., clearing status in openPrj).
    virtual void NotifyStatusCallback(void* rawStatusCb, const char* text) const = 0;
};

} // namespace fk
