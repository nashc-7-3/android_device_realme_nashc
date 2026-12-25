/*
 * SPDX-FileCopyrightText: 2018-2019 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include "Light.h"

#include <fstream>

#define PANEL_BACKLIGHT "/sys/class/backlight/ams643xy04/"

#define BRIGHTNESS      "brightness"
#define MAX_BRIGHTNESS  "max_brightness"

namespace {
static uint32_t getBrightness(const HwLightState& state) {
    uint32_t alpha, red, green, blue;

    /*
     * Extract brightness from AARRGGBB.
     */
    alpha = (state.color >> 24) & 0xFF;
    red = (state.color >> 16) & 0xFF;
    green = (state.color >> 8) & 0xFF;
    blue = state.color & 0xFF;

    /*
     * Scale RGB brightness if the Alpha brightness is within the proper range (0-255).
     */
    if (alpha > 0 && alpha < 255) {
        red = red * alpha / 0xFF;
        green = green * alpha / 0xFF;
        blue = blue * alpha / 0xFF;
    }

    return (77 * red + 150 * green + 29 * blue) >> 8;
}

static inline uint32_t scaleBrightness(uint32_t brightness, uint32_t maxBrightness) {
    if (brightness == 0) {
        return 0;
    }

    return (brightness - 1) * (maxBrightness - 1) / (0xFF - 1) + 1;
}

static inline uint32_t getScaledBrightness(const HwLightState& state, uint32_t maxBrightness) {
    return scaleBrightness(getBrightness(state), maxBrightness);
}

static bool handleBacklight(const HwLightState& state) {
    std::ifstream maxFile(PANEL_BACKLIGHT MAX_BRIGHTNESS);
    int maxBrightness = 0;
    if (!(maxFile >> maxBrightness) || maxBrightness <= 0) {
        LOG(ERROR) << "Cannot read " PANEL_BACKLIGHT MAX_BRIGHTNESS;
        return false;
    }
    std::ofstream brightness(PANEL_BACKLIGHT BRIGHTNESS);
    brightness << getScaledBrightness(state, maxBrightness);
    brightness.close();
    if (!brightness) {
        LOG(ERROR) << "Cannot set " PANEL_BACKLIGHT BRIGHTNESS;
        return false;
    }
    return true;
}

/* Keep sorted in the order of importance. */
static std::vector<LightType> backends = {
    LightType::BACKLIGHT,
};

}  // anonymous namespace

namespace aidl {
namespace android{
namespace hardware {
namespace light {

ndk::ScopedAStatus Lights::setLightState(int id, const HwLightState& state) {
    switch(id) {
        case (int) LightType::BACKLIGHT:
            if (!handleBacklight(state)) {
                return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
            }
            return ndk::ScopedAStatus::ok();
        default:
            return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }
}

ndk::ScopedAStatus Lights::getLights(std::vector<HwLight>* lights) {
    int i = 0;

    for (const LightType& backend : backends) {
        HwLight hwLight;
        hwLight.id = (int) backend;
        hwLight.type = backend;
        hwLight.ordinal = i;
        lights->push_back(hwLight);
        i++;
    }

    return ndk::ScopedAStatus::ok();
}

}  // namespace light
}  // namespace hardware
}  // namespace android
}  // namespace aidl
