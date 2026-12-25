// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sound/asound.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include <aidl/android/media/audio/common/AudioDevice.h>
#include <aidl/android/media/audio/common/AudioMode.h>
#include <android-base/logging.h>
#include <tinyalsa/mixer.h>
#include <tinyalsa/pcm.h>

namespace aidl::android::hardware::audio::core::primary {

namespace speech_detail {

inline constexpr const char* kCcciAudPath = "/dev/ccci_aud";
inline constexpr size_t kCcciAudSmemSize = 0xd000;  // 52 KiB (NC_AUDIO_SIZE in rosemary_ccci)
inline constexpr uint32_t kCcciPcmRx = 4;
inline constexpr uint32_t kCcciPcmTx = 5;
inline constexpr uint32_t kCcciMagic = 0xffffffffu;
inline constexpr uint16_t kDataSyncA2M = 0xa2a2;
inline constexpr uint16_t kDataSyncM2A = 0x1234;
inline constexpr uint16_t kPayloadTypeSphInfo = 25;
inline constexpr int kHostlessSpeechPcmDevice = 2;
inline constexpr unsigned int kSpeechSampleRate = 48000;
inline constexpr uint8_t kSpeechRateEnum48k = 3;

// MT6785 Gen93 AP <-> MD speech message IDs (reversed from stock audio.primary.mt6785.so).
inline constexpr uint16_t kMsgA2mMuteSphUl = 0x2f02;
inline constexpr uint16_t kMsgA2mMuteSphDl = 0x2f03;
inline constexpr uint16_t kMsgA2mSphOn = 0x2f20;
inline constexpr uint16_t kMsgA2mSphOff = 0x2f21;
inline constexpr uint16_t kMsgA2mSphEnh = 0x2f23;
inline constexpr uint16_t kMsgA2mSphDevChange = 0x2f2b;
inline constexpr uint16_t kMsgA2mSphEnhMask = 0x2f2c;
inline constexpr uint16_t kMsgA2mEpofAck = 0x2f78;
inline constexpr uint16_t kMsgA2mSphParam = 0x2f7b;
inline constexpr uint16_t kMsgA2mMdAliveAck = 0x2fa0;

inline constexpr uint16_t kMsgM2aEpof = 0xaf78;
inline constexpr uint16_t kMsgM2aMdAlive = 0xafa0;
inline constexpr uint16_t kMsgM2aAckMask = 0x8000;

struct CcciHeader {
    uint32_t data0;
    uint32_t data1;
    uint32_t channel;
    uint32_t reserved;
};
static_assert(sizeof(CcciHeader) == 16);

struct ShmRegionInfo {
    uint32_t offset;
    uint32_t size;
    uint32_t readIdx;
    uint32_t writeIdx;
};
static_assert(sizeof(ShmRegionInfo) == 16);

struct SphInfoPayload {
    uint8_t bytes[128];
};
static_assert(sizeof(SphInfoPayload) == 128);

struct SpeechParserAttr {
    int32_t inputDevice;
    int32_t outputDevice;
    int32_t idxVolume;
    int32_t driverScenario;
    int32_t speechFeatureOn;
    uint16_t ttyMode;
    uint8_t custType;
    uint8_t ipcPath;
    uint8_t extraMode;
    uint8_t memoryIdx;
    uint8_t pad[2];
};

struct SpeechDataBuf {
    uint32_t memorySize;
    uint32_t dataSize;
    void* bufferAddr;
};

inline bool setMixerEnum(struct mixer* card, const char* name, const char* value, bool warn = false) {
    auto* ctl = mixer_get_ctl_by_name(card, name);
    if (!ctl || mixer_ctl_set_enum_by_string(ctl, value) < 0) {
        if (warn) LOG(WARNING) << "nashc_speech: failed to select " << name << " = " << value;
        return false;
    }
    return true;
}

inline bool setMixerVal(struct mixer* card, const char* name, int value, bool warn = false) {
    auto* ctl = mixer_get_ctl_by_name(card, name);
    const auto count = ctl ? mixer_ctl_get_num_values(ctl) : 0;
    if (count == 0) {
        if (warn) LOG(WARNING) << "nashc_speech: missing control " << name;
        return false;
    }
    for (unsigned i = 0; i < count; ++i) {
        if (mixer_ctl_set_value(ctl, i, value) < 0) {
            if (warn) LOG(WARNING) << "nashc_speech: failed to set " << name << " = " << value;
            return false;
        }
    }
    return true;
}

inline int getMixerVal(struct mixer* card, const char* name, int fallback = 0) {
    auto* ctl = mixer_get_ctl_by_name(card, name);
    return ctl ? mixer_ctl_get_value(ctl, 0) : fallback;
}

enum class SpeechOutPath {
    Earpiece,
    Speaker,
    WiredHeadset,
};

inline SpeechOutPath classifyOutDevice(const ::aidl::android::media::audio::common::AudioDevice& dev) {
    using ::aidl::android::media::audio::common::AudioDeviceDescription;
    using Type = ::aidl::android::media::audio::common::AudioDeviceType;
    const auto type = dev.type.type;
    const bool analog = dev.type.connection == AudioDeviceDescription::CONNECTION_ANALOG;
    if (analog && (type == Type::OUT_HEADSET || type == Type::OUT_HEADPHONE)) {
        return SpeechOutPath::WiredHeadset;
    }
    if (type == Type::OUT_SPEAKER || type == Type::OUT_SPEAKER_SAFE) {
        return SpeechOutPath::Speaker;
    }
    return SpeechOutPath::Earpiece;
}

inline uint32_t toLegacyOutDeviceMask(SpeechOutPath path) {
    switch (path) {
        case SpeechOutPath::Speaker:
            return 0x2;  // AUDIO_DEVICE_OUT_SPEAKER
        case SpeechOutPath::WiredHeadset:
            return 0x4;  // AUDIO_DEVICE_OUT_WIRED_HEADSET
        case SpeechOutPath::Earpiece:
            return 0x1;  // AUDIO_DEVICE_OUT_EARPIECE
    }
}

inline uint16_t extDevInfoForPath(SpeechOutPath path) {
    switch (path) {
        case SpeechOutPath::Earpiece:
            return 5;
        case SpeechOutPath::Speaker:
            return 3;
        case SpeechOutPath::WiredHeadset:
            return 0;
    }
}

}  // namespace speech_detail

class MtkSpeechController {
  public:
    using AudioDevice = ::aidl::android::media::audio::common::AudioDevice;
    using AudioMode = ::aidl::android::media::audio::common::AudioMode;

