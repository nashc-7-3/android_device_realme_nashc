/*
 * Copyright (C) 2025 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#define FAILURE_DEBUG_PREFIX "RadioModem"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <format>
#include <thread>

#include "RadioModem.h"

#include "atCmds.h"
#include "debug.h"
#include "makeRadioResponseInfo.h"
#include "ratUtils.h"

namespace aidl {
namespace android {
namespace hardware {
namespace radio {
namespace implementation {
namespace {
constexpr char kBasebandversion[] = "MOLY.LR13";
constexpr char kModemUuid[] = "com.mediatek.mt6785.modem";
constexpr char kSimUuid[] = "com.mediatek.mt6785.sim";

std::string cleanAtString(std::string_view s, std::string_view prefix) {
    while (!s.empty() && (s.front() <= ' ' || s.front() == '\r' || s.front() == '\n')) s.remove_prefix(1);
    while (!s.empty() && (s.back() <= ' ' || s.back() == '\r' || s.back() == '\n')) s.remove_suffix(1);
    if (s.starts_with(prefix)) s.remove_prefix(prefix.size());
    while (!s.empty() && (s.front() <= ' ')) s.remove_prefix(1);
    if (s.size() >= 2 && s.front() == '"' && s.back() == '"') {
        s.remove_prefix(1);
        s.remove_suffix(1);
    }
    return std::string(s);
}

bool isExpectedPlainResponse(const AtResponse& r, std::string_view expectedPrefix,
                             bool requireDigits) {
    if (r.isERROR() || r.holds<AtResponse::CmeError>()) {
        return true;
    }
    const std::string* s = r.get_if<std::string>();
    if (!s) {
        return false;
    }
    std::string_view sv = *s;
    while (!sv.empty() && sv.front() <= ' ') sv.remove_prefix(1);
    if (sv.starts_with(expectedPrefix)) {
        return true;
    }
    if (sv.empty() || sv.starts_with('+')) {
        return false;
    }
    if (requireDigits) {
        return std::any_of(sv.begin(), sv.end(), [](unsigned char c) { return std::isdigit(c); });
    }
    return true;
}

std::string extractImeiDigits(std::string_view raw, std::string_view prefix) {
    std::string cleaned = cleanAtString(raw, prefix);
    std::string out;
    out.reserve(cleaned.size());
    for (unsigned char c : cleaned) {
        if (std::isdigit(c)) {
            out.push_back(static_cast<char>(c));
        } else if (!out.empty()) {
            // Stop at trailing delimiters once digits have started (e.g. "imei,sv").
            break;
        }
    }
    return out;
}
}  // namespace

RadioModem::RadioModem(std::shared_ptr<AtSlotChannel> atChannel) : mAtChannel(std::move(atChannel)) {
}

ScopedAStatus RadioModem::enableModem(const int32_t serial, const bool /*on*/) {
    NOT_NULL(mRadioModemResponse)->enableModemResponse(
        makeRadioResponseInfo(serial));
    return ScopedAStatus::ok();
}

ScopedAStatus RadioModem::getBasebandVersion(const int32_t serial) {
    mAtChannel->queueRequester([this, serial](const AtChannel::RequestPipe requestPipe) -> bool {
        using CmeError = AtResponse::CmeError;
        std::string version = kBasebandversion;
        const AtResponsePtr response =
            mAtConversation(requestPipe, atCmds::getRevision,
                            [](const AtResponse& r) {
                                return isExpectedPlainResponse(r, "+CGMR:", false);
                            });
        if (const std::string* rev = response ? response->get_if<std::string>() : nullptr) {
            std::string cleaned = cleanAtString(*rev, "+CGMR:");
            size_t comma = cleaned.find_first_of(",\\");
            if (comma != cleaned.npos) cleaned = cleaned.substr(0, comma);
            if (!cleaned.empty()) version = std::move(cleaned);
        }
        NOT_NULL(mRadioModemResponse)->getBasebandVersionResponse(
                makeRadioResponseInfo(serial), version);
        return true;
    });
    return ScopedAStatus::ok();
}

