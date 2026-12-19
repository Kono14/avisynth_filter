// License: https://github.com/CrendKing/avisynth_filter/blob/master/LICENSE.txt

#pragma once

#include "api.h"
#include "macros.h"
#include "util.h"


namespace SynthFilter {

class CSynthFilter;

class RemoteControl {
public:
    explicit RemoteControl(CSynthFilter &filter);
    ~RemoteControl();

    DISABLE_COPYING(RemoteControl)

    auto Start() -> void;
#ifdef AVSF_VAPOURSYNTH
    auto SetPlaybackRate(double rate) -> void;
#endif

private:
    static auto CALLBACK WndProc(HWND hWnd, UINT uMsg, WPARAM wParam, LPARAM lParam) -> LRESULT;

    auto Run() -> void;
    auto OpenWindow(double rate) -> void;
    auto RunMessageLoop() -> void;
    auto PlaybackFps() const -> int;
    auto SendString(HWND hReceiverWindow, ULONG_PTR msgId, std::string_view data) const -> void;
    auto SendString(HWND hReceiverWindow, ULONG_PTR msgId, std::wstring_view data) const -> void;
    auto HandleCopyData(HWND hSenderWindow, const COPYDATASTRUCT *copyData) const -> LRESULT;

    static inline const std::wstring API_CSV_DELIMITER_STR = ConvertUtf8ToWide(API_CSV_DELIMITER);

    std::thread _msgThread;
    HANDLE _wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    std::atomic<bool> _stopping = false;
    std::atomic<double> _requestedRate = 1.0;

    // The following two fields are owned exclusively by the message thread.
    HWND _hWnd = nullptr;
    double _announcedRate = 1.0;

    CSynthFilter &_filter;
};

}