    static MtkSpeechController& instance() {
        static MtkSpeechController inst;
        return inst;
    }

    void ensureStarted() {
        std::lock_guard<std::mutex> lock(mCcciMutex);
        if (!mRunning) {
            mRunning = true;
            mRxThread = std::thread(&MtkSpeechController::rxLoop, this);
        }
    }

    bool isInCall() const { return mInCall.load(std::memory_order_relaxed); }

    // Called from PrimaryAlsaRoutes when primary output device changes.
    void onOutputDeviceConnected(const AudioDevice& dev) {
        std::lock_guard<std::mutex> lock(mCallMutex);
        const auto newPath = speech_detail::classifyOutDevice(dev);
        if (mOutPath == newPath && mInCall.load(std::memory_order_relaxed)) {
            return;
        }
        mOutPath = newPath;
        if (!mInCall.load(std::memory_order_relaxed)) {
            return;
        }
        LOG(INFO) << "nashc_speech: switching active call device path=" << static_cast<int>(mOutPath);
        closeHostlessPcmLocked();
        applySpeechAlsaRouteLocked(true);
        openHostlessPcmLocked();
        sendSphInfoLocked(speech_detail::kMsgA2mSphDevChange);
    }

    void setAudioMode(AudioMode mode) {
        ensureStarted();
        std::lock_guard<std::mutex> lock(mCallMutex);
        const bool wantCall = (mode == AudioMode::IN_CALL);
        const bool wasCall = mInCall.load(std::memory_order_relaxed);
        if (wantCall == wasCall) return;

        if (wantCall) {
            LOG(INFO) << "nashc_speech: starting IN_CALL audio (path=" << static_cast<int>(mOutPath)
                      << ", vol=" << mVoiceVolume << ", micMute=" << mMicMute << ")";
            mInCall.store(true, std::memory_order_relaxed);
            applySpeechAlsaRouteLocked(true);
            openHostlessPcmLocked();

            uint32_t paramSize = 0;
            uint32_t paramIdx = 0;
            if (tryWriteSpeechParamsLocked(&paramSize, &paramIdx)) {
                sendSphInfoLocked(speech_detail::kMsgA2mSphOn, paramSize, paramIdx);
            } else {
                sendSphInfoLocked(speech_detail::kMsgA2mSphOn, 0, 0);
            }
            sendMailboxAndWaitAck(speech_detail::kMsgA2mSphEnh, 1, 0);
            sendMailbox(speech_detail::kMsgA2mSphEnhMask, 0xffff, 0);
            if (mMicMute) {
                sendMailboxAndWaitAck(speech_detail::kMsgA2mMuteSphUl, 1, 0);
            }
        } else {
            LOG(INFO) << "nashc_speech: stopping IN_CALL audio";
            sendMailboxAndWaitAck(speech_detail::kMsgA2mSphOff, 0, 0);
            mInCall.store(false, std::memory_order_relaxed);
            closeHostlessPcmLocked();
            applySpeechAlsaRouteLocked(false);
        }
    }