ScopedAStatus RadioModem::getImei(const int32_t serial) {
    mAtChannel->queueRequester([this, serial](const AtChannel::RequestPipe requestPipe) -> bool {
        using CmeError = AtResponse::CmeError;
        const bool primary = (mAtChannel->slot() == 0);
        const std::string_view cmd = primary ? atCmds::getIMEI : atCmds::getIMEI2;
        const std::string_view pfx = primary ? "+CGSN:" : "+EGMR:";

        const AtResponsePtr response =
            mAtConversation(requestPipe, cmd,
                            [pfx](const AtResponse& response) -> bool {
                                return isExpectedPlainResponse(response, pfx, true);
                            });
        if (!response) {
            RLOGW("RadioModem::getImei(slot=%d) timed out", mAtChannel->slot());
            NOT_NULL(mRadioModemResponse)->getImeiResponse(
                    makeRadioResponseInfo(serial, RadioError::RADIO_NOT_AVAILABLE), {});
            return false;
        } else if (const std::string* raw = response->get_if<std::string>()) {
            std::string digits = extractImeiDigits(*raw, pfx);
            if (digits.size() < 15) {
                RLOGW("RadioModem::getImei(slot=%d) short reply '%s'",
                      mAtChannel->slot(), raw->c_str());
                NOT_NULL(mRadioModemResponse)->getImeiResponse(
                    makeRadioResponseInfo(serial, RadioError::RADIO_NOT_AVAILABLE), {});
                return true;
            }
            modem::ImeiInfo imeiInfo = {
                .type = primary ? modem::ImeiInfo::ImeiType::PRIMARY
                                : modem::ImeiInfo::ImeiType::SECONDARY,
                .imei = digits.substr(0, 15),
                .svn = digits.size() >= 17 ? digits.substr(15, 2) : "00",
            };
            NOT_NULL(mRadioModemResponse)->getImeiResponse(
                makeRadioResponseInfo(serial), std::move(imeiInfo));
            return true;
        } else {
            RLOGW("RadioModem::getImei(slot=%d) unexpected reply=%.*s",
                  mAtChannel->slot(),
                  static_cast<int>(response->what().size()), response->what().data());
            NOT_NULL(mRadioModemResponse)->getImeiResponse(
                makeRadioResponseInfo(serial, RadioError::RADIO_NOT_AVAILABLE), {});
            return true;
        }
    });

    return ScopedAStatus::ok();
}

ScopedAStatus RadioModem::getHardwareConfig(const int32_t serial) {
    mAtChannel->queueRequester([this, serial](const AtChannel::RequestPipe requestPipe) -> bool {
        using modem::HardwareConfig;
        using modem::HardwareConfigModem;
        using modem::HardwareConfigSim;

        std::vector<HardwareConfig> config;

        const auto [status, rafBitmask] =
            getSupportedRadioTechs(requestPipe, mAtConversation);
        if (status == RadioError::NONE) {
            const HardwareConfigModem modemHwConfig = {
                .rilModel = 0,  // 0 - single: one-to-one relationship between a modem hardware and a ril daemon.
                .rat = static_cast<RadioTechnology>(rafBitmask),
                .maxVoiceCalls = 1,
                .maxDataCalls = 1,
                .maxStandby = 1,
            };

            HardwareConfig modemConfig = {
                .type = HardwareConfig::TYPE_MODEM,
                .uuid = kModemUuid,
                .state = HardwareConfig::STATE_ENABLED,
            };

            modemConfig.modem.push_back(modemHwConfig);

            HardwareConfig simConfig = {
                .type = HardwareConfig::TYPE_SIM,
                .uuid = kSimUuid,
                .state = HardwareConfig::STATE_ENABLED,
            };

            HardwareConfigSim simHwConfig = {
                .modemUuid = modemConfig.uuid,
            };
            simConfig.sim.push_back(simHwConfig);

            config.push_back(std::move(modemConfig));
            config.push_back(std::move(simConfig));
        }

        NOT_NULL(mRadioModemResponse)->getHardwareConfigResponse(
                makeRadioResponseInfo(serial, status), std::move(config));
        return status != RadioError::INTERNAL_ERR;
    });

    return ScopedAStatus::ok();
}

