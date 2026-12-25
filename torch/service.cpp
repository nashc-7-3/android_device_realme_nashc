//
// SPDX-FileCopyrightText: 2026 The LineageOS Project
// SPDX-License-Identifier: Apache-2.0
//

#define LOG_TAG "nashc-torch-provider"

#include <aidl/android/hardware/camera/common/CameraDeviceStatus.h>
#include <aidl/android/hardware/camera/common/CameraResourceCost.h>
#include <aidl/android/hardware/camera/common/Status.h>
#include <aidl/android/hardware/camera/common/TorchModeStatus.h>
#include <aidl/android/hardware/camera/common/VendorTagSection.h>
#include <aidl/android/hardware/camera/device/BnCameraDevice.h>
#include <aidl/android/hardware/camera/device/BnCameraDeviceSession.h>
#include <aidl/android/hardware/camera/device/BufferCache.h>
#include <aidl/android/hardware/camera/device/BufferStatus.h>
#include <aidl/android/hardware/camera/device/CameraMetadata.h>
#include <aidl/android/hardware/camera/device/CameraOfflineSessionInfo.h>
#include <aidl/android/hardware/camera/device/CaptureRequest.h>
#include <aidl/android/hardware/camera/device/CaptureResult.h>
#include <aidl/android/hardware/camera/device/ErrorCode.h>
#include <aidl/android/hardware/camera/device/ErrorMsg.h>
#include <aidl/android/hardware/camera/device/HalStream.h>
#include <aidl/android/hardware/camera/device/ICameraDeviceCallback.h>
#include <aidl/android/hardware/camera/device/NotifyMsg.h>
#include <aidl/android/hardware/camera/device/RequestTemplate.h>
#include <aidl/android/hardware/camera/device/ShutterMsg.h>
#include <aidl/android/hardware/camera/device/Stream.h>
#include <aidl/android/hardware/camera/device/StreamBuffer.h>
#include <aidl/android/hardware/camera/device/StreamConfigurationMode.h>
#include <aidl/android/hardware/camera/device/StreamType.h>
#include <aidl/android/hardware/camera/provider/BnCameraProvider.h>
#include <aidl/android/hardware/camera/provider/CameraIdAndStreamCombination.h>
#include <aidl/android/hardware/camera/provider/ConcurrentCameraIdCombination.h>
#include <aidl/android/hardware/camera/provider/ICameraProviderCallback.h>
#include <aidl/android/hardware/common/fmq/MQDescriptor.h>
#include <aidl/android/hardware/common/fmq/SynchronizedReadWrite.h>
#include <aidl/android/hardware/graphics/common/BufferUsage.h>
#include <aidl/android/hardware/graphics/common/PixelFormat.h>

#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/strings.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <cutils/native_handle.h>
#include <fmq/AidlMessageQueue.h>
#include <hardware/gralloc.h>
#include <log/log.h>
#include <sync/sync.h>
#include <system/camera_metadata.h>
#include <ui/GraphicBufferMapper.h>
#include <ui/Rect.h>
#include <unistd.h>
#include <utils/Timers.h>

#include <algorithm>
#include <chrono>
#include <cinttypes>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

using ::aidl::android::hardware::camera::common::CameraDeviceStatus;
using ::aidl::android::hardware::camera::common::CameraResourceCost;
using ::aidl::android::hardware::camera::common::Status;
using ::aidl::android::hardware::camera::common::TorchModeStatus;
using ::aidl::android::hardware::camera::common::VendorTagSection;
using ::aidl::android::hardware::camera::device::BnCameraDevice;
using ::aidl::android::hardware::camera::device::BnCameraDeviceSession;
using ::aidl::android::hardware::camera::device::BufferCache;
using ::aidl::android::hardware::camera::device::BufferStatus;
using ::aidl::android::hardware::camera::device::CameraMetadata;
using ::aidl::android::hardware::camera::device::CameraOfflineSessionInfo;
using ::aidl::android::hardware::camera::device::CaptureRequest;
using ::aidl::android::hardware::camera::device::CaptureResult;
using ::aidl::android::hardware::camera::device::ErrorCode;
using ::aidl::android::hardware::camera::device::ErrorMsg;
using ::aidl::android::hardware::camera::device::HalStream;
using ::aidl::android::hardware::camera::device::ICameraDevice;
using ::aidl::android::hardware::camera::device::ICameraDeviceCallback;
using ::aidl::android::hardware::camera::device::ICameraDeviceSession;
using ::aidl::android::hardware::camera::device::ICameraInjectionSession;
using ::aidl::android::hardware::camera::device::ICameraOfflineSession;
using ::aidl::android::hardware::camera::device::NotifyMsg;
using ::aidl::android::hardware::camera::device::RequestTemplate;
using ::aidl::android::hardware::camera::device::ShutterMsg;
using ::aidl::android::hardware::camera::device::Stream;
using ::aidl::android::hardware::camera::device::StreamBuffer;
using ::aidl::android::hardware::camera::device::StreamConfiguration;
using ::aidl::android::hardware::camera::device::StreamConfigurationMode;
using ::aidl::android::hardware::camera::device::StreamType;
using ::aidl::android::hardware::camera::provider::BnCameraProvider;
using ::aidl::android::hardware::camera::provider::CameraIdAndStreamCombination;
using ::aidl::android::hardware::camera::provider::ConcurrentCameraIdCombination;
using ::aidl::android::hardware::camera::provider::ICameraProviderCallback;
using ::aidl::android::hardware::common::fmq::MQDescriptor;
using ::aidl::android::hardware::common::fmq::SynchronizedReadWrite;
using ::aidl::android::hardware::graphics::common::BufferUsage;
using ::aidl::android::hardware::graphics::common::PixelFormat;
using ::android::AidlMessageQueue;

