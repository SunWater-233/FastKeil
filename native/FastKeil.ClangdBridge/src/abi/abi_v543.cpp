#include "abi_adapter.h"

#include "config.h"
#include "encoding.h"
#include "keil_abi_v543.h"

#include <windows.h>
#include <string>
#include <utility>
#include <vector>

namespace fk::abi {

namespace {

using v543::DiagItem;
using v543::TUData;
using v543::UvCallbackFn;
using v543::UvUnsavedFile;

constexpr int kMsgSyntaxReady     = 0x49;
constexpr int kMsgCompletionReady = 0x4c;
constexpr int kMsgStatusBarText   = 0x835;

class V543TuHandle final : public IKeilTuHandle {
public:
    V543TuHandle() {
        data_.hMutex = CreateMutexW(nullptr, FALSE, nullptr);
        data_.pDepsVector = &deps_;
    }

    ~V543TuHandle() override {
        if (data_.hMutex) {
            CloseHandle(data_.hMutex);
            data_.hMutex = nullptr;
        }
    }

    void* RawAbiPtr() override {
        return &data_;
    }

    void ResetForAction(int actionKind, const char* filePathAcp, const char* prjPathAcp) override {
        // Match original UVAC.dll 0x1001d5c0 reset behavior
        WaitForSingleObject(data_.hMutex, INFINITE);
        data_.actionKind = actionKind;
        data_.filePath = filePathAcp ? filePathAcp : "";
        data_.prjPath = prjPathAcp ? prjPathAcp : "";
        data_.compilerFlags &= ~1u;
        data_.defines = nullptr;
        data_.includePaths = nullptr;
        data_.preIncludes = nullptr;
        data_.extraFlags = nullptr;
        data_.calltipResult.clear();
        data_.hasError = 0;
        ReleaseMutex(data_.hMutex);
    }

    TuCompletionSnapshot SnapshotForCompletion() override {
        TuCompletionSnapshot snap;
        WaitForSingleObject(data_.hMutex, INFINITE);
        data_.calltipResult = data_.currentWord;
        FillTuArgsLocked(snap.args);
        snap.line = data_.line;
        snap.column = data_.column;
        snap.caretLine = data_.caretLine;
        snap.caretCol = data_.caretCol;
        snap.actionKind = data_.actionKind;
        snap.triggerChar = data_.triggerChar;
        snap.listSeparator = data_.listSeparator ? data_.listSeparator : ' ';
        snap.currentWord = data_.currentWord;
        ReleaseMutex(data_.hMutex);
        return snap;
    }

    TuSyntaxSnapshot SnapshotForSyntax() override {
        TuSyntaxSnapshot snap;
        WaitForSingleObject(data_.hMutex, INFINITE);
        FillTuArgsLocked(snap.args);
        snap.needReparse = (data_.needReparse != 0);
        data_.needReparse = 0;
        ReleaseMutex(data_.hMutex);
        return snap;
    }

    void PublishCompletion(const CompletionOutcome& outcome) override {
        UvCallbackFn cb = nullptr;
        WaitForSingleObject(data_.hMutex, INFINITE);
        data_.completionList = outcome.completionList;
        if (outcome.updateTriggerChar) {
            data_.triggerChar = outcome.newTriggerChar;
        }
        data_.hasError = outcome.ok ? 0 : 1;
        cb = data_.callback;
        ReleaseMutex(data_.hMutex);
        if (cb) cb(kMsgCompletionReady, &data_);
    }

    void PublishSignatureHelp(const SignatureOutcome& outcome) override {
        UvCallbackFn cb = nullptr;
        WaitForSingleObject(data_.hMutex, INFINITE);
        data_.calltipResult = outcome.calltip;
        data_.calltipHighlightStart = outcome.highlightStart;
        data_.calltipHighlightEnd = outcome.highlightEnd;
        data_.hasError = outcome.ok ? 0 : 1;
        cb = data_.callback;
        ReleaseMutex(data_.hMutex);
        if (cb) cb(kMsgCompletionReady, &data_);
    }

    void PublishDiagnostics(const SyntaxOutcome& outcome) override {
        std::vector<DiagItem> abiDiags;
        abiDiags.reserve(outcome.diagnostics.size());
        for (const auto& src : outcome.diagnostics) {
            DiagItem dst;
            dst.severity = src.severity;
            dst.line = src.line;
            dst.column = src.column;
            dst.fixitStartLine = src.fixitStartLine;
            dst.fixitStartCol = src.fixitStartCol;
            dst.fixitEndLine = src.fixitEndLine;
            dst.fixitEndCol = src.fixitEndCol;
            dst.message = src.messageAcp;
            dst.filePath = src.filePathAcp;
            dst.fixitText = src.fixitTextAcp;
            abiDiags.push_back(std::move(dst));
        }

        UvCallbackFn cb = nullptr;
        WaitForSingleObject(data_.hMutex, INFINITE);
        data_.diagMap2 = std::move(data_.diagMap);
        data_.diagMap.clear();
        data_.skippedRanges.clear();
        if (!abiDiags.empty()) {
            data_.diagMap[data_.filePath] = std::move(abiDiags);
        }
        data_.hasError = outcome.ok ? 0 : 1;
        cb = data_.callback;
        ReleaseMutex(data_.hMutex);
        if (cb) cb(kMsgSyntaxReady, &data_);
    }