    void setMicMute(bool mute) {
        std::lock_guard<std::mutex> lock(mCallMutex);
        if (mMicMute == mute) return;
        mMicMute = mute;
        if (mInCall.load(std::memory_order_relaxed)) {
            LOG(INFO) << "nashc_speech: setMicMute=" << mute;
            sendMailboxAndWaitAck(speech_detail::kMsgA2mMuteSphUl, mute ? 1 : 0, 0);
        }
    }

    void setVoiceVolume(float volume) {
        std::lock_guard<std::mutex> lock(mCallMutex);
        mVoiceVolume = std::clamp(volume, 0.0f, 1.0f);
        if (mInCall.load(std::memory_order_relaxed)) {
            applyVoiceVolumeToCodecLocked();
        }
    }

  private:
    MtkSpeechController() = default;
    ~MtkSpeechController() {
        {
            std::lock_guard<std::mutex> lock(mCcciMutex);
            mRunning = false;
            if (mCcciFd >= 0) {
                close(mCcciFd);
                mCcciFd = -1;
            }
        }
        if (mRxThread.joinable()) mRxThread.join();
    }

    bool openAndFormatCcciLocked() {
        if (mCcciFd >= 0 && mSmem != nullptr) return true;
        if (mCcciFd < 0) {
            mCcciFd = open(speech_detail::kCcciAudPath, O_RDWR | O_CLOEXEC);
            if (mCcciFd < 0) {
                PLOG(WARNING) << "nashc_speech: open(" << speech_detail::kCcciAudPath << ") failed";
                return false;
            }
        }
        if (mSmem == nullptr) {
            void* mapped = mmap(nullptr, speech_detail::kCcciAudSmemSize, PROT_READ | PROT_WRITE,
                                MAP_SHARED, mCcciFd, 0);
            if (mapped == MAP_FAILED) {
                PLOG(ERROR) << "nashc_speech: mmap(/dev/ccci_aud) failed";
                close(mCcciFd);
                mCcciFd = -1;
                return false;
            }
            mSmem = static_cast<uint8_t*>(mapped);
            formatShareMemoryLocked();
        }
        return true;
    }

    void formatShareMemoryLocked() {
        std::memset(mSmem, 0x0a, 32);
        auto writeU32 = [&](size_t off, uint32_t v) { std::memcpy(mSmem + off, &v, sizeof(v)); };
        writeU32(0x20, 0);
        writeU32(0x24, 0);
        // sph_param: [0x80, 0x3080)
        writeU32(0x28, 0x80);
        writeU32(0x2c, 0x3000);
        writeU32(0x30, 0);
        writeU32(0x34, 0);
        // ap_data: [0x3080, 0x5080)
        writeU32(0x38, 0x3080);
        writeU32(0x3c, 0x2000);
        writeU32(0x40, 0);
        writeU32(0x44, 0);
        // md_data: [0x5080, 0xcfe0)
        writeU32(0x48, 0x5080);
        writeU32(0x4c, 0x7f60);
        writeU32(0x50, 0);
        writeU32(0x54, 0);
        std::memset(mSmem + 0x58, 0, 0x7c - 0x58);
        writeU32(0x7c, 124);  // struct_checksum
        std::memset(mSmem + 0x80, 0, 0xcfe0 - 0x80);
        std::memset(mSmem + 0xcfe0, 0x0a, 32);
        writeU32(0x20, 1);  // ap_flag bit0: shm initialized
        __sync_synchronize();
        LOG(INFO) << "nashc_speech: formatted ccci_aud SMEM (" << speech_detail::kCcciAudSmemSize
                  << " bytes)";
    }

