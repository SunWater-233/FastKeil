#include "ui_dispatcher.h"
#include "config.h"

#include <utility>

namespace fk {
namespace {
constexpr wchar_t kClass[] = L"FastKeil.Bridge.Results";
constexpr UINT kReady = WM_APP + 1;
}

bool UiDispatcher::Open() {
    // Keep the window procedure and worker code mapped until matching shutdown.
    // An off-thread Close may have left the class registered. Reuse that
    // reference until the UI can destroy all windows and unregister it.
    if (!module_) {
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                                reinterpret_cast<LPCWSTR>(&WindowProc), &module_)) return false;
        WNDCLASSW wc{};
        wc.hInstance = module_;
        wc.lpszClassName = kClass;
        wc.lpfnWndProc = WindowProc;
        if (!RegisterClassW(&wc)) {
            FreeLibrary(std::exchange(module_, nullptr));
            return false;
        }
    }
    HWND window = CreateWindowExW(0, kClass, L"", 0, 0, 0, 0, 0, HWND_MESSAGE,
                                  nullptr, module_, this);
    if (!window) {
        Close();
        return false;
    }
    std::lock_guard lock(mu_);
    window_ = window;
    return true;
}

void UiDispatcher::Close() {
    HWND window;
    {
        std::lock_guard lock(mu_);
        window = std::exchange(window_, nullptr);
        ClearLocked("shutdown");
    }
    // Never hold mu_ across DestroyWindow (synchronous WM_NCDESTROY).
    if (window && !DestroyWindow(window)) {
        // An unexpected off-thread shutdown cannot destroy the UI's window.
        // Leave the disabled procedure mapped rather than wait for the UI.
        LogMsg(1, "Result window destruction failed (%lu)", GetLastError());
        PostMessageW(window, WM_CLOSE, 0, 0);
        return;
    }
    if (module_ && UnregisterClassW(kClass, module_))
        FreeLibrary(std::exchange(module_, nullptr));
}

bool UiDispatcher::Post(uint64_t id, std::stop_token cancel, std::function<void()> run) {
    std::lock_guard lock(mu_);
    if (!window_ || cancel.stop_requested()) return false;
    pending_.push_back({id, cancel, std::move(run)});
    if (!awake_ && !PostMessageW(window_, kReady, 0, 0)) {
        pending_.pop_back();
        return false;
    }
    awake_ = true;
    return true;
}

void UiDispatcher::DiscardCancelled() {
    std::lock_guard lock(mu_);
    std::erase_if(pending_, [](const Item& item) {
        if (!item.cancel.stop_requested()) return false;
        LogMsg(2, "Result #%llu dropped: cancelled", item.id);
        return true;
    });
}

void UiDispatcher::ClearLocked(const char* reason) {
    for (const auto& item : pending_)
        LogMsg(2, "Result #%llu dropped: %s", item.id, reason);
    pending_.clear();
    awake_ = false;
}

void UiDispatcher::Drain(HWND hwnd) {
    // Keep awake_ set through the host call. A nested message loop must not
    // deliver a second result into a TU that the host is still reading.
    for (;;) {
        Item item;
        {
            std::lock_guard lock(mu_);
            if (window_ != hwnd) return;
            if (pending_.empty()) {
                awake_ = false;
                return;
            }
            item = std::move(pending_.front());
            pending_.pop_front();
        }
        try {
            item.run();
        } catch (...) {
            LogMsg(1, "Result #%llu dispatch failed", item.id);
        }
    }
}

LRESULT CALLBACK UiDispatcher::WindowProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) {
        auto create = reinterpret_cast<CREATESTRUCTW*>(lp);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
    }
    auto self = reinterpret_cast<UiDispatcher*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (self && msg == kReady) {
        self->Drain(hwnd);
        return 0;
    }
    if (self && msg == WM_NCDESTROY) {
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        std::lock_guard lock(self->mu_);
        if (self->window_ == hwnd) {
            self->window_ = nullptr;
            self->ClearLocked("window destroyed");
        }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace fk