constexpr size_t kMetadataFmqSize = 64 * 1024;

constexpr char kDeviceName[] = "device@1.1/internal/0";
constexpr const char* kLedCandidates[] = {
    "/sys/class/leds/white:flash-1",
    "/sys/class/leds/white:flash-2",
    "/sys/class/leds/white:torch-1",
    "/sys/class/leds/torch-light0",
};

inline ndk::ScopedAStatus fromStatus(Status status) {
    return status == Status::OK
                   ? ndk::ScopedAStatus::ok()
                   : ndk::ScopedAStatus::fromServiceSpecificError(static_cast<int32_t>(status));
}

struct LedNode {
    std::string brightnessPath;
    int maxBrightness;
};

std::vector<LedNode> discoverLedNodes() {
    std::vector<LedNode> nodes;
    for (const char* base : kLedCandidates) {
        std::string bPath = std::string(base) + "/brightness";
        if (access(bPath.c_str(), F_OK) != 0) continue;

        int maxVal = 1;
        std::string maxStr;
        if (android::base::ReadFileToString(std::string(base) + "/max_brightness", &maxStr)) {
            int parsed = atoi(android::base::Trim(maxStr).c_str());
            if (parsed > 0) maxVal = parsed;
        }
        nodes.push_back({bPath, maxVal});
    }
    return nodes;
}

class TorchState {
  public:
    TorchState() : mLeds(discoverLedNodes()) {
        for (const auto& led : mLeds) {
            if (led.maxBrightness > mMaxLevel) mMaxLevel = led.maxBrightness;
        }
    }

    bool hasLeds() const { return !mLeds.empty(); }
    int32_t maxLevel() const { return mMaxLevel; }

    void setCallback(const std::shared_ptr<ICameraProviderCallback>& cb) {
        std::lock_guard<std::mutex> lock(mLock);
        mCallback = cb;
    }

    bool writeLevel(int32_t level) {
        std::shared_ptr<ICameraProviderCallback> cb;
        bool ok = true;
        {
            std::lock_guard<std::mutex> lock(mLock);
            if (mLeds.empty()) return false;
            int32_t clamped = std::max<int32_t>(0, std::min<int32_t>(level, mMaxLevel));
            for (const auto& led : mLeds) {
                int32_t v = std::min(clamped, led.maxBrightness);
                if (!android::base::WriteStringToFile(std::to_string(v), led.brightnessPath)) {
                    ALOGE("Failed writing %d to %s", v, led.brightnessPath.c_str());
                    ok = false;
                }
            }
            if (ok) mCurrentLevel = clamped;
            cb = mCallback;
        }
        if (ok && cb) {
            cb->torchModeStatusChange(kDeviceName,
                                      level > 0 ? TorchModeStatus::AVAILABLE_ON
                                                : TorchModeStatus::AVAILABLE_OFF);
        }
        return ok;
    }

    int32_t currentLevel() {
        std::lock_guard<std::mutex> lock(mLock);
        return mCurrentLevel;
    }

  private:
    std::mutex mLock;
    std::vector<LedNode> mLeds;
    int32_t mMaxLevel = 1;
    int32_t mCurrentLevel = 0;
    std::shared_ptr<ICameraProviderCallback> mCallback;
};

class TorchCameraSession : public BnCameraDeviceSession {
  public:
    TorchCameraSession(std::shared_ptr<TorchState> state,
                       std::shared_ptr<ICameraDeviceCallback> callback)
        : mState(std::move(state)),
          mCallback(std::move(callback)),
          mRequestQueue(std::make_unique<AidlMessageQueue<int8_t, SynchronizedReadWrite>>(
                  kMetadataFmqSize, false)),
          mResultQueue(std::make_unique<AidlMessageQueue<int8_t, SynchronizedReadWrite>>(
                  kMetadataFmqSize, false)) {
        mWorker = std::thread([this]() { workerLoop(); });
    }

    ~TorchCameraSession() override { closeImpl(); }

    ndk::ScopedAStatus close() override {
        closeImpl();
        return fromStatus(Status::OK);
    }

    ndk::ScopedAStatus configureStreams(const StreamConfiguration& in_requestedConfiguration,
                                        std::vector<HalStream>* _aidl_return) override {
        if (!_aidl_return) return fromStatus(Status::ILLEGAL_ARGUMENT);
        _aidl_return->clear();

        if (in_requestedConfiguration.operationMode != StreamConfigurationMode::NORMAL_MODE ||
            in_requestedConfiguration.streams.empty()) {
            return fromStatus(Status::ILLEGAL_ARGUMENT);
        }

        std::lock_guard<std::mutex> lock(mLock);
        if (mClosed) return fromStatus(Status::INTERNAL_ERROR);

        std::vector<HalStream> out;
        out.reserve(in_requestedConfiguration.streams.size());
        std::unordered_map<int32_t, PixelFormat> configured;
        for (const Stream& stream : in_requestedConfiguration.streams) {
            if (stream.streamType != StreamType::OUTPUT || stream.width != 640 ||
                stream.height != 480) {
                return fromStatus(Status::ILLEGAL_ARGUMENT);
            }
            HalStream hs{};
            hs.id = stream.id;
            hs.overrideDataSpace = stream.dataSpace;
            hs.producerUsage = static_cast<BufferUsage>(
                    static_cast<int64_t>(stream.usage) |
                    static_cast<int64_t>(BufferUsage::CPU_WRITE_OFTEN) |
                    static_cast<int64_t>(BufferUsage::CAMERA_OUTPUT));
            hs.consumerUsage = static_cast<BufferUsage>(0);
            hs.maxBuffers = 4;

            switch (stream.format) {
                case PixelFormat::BLOB:
                case PixelFormat::YCBCR_420_888:
                case PixelFormat::YV12:
                    hs.overrideFormat = stream.format;
                    break;
                case PixelFormat::IMPLEMENTATION_DEFINED:
                    hs.overrideFormat = PixelFormat::YCBCR_420_888;
                    break;
                default:
                    return fromStatus(Status::ILLEGAL_ARGUMENT);
            }
            configured[stream.id] = hs.overrideFormat;
            out.push_back(hs);
        }

        mStreams = std::move(configured);
        for (auto it = mBufferCache.begin(); it != mBufferCache.end();) {
            if (mStreams.find(it->first.first) == mStreams.end()) {
                android::GraphicBufferMapper::get().freeBuffer(it->second);
                it = mBufferCache.erase(it);
            } else {
                ++it;
            }
        }
        *_aidl_return = std::move(out);
        return fromStatus(Status::OK);
    }

