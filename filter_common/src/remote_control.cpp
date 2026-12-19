// License: https://github.com/CrendKing/avisynth_filter/blob/master/LICENSE.txt

#include "remote_control.h"

#include "constants.h"
#include "filter.h"

#include <cmath>
#include <limits>


namespace SynthFilter {

RemoteControl::RemoteControl(CSynthFilter &filter)
    : _filter(filter) {}

RemoteControl::~RemoteControl() {
    // A window can be replaced while the graph is shutting down. Signal the
    // thread independently of the current HWND, even before its queue exists.
    if (_msgThread.joinable()) {
        _stopping = true;
        SetEvent(_wake);
        _msgThread.join();
    }
    if (_wake) {
        CloseHandle(_wake);
    }
}

auto RemoteControl::Start() -> void {
    if (_wake && !_msgThread.joinable()) {
        _msgThread = std::thread(&RemoteControl::Run, this);
    }
}

#ifdef AVSF_VAPOURSYNTH
auto RemoteControl::SetPlaybackRate(double rate) -> void {
    if (_wake && std::isfinite(rate) && rate > 0 && _requestedRate.exchange(rate) != rate) {
        SetEvent(_wake);
    }
}
#endif

auto CALLBACK RemoteControl::WndProc(HWND hWnd, UINT uMsg, WPARAM wParam, LPARAM lParam) -> LRESULT {
    switch (uMsg) {
    case WM_COPYDATA: {
        const RemoteControl *rc = reinterpret_cast<const RemoteControl *>(GetWindowLongPtrW(hWnd, GWLP_USERDATA));
        if (!rc || rc->_stopping || hWnd != rc->_hWnd) {
            return FALSE;
        }
        return rc->HandleCopyData(reinterpret_cast<HWND>(wParam), reinterpret_cast<const COPYDATASTRUCT *>(lParam));
    }

    case WM_CLOSE: {
        PostQuitMessage(0);
        return 0;
    }

    default:
        return DefWindowProcW(hWnd, uMsg, wParam, lParam);
    }
}

auto RemoteControl::Run() -> void {
#ifdef _DEBUG
    SetThreadDescription(GetCurrentThread(), L"CSynthFilter Remote Control");
#endif

    WNDCLASSA wc {};
    wc.lpfnWndProc = &RemoteControl::WndProc;
    wc.hInstance = g_hInst;
    wc.lpszClassName = API_WND_CLASS_NAME;
    if (RegisterClassA(&wc) == 0) {
        Environment::GetInstance().Log(L"Remote control failed to register window class: %5ld", GetLastError());
        return;
    }

    OpenWindow(_requestedRate.load());
    if (_hWnd) {
        RunMessageLoop();
        DestroyWindow(_hWnd);
        _hWnd = nullptr;
    }

    if (!UnregisterClassA(API_WND_CLASS_NAME, wc.hInstance)) {
        Environment::GetInstance().Log(L"Remote control failed to unregister window class: %5ld", GetLastError());
        return;
    }

    Environment::GetInstance().Log(L"Remote control stopped");
}

auto RemoteControl::OpenWindow(double rate) -> void {
    // SVP reads the source metadata only when discovering a remote window.
    // Keep the old endpoint if Windows cannot create its replacement.
    const HWND next = CreateWindowExA(0, API_WND_CLASS_NAME, nullptr, 0, 0, 0, 0, 0, nullptr, nullptr, g_hInst, nullptr);
    if (!next) {
        Environment::GetInstance().Log(L"Remote control failed to create window: %5ld", GetLastError());
        return;
    }
    SetWindowLongPtrW(next, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
    const HWND previous = _hWnd;
    _announcedRate = rate;
    _hWnd = next;
    if (previous) {
        DestroyWindow(previous);
    }
}

auto RemoteControl::RunMessageLoop() -> void {
    // Coalesce wheel steps and short holds. Never block the streaming thread
    // on window creation or SVP's synchronous WM_COPYDATA requests.
    constexpr ULONGLONG settleMs = 250;
    ULONGLONG deadline = 0;
    while (!_stopping) {
        const auto now = GetTickCount64();
        const DWORD timeout = !deadline ? INFINITE : (now < deadline ? static_cast<DWORD>(deadline - now) : 0);
        const DWORD result = MsgWaitForMultipleObjectsEx(1, &_wake, timeout, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        if (_stopping) {
            break;
        }
        if (result == WAIT_OBJECT_0) {
            deadline = _requestedRate.load() == _announcedRate ? 0 : GetTickCount64() + settleMs;
        } else if (result == WAIT_FAILED) {
            Environment::GetInstance().Log(L"Remote control wait failed: %5ld", GetLastError());
            break;
        } else {
            MSG msg;
            if (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) {
                    break;
                }
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            if (deadline && GetTickCount64() >= deadline && !_stopping) {
                deadline = 0;
                if (const double rate = _requestedRate.load(); rate != _announcedRate) {
                    OpenWindow(rate);
                }
            }
        }
    }
}

auto RemoteControl::PlaybackFps() const -> int {
    const int source = MainFrameServer::GetInstance().GetSourceAvgFrameRate();
    const double effective = source * _announcedRate;
    if (effective < 1 || effective > std::numeric_limits<int>::max()) {
        return source;
    }
    return static_cast<int>(std::lround(effective));
}

auto RemoteControl::SendString(HWND hReceiverWindow, ULONG_PTR msgId, std::string_view data) const -> void {
    if (!hReceiverWindow) {
        return;
    }

    const COPYDATASTRUCT copyData { .dwData = msgId, .cbData = static_cast<DWORD>(data.size()), .lpData = const_cast<char *>(data.data()) };
    SendMessageTimeoutA(hReceiverWindow,
                        WM_COPYDATA,
                        reinterpret_cast<WPARAM>(_hWnd),
                        reinterpret_cast<LPARAM>(&copyData),
                        SMTO_NORMAL | SMTO_ABORTIFHUNG,
                        REMOTE_CONTROL_SMTO_TIMEOUT_MS,
                        nullptr);
}

auto RemoteControl::SendString(HWND hReceiverWindow, ULONG_PTR msgId, std::wstring_view data) const -> void {
    // the API should always send UTF-8 strings
    // convert WCHAR to UTF-8

    std::string utf8Data;
    if (!data.empty()) {
        utf8Data = ConvertWideToUtf8(data);
    }

    SendString(hReceiverWindow, msgId, utf8Data);
}

auto RemoteControl::HandleCopyData(HWND hSenderWindow, const COPYDATASTRUCT *copyData) const -> LRESULT {
    if (copyData == nullptr) {
        return FALSE;
    }

    switch (copyData->dwData) {
    case API_MSG_GET_API_VERSION:
        return API_VERSION;

    case API_MSG_GET_VIDEO_FILTERS:
        SendString(hSenderWindow, copyData->dwData, JoinStrings(_filter.GetVideoFilterNames(), API_CSV_DELIMITER_STR));
        return TRUE;

    case API_MSG_GET_INPUT_WIDTH:
        return _filter.GetInputFormat().videoInfo.width;

    case API_MSG_GET_INPUT_HEIGHT:
        return _filter.GetInputFormat().videoInfo.height;

    case API_MSG_GET_INPUT_PAR:
        return static_cast<LRESULT>(llMulDiv(_filter.GetInputFormat().pixelAspectRatioNum, PAR_SCALE_FACTOR, _filter.GetInputFormat().pixelAspectRatioDen, 0));

    case API_MSG_GET_CURRENT_INPUT_FPS:
        // Preserve the measured rate at normal speed (including VFR).
        return _announcedRate == 1.0 ? _filter.frameHandler->GetCurrentInputFrameRate() : PlaybackFps();

    case API_MSG_GET_INPUT_SOURCE_PATH:
        if (_announcedRate != 1.0) {
            // With a real file SVP prefers MediaInfo's original fps. A nonempty
            // stream name makes SVP use the effective rate for this session.
            SendString(hSenderWindow, copyData->dwData, std::format("VapourSynth-live-{}.mp4", GetCurrentProcessId()));
        } else {
            SendString(hSenderWindow, copyData->dwData, _filter.GetVideoSourcePath().native());
        }
        return TRUE;

    case API_MSG_GET_INPUT_CODEC:
        return _filter.GetInputFormat().GetCodecFourCC();

    case API_MSG_GET_INPUT_HDR_TYPE:
        return _filter.GetInputFormat().hdrType;

    case API_MSG_GET_INPUT_HDR_LUMINANCE:
        return _filter.GetInputFormat().hdrLuminance;

    case API_MSG_GET_SOURCE_AVG_FPS:
        return PlaybackFps();

    case API_MSG_GET_CURRENT_OUTPUT_FPS:
        return _filter.frameHandler->GetCurrentOutputFrameRate();

    case API_MSG_GET_AVS_STATE:
        return static_cast<LRESULT>(_filter.GetFrameServerState());

    case API_MSG_GET_AVS_ERROR:
        if (const std::optional<std::string> optFrameServerError = MainFrameServer::GetInstance().GetErrorString()) {
            SendString(hSenderWindow, copyData->dwData, *optFrameServerError);
            return TRUE;
        }

        return FALSE;

    case API_MSG_GET_AVS_SOURCE_FILE: {
        const std::filesystem::path &effectiveScriptPath = FrameServerCommon::GetInstance().GetScriptPath();
        if (effectiveScriptPath.empty()) {
            return FALSE;
        }

        SendString(hSenderWindow, copyData->dwData, effectiveScriptPath.native());
        return TRUE;
    }

    case API_MSG_SET_AVS_SOURCE_FILE: {
        const char *newScriptPathPtr = static_cast<const char *>(copyData->lpData);
        _filter.ReloadScript(std::filesystem::path(newScriptPathPtr, newScriptPathPtr + copyData->cbData));
        return TRUE;
    }

    default:
        return FALSE;
    }
}

}