ScopedAStatus RadioModem::getModemActivityInfo(const int32_t serial) {
    using modem::ActivityStatsInfo;
    using modem::ActivityStatsTechSpecificInfo;

    ActivityStatsInfo activityStatsInfo = {
        .sleepModeTimeMs = 42,
        .idleModeTimeMs = 14,
        .techSpecificInfo = {
            {
                .frequencyRange = ActivityStatsTechSpecificInfo::FREQUENCY_RANGE_UNKNOWN,
                .txmModetimeMs = { 1, 3, 6, 8, 9 },
                .rxModeTimeMs = 9,
            },
        },
    };

    NOT_NULL(mRadioModemResponse)->getModemActivityInfoResponse(
            makeRadioResponseInfo(serial), std::move(activityStatsInfo));
    return ScopedAStatus::ok();
}

ScopedAStatus RadioModem::getModemStackStatus(const int32_t serial) {
    NOT_NULL(mRadioModemResponse)->getModemStackStatusResponse(
            makeRadioResponseInfo(serial), true);
    return ScopedAStatus::ok();
}

ScopedAStatus RadioModem::getRadioCapability(const int32_t serial) {
    mAtChannel->queueRequester([this, serial](const AtChannel::RequestPipe requestPipe) -> bool {
        using modem::RadioCapability;
        RadioCapability cap;

        const auto [status, rafBitmask] =
            getSupportedRadioTechs(requestPipe, mAtConversation);
        if (status == RadioError::NONE) {
            cap.session = serial;
            cap.phase = RadioCapability::PHASE_CONFIGURED;
            cap.raf = rafBitmask;
            cap.logicalModemUuid = kModemUuid;
            cap.status = RadioCapability::STATUS_SUCCESS;
        }

        NOT_NULL(mRadioModemResponse)->getRadioCapabilityResponse(
                makeRadioResponseInfo(serial, status), std::move(cap));
        return status != RadioError::INTERNAL_ERR;
    });

    return ScopedAStatus::ok();
}

ScopedAStatus RadioModem::requestShutdown(const int32_t serial) {
    mAtChannel->queueRequester([this, serial]
                               (const AtChannel::RequestPipe requestPipe) -> bool {
        if (!mAtChannel->isSlotAvailable()) {
            {
                std::lock_guard<std::mutex> lock(mMtx);
                mRadioState = modem::RadioState::OFF;
            }
            if (mRadioModemIndication) {
                mRadioModemIndication->radioStateChanged(
                    RadioIndicationType::UNSOLICITED, modem::RadioState::OFF);
            }
            NOT_NULL(mRadioModemResponse)->requestShutdownResponse(
                makeRadioResponseInfo(serial, RadioError::NONE));
            return true;
        }
        const bool ok = setRadioPowerImpl(requestPipe, false);
        NOT_NULL(mRadioModemResponse)->requestShutdownResponse(
            makeRadioResponseInfo(serial, ok ? RadioError::NONE : RadioError::GENERIC_FAILURE));
        return ok;
    });

    return ScopedAStatus::ok();
}

ScopedAStatus RadioModem::sendDeviceState(const int32_t serial,
                                          const modem::DeviceStateType /*stateType*/,
                                          const bool /*state*/) {
    // matches reference-ril.c
    NOT_NULL(mRadioModemResponse)->sendDeviceStateResponse(
        makeRadioResponseInfoNOP(serial));
    return ScopedAStatus::ok();
}

ScopedAStatus RadioModem::setRadioCapability(const int32_t serial,
                                             const modem::RadioCapability& /*rc*/) {
    // matches reference-ril.c
    NOT_NULL(mRadioModemResponse)->setRadioCapabilityResponse(
        makeRadioResponseInfoNOP(serial), {});
    return ScopedAStatus::ok();
}