    ndk::ScopedAStatus constructDefaultRequestSettings(RequestTemplate in_type,
                                                       CameraMetadata* _aidl_return) override {
        if (!_aidl_return) return fromStatus(Status::ILLEGAL_ARGUMENT);
        uint8_t intent = ANDROID_CONTROL_CAPTURE_INTENT_PREVIEW;
        switch (in_type) {
            case RequestTemplate::PREVIEW:
                intent = ANDROID_CONTROL_CAPTURE_INTENT_PREVIEW;
                break;
            case RequestTemplate::STILL_CAPTURE:
                intent = ANDROID_CONTROL_CAPTURE_INTENT_STILL_CAPTURE;
                break;
            case RequestTemplate::VIDEO_RECORD:
                intent = ANDROID_CONTROL_CAPTURE_INTENT_VIDEO_RECORD;
                break;
            case RequestTemplate::VIDEO_SNAPSHOT:
                intent = ANDROID_CONTROL_CAPTURE_INTENT_VIDEO_SNAPSHOT;
                break;
            default:
                return fromStatus(Status::ILLEGAL_ARGUMENT);
        }

        camera_metadata_t* md = allocate_camera_metadata(16, 256);
        if (!md) return fromStatus(Status::INTERNAL_ERROR);
        const uint8_t controlMode = ANDROID_CONTROL_MODE_AUTO;
        const uint8_t aeMode = ANDROID_CONTROL_AE_MODE_ON;
        const uint8_t afMode = ANDROID_CONTROL_AF_MODE_OFF;
        const uint8_t awbMode = ANDROID_CONTROL_AWB_MODE_AUTO;
        const uint8_t flashMode = ANDROID_FLASH_MODE_OFF;
        add_camera_metadata_entry(md, ANDROID_CONTROL_MODE, &controlMode, 1);
        add_camera_metadata_entry(md, ANDROID_CONTROL_AE_MODE, &aeMode, 1);
        add_camera_metadata_entry(md, ANDROID_CONTROL_AF_MODE, &afMode, 1);
        add_camera_metadata_entry(md, ANDROID_CONTROL_AWB_MODE, &awbMode, 1);
        add_camera_metadata_entry(md, ANDROID_CONTROL_CAPTURE_INTENT, &intent, 1);
        add_camera_metadata_entry(md, ANDROID_FLASH_MODE, &flashMode, 1);
        sort_camera_metadata(md);

        const size_t size = get_camera_metadata_size(md);
        _aidl_return->metadata.resize(size);
        std::memcpy(_aidl_return->metadata.data(), md, size);
        free_camera_metadata(md);
        return fromStatus(Status::OK);
    }

    ndk::ScopedAStatus flush() override {
        std::unique_lock<std::mutex> lock(mLock);
        if (mClosed) return fromStatus(Status::INTERNAL_ERROR);
        mFlushing = true;
        mCond.notify_all();
        mFlushDoneCond.wait(lock, [this]() { return mQueue.empty() && !mInFlight; });
        mFlushing = false;
        return fromStatus(Status::OK);
    }

    ndk::ScopedAStatus getCaptureRequestMetadataQueue(
            MQDescriptor<int8_t, SynchronizedReadWrite>* _aidl_return) override {
        if (!_aidl_return) return fromStatus(Status::ILLEGAL_ARGUMENT);
        *_aidl_return = mRequestQueue->dupeDesc();
        return fromStatus(Status::OK);
    }

    ndk::ScopedAStatus getCaptureResultMetadataQueue(
            MQDescriptor<int8_t, SynchronizedReadWrite>* _aidl_return) override {
        if (!_aidl_return) return fromStatus(Status::ILLEGAL_ARGUMENT);
        *_aidl_return = mResultQueue->dupeDesc();
        return fromStatus(Status::OK);
    }

    ndk::ScopedAStatus isReconfigurationRequired(const CameraMetadata& in_oldSessionParams,
                                                 const CameraMetadata& in_newSessionParams,
                                                 bool* _aidl_return) override {
        if (!_aidl_return) return fromStatus(Status::ILLEGAL_ARGUMENT);
        *_aidl_return = (in_oldSessionParams != in_newSessionParams);
        return fromStatus(Status::OK);
    }

