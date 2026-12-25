#include "syntax_service.h"

#include "config.h"
#include "encoding.h"

namespace fk {

std::vector<InternalDiag> BuildKeilDiagnostics(const PublishedDiagnostics& pd,
                                               std::string_view rawBuf,
                                               bool wasAcp,
                                               bool utf8Offsets,
                                               const std::wstring& filePathW) {
    const auto& cfgMgr = ConfigManager::Instance();
    std::string fileAcp = WideToAcp(filePathW);
    std::string fileUtf8 = WideToUtf8(filePathW);

    std::vector<InternalDiag> diagList;
    diagList.reserve(pd.items.size());

    for (const auto& d : pd.items) {
        KeilPos kp = MapLspPosToKeil(rawBuf, wasAcp, d.startLine0, d.startChar0, utf8Offsets);
        if (cfgMgr.ShouldIgnoreDiagnostic(fileUtf8, kp.line)) continue;

        InternalDiag item;
        // Map LSP severity (1=Error, 2=Warning, 3=Info, 4=Hint) -> Keil severity (1=Warning, 2=Error)
        if (d.severity == 1) item.severity = 2;
        else if (d.severity == 2) item.severity = 1;
        else continue; // skip Info/Hint noise

        item.line = static_cast<int32_t>(kp.line);
        item.column = static_cast<int32_t>(kp.column);

        std::string msg = d.message;
        if (item.severity == 1) {
            size_t wpos = msg.rfind(" [-W");
            if (wpos != std::string::npos && msg.back() == ']') {
                msg.resize(wpos);
            }
        }
        item.messageAcp = Utf8ToAcp(msg);
        item.filePathAcp = fileAcp;
        diagList.push_back(std::move(item));
    }

    return diagList;
}

} // namespace fk