    bool tryWriteSpeechParamsLocked(uint32_t* outSize, uint32_t* outIdx) {
        *outSize = 0;
        *outIdx = 0;
        static void* spLib = dlopen("/vendor/lib64/libspeechparser_vendor.so", RTLD_NOW);
        if (!spLib) return false;

        using InitFn = int (*)();
        using InstFn = void* (*)();
        using GetParamFn = int (*)(void*, const speech_detail::SpeechParserAttr*,
                                   speech_detail::SpeechDataBuf*);
        auto fnInit = reinterpret_cast<InitFn>(dlsym(spLib, "spHandleInit"));
        auto fnInst = reinterpret_cast<InstFn>(dlsym(spLib, "spHandleGetInstance"));
        auto fnGet = reinterpret_cast<GetParamFn>(dlsym(spLib, "getParamBuffer"));
        if (!fnInit || !fnInst || !fnGet) return false;
        fnInit();
        void* handle = fnInst();
        if (!handle) return false;

        std::vector<uint8_t> buf(65536, 0);
        speech_detail::SpeechParserAttr attr{};
        attr.inputDevice = 0x80000004u;  // AUDIO_DEVICE_IN_BUILTIN_MIC
        attr.outputDevice = static_cast<int32_t>(speech_detail::toLegacyOutDeviceMask(mOutPath));
        attr.idxVolume = 3;
        attr.driverScenario = 0;  // SPEECH_SCENARIO_SPEECH_ON
        attr.speechFeatureOn = 1;
        speech_detail::SpeechDataBuf outBuf{static_cast<uint32_t>(buf.size()), 0, buf.data()};
        if (fnGet(handle, &attr, &outBuf) != 0 || outBuf.dataSize == 0 ||
            outBuf.dataSize > 0x2f00) {
            LOG(INFO) << "nashc_speech: parser skipped (size=" << outBuf.dataSize
                      << "), using MD NVRAM speech params";
            return false;
        }

        std::lock_guard<std::mutex> ccciLock(mCcciMutex);
        if (!openAndFormatCcciLocked()) return false;
        // Write linearly into sph_param region [0x80, 0x3080) and set writeIdx = dataSize.
        std::memcpy(mSmem + 0x80, buf.data(), outBuf.dataSize);
        uint32_t zero = 0;
        std::memcpy(mSmem + 0x30, &zero, sizeof(zero));
        std::memcpy(mSmem + 0x34, &outBuf.dataSize, sizeof(outBuf.dataSize));
        __sync_synchronize();
        *outSize = outBuf.dataSize;
        *outIdx = 0;
        return true;
    }

    bool writeCcciRaw(const void* buf, size_t len) {
        std::lock_guard<std::mutex> lock(mCcciMutex);
        if (!openAndFormatCcciLocked()) return false;
        for (int attempt = 0; attempt < 15; ++attempt) {
            ssize_t n = write(mCcciFd, buf, len);
            if (n == static_cast<ssize_t>(len)) return true;
            if (errno != EAGAIN && errno != ENODEV && errno != EINTR) {
                PLOG(WARNING) << "nashc_speech: write(len=" << len << ") failed";
                return false;
            }
            usleep(2000);
        }
        return false;
    }

    bool sendMailbox(uint16_t msgId, uint16_t param16, uint32_t param32) {
        speech_detail::CcciHeader h{};
        h.data0 = speech_detail::kCcciMagic;
        h.data1 = static_cast<uint32_t>(param16) | (static_cast<uint32_t>(msgId) << 16);
        h.channel = speech_detail::kCcciPcmTx;
        h.reserved = param32;
        return writeCcciRaw(&h, sizeof(h));
    }