    ndk::ScopedAStatus processCaptureRequest(const std::vector<CaptureRequest>& in_requests,
                                             const std::vector<BufferCache>& in_cachesToRemove,
                                             int32_t* _aidl_return) override {
        if (!_aidl_return) return fromStatus(Status::ILLEGAL_ARGUMENT);
        *_aidl_return = 0;

        std::lock_guard<std::mutex> lock(mLock);
        if (mClosed) return fromStatus(Status::INTERNAL_ERROR);

        for (const BufferCache& cache : in_cachesToRemove) {
            auto it = mBufferCache.find({cache.streamId, cache.bufferId});
            if (it != mBufferCache.end()) {
                android::GraphicBufferMapper::get().freeBuffer(it->second);
                mBufferCache.erase(it);
            }
        }

        for (const CaptureRequest& req : in_requests) {
            if (req.inputBuffer.streamId != -1 || req.outputBuffers.empty()) {
                return fromStatus(Status::ILLEGAL_ARGUMENT);
            }
            for (const StreamBuffer& buf : req.outputBuffers) {
                if (mStreams.find(buf.streamId) == mStreams.end()) {
                    return fromStatus(Status::ILLEGAL_ARGUMENT);
                }
                const auto key = std::make_pair(buf.streamId, buf.bufferId);
                if (!buf.buffer.fds.empty() || !buf.buffer.ints.empty()) {
                    native_handle_t* raw = native_handle_create(
                            static_cast<int>(buf.buffer.fds.size()),
                            static_cast<int>(buf.buffer.ints.size()));
                    if (!raw) return fromStatus(Status::INTERNAL_ERROR);
                    for (size_t i = 0; i < buf.buffer.fds.size(); ++i) {
                        raw->data[i] = buf.buffer.fds[i].get();
                    }
                    for (size_t i = 0; i < buf.buffer.ints.size(); ++i) {
                        raw->data[buf.buffer.fds.size() + i] = buf.buffer.ints[i];
                    }
                    buffer_handle_t imported = nullptr;
                    android::status_t err =
                            android::GraphicBufferMapper::get().importBufferNoValidate(raw,
                                                                                       &imported);
                    native_handle_delete(raw);
                    if (err != android::OK || !imported) {
                        ALOGE("Torch buffer import failed stream=%d buf=%" PRId64 " err=%d",
                              buf.streamId, buf.bufferId, err);
                        return fromStatus(Status::INTERNAL_ERROR);
                    }
                    auto prev = mBufferCache.find(key);
                    if (prev != mBufferCache.end()) {
                        android::GraphicBufferMapper::get().freeBuffer(prev->second);
                    }
                    mBufferCache[key] = imported;
                }
            }

            QueuedRequest queued;
            queued.frameNumber = req.frameNumber;
            if (req.fmqSettingsSize > 0) {
                std::vector<int8_t> raw(req.fmqSettingsSize);
                if (mRequestQueue->read(raw.data(), req.fmqSettingsSize)) {
                    queued.settings.assign(reinterpret_cast<const uint8_t*>(raw.data()),
                                           reinterpret_cast<const uint8_t*>(raw.data()) +
                                                   raw.size());
                }
            } else {
                queued.settings = req.settings.metadata;
            }

            for (const StreamBuffer& buf : req.outputBuffers) {
                QueuedBuffer qb;
                qb.streamId = buf.streamId;
                qb.bufferId = buf.bufferId;
                for (const auto& fd : buf.acquireFence.fds) {
                    if (fd.get() >= 0) {
                        int duped = ::dup(fd.get());
                        if (duped >= 0) {
                            qb.acquireFds.push_back(duped);
                        }
                    }
                }
                queued.buffers.push_back(std::move(qb));
            }
            mQueue.push_back(std::move(queued));
            (*_aidl_return)++;
        }
        mCond.notify_all();
        return fromStatus(Status::OK);
    }

    ndk::ScopedAStatus signalStreamFlush(const std::vector<int32_t>&, int32_t) override {
        return fromStatus(Status::OK);
    }

    ndk::ScopedAStatus switchToOffline(const std::vector<int32_t>&,
                                       CameraOfflineSessionInfo*,
                                       std::shared_ptr<ICameraOfflineSession>* _aidl_return) override {
        if (_aidl_return) *_aidl_return = nullptr;
        return fromStatus(Status::OPERATION_NOT_SUPPORTED);
    }

    ndk::ScopedAStatus repeatingRequestEnd(int32_t, const std::vector<int32_t>&) override {
        return fromStatus(Status::OK);
    }

  private:
    struct QueuedBuffer {
        int32_t streamId = -1;
        int64_t bufferId = 0;
        std::vector<int> acquireFds;
    };

    struct QueuedRequest {
        int32_t frameNumber = 0;
        std::vector<uint8_t> settings;
        std::vector<QueuedBuffer> buffers;
    };

    void closeImpl() {
        {
            std::lock_guard<std::mutex> lock(mLock);
            if (mClosed) return;
            mClosed = true;
            mFlushing = true;
            mCond.notify_all();
        }
        if (mWorker.joinable()) {
            mWorker.join();
        }
        for (const auto& [key, handle] : mBufferCache) {
            (void)key;
            android::GraphicBufferMapper::get().freeBuffer(handle);
        }
        mBufferCache.clear();
        if (mSessionTorchActive) {
            mState->writeLevel(0);
            mSessionTorchActive = false;
        }
    }

    void updateTorchFromSettings(const std::vector<uint8_t>& rawSettings) {
        if (rawSettings.empty()) return;
        const auto* md = reinterpret_cast<const camera_metadata_t*>(rawSettings.data());
        camera_metadata_ro_entry_t entry;
        if (find_camera_metadata_ro_entry(md, ANDROID_FLASH_MODE, &entry) != 0 ||
            entry.count == 0) {
            return;
        }
        const uint8_t mode = entry.data.u8[0];
        if (mode == ANDROID_FLASH_MODE_TORCH || mode == ANDROID_FLASH_MODE_SINGLE) {
            if (!mSessionTorchActive) {
                mSessionTorchActive = mState->writeLevel(1);
            }
        } else if (mSessionTorchActive) {
            mState->writeLevel(0);
            mSessionTorchActive = false;
        }
    }