ScopedAStatus RadioModem::setRadioPower(const int32_t serial, const bool powerOn,
                                        const bool /*forEmergencyCall*/,
                                        const bool /*preferredForEmergencyCall*/) {
    mAtChannel->queueRequester([this, serial, powerOn]
                               (const AtChannel::RequestPipe requestPipe) -> bool {
        if (!mAtChannel->isSlotAvailable()) {
            const modem::RadioState newState =
                powerOn ? modem::RadioState::ON : modem::RadioState::OFF;
            bool changed = false;
            {
                std::lock_guard<std::mutex> lock(mMtx);
                changed = (mRadioState != newState);
                mRadioState = newState;
            }
            if (changed && mRadioModemIndication) {
                mRadioModemIndication->radioStateChanged(
                    RadioIndicationType::UNSOLICITED, newState);
            }
            NOT_NULL(mRadioModemResponse)->setRadioPowerResponse(
                    makeRadioResponseInfo(serial, RadioError::NONE));
            return true;
        }
        const bool ok = setRadioPowerImpl(requestPipe, powerOn);
        NOT_NULL(mRadioModemResponse)->setRadioPowerResponse(
                makeRadioResponseInfo(serial, ok ? RadioError::NONE : RadioError::GENERIC_FAILURE));
        return ok;
    });

    return ScopedAStatus::ok();
}

ScopedAStatus RadioModem::nvResetConfig(const int32_t serial, const modem::ResetNvType resetNvType) {
    if (resetNvType != modem::ResetNvType::RELOAD) {
        NOT_NULL(mRadioModemResponse)->nvResetConfigResponse(
            makeRadioResponseInfoDeprecated(serial));
        return ScopedAStatus::ok();
    }

    mAtChannel->queueRequester([this, serial]
                               (const AtChannel::RequestPipe requestPipe) -> bool {
        NOT_NULL(mRadioModemResponse)->nvResetConfigResponse(
            makeRadioResponseInfo(serial));

        if (!mAtChannel->isSlotAvailable()) {
            return true;
        }
        return setRadioPowerImpl(requestPipe, false);
    });

    return ScopedAStatus::ok();
}

ScopedAStatus RadioModem::responseAcknowledgement() {
    return ScopedAStatus::ok();
}

void RadioModem::atResponseSink(const AtResponsePtr& response) {
    if (!mAtConversation.send(response)) {
        response->visit([this](const auto& msg){ handleUnsolicited(msg); });
    }
}

void RadioModem::handleUnsolicited(const AtResponse::CFUN& cfun) {
    bool changed;
    {
        std::lock_guard<std::mutex> lock(mMtx);
        changed = (mRadioState != cfun.state);
        mRadioState = cfun.state;
    }

    if (changed && mRadioModemIndication) {
        mRadioModemIndication->radioStateChanged(
            RadioIndicationType::UNSOLICITED, cfun.state);
    }
}

ScopedAStatus RadioModem::setResponseFunctions(
        const std::shared_ptr<modem::IRadioModemResponse>& radioModemResponse,
        const std::shared_ptr<modem::IRadioModemIndication>& radioModemIndication) {
    mRadioModemResponse = NOT_NULL(radioModemResponse);
    mRadioModemIndication = NOT_NULL(radioModemIndication);

    modem::RadioState radioState;

    {
        std::lock_guard<std::mutex> lock(mMtx);
        radioState = mRadioState;
    }

    radioModemIndication->rilConnected(RadioIndicationType::UNSOLICITED);

    radioModemIndication->radioStateChanged(
            RadioIndicationType::UNSOLICITED, radioState);

    return ScopedAStatus::ok();
}

std::pair<RadioError, uint32_t> RadioModem::getSupportedRadioTechs(
            const AtChannel::RequestPipe /*requestPipe*/,
            AtChannel::Conversation& /*atConversation*/) {
    using ratUtils::ModemTechnology;
    const uint32_t rafBitmask =
        ratUtils::supportedRadioTechBitmask(ModemTechnology::GSM) |
        ratUtils::supportedRadioTechBitmask(ModemTechnology::WCDMA) |
        ratUtils::supportedRadioTechBitmask(ModemTechnology::LTE);
    return {RadioError::NONE, rafBitmask};
}