    bool sendMailboxAndWaitAck(uint16_t msgId, uint16_t param16, uint32_t param32) {
        const uint16_t expectedAck = static_cast<uint16_t>(msgId | speech_detail::kMsgM2aAckMask);
        {
            std::lock_guard<std::mutex> lock(mAckMutex);
            mLastAckId = 0;
        }
        if (!sendMailbox(msgId, param16, param32)) return false;
        std::unique_lock<std::mutex> lock(mAckMutex);
        bool got = mAckCv.wait_for(lock, std::chrono::milliseconds(1000),
                                   [&] { return mLastAckId == expectedAck; });
        LOG(INFO) << "nashc_speech: A2M mailbox 0x" << std::hex << msgId
                  << " p16=0x" << param16 << (got ? " acked" : " ack-timeout") << std::dec;
        return got;
    }

    bool sendPayloadAndWaitAck(uint16_t msgId, uint16_t dataType, const void* payload,
                               uint16_t payloadSize) {
        std::vector<uint8_t> pkt(22 + payloadSize, 0);
        auto* h = reinterpret_cast<speech_detail::CcciHeader*>(pkt.data());
        h->data0 = 0;
        h->data1 = static_cast<uint32_t>(payloadSize + 6);
        h->channel = speech_detail::kCcciPcmTx;
        const uint16_t resLow = static_cast<uint16_t>(payloadSize + 6);
        h->reserved = static_cast<uint32_t>(resLow) | (static_cast<uint32_t>(msgId) << 16);
        std::memcpy(pkt.data() + 16, &speech_detail::kDataSyncA2M, 2);
        std::memcpy(pkt.data() + 18, &dataType, 2);
        std::memcpy(pkt.data() + 20, &payloadSize, 2);
        if (payloadSize > 0 && payload) {
            std::memcpy(pkt.data() + 22, payload, payloadSize);
        }

        const uint16_t expectedAck = static_cast<uint16_t>(msgId | speech_detail::kMsgM2aAckMask);
        {
            std::lock_guard<std::mutex> lock(mAckMutex);
            mLastAckId = 0;
        }
        if (!writeCcciRaw(pkt.data(), pkt.size())) return false;
        std::unique_lock<std::mutex> lock(mAckMutex);
        bool got = mAckCv.wait_for(lock, std::chrono::milliseconds(1500),
                                   [&] { return mLastAckId == expectedAck; });
        LOG(INFO) << "nashc_speech: A2M payload 0x" << std::hex << msgId
                  << " size=" << std::dec << payloadSize
                  << (got ? " acked" : " ack-timeout");
        return got;
    }

    void sendSphInfoLocked(uint16_t msgId, uint32_t paramSize = 0, uint32_t paramIdx = 0) {
        speech_detail::SphInfoPayload info{};
        info.bytes[0x00] = 0;  // application = VOICE_CALL
        info.bytes[0x01] = 0;  // bt_info
        info.bytes[0x02] = speech_detail::kSpeechRateEnum48k;
        info.bytes[0x03] = 0;  // opendsp_echo_ref
        info.bytes[0x04] = (paramSize > 0) ? 2 : 0;  // share mem type (2 = CCCI)
        info.bytes[0x05] = (paramSize > 0) ? 1 : 0;  // param_emi_valid
        const uint16_t extDev = speech_detail::extDevInfoForPath(mOutPath);
        std::memcpy(&info.bytes[0x0a], &extDev, sizeof(extDev));
        info.bytes[0x11] = mMicMute ? 1 : 0;
        const uint16_t enhCtrl = 0xffff;
        std::memcpy(&info.bytes[0x12], &enhCtrl, sizeof(enhCtrl));
        std::memcpy(&info.bytes[0x14], &paramSize, sizeof(paramSize));
        std::memcpy(&info.bytes[0x18], &paramIdx, sizeof(paramIdx));
        info.bytes[0x54] = 1;  // mono SmartPA (AW88264)
        sendPayloadAndWaitAck(msgId, speech_detail::kPayloadTypeSphInfo, &info, sizeof(info));
    }

