#pragma once

#include <windows.h>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <stop_token>

namespace fk {

// One message-only window per loaded bridge, owned by the InitDll UI thread.
// Windows messages are wakeups only. All payloads stay in the owning DLL.
class UiDispatcher {
public:
    bool Open();
    void Close();
    bool Post(uint64_t id, std::stop_token cancel, std::function<void()> run);
    void DiscardCancelled();

private:
    static LRESULT CALLBACK WindowProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    void Drain(HWND hwnd);
    void ClearLocked(const char* reason);

    struct Item {
        uint64_t id;
        std::stop_token cancel;
        std::function<void()> run;
    };
    std::mutex mu_;
    std::deque<Item> pending_;
    HWND window_ = nullptr;
    HMODULE module_ = nullptr;
    bool awake_ = false;
};

} // namespace fk