    void completeRequest(QueuedRequest& req, bool error) {
        if (!error) {
            updateTorchFromSettings(req.settings);
        }
        for (QueuedBuffer& qb : req.buffers) {
            for (int fd : qb.acquireFds) {
                if (!error) {
                    ::sync_wait(fd, 500);
                }
                ::close(fd);
            }
            qb.acquireFds.clear();
        }

        const nsecs_t ts = systemTime(SYSTEM_TIME_MONOTONIC);
        if (!error) {
            NotifyMsg msg;
            msg.set<NotifyMsg::Tag::shutter>(ShutterMsg{
                    .frameNumber = req.frameNumber,
                    .timestamp = ts,
            });
            mCallback->notify({msg});
        } else {
            NotifyMsg msg;
            msg.set<NotifyMsg::Tag::error>(ErrorMsg{
                    .frameNumber = req.frameNumber,
                    .errorStreamId = -1,
                    .errorCode = ErrorCode::ERROR_RESULT,
            });
            mCallback->notify({msg});
        }

        CaptureResult res{};
        res.frameNumber = req.frameNumber;
        res.inputBuffer.streamId = -1;
        res.partialResult = 1;
        for (const QueuedBuffer& qb : req.buffers) {
            StreamBuffer sb{};
            sb.streamId = qb.streamId;
            sb.bufferId = qb.bufferId;
            if (!error) {
                fillBlackYuvFrame(qb.streamId, qb.bufferId);
            }
            sb.status = error ? BufferStatus::ERROR : BufferStatus::OK;
            res.outputBuffers.push_back(std::move(sb));
        }

        camera_metadata_t* md = allocate_camera_metadata(8, 128);
        if (md) {
            const uint8_t aeMode = ANDROID_CONTROL_AE_MODE_ON;
            const uint8_t aeState = ANDROID_CONTROL_AE_STATE_CONVERGED;
            const uint8_t flashMode = mSessionTorchActive ? ANDROID_FLASH_MODE_TORCH
                                                          : ANDROID_FLASH_MODE_OFF;
            const uint8_t flashState = mSessionTorchActive ? ANDROID_FLASH_STATE_FIRED
                                                           : ANDROID_FLASH_STATE_READY;
            add_camera_metadata_entry(md, ANDROID_CONTROL_AE_MODE, &aeMode, 1);
            add_camera_metadata_entry(md, ANDROID_CONTROL_AE_STATE, &aeState, 1);
            add_camera_metadata_entry(md, ANDROID_FLASH_MODE, &flashMode, 1);
            add_camera_metadata_entry(md, ANDROID_FLASH_STATE, &flashState, 1);
            add_camera_metadata_entry(md, ANDROID_SENSOR_TIMESTAMP, &ts, 1);
            sort_camera_metadata(md);
            const size_t size = get_camera_metadata_size(md);
            if (mResultQueue->availableToWrite() >= size &&
                mResultQueue->write(reinterpret_cast<const int8_t*>(md), size)) {
                res.fmqResultSize = static_cast<int64_t>(size);
            } else {
                res.result.metadata.resize(size);
                std::memcpy(res.result.metadata.data(), md, size);
            }
            free_camera_metadata(md);
        }

        std::vector<CaptureResult> results;
        results.push_back(std::move(res));
        mCallback->processCaptureResult(results);
    }

    void workerLoop() {
        while (true) {
            QueuedRequest req;
            bool flushError = false;
            {
                std::unique_lock<std::mutex> lock(mLock);
                mCond.wait(lock, [this]() { return mClosed || !mQueue.empty(); });
                if (mClosed && mQueue.empty()) {
                    mInFlight = false;
                    mFlushDoneCond.notify_all();
                    return;
                }
                req = std::move(mQueue.front());
                mQueue.pop_front();
                mInFlight = true;
                flushError = mFlushing;
            }

            if (!flushError) {
                std::this_thread::sleep_for(std::chrono::milliseconds(33));
            }
            completeRequest(req, flushError);

            {
                std::lock_guard<std::mutex> lock(mLock);
                mInFlight = false;
                if (mQueue.empty()) {
                    mFlushDoneCond.notify_all();
                }
            }
        }
    }

    std::shared_ptr<TorchState> mState;
    std::shared_ptr<ICameraDeviceCallback> mCallback;
    std::unique_ptr<AidlMessageQueue<int8_t, SynchronizedReadWrite>> mRequestQueue;
    std::unique_ptr<AidlMessageQueue<int8_t, SynchronizedReadWrite>> mResultQueue;
    std::mutex mLock;
    std::condition_variable mCond;
    std::condition_variable mFlushDoneCond;
    void fillBlackYuvFrame(int32_t streamId, int64_t bufferId) {
        buffer_handle_t handle = nullptr;
        PixelFormat fmt = PixelFormat::UNSPECIFIED;
        {
            std::lock_guard<std::mutex> lock(mLock);
            auto hIt = mBufferCache.find({streamId, bufferId});
            if (hIt != mBufferCache.end()) handle = hIt->second;
            auto fIt = mStreams.find(streamId);
            if (fIt != mStreams.end()) fmt = fIt->second;
        }
        if (!handle || (fmt != PixelFormat::YCBCR_420_888 && fmt != PixelFormat::YV12)) {
            return;
        }
        android_ycbcr ycbcr{};
        auto& mapper = android::GraphicBufferMapper::get();
        if (mapper.lockYCbCr(handle, GRALLOC_USAGE_SW_WRITE_OFTEN, android::Rect(640, 480),
                             &ycbcr) != android::OK) {
            return;
        }
        auto* y = static_cast<uint8_t*>(ycbcr.y);
        auto* cb = static_cast<uint8_t*>(ycbcr.cb);
        auto* cr = static_cast<uint8_t*>(ycbcr.cr);
        if (y) {
            for (int row = 0; row < 480; ++row) {
                std::memset(y + row * ycbcr.ystride, 16, 640);
            }
        }
        if (cb && cr) {
            const size_t step = ycbcr.chroma_step ? ycbcr.chroma_step : 1;
            for (int row = 0; row < 240; ++row) {
                uint8_t* cbRow = cb + row * ycbcr.cstride;
                uint8_t* crRow = cr + row * ycbcr.cstride;
                if (step == 1) {
                    std::memset(cbRow, 128, 320);
                    std::memset(crRow, 128, 320);
                } else {
                    for (int col = 0; col < 320; ++col) {
                        cbRow[col * step] = 128;
                        crRow[col * step] = 128;
                    }
                }
            }
        }
        mapper.unlock(handle);
    }