bool RadioModem::setRadioPowerImpl(const AtChannel::RequestPipe requestPipe,
                                   const bool powerOn) {
    {
        std::lock_guard<std::mutex> lock(mMtx);
        if (powerOn == (mRadioState == modem::RadioState::ON)) {
            return true;
        }
    }

    using CmeError = AtResponse::CmeError;
    RLOGI("RadioModem: setRadioPower(slot=%d, powerOn=%d)", mAtChannel->slot(), powerOn ? 1 : 0);
    AtResponsePtr response =
        mAtConversation(requestPipe, std::format("AT+CFUN={0:d}", powerOn ? 1 : 0),
                        [](const AtResponse& response) -> bool {
                            return response.holds<AtResponse::OK>() ||
                                   response.isERROR() ||
                                   response.holds<CmeError>();
                        }, std::chrono::seconds(10));
    if (!response || !response->isOK()) {
        return FAILURE(false);
    }

    if (powerOn) {
        // Re-enable registration and PS attach/cause reporting after power-on
        // without sending blocking AT+CGATT=1 commands that wedge MTK L4C.
        static constexpr const char* kPostPowerOnCmds[] = {
            "AT+CREG=2",
            "AT+CGREG=2",
            "AT+CEREG=3",
            "AT+ECEREG=1",
            "AT+EMODCFG=1",
            "AT+EIAREG=1",
            "AT+ECCAUSE=1",
        };
        const auto runBestEffort = [&](const std::string_view cmd) {
            mAtConversation(requestPipe, cmd, [](const AtResponse& r) {
                return r.isOK() || r.isERROR() || r.holds<CmeError>();
            });
        };
        for (const std::string_view cmd : kPostPowerOnCmds) {
            runBestEffort(cmd);
        }
        // D2AM rejects dual EDALLOW=1 across SIM1/SIM2; allow PS only on primary slot.
        if (mAtChannel->slot() == 0) {
            runBestEffort("AT+EGTP=1");
            runBestEffort("AT+EMPPCH=1");
            runBestEffort("AT+EDALLOW=2,0");
            runBestEffort("AT+EDALLOW=1");
            runBestEffort("AT+EGTYPE=4");
        } else {
            runBestEffort("AT+EDALLOW=0");
        }
    }

    mAtConversation(requestPipe, atCmds::getModemPowerState,
                    [](const AtResponse& response) -> bool {
                        return response.holds<AtResponse::CFUN>() ||
                               response.isERROR() ||
                               response.holds<CmeError>();
                    });

    using modem::RadioState;

    const modem::RadioState newState =
        powerOn ? RadioState::ON : RadioState::OFF;

    {
        std::lock_guard<std::mutex> lock(mMtx);
        mRadioState = newState;
    }

    NOT_NULL(mRadioModemIndication)->radioStateChanged(
            RadioIndicationType::UNSOLICITED, newState);

    return true;
}

/************************* deprecated *************************/
ScopedAStatus RadioModem::getDeviceIdentity(const int32_t serial) {
    NOT_NULL(mRadioModemResponse)->getDeviceIdentityResponse(
        makeRadioResponseInfoDeprecated(serial),
        "", "", "", "");
    return ScopedAStatus::ok();
}

ScopedAStatus RadioModem::nvReadItem(const int32_t serial, modem::NvItem) {
    NOT_NULL(mRadioModemResponse)->nvReadItemResponse(
        makeRadioResponseInfoDeprecated(serial), "");
    return ScopedAStatus::ok();
}

ScopedAStatus RadioModem::nvWriteCdmaPrl(const int32_t serial, const std::vector<uint8_t>&) {
    NOT_NULL(mRadioModemResponse)->nvWriteCdmaPrlResponse(
        makeRadioResponseInfoDeprecated(serial));
    return ScopedAStatus::ok();
}

ScopedAStatus RadioModem::nvWriteItem(const int32_t serial, const modem::NvWriteItem&) {
    NOT_NULL(mRadioModemResponse)->nvWriteItemResponse(
        makeRadioResponseInfoDeprecated(serial));
    return ScopedAStatus::ok();
}

}  // namespace implementation
}  // namespace radio
}  // namespace hardware
}  // namespace android
}  // namespace aidl
