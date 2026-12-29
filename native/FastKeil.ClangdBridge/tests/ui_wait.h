#pragma once

#include <windows.h>
#include <chrono>

// A simulated UV4 UI must dispatch messages while waiting for the bridge.
template<class Predicate>
bool PumpUntil(std::chrono::milliseconds timeout, Predicate ready) {
    using namespace std::chrono;
    const auto end = steady_clock::now() + timeout;
    while (!ready()) {
        const auto left = ceil<milliseconds>(end - steady_clock::now()).count();
        if (left <= 0) return false;
        MSG msg{};
        if (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        } else if (MsgWaitForMultipleObjectsEx(0, nullptr, static_cast<DWORD>(left),
                                               QS_ALLINPUT, MWMO_INPUTAVAILABLE) == WAIT_FAILED) {
            return false;
        }
    }
    return true;
}