    struct BufferKeyHash {
        size_t operator()(const std::pair<int32_t, int64_t>& k) const noexcept {
            return std::hash<int32_t>()(k.first) ^ (std::hash<int64_t>()(k.second) << 1);
        }
    };

    std::unordered_map<int32_t, PixelFormat> mStreams;
    std::unordered_map<std::pair<int32_t, int64_t>, buffer_handle_t, BufferKeyHash> mBufferCache;
    std::deque<QueuedRequest> mQueue;
    std::thread mWorker;
    bool mClosed = false;
    bool mFlushing = false;
    bool mInFlight = false;
    bool mSessionTorchActive = false;
};

class TorchCameraDevice : public BnCameraDevice {
  public:
    explicit TorchCameraDevice(std::shared_ptr<TorchState> state) : mState(std::move(state)) {}

    ndk::ScopedAStatus getCameraCharacteristics(CameraMetadata* _aidl_return) override {
        if (!_aidl_return) return fromStatus(Status::ILLEGAL_ARGUMENT);

        camera_metadata_t* md = allocate_camera_metadata(32, 2048);
        if (!md) return fromStatus(Status::INTERNAL_ERROR);

        const uint8_t hwLevel = ANDROID_INFO_SUPPORTED_HARDWARE_LEVEL_LIMITED;
        const uint8_t facing = ANDROID_LENS_FACING_BACK;
        const uint8_t flashAvailable = ANDROID_FLASH_INFO_AVAILABLE_TRUE;
        const int32_t defaultStrength = 1;
        const int32_t maxStrength = mState->maxLevel();
        const int32_t orientation = 90;
        const int32_t activeArray[4] = {0, 0, 640, 480};
        const int32_t pixelArray[2] = {640, 480};
        const int32_t streamConfigs[] = {
            0x21, 640, 480, ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT,
            0x22, 640, 480, ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT,
            0x23, 640, 480, ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT,
        };
        const int64_t minFrameDurations[] = {
            0x21, 640, 480, 33333333LL,
            0x22, 640, 480, 33333333LL,
            0x23, 640, 480, 33333333LL,
        };
        const int64_t stallDurations[] = {
            0x21, 640, 480, 33333333LL,
            0x22, 640, 480, 0LL,
            0x23, 640, 480, 0LL,
        };
        const uint8_t capabilities[] = {
            ANDROID_REQUEST_AVAILABLE_CAPABILITIES_BACKWARD_COMPATIBLE,
        };
        const uint8_t aeModes[] = {
            ANDROID_CONTROL_AE_MODE_ON,
            ANDROID_CONTROL_AE_MODE_ON_AUTO_FLASH,
        };
        const int32_t fpsRanges[] = {15, 30};
        const uint8_t controlModes[] = {
            ANDROID_CONTROL_MODE_OFF,
            ANDROID_CONTROL_MODE_AUTO,
        };
        const uint8_t afModes[] = {ANDROID_CONTROL_AF_MODE_OFF};
        const uint8_t awbModes[] = {ANDROID_CONTROL_AWB_MODE_AUTO};
        const int32_t partialResultCount = 1;
        const uint8_t pipelineMaxDepth = 2;
        const int32_t maxNumOutputStreams[] = {0, 2, 1};
        const int32_t maxJpegSize = 1048576;
        const int32_t thumbnailSizes[] = {0, 0, 160, 120};
        const int32_t charKeys[] = {
            ANDROID_INFO_SUPPORTED_HARDWARE_LEVEL,
            ANDROID_LENS_FACING,
            ANDROID_FLASH_INFO_AVAILABLE,
            ANDROID_FLASH_INFO_STRENGTH_DEFAULT_LEVEL,
            ANDROID_FLASH_INFO_STRENGTH_MAXIMUM_LEVEL,
            ANDROID_JPEG_MAX_SIZE,
            ANDROID_JPEG_AVAILABLE_THUMBNAIL_SIZES,
            ANDROID_SENSOR_ORIENTATION,
            ANDROID_SENSOR_INFO_ACTIVE_ARRAY_SIZE,
            ANDROID_SENSOR_INFO_PRE_CORRECTION_ACTIVE_ARRAY_SIZE,
            ANDROID_SENSOR_INFO_PIXEL_ARRAY_SIZE,
            ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS,
            ANDROID_SCALER_AVAILABLE_MIN_FRAME_DURATIONS,
            ANDROID_SCALER_AVAILABLE_STALL_DURATIONS,
            ANDROID_REQUEST_AVAILABLE_CAPABILITIES,
            ANDROID_REQUEST_PARTIAL_RESULT_COUNT,
            ANDROID_REQUEST_PIPELINE_MAX_DEPTH,
            ANDROID_REQUEST_MAX_NUM_OUTPUT_STREAMS,
            ANDROID_CONTROL_AE_AVAILABLE_MODES,
            ANDROID_CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES,
            ANDROID_CONTROL_AVAILABLE_MODES,
            ANDROID_CONTROL_AF_AVAILABLE_MODES,
            ANDROID_CONTROL_AWB_AVAILABLE_MODES,
        };
        const int32_t requestKeys[] = {
            ANDROID_CONTROL_MODE,
            ANDROID_CONTROL_AE_MODE,
            ANDROID_CONTROL_AF_MODE,
            ANDROID_CONTROL_AWB_MODE,
            ANDROID_CONTROL_CAPTURE_INTENT,
            ANDROID_FLASH_MODE,
        };
        const int32_t resultKeys[] = {
            ANDROID_CONTROL_AE_MODE,
            ANDROID_CONTROL_AE_STATE,
            ANDROID_FLASH_MODE,
            ANDROID_FLASH_STATE,
            ANDROID_SENSOR_TIMESTAMP,
        };

        add_camera_metadata_entry(md, ANDROID_INFO_SUPPORTED_HARDWARE_LEVEL, &hwLevel, 1);
        add_camera_metadata_entry(md, ANDROID_LENS_FACING, &facing, 1);
        add_camera_metadata_entry(md, ANDROID_FLASH_INFO_AVAILABLE, &flashAvailable, 1);
        add_camera_metadata_entry(md, ANDROID_FLASH_INFO_STRENGTH_DEFAULT_LEVEL, &defaultStrength, 1);
        add_camera_metadata_entry(md, ANDROID_FLASH_INFO_STRENGTH_MAXIMUM_LEVEL, &maxStrength, 1);
        add_camera_metadata_entry(md, ANDROID_SENSOR_ORIENTATION, &orientation, 1);
        add_camera_metadata_entry(md, ANDROID_SENSOR_INFO_ACTIVE_ARRAY_SIZE, activeArray, 4);
        add_camera_metadata_entry(md, ANDROID_SENSOR_INFO_PRE_CORRECTION_ACTIVE_ARRAY_SIZE,
                                  activeArray, 4);
        add_camera_metadata_entry(md, ANDROID_SENSOR_INFO_PIXEL_ARRAY_SIZE, pixelArray, 2);
        add_camera_metadata_entry(md, ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS, streamConfigs,
                                  sizeof(streamConfigs) / sizeof(streamConfigs[0]));
        add_camera_metadata_entry(md, ANDROID_SCALER_AVAILABLE_MIN_FRAME_DURATIONS,
                                  minFrameDurations,
                                  sizeof(minFrameDurations) / sizeof(minFrameDurations[0]));
        add_camera_metadata_entry(md, ANDROID_SCALER_AVAILABLE_STALL_DURATIONS, stallDurations,
                                  sizeof(stallDurations) / sizeof(stallDurations[0]));
        add_camera_metadata_entry(md, ANDROID_REQUEST_AVAILABLE_CAPABILITIES, capabilities, 1);
        add_camera_metadata_entry(md, ANDROID_REQUEST_PARTIAL_RESULT_COUNT, &partialResultCount, 1);
        add_camera_metadata_entry(md, ANDROID_REQUEST_PIPELINE_MAX_DEPTH, &pipelineMaxDepth, 1);
        add_camera_metadata_entry(md, ANDROID_REQUEST_MAX_NUM_OUTPUT_STREAMS, maxNumOutputStreams,
                                  3);
        add_camera_metadata_entry(md, ANDROID_JPEG_MAX_SIZE, &maxJpegSize, 1);
        add_camera_metadata_entry(md, ANDROID_JPEG_AVAILABLE_THUMBNAIL_SIZES, thumbnailSizes,
                                  sizeof(thumbnailSizes) / sizeof(thumbnailSizes[0]));
        add_camera_metadata_entry(md, ANDROID_CONTROL_AE_AVAILABLE_MODES, aeModes, 2);
        add_camera_metadata_entry(md, ANDROID_CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES, fpsRanges, 2);
        add_camera_metadata_entry(md, ANDROID_CONTROL_AVAILABLE_MODES, controlModes, 2);
        add_camera_metadata_entry(md, ANDROID_CONTROL_AF_AVAILABLE_MODES, afModes, 1);
        add_camera_metadata_entry(md, ANDROID_CONTROL_AWB_AVAILABLE_MODES, awbModes, 1);
        add_camera_metadata_entry(md, ANDROID_REQUEST_AVAILABLE_CHARACTERISTICS_KEYS, charKeys,
                                  sizeof(charKeys) / sizeof(charKeys[0]));
        add_camera_metadata_entry(md, ANDROID_REQUEST_AVAILABLE_REQUEST_KEYS, requestKeys,
                                  sizeof(requestKeys) / sizeof(requestKeys[0]));
        add_camera_metadata_entry(md, ANDROID_REQUEST_AVAILABLE_RESULT_KEYS, resultKeys,
                                  sizeof(resultKeys) / sizeof(resultKeys[0]));

        sort_camera_metadata(md);
        const size_t size = get_camera_metadata_size(md);
        _aidl_return->metadata.resize(size);
        std::memcpy(_aidl_return->metadata.data(), md, size);
        free_camera_metadata(md);
        return fromStatus(Status::OK);
    }

