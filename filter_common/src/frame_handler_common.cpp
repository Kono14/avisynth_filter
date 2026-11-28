// License: https://github.com/CrendKing/avisynth_filter/blob/master/LICENSE.txt

#include "constants.h"
#include "filter.h"


namespace SynthFilter {

namespace {

auto GetSourceRect(const VIDEOINFOHEADER *vih, const BITMAPINFOHEADER *bmi) -> RECT {
    if (IsRectEmpty(&vih->rcSource)) {
        return { .left = 0, .top = 0, .right = bmi->biWidth, .bottom = std::abs(bmi->biHeight) };
    }

    return vih->rcSource;
}

/*
 * Return a copy of the connected output media type, updated with the properties of the candidate media type that do not affect
 * the memory layout of the output samples (frame rate, aspect ratio, interlace and color flags).
 * Return nullopt if the candidate needs a different sample layout, which requires a full reconnection with downstream.
 */
auto AdjustConnectedMediaType(const CMediaType &connected, const CMediaType &candidate) -> std::optional<CMediaType> {
    if (connected.majortype != candidate.majortype || connected.subtype != candidate.subtype || connected.formattype != candidate.formattype) {
        return std::nullopt;
    }

    const BITMAPINFOHEADER *connectedBmi = Format::GetBitmapInfo(connected);
    const BITMAPINFOHEADER *candidateBmi = Format::GetBitmapInfo(candidate);
    if (connectedBmi == nullptr || candidateBmi == nullptr) {
        return std::nullopt;
    }

    // VIDEOINFOHEADER and VIDEOINFOHEADER2 share the same layout up to AvgTimePerFrame
    const VIDEOINFOHEADER *connectedVih = reinterpret_cast<const VIDEOINFOHEADER *>(connected.Format());
    const VIDEOINFOHEADER *candidateVih = reinterpret_cast<const VIDEOINFOHEADER *>(candidate.Format());
    const RECT connectedRect = GetSourceRect(connectedVih, connectedBmi);
    const RECT candidateRect = GetSourceRect(candidateVih, candidateBmi);

    // downstream may have widened biWidth to its preferred stride, so only require the connected stride to be wide enough
    if (!EqualRect(&connectedRect, &candidateRect)
        || connectedBmi->biHeight != candidateBmi->biHeight
        || connectedBmi->biBitCount != candidateBmi->biBitCount
        || connectedBmi->biCompression != candidateBmi->biCompression
        || connectedBmi->biWidth < candidateBmi->biWidth) {
        return std::nullopt;
    }

    CMediaType adjusted(connected);
    reinterpret_cast<VIDEOINFOHEADER *>(adjusted.Format())->AvgTimePerFrame = candidateVih->AvgTimePerFrame;

    if (adjusted.formattype == FORMAT_VideoInfo2) {
        VIDEOINFOHEADER2 *adjustedVih2 = reinterpret_cast<VIDEOINFOHEADER2 *>(adjusted.Format());
        const VIDEOINFOHEADER2 *candidateVih2 = reinterpret_cast<const VIDEOINFOHEADER2 *>(candidate.Format());
        adjustedVih2->dwInterlaceFlags = candidateVih2->dwInterlaceFlags;
        adjustedVih2->dwPictAspectRatioX = candidateVih2->dwPictAspectRatioX;
        adjustedVih2->dwPictAspectRatioY = candidateVih2->dwPictAspectRatioY;
        adjustedVih2->dwControlFlags = candidateVih2->dwControlFlags;
    }

    return adjusted;
}

}

FrameHandler::FrameHandler(CSynthFilter &filter)
    : _filter(filter) {
    ResetInput();
}

FrameHandler::~FrameHandler() {
    if (_workerThread.joinable()) {
        _isStopping = true;

        // the paired BeginFlush() is in StopStreaming()
        WaitForWorkerLatch();
        EndFlush();

        _workerThread.join();
    }
}

auto FrameHandler::StartWorker() -> void {
    if (!_workerThread.joinable()) {
        _isStopping = false;
        _workerThread = std::thread(&FrameHandler::WorkerProc, this);
    }
}

auto FrameHandler::WaitForWorkerLatch() -> void {
    _isWorkerLatched.wait(false);
}

auto FrameHandler::UpdateExtraSrcBuffer() -> void {
    if (const int sourceAvgFps = MainFrameServer::GetInstance().GetSourceAvgFrameRate();
        _nextSourceFrameNb % (sourceAvgFps / FRAME_RATE_SCALE_FACTOR) == 0) {
        const double ratio = static_cast<double>(_currentInputFrameRate) / sourceAvgFps;
        Environment::GetInstance().Log(L"Source rate ratio %5f", ratio);
        if (ratio < 1 - EXTRA_SRC_BUFFER_CHANGE_THRESHOLD) {
            _extraSrcBuffer += Environment::GetInstance().GetExtraSrcBufferIncStep();
        } else if (ratio > 1 + EXTRA_SRC_BUFFER_CHANGE_THRESHOLD) {
            _extraSrcBuffer -= Environment::GetInstance().GetExtraSrcBufferDecStep();
        }

        _extraSrcBuffer = std::clamp(_extraSrcBuffer, Environment::GetInstance().GetMinExtraSrcBuffer(), Environment::GetInstance().GetMaxExtraSrcBuffer());
    }
}

auto FrameHandler::GetInputBufferSize() const -> int {
    const std::shared_lock sharedSourceLock(_sourceMutex);

    return static_cast<int>(_sourceFrames.size());
}

auto FrameHandler::RefreshFrameRatesTemplate(int sampleNb, int &checkpointSampleNb, std::chrono::steady_clock::time_point &checkpointTime, int &currentFrameRate) -> void {
    const std::chrono::steady_clock::time_point currentTime = std::chrono::steady_clock::now();
    bool reachCheckpoint = checkpointTime.time_since_epoch().count() == 0;

    if (const std::chrono::steady_clock::duration elapsed = currentTime - checkpointTime; elapsed >= STATUS_PAGE_TIMER_INTERVAL) {
        currentFrameRate = static_cast<int>(
            llMulDiv((static_cast<LONGLONG>(sampleNb) - checkpointSampleNb) * FRAME_RATE_SCALE_FACTOR, NANOSECONDS, std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count(), 0));
        reachCheckpoint = true;
    }

    if (reachCheckpoint) {
        checkpointSampleNb = sampleNb;
        checkpointTime = currentTime;
    }
}

auto FrameHandler::GarbageCollect(int srcFrameNb) -> void {
    const std::unique_lock uniqueSourceLock(_sourceMutex);

    const size_t dbgPreSize = _sourceFrames.size();

    // search for all previous frames in case of some source frames are never used
    // this could happen by plugins that decrease frame rate
    const auto sourceEnd = _sourceFrames.end();
    for (auto iter = _sourceFrames.begin(); iter != sourceEnd && iter->first <= srcFrameNb; iter = _sourceFrames.begin()) {
        _sourceFrames.erase(iter);
    }

    _addInputSampleCv.notify_all();

    Environment::GetInstance().Log(L"GarbageCollect frames until %6d pre size %3zd post size %3zd", srcFrameNb, dbgPreSize, _sourceFrames.size());
}

auto FrameHandler::ChangeOutputFormat() -> bool {
    Environment::GetInstance().Log(L"Upstream proposes to change input format: name %ls, width %5ld, height %5ld",
                                   _filter._inputVideoFormat.pixelFormat->name,
                                   _filter._inputVideoFormat.bmi.biWidth,
                                   _filter._inputVideoFormat.bmi.biHeight);

    _filter.StopStreaming();

    _filter._isInputMediaTypeChanged = false;
    _filter._needReloadScript = false;

    AuxFrameServer::GetInstance().ReloadScript(_filter.m_pInput->CurrentMediaType(), true);
    auto potentialOutputMediaTypes = _filter.InputToOutputMediaType(&_filter.m_pInput->CurrentMediaType());

    bool isOutputMediaTypeSettled = false;
    bool notifyChangedOutputMediaType = false;

    /*
     * ReceiveConnection() runs on the streaming thread while the filter is flushing. Some renderers (e.g. madVR) acquire locks of
     * upstream filters inside ReceiveConnection(). If the application seeks or pauses at the same time, it holds such lock while
     * waiting for our flush to finish, and the graph deadlocks (issue #108). Script reloads (e.g. from SVP) usually keep the
     * sample layout, so avoid the reconnection whenever possible:
     *   - if the output media type is unchanged, keep the connection without calling downstream at all
     *   - if only properties like frame rate or aspect ratio change, use QueryAccept() and attach the new media type to the next sample
     */
    {
        const CMediaType &connectedMediaType = _filter.m_pOutput->CurrentMediaType();

        for (const CMediaType &outputMediaType : potentialOutputMediaTypes) {
            const std::optional<CMediaType> adjustedMediaType = AdjustConnectedMediaType(connectedMediaType, outputMediaType);
            if (!adjustedMediaType) {
                continue;
            }

            if (*adjustedMediaType == connectedMediaType) {
                Environment::GetInstance().Log(L"Output media type is unchanged, keep the current output connection");
                isOutputMediaTypeSettled = true;
                break;
            }

            /*
             * madVR acquires a lock of the upstream source filter on every path that announces a new media type (QueryAccept(),
             * ReceiveConnection() and Receive() of a sample carrying the media type), while the seeking thread holds that lock and
             * waits for either this filter or madVR to flush. The connected media type can not tell if downstream already knows the
             * candidate, because renderers drop fields in their counter proposal (madVR zeroes dwControlFlags). Thus compare with
             * what we announced last time. Samples carry their own time stamps, so a mere frame rate change is not announced either
             */
            if (std::optional<CMediaType> announcedMediaType = AdjustConnectedMediaType(_filter._announcedOutputMediaType, outputMediaType)) {
                reinterpret_cast<VIDEOINFOHEADER *>(announcedMediaType->Format())->AvgTimePerFrame =
                    reinterpret_cast<const VIDEOINFOHEADER *>(_filter._announcedOutputMediaType.Format())->AvgTimePerFrame;

                if (*announcedMediaType == _filter._announcedOutputMediaType) {
                    Environment::GetInstance().Log(L"Output media type is already announced, keep the current output connection");
                    isOutputMediaTypeSettled = true;
                    break;
                }
            }

            Environment::GetInstance().Log(L"Query downstream for the new output media type with the same sample layout");
            if (_filter.m_pOutput->GetConnected()->QueryAccept(&*adjustedMediaType) == S_OK) {
                Environment::GetInstance().Log(L"Downstream accepts the new output media type with the same sample layout: output %ls",
                                               Format::LookupMediaSubtype(adjustedMediaType->subtype)->name);
                _filter.m_pOutput->SetMediaType(&*adjustedMediaType);
                _filter._announcedOutputMediaType = *adjustedMediaType;
                _filter._outputVideoFormat = Format::GetVideoFormat(*adjustedMediaType, &AuxFrameServer::GetInstance());
                isOutputMediaTypeSettled = true;
                notifyChangedOutputMediaType = true;
                break;
            }
        }
    }

    if (!isOutputMediaTypeSettled) {
        if (const auto newOutputMediaTypeIter = std::ranges::find_if(potentialOutputMediaTypes,
            [this, &notifyChangedOutputMediaType](const CMediaType &outputMediaType) -> bool {
                /*
                 * "QueryAccept (Downstream)" forces the downstream to use the new output media type as-is, which may lead to wrong rendering result
                 * "ReceiveConnection" allows downstream to counter-propose suitable media type for the connection
                 * after ReceiveConnection(), the next output sample should carry the new output media type, which is handled in PrepareOutputSample()
                 */

                const bool result = SUCCEEDED(_filter.m_pOutput->GetConnected()->ReceiveConnection(_filter.m_pOutput, &outputMediaType));
                Environment::GetInstance().Log(L"Attempt to reconnect output pin with media type: output %ls result %d",
                                               Format::LookupMediaSubtype(outputMediaType.subtype)->name,
                                               result);
                if (result) {
                    _filter.m_pOutput->SetMediaType(&outputMediaType);
                    _filter._announcedOutputMediaType = outputMediaType;
                    _filter._outputVideoFormat = Format::GetVideoFormat(outputMediaType, &AuxFrameServer::GetInstance());
                    notifyChangedOutputMediaType = true;
                }

                return result;
            });
            newOutputMediaTypeIter == potentialOutputMediaTypes.end()) {
            Environment::GetInstance().Log(L"Downstream does not accept any of the new output media types");
            _filter.AbortPlayback(VFW_E_TYPE_NOT_ACCEPTED);
            return false;
        }
    }

    _filter.StartStreaming();

    // set after StartStreaming(), because ending the flush calls ResetInput(), which clears this flag
    if (notifyChangedOutputMediaType) {
        _notifyChangedOutputMediaType = true;
    }

    return true;
}

auto FrameHandler::RefreshInputFrameRates(int frameNb) -> void {
    RefreshFrameRatesTemplate(frameNb, _frameRateCheckpointInputSampleNb, _frameRateCheckpointInputSampleTime, _currentInputFrameRate);
}

auto FrameHandler::RefreshOutputFrameRates(int frameNb) -> void {
    RefreshFrameRatesTemplate(frameNb, _frameRateCheckpointOutputFrameNb, _frameRateCheckpointOutputFrameTime, _currentOutputFrameRate);
}

auto FrameHandler::RefreshDeliveryFrameRates(int frameNb) -> void {
    RefreshFrameRatesTemplate(frameNb, _frameRateCheckpointDeliveryFrameNb, _frameRateCheckpointDeliveryFrameTime, _currentDeliveryFrameRate);
}

}
