// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstring>
#include <memory>
#include <mutex>

#include <aidl/android/media/audio/common/AudioDevice.h>
#include <aidl/android/media/audio/common/AudioMode.h>
#include <android-base/logging.h>
#include <tinyalsa/mixer.h>

#include "MtkSpeechController.h"

namespace aidl::android::hardware::audio::core::primary {

inline std::mutex routeLock;
using MixerPtr = std::unique_ptr<mixer, decltype(&mixer_close)>;

inline void ensureSpeechStarted() {
    MtkSpeechController::instance().ensureStarted();
}

inline void setAudioMode(::aidl::android::media::audio::common::AudioMode mode) {
    MtkSpeechController::instance().setAudioMode(mode);
}

inline void setMicMute(bool mute) {
    MtkSpeechController::instance().setMicMute(mute);
}

inline void setVoiceVolume(float volume) {
    MtkSpeechController::instance().setVoiceVolume(volume);
}

inline MixerPtr openPrimaryMixer() {
    MixerPtr card(mixer_open(0), mixer_close);
    if (card && strcmp(mixer_get_name(card.get()), "Realme 8") != 0) card.reset();
    return card;
}

inline void disconnectRoute(bool input) {
    std::lock_guard guard(routeLock);
    const bool inCall = MtkSpeechController::instance().isInCall();
    auto card = openPrimaryMixer();
    if (!card) return;
    auto clear = [&](const char* name, const char* value) {
        auto* ctl = mixer_get_ctl_by_name(card.get(), name);
        if (!ctl || mixer_ctl_set_enum_by_string(ctl, value) < 0) {
            LOG(WARNING) << "nashc: failed to reset " << name;
        }
    };
    if (input) {
        if (inCall) return;
        clear("ADC_L_Mux", "Idle");
        clear("ADC_R_Mux", "Idle");
        clear("PGA_L_Mux", "None");
        clear("PGA_R_Mux", "None");
    } else {
        for (const char* name : {"I2S3_CH1 DL1_CH1", "I2S3_CH2 DL1_CH2"}) {
            if (auto* ctl = mixer_get_ctl_by_name(card.get(), name)) mixer_ctl_set_value(ctl, 0, 0);
        }
        if (!inCall) {
            clear("HP Mux", "Open");
            clear("RCV Mux", "Open");
        }
    }
}

// MT6785_DL1 and MT6785_UL1 are separate ALSA front ends. Program the
// interconnect before opening the PCM so DPCM can find the active back end.
inline int configureRoute(bool input, const ::aidl::android::media::audio::common::AudioDevice& dev) {
    using ::aidl::android::media::audio::common::AudioDeviceDescription;
    using Type = ::aidl::android::media::audio::common::AudioDeviceType;
    const auto type = dev.type.type;
    const bool analog = dev.type.connection == AudioDeviceDescription::CONNECTION_ANALOG;
    const bool wired = analog && (type == Type::OUT_HEADSET || type == Type::OUT_HEADPHONE);
    const bool receiver = type == Type::OUT_SPEAKER_EARPIECE;
    const bool speaker = type == Type::OUT_SPEAKER || type == Type::OUT_SPEAKER_SAFE;
    const bool headsetMic = analog && type == Type::IN_HEADSET;
    const bool back = type == Type::IN_MICROPHONE_BACK;
    if (input ? (!headsetMic && !back && type != Type::IN_MICROPHONE)
              : (!wired && !receiver && !speaker)) return -1;

    bool routed = false;
    {
        std::lock_guard guard(routeLock);
        auto card = openPrimaryMixer();
        if (!card) {
            LOG(ERROR) << "nashc: Realme 8 sound card not ready";
            return -1;
        }
        auto select = [&](const char* name, const char* value) {
            auto* ctl = mixer_get_ctl_by_name(card.get(), name);
            if (!ctl || mixer_ctl_set_enum_by_string(ctl, value) < 0) {
                LOG(ERROR) << "nashc: failed to select " << name << " = " << value;
                return false;
            }
            return true;
        };
        auto set = [&](const char* name, int value) {
            auto* ctl = mixer_get_ctl_by_name(card.get(), name);
            const auto count = ctl ? mixer_ctl_get_num_values(ctl) : 0;
            if (count == 0) LOG(ERROR) << "nashc: missing control " << name;
            for (unsigned i = 0; i < count; ++i) {
                if (mixer_ctl_set_value(ctl, i, value) < 0) {
                    LOG(ERROR) << "nashc: failed to set " << name;
                    return false;
                }
            }
            return count != 0;
        };
        if (input) {
            // The stock F.12 mixer uses AIN0 for the bottom microphone, AIN2
            // for the rear microphone, and AIN1 for a four-pole headset.
            const char* channel = back ? "UL1_CH2" : "UL1_CH1";
            if (!select("ADDA_UL_Mux", "MTKAIF") || !select("AIF Out Mux", "Normal Path") ||
                !select("UL_SRC_MUX", "AMIC") || !select("PGA_L_Mux", back ? "None" :
                                                           (headsetMic ? "AIN1" : "AIN0")) ||
                !select("PGA_R_Mux", back ? "AIN2" : "None") ||
                !select("ADC_L_Mux", back ? "Idle" : "Left Preamplifier") ||
                !select("ADC_R_Mux", back ? "Right Preamplifier" : "Idle") ||
                !select("MISO0_MUX", channel) || !select("MISO1_MUX", channel) ||
                !set(back ? "PGA2 Volume" : "PGA1 Volume", 4) ||
                !set("UL1_CH1 ADDA_UL_CH1", 1) || !set("UL1_CH2 ADDA_UL_CH2", 1)) return -1;
            return 1;
        }
        // Route only after the kernel has identified the amp and validated the
        // stock profile. A failed start latches the amp off until the next boot.
        auto* ready = mixer_get_ctl_by_name(card.get(), "AW88264 Available");
        if (speaker && ready && mixer_ctl_get_value(ready, 0) == 1 &&
            select("HP Mux", "Open") && select("RCV Mux", "Open") &&
            set("ADDA_DL_CH1 DL1_CH1", 0) && set("ADDA_DL_CH2 DL1_CH2", 0) &&
            select("I2S3_HD_Mux", "Low_Jitter") && set("I2S3_CH1 DL1_CH1", 1) &&
            set("I2S3_CH2 DL1_CH2", 1) && mixer_ctl_get_value(ready, 0) == 1) {
            routed = true;
        } else {
            if (ready && (!set("I2S3_CH1 DL1_CH1", 0) || !set("I2S3_CH2 DL1_CH2", 0))) return -1;
            if (speaker) LOG(WARNING) << "nashc: speaker unavailable, using receiver";
            if (!select(wired ? "RCV Mux" : "HP Mux", "Open") ||
                !set(wired ? "Headset Volume" : "Handset Volume", wired ? 6 : 3) ||
                !select("DAC In Mux", "Normal Path") || !set("ADDA_DL_CH1 DL1_CH1", 1) ||
                !set("ADDA_DL_CH2 DL1_CH2", 1) ||
                !select(wired ? "HP Mux" : "RCV Mux", wired ? "Audio Playback" : "Voice Playback")) {
                return -1;
            }
            routed = true;
        }
    }
    if (routed) {
        MtkSpeechController::instance().onOutputDeviceConnected(dev);
    }
    return 0;
}

}  // namespace aidl::android::hardware::audio::core::primary