    ndk::ScopedAStatus getPhysicalCameraCharacteristics(const std::string&,
                                                        CameraMetadata*) override {
        return fromStatus(Status::ILLEGAL_ARGUMENT);
    }

    ndk::ScopedAStatus getResourceCost(CameraResourceCost* _aidl_return) override {
        if (!_aidl_return) return fromStatus(Status::ILLEGAL_ARGUMENT);
        _aidl_return->resourceCost = 100;
        return fromStatus(Status::OK);
    }

    ndk::ScopedAStatus isStreamCombinationSupported(const StreamConfiguration&,
                                                    bool* _aidl_return) override {
        if (!_aidl_return) return fromStatus(Status::ILLEGAL_ARGUMENT);
        *_aidl_return = false;
        return fromStatus(Status::OK);
    }

    ndk::ScopedAStatus open(const std::shared_ptr<ICameraDeviceCallback>& in_callback,
                            std::shared_ptr<ICameraDeviceSession>* _aidl_return) override {
        if (!in_callback || !_aidl_return) return fromStatus(Status::ILLEGAL_ARGUMENT);
        *_aidl_return = ndk::SharedRefBase::make<TorchCameraSession>(mState, in_callback);
        return fromStatus(Status::OK);
    }

    ndk::ScopedAStatus openInjectionSession(
            const std::shared_ptr<ICameraDeviceCallback>&,
            std::shared_ptr<ICameraInjectionSession>*) override {
        return fromStatus(Status::OPERATION_NOT_SUPPORTED);
    }