    void rxLoop() {
        std::vector<uint8_t> buf(4096);
        while (mRunning) {
            int fd = -1;
            {
                std::lock_guard<std::mutex> lock(mCcciMutex);
                if (!openAndFormatCcciLocked()) {
                    fd = -1;
                } else {
                    fd = mCcciFd;
                }
            }
            if (fd < 0) {
                usleep(500000);
                continue;
            }
            struct pollfd pfd{.fd = fd, .events = POLLIN, .revents = 0};
            int pr = poll(&pfd, 1, 500);
            if (pr < 0) {
                if (errno == EINTR) continue;
                usleep(100000);
                continue;
            }
            if (pr == 0 || !(pfd.revents & POLLIN)) continue;

            ssize_t n = read(fd, buf.data(), buf.size());
            if (n < 16) {
                if (n <= 0 && errno != EAGAIN && errno != EINTR) {
                    std::lock_guard<std::mutex> lock(mCcciMutex);
                    if (mCcciFd == fd) {
                        close(mCcciFd);
                        mCcciFd = -1;
                    }
                    usleep(200000);
                }
                continue;
            }

            speech_detail::CcciHeader h{};
            std::memcpy(&h, buf.data(), sizeof(h));
            uint16_t msgId = 0;
            uint16_t param16 = 0;
            if (h.data0 == speech_detail::kCcciMagic) {
                param16 = static_cast<uint16_t>(h.data1 & 0xffffu);
                msgId = static_cast<uint16_t>((h.data1 >> 16) & 0xffffu);
            } else if (n >= 26) {
                msgId = static_cast<uint16_t>((h.reserved >> 16) & 0xffffu);
            }
            LOG(DEBUG) << "nashc_speech: M2A rx len=" << n << " msg=0x" << std::hex << msgId
                       << " p16=0x" << param16 << std::dec;

            if (msgId == speech_detail::kMsgM2aMdAlive) {
                sendMailbox(speech_detail::kMsgA2mMdAliveAck, 0, 0);
            } else if (msgId == speech_detail::kMsgM2aEpof) {
                sendMailbox(speech_detail::kMsgA2mEpofAck, 0, 0);
            } else if ((msgId & 0xff00u) == 0xaf00u) {
                std::lock_guard<std::mutex> lock(mAckMutex);
                mLastAckId = msgId;
                mAckCv.notify_all();
            }
        }
    }

    /* MT6359 ZCD_CON2/3 use attenuation indices (0 = +8 dB, 8 = 0 dB, 18 = -10 dB). */
    int voiceScaleToCodecVol(int minAtten, int maxAtten) const {
        return maxAtten - static_cast<int>(std::lround(mVoiceVolume * (maxAtten - minAtten)));
    }

    void applyVoiceVolumeToCodecLocked() {
        struct mixer* card = mixer_open(0);
        if (!card) return;
        if (strcmp(mixer_get_name(card), "Realme 8") == 0) {
            if (mOutPath == speech_detail::SpeechOutPath::WiredHeadset) {
                speech_detail::setMixerVal(card, "Headset Volume", voiceScaleToCodecVol(4, 18));
            } else if (mOutPath == speech_detail::SpeechOutPath::Earpiece) {
                speech_detail::setMixerVal(card, "Handset Volume", voiceScaleToCodecVol(3, 16));
            }
        }
        mixer_close(card);
    }