    void NotifyCompletionDone(bool failed) override {
        UvCallbackFn cb = nullptr;
        WaitForSingleObject(data_.hMutex, INFINITE);
        if (failed) data_.hasError = 1;
        cb = data_.callback;
        ReleaseMutex(data_.hMutex);
        if (cb) cb(kMsgCompletionReady, &data_);
    }

private:
    void FillTuArgsLocked(TuArgs& out) const {
        out.filePathW = NormalizePathWide(AcpToWide(data_.filePath));
        out.prjPathW = data_.prjPath.empty() ? L"" : NormalizePathWide(AcpToWide(data_.prjPath));
        out.compilerFlags = data_.compilerFlags;
        out.defines = data_.defines ? data_.defines : "";
        out.includePaths = data_.includePaths ? data_.includePaths : "";
        out.preIncludes = data_.preIncludes ? data_.preIncludes : "";
        out.extraFlags = data_.extraFlags ? data_.extraFlags : "";
        out.valid = true;
    }

    TUData data_;
    std::vector<void*> deps_;
};

class V543AbiAdapter final : public IKeilAbiAdapter {
public:
    explicit V543AbiAdapter(const char* profileName) : profileName_(profileName ? profileName : "v543") {}

    const char* ProfileName() const override {
        return profileName_;
    }

    std::shared_ptr<IKeilTuHandle> CreateTuHandle() override {
        return std::make_shared<V543TuHandle>();
    }

    std::vector<UnsavedFileCopy> UnpackUnsavedFiles(const void* rawUnsavedVec) const override {
        std::vector<UnsavedFileCopy> out;
        const auto* vec = static_cast<const std::vector<UvUnsavedFile>*>(rawUnsavedVec);
        if (!vec) return out;
        out.reserve(vec->size());
        for (const auto& u : *vec) {
            if (!u.filename || !*u.filename) continue;
            UnsavedFileCopy c;
            c.pathW = NormalizePathWide(AcpToWide(u.filename));
            c.uri = PathWideToFileUri(c.pathW);
            c.padTrailing = (u.padTrailing != 0);
            if (u.contents && u.length > 0) {
                c.rawBytes.assign(u.contents, u.length);
            }
            if (c.padTrailing) {
                c.rawBytes.append("  ");
            }
            out.push_back(std::move(c));
        }
        return out;
    }

    std::vector<std::wstring> UnpackProjectFileList(const void* rawFileListVec) const override {
        std::vector<std::wstring> out;
        const auto* fileList = static_cast<const std::vector<std::string>*>(rawFileListVec);
        if (!fileList) return out;
        out.reserve(fileList->size());
        for (const auto& f : *fileList) {
            if (!f.empty()) out.push_back(NormalizePathWide(AcpToWide(f)));
        }
        return out;
    }

    void NotifyStatusCallback(void* rawStatusCb, const char* text) const override {
        auto cb = reinterpret_cast<UvCallbackFn>(rawStatusCb);
        if (cb) {
            cb(kMsgStatusBarText, const_cast<char*>(text ? text : ""));
        }
    }

private:
    const char* profileName_;
};

class UnsupportedAbiAdapter final : public IKeilAbiAdapter {
public:
    explicit UnsupportedAbiAdapter(std::string reason) : reason_(std::move(reason)) {}

    const char* ProfileName() const override { return "unsupported"; }
    bool IsSupported() const override { return false; }

    std::shared_ptr<IKeilTuHandle> CreateTuHandle() override { return nullptr; }
    std::vector<UnsavedFileCopy> UnpackUnsavedFiles(const void*) const override { return {}; }
    std::vector<std::wstring> UnpackProjectFileList(const void*) const override { return {}; }
    void NotifyStatusCallback(void*, const char*) const override {}

private:
    std::string reason_;
};

} // namespace

std::shared_ptr<IKeilAbiAdapter> CreateV543AbiAdapter(const char* profileName) {
    return std::make_shared<V543AbiAdapter>(profileName);
}

std::shared_ptr<IKeilAbiAdapter> CreateUnsupportedAbiAdapter(std::string reason) {
    return std::make_shared<UnsupportedAbiAdapter>(std::move(reason));
}

std::shared_ptr<IKeilAbiAdapter> CreateAbiAdapter(AbiProfileId profile, const KeilHostInfo& host) {
    switch (profile) {
        case AbiProfileId::V533:
            // Disassembly-verified: MDK 5.33.0.0 (MSVC 14.00 /MT) shares identical TUData (0x2cc),
            // DiagItem (0x64), UvUnsavedFile (0x10), map/list node sizes, and callback IDs with 5.43.
            return CreateV543AbiAdapter("v533");
        case AbiProfileId::V543:
            return CreateV543AbiAdapter("v543");
        case AbiProfileId::Unsupported: {
            std::string reason = "Unverified Keil UV4.exe version '" +
                                 (host.versionString.empty() ? std::string("unknown") : host.versionString) +
                                 "'. Set abi_profile=v543 in clangd-bridge.ini only for explicit ABI testing.";
            LogMsg(1, "ABI adapter disabled: %s", reason.c_str());
            return CreateUnsupportedAbiAdapter(std::move(reason));
        }
    }
    return CreateUnsupportedAbiAdapter("Unknown ABI profile");
}

} // namespace fk::abi