    ndk::ScopedAStatus setTorchMode(bool in_on) override {
        return mState->writeLevel(in_on ? 1 : 0) ? fromStatus(Status::OK)
                                                 : fromStatus(Status::INTERNAL_ERROR);
    }

    ndk::ScopedAStatus turnOnTorchWithStrengthLevel(int32_t in_torchStrength) override {
        if (in_torchStrength < 1 || in_torchStrength > mState->maxLevel()) {
            return fromStatus(Status::ILLEGAL_ARGUMENT);
        }
        return mState->writeLevel(in_torchStrength) ? fromStatus(Status::OK)
                                                    : fromStatus(Status::INTERNAL_ERROR);
    }

    ndk::ScopedAStatus getTorchStrengthLevel(int32_t* _aidl_return) override {
        if (!_aidl_return) return fromStatus(Status::ILLEGAL_ARGUMENT);
        *_aidl_return = mState->currentLevel();
        return fromStatus(Status::OK);
    }

  private:
    std::shared_ptr<TorchState> mState;
};

class TorchCameraProvider : public BnCameraProvider {
  public:
    TorchCameraProvider() : mState(std::make_shared<TorchState>()) {
        if (mState->hasLeds()) {
            mDevice = ndk::SharedRefBase::make<TorchCameraDevice>(mState);
            ALOGI("Discovered MT6360 flash LEDs (max strength %d)", mState->maxLevel());
        } else {
            ALOGW("No flash LED sysfs nodes found; torch disabled");
        }
    }

    ndk::ScopedAStatus setCallback(
            const std::shared_ptr<ICameraProviderCallback>& in_callback) override {
        if (!in_callback) return fromStatus(Status::ILLEGAL_ARGUMENT);
        mState->setCallback(in_callback);
        if (mDevice) {
            in_callback->cameraDeviceStatusChange(kDeviceName, CameraDeviceStatus::PRESENT);
            in_callback->torchModeStatusChange(kDeviceName, TorchModeStatus::AVAILABLE_OFF);
        }
        return fromStatus(Status::OK);
    }

    ndk::ScopedAStatus getVendorTags(std::vector<VendorTagSection>* _aidl_return) override {
        if (!_aidl_return) return fromStatus(Status::ILLEGAL_ARGUMENT);
        *_aidl_return = {};
        return fromStatus(Status::OK);
    }

    ndk::ScopedAStatus getCameraIdList(std::vector<std::string>* _aidl_return) override {
        if (!_aidl_return) return fromStatus(Status::ILLEGAL_ARGUMENT);
        if (mDevice) {
            *_aidl_return = {kDeviceName};
        } else {
            *_aidl_return = {};
        }
        return fromStatus(Status::OK);
    }

    ndk::ScopedAStatus getCameraDeviceInterface(const std::string& in_cameraDeviceName,
                                                std::shared_ptr<ICameraDevice>* _aidl_return) override {
        if (!_aidl_return) return fromStatus(Status::ILLEGAL_ARGUMENT);
        if (mDevice && in_cameraDeviceName == kDeviceName) {
            *_aidl_return = mDevice;
            return fromStatus(Status::OK);
        }
        *_aidl_return = nullptr;
        return fromStatus(Status::ILLEGAL_ARGUMENT);
    }

    ndk::ScopedAStatus notifyDeviceStateChange(int64_t) override { return fromStatus(Status::OK); }

    ndk::ScopedAStatus getConcurrentCameraIds(
            std::vector<ConcurrentCameraIdCombination>* _aidl_return) override {
        if (!_aidl_return) return fromStatus(Status::ILLEGAL_ARGUMENT);
        *_aidl_return = {};
        return fromStatus(Status::OK);
    }

    ndk::ScopedAStatus isConcurrentStreamCombinationSupported(
            const std::vector<CameraIdAndStreamCombination>&, bool* _aidl_return) override {
        if (!_aidl_return) return fromStatus(Status::ILLEGAL_ARGUMENT);
        *_aidl_return = false;
        return fromStatus(Status::OK);
    }

  private:
    std::shared_ptr<TorchState> mState;
    std::shared_ptr<TorchCameraDevice> mDevice;
};

}  // namespace

int main() {
    ALOGI("Starting nashc torch-only AIDL camera provider");
    ABinderProcess_setThreadPoolMaxThreadCount(4);

    auto provider = ndk::SharedRefBase::make<TorchCameraProvider>();
    const std::string serviceName = std::string(TorchCameraProvider::descriptor) + "/internal/0";
    binder_exception_t ret =
            AServiceManager_addService(provider->asBinder().get(), serviceName.c_str());
    LOG_ALWAYS_FATAL_IF(ret != EX_NONE, "Failed registering %s: %d", serviceName.c_str(), ret);

    ABinderProcess_joinThreadPool();
    return EXIT_FAILURE;
}