    void applySpeechAlsaRouteLocked(bool enable) {
        struct mixer* card = mixer_open(0);
        if (!card) {
            LOG(ERROR) << "nashc_speech: mixer_open(0) failed";
            return;
        }
        if (strcmp(mixer_get_name(card), "Realme 8") != 0) {
            mixer_close(card);
            return;
        }

        if (!enable) {
            speech_detail::setMixerVal(card, "PCM_2_PB_CH1 ADDA_UL_CH1", 0);
            speech_detail::setMixerVal(card, "PCM_2_PB_CH2 ADDA_UL_CH2", 0);
            speech_detail::setMixerVal(card, "ADDA_DL_CH1 PCM_2_CAP_CH1", 0);
            speech_detail::setMixerVal(card, "ADDA_DL_CH2 PCM_2_CAP_CH1", 0);
            speech_detail::setMixerVal(card, "I2S3_CH1 PCM_2_CAP_CH1", 0);
            speech_detail::setMixerVal(card, "I2S3_CH2 PCM_2_CAP_CH1", 0);
            speech_detail::setMixerEnum(card, "RCV Mux", "Open");
            speech_detail::setMixerEnum(card, "HP Mux", "Open");
            speech_detail::setMixerEnum(card, "ADC_L_Mux", "Idle");
            speech_detail::setMixerEnum(card, "ADC_R_Mux", "Idle");
            speech_detail::setMixerEnum(card, "PGA_L_Mux", "None");
            speech_detail::setMixerEnum(card, "PGA_R_Mux", "None");
            mixer_close(card);
            return;
        }

        // Uplink mic path: AIN1 for 4-pole headset, AIN0 for bottom main mic.
        const bool headsetMic = (mOutPath == speech_detail::SpeechOutPath::WiredHeadset);
        speech_detail::setMixerEnum(card, "ADDA_UL_Mux", "MTKAIF", true);
        speech_detail::setMixerEnum(card, "AIF Out Mux", "Normal Path", true);
        speech_detail::setMixerEnum(card, "UL_SRC_MUX", "AMIC", true);
        speech_detail::setMixerEnum(card, "PGA_L_Mux", headsetMic ? "AIN1" : "AIN0", true);
        speech_detail::setMixerEnum(card, "PGA_R_Mux", "None");
        speech_detail::setMixerEnum(card, "ADC_L_Mux", "Left Preamplifier", true);
        speech_detail::setMixerEnum(card, "ADC_R_Mux", "Idle");
        speech_detail::setMixerEnum(card, "MISO0_MUX", "UL1_CH1", true);
        speech_detail::setMixerEnum(card, "MISO1_MUX", "UL1_CH1", true);
        speech_detail::setMixerVal(card, "PGA1 Volume", 4, true);
        speech_detail::setMixerVal(card, "PCM_2_PB_CH1 ADDA_UL_CH1", 1, true);
        speech_detail::setMixerVal(card, "PCM_2_PB_CH2 ADDA_UL_CH2", 1, true);

        // Downlink modem voice path -> speaker (I2S3) / headset (HP) / earpiece (RCV).
        const bool spkAvail = (speech_detail::getMixerVal(card, "AW88264 Available", 0) == 1);
        const bool useSpeaker =
                (mOutPath == speech_detail::SpeechOutPath::Speaker) && spkAvail;
        if (useSpeaker) {
            speech_detail::setMixerEnum(card, "HP Mux", "Open");
            speech_detail::setMixerEnum(card, "RCV Mux", "Open");
            speech_detail::setMixerVal(card, "ADDA_DL_CH1 PCM_2_CAP_CH1", 0);
            speech_detail::setMixerVal(card, "ADDA_DL_CH2 PCM_2_CAP_CH1", 0);
            speech_detail::setMixerEnum(card, "I2S3_HD_Mux", "Low_Jitter", true);
            speech_detail::setMixerVal(card, "I2S3_CH1 PCM_2_CAP_CH1", 1, true);
            speech_detail::setMixerVal(card, "I2S3_CH2 PCM_2_CAP_CH1", 1, true);
        } else {
            speech_detail::setMixerVal(card, "I2S3_CH1 PCM_2_CAP_CH1", 0);
            speech_detail::setMixerVal(card, "I2S3_CH2 PCM_2_CAP_CH1", 0);
            const bool wired = (mOutPath == speech_detail::SpeechOutPath::WiredHeadset);
            speech_detail::setMixerEnum(card, wired ? "RCV Mux" : "HP Mux", "Open");
            speech_detail::setMixerVal(card, wired ? "Headset Volume" : "Handset Volume",
                                       wired ? voiceScaleToCodecVol(4, 18)
                                             : voiceScaleToCodecVol(3, 16),
                                       true);
            speech_detail::setMixerEnum(card, "DAC In Mux", "Normal Path", true);
            speech_detail::setMixerVal(card, "ADDA_DL_CH1 PCM_2_CAP_CH1", 1, true);
            speech_detail::setMixerVal(card, "ADDA_DL_CH2 PCM_2_CAP_CH1", 1, true);
            speech_detail::setMixerEnum(card, wired ? "HP Mux" : "RCV Mux",
                                        wired ? "Audio Playback" : "Voice Playback", true);
        }
        mixer_close(card);
    }

    void openHostlessPcmLocked() {
        closeHostlessPcmLocked();
        struct pcm_config cfg{};
        cfg.channels = 2;
        cfg.rate = speech_detail::kSpeechSampleRate;
        cfg.period_size = 1024;
        cfg.period_count = 2;
        cfg.format = PCM_FORMAT_S16_LE;

        mHostlessOut = pcm_open(0, speech_detail::kHostlessSpeechPcmDevice, PCM_OUT, &cfg);
        if (!mHostlessOut || !pcm_is_ready(mHostlessOut)) {
            LOG(ERROR) << "nashc_speech: Hostless_Speech PCM_OUT open failed: "
                       << (mHostlessOut ? pcm_get_error(mHostlessOut) : "null");
            if (mHostlessOut) {
                pcm_close(mHostlessOut);
                mHostlessOut = nullptr;
            }
        }
        mHostlessIn = pcm_open(0, speech_detail::kHostlessSpeechPcmDevice, PCM_IN, &cfg);
        if (!mHostlessIn || !pcm_is_ready(mHostlessIn)) {
            LOG(ERROR) << "nashc_speech: Hostless_Speech PCM_IN open failed: "
                       << (mHostlessIn ? pcm_get_error(mHostlessIn) : "null");
            if (mHostlessIn) {
                pcm_close(mHostlessIn);
                mHostlessIn = nullptr;
            }
        }
        if (mHostlessOut) {
            /*
             * 64-bit tinyalsa's pcm_config.stop_threshold is 32-bit, which stays below the
             * 64-bit kernel ALSA boundary so snd_pcm_playback_data() rejects empty hostless
             * PCM_OUT start with -EPIPE. Set 64-bit stop_threshold >= boundary via sw_params.
             */
            struct snd_pcm_sw_params sw{};
            sw.tstamp_mode = SNDRV_PCM_TSTAMP_NONE;
            sw.period_step = 1;
            sw.avail_min = 1;
            sw.xfer_align = cfg.period_size / 2;
            sw.start_threshold = cfg.period_size * cfg.period_count / 2;
            sw.stop_threshold = std::numeric_limits<snd_pcm_uframes_t>::max();
            sw.silence_threshold = 0;
            sw.silence_size = 0;
            sw.proto = SNDRV_PCM_VERSION;
            sw.tstamp_type = SNDRV_PCM_TSTAMP_TYPE_GETTIMEOFDAY;
            if (ioctl(pcm_get_poll_fd(mHostlessOut), SNDRV_PCM_IOCTL_SW_PARAMS, &sw) < 0) {
                PLOG(WARNING) << "nashc_speech: Hostless_Speech OUT SNDRV_PCM_IOCTL_SW_PARAMS failed";
            }
            if (pcm_prepare(mHostlessOut) < 0 || pcm_start(mHostlessOut) < 0) {
                LOG(WARNING) << "nashc_speech: Hostless_Speech OUT prepare/start: "
                             << pcm_get_error(mHostlessOut);
            }
        }
        if (mHostlessIn) {
            if (pcm_prepare(mHostlessIn) < 0 || pcm_start(mHostlessIn) < 0) {
                LOG(WARNING) << "nashc_speech: Hostless_Speech IN prepare/start: "
                             << pcm_get_error(mHostlessIn);
            }
        }
    }

    void closeHostlessPcmLocked() {
        if (mHostlessIn) {
            pcm_stop(mHostlessIn);
            pcm_close(mHostlessIn);
            mHostlessIn = nullptr;
        }
        if (mHostlessOut) {
            pcm_stop(mHostlessOut);
            pcm_close(mHostlessOut);
            mHostlessOut = nullptr;
        }
    }

    std::mutex mCcciMutex;
    int mCcciFd = -1;
    uint8_t* mSmem = nullptr;
    bool mRunning = false;
    std::thread mRxThread;

    std::mutex mAckMutex;
    std::condition_variable mAckCv;
    uint16_t mLastAckId = 0;

    std::mutex mCallMutex;
    std::atomic<bool> mInCall{false};
    speech_detail::SpeechOutPath mOutPath = speech_detail::SpeechOutPath::Earpiece;
    bool mMicMute = false;
    float mVoiceVolume = 0.75f;
    struct pcm* mHostlessOut = nullptr;
    struct pcm* mHostlessIn = nullptr;
};

}  // namespace aidl::android::hardware::audio::core::primary
