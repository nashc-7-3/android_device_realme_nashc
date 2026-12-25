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

#define FAILURE_DEBUG_PREFIX "RadioConfig"

#include <format>

#include <aidl/android/hardware/radio/sim/CardStatus.h>

#include "RadioConfig.h"

#include "atCmds.h"
#include "debug.h"
#include "makeRadioResponseInfo.h"

namespace aidl {
namespace android {
namespace hardware {
namespace radio {
namespace implementation {
constexpr int8_t kLogicalModemId = 0;

RadioConfig::RadioConfig(std::shared_ptr<AtChannel> atChannel) : mAtChannel(std::move(atChannel)) {
}

ScopedAStatus RadioConfig::getHalDeviceCapabilities(const int32_t serial) {
    NOT_NULL(mRadioConfigResponse)->getHalDeviceCapabilitiesResponse(
            makeRadioResponseInfo(serial), false);
    return ScopedAStatus::ok();
}

ScopedAStatus RadioConfig::getNumOfLiveModems(const int32_t serial) {
    NOT_NULL(mRadioConfigResponse)->getNumOfLiveModemsResponse(
            makeRadioResponseInfo(serial), 2);
    return ScopedAStatus::ok();
}

ScopedAStatus RadioConfig::getPhoneCapability(const int32_t serial) {
    config::PhoneCapability capability = {
        .maxActiveData = 1,
        .maxActiveInternetData = 1,
        .isInternetLingeringSupported = false,
        .logicalModemIds = { 0, 1 },
        .maxActiveVoice = 1,
    };
    NOT_NULL(mRadioConfigResponse)->getPhoneCapabilityResponse(
            makeRadioResponseInfo(serial), std::move(capability));
    return ScopedAStatus::ok();
}

ScopedAStatus RadioConfig::getSimultaneousCallingSupport(const int32_t serial) {
    NOT_NULL(mRadioConfigResponse)->getSimultaneousCallingSupportResponse(
            makeRadioResponseInfoNOP(serial), {});
    return ScopedAStatus::ok();
}

std::pair<bool, config::SimSlotStatus> RadioConfig::querySingleSlotStatus(
        const AtChannel::RequestPipe requestPipe, const int slot, const char* const caller) {
    using config::SimSlotStatus;
    using config::SimPortInfo;
    using CmeError = AtResponse::CmeError;
    using CPIN = AtResponse::CPIN;

    SimSlotStatus simSlotStatus = {
        .cardState = sim::CardStatus::STATE_ABSENT,
        .atr = "",
        .eid = "",
    };
    SimPortInfo simPortInfo = {
        .logicalSlotId = slot,
        .portActive = true,
    };

    const auto sel = mAtChannel->selectSlot(requestPipe, slot);
    if (sel == AtChannel::SlotSelectResult::IO_ERROR) {
        return {false, {}};
    }
    if (sel == AtChannel::SlotSelectResult::UNSUPPORTED) {
        simSlotStatus.portInfo.push_back(std::move(simPortInfo));
        return {true, std::move(simSlotStatus)};
    }

    AtResponsePtr response =
        mAtConversation(requestPipe, atCmds::getSimCardStatus,
                        [](const AtResponse& response) -> bool {
                           return response.holds<CPIN>() ||
                                  response.isERROR() ||
                                  response.holds<CmeError>();
                        });
    if (!response || response->isParseError()) {
        return {false, {}};
    } else if (const CPIN* cpin = response->get_if<CPIN>()) {
        switch (cpin->state) {
        case CPIN::State::READY:
            simSlotStatus.cardState = sim::CardStatus::STATE_PRESENT;
            break;

        case CPIN::State::PIN:
        case CPIN::State::PUK:
            simSlotStatus.cardState = sim::CardStatus::STATE_RESTRICTED;
            break;

        case CPIN::State::NOT_READY:
            simSlotStatus.cardState = sim::CardStatus::STATE_ERROR;
            break;

        default:
            return {false, {}};
        }
    } else if (const CmeError* cmeError = response->get_if<CmeError>()) {
        switch (cmeError->error) {
        case RadioError::SIM_ABSENT:
            simSlotStatus.cardState = sim::CardStatus::STATE_ABSENT;
            break;
        case RadioError::SIM_BUSY:
        case RadioError::SIM_ERR:
        case RadioError::OPERATION_NOT_ALLOWED:
            simSlotStatus.cardState = sim::CardStatus::STATE_ERROR;
            break;

        default:
            RLOGE("%s:%s:%s:%d unexpected error: '%s'",
                  FAILURE_DEBUG_PREFIX, caller, "CPIN", __LINE__,
                  toString(cmeError->error).c_str());
            return {false, {}};
        }
    } else if (response->isERROR()) {
        simSlotStatus.cardState = sim::CardStatus::STATE_ERROR;
    } else {
        response->unexpected(FAILURE_DEBUG_PREFIX, caller);
        return {false, {}};
    }

    if (simSlotStatus.cardState == sim::CardStatus::STATE_PRESENT ||
        simSlotStatus.cardState == sim::CardStatus::STATE_RESTRICTED) {
        response =
            mAtConversation(requestPipe, atCmds::getICCID,
                            [](const AtResponse& response) -> bool {
                               return response.holds<AtResponse::CRSM>() ||
                                      response.isERROR() ||
                                      response.holds<CmeError>();
                            });
        if (const AtResponse::CRSM* crsm = response ? response->get_if<AtResponse::CRSM>() : nullptr) {
            simPortInfo.iccId = decodeIccidBcd(crsm->response);
        }
    }

    simSlotStatus.portInfo.push_back(std::move(simPortInfo));
    return {true, std::move(simSlotStatus)};
}

bool RadioConfig::queryAllSlotsStatus(const AtChannel::RequestPipe requestPipe,
                                      std::vector<config::SimSlotStatus>* out,
                                      const char* const caller) {
    out->clear();
    out->reserve(2);
    for (int slot = 0; slot < 2; ++slot) {
        auto [ok, slotStatus] = querySingleSlotStatus(requestPipe, slot, caller);
        if (!ok) {
            mAtChannel->selectSlot(requestPipe, 0);
            return false;
        }
        out->push_back(std::move(slotStatus));
    }
    mAtChannel->selectSlot(requestPipe, 0);
    return true;
}

ScopedAStatus RadioConfig::getSimSlotsStatus(const int32_t serial) {
    static const char* const kFunc = __func__;
    mAtChannel->queueRequester(0, [this, serial](const AtChannel::RequestPipe requestPipe) -> bool {
        std::vector<config::SimSlotStatus> statuses;
        if (!queryAllSlotsStatus(requestPipe, &statuses, kFunc)) {
            NOT_NULL(mRadioConfigResponse)->getSimSlotsStatusResponse(
                makeRadioResponseInfo(serial, FAILURE(RadioError::INTERNAL_ERR)), {});
            return false;
        }

        {
            std::lock_guard<std::mutex> lock(mStateMtx);
            mLastSlotStatuses = statuses;
            mHasLastSlotStatuses = true;
        }

        NOT_NULL(mRadioConfigResponse)->getSimSlotsStatusResponse(
                makeRadioResponseInfo(serial), std::move(statuses));
        return true;
    });

    return ScopedAStatus::ok();
}

ScopedAStatus RadioConfig::setNumOfLiveModems(const int32_t serial,
                                              const int8_t numOfLiveModems) {
    const RadioError result = (numOfLiveModems == 1 || numOfLiveModems == 2) ?
        RadioError::NONE : FAILURE_V(RadioError::INVALID_ARGUMENTS,
                                     "numOfLiveModems=%d", numOfLiveModems);

    NOT_NULL(mRadioConfigResponse)->setNumOfLiveModemsResponse(
            makeRadioResponseInfo(serial, result));
    return ScopedAStatus::ok();
}

ScopedAStatus RadioConfig::setPreferredDataModem(const int32_t serial,
                                                 const int8_t modemId) {
    if (modemId != 0 && modemId != 1) {
        NOT_NULL(mRadioConfigResponse)->setPreferredDataModemResponse(
            makeRadioResponseInfo(serial, FAILURE_V(RadioError::INVALID_ARGUMENTS,
                                                    "modemId=%d", modemId)));
        return ScopedAStatus::ok();
    }

    mAtChannel->queueRequester(modemId, [this, serial, modemId]
                                        (const AtChannel::RequestPipe requestPipe) -> bool {
        const auto runBestEffort = [&](const std::string_view cmd) {
            return mAtConversation(requestPipe, cmd, [](const AtResponse& r) {
                return r.isOK() || r.isERROR() || r.holds<AtResponse::CmeError>();
            });
        };

        const int otherSlot = 1 - modemId;
        if (mAtChannel->selectSlot(requestPipe, otherSlot) == AtChannel::SlotSelectResult::OK) {
            runBestEffort("AT+EDALLOW=0");
        }
        mAtChannel->selectSlot(requestPipe, modemId);
        const AtResponsePtr defResp = runBestEffort(std::format("AT+EDALLOW=2,{0:d}", modemId));
        const AtResponsePtr allowResp = runBestEffort("AT+EDALLOW=1");
        const AtResponsePtr egtypeResp = runBestEffort("AT+EGTYPE=4");
        RLOGI("RadioConfig: setPreferredDataModem(modemId=%d) edallow2=%.*s edallow1=%.*s egtype=%.*s",
              modemId,
              defResp ? static_cast<int>(defResp->what().size()) : 4,
              defResp ? defResp->what().data() : "null",
              allowResp ? static_cast<int>(allowResp->what().size()) : 4,
              allowResp ? allowResp->what().data() : "null",
              egtypeResp ? static_cast<int>(egtypeResp->what().size()) : 4,
              egtypeResp ? egtypeResp->what().data() : "null");

        NOT_NULL(mRadioConfigResponse)->setPreferredDataModemResponse(
            makeRadioResponseInfo(serial, RadioError::NONE));
        return true;
    });
    return ScopedAStatus::ok();
}

ScopedAStatus RadioConfig::setSimSlotsMapping(
        const int32_t serial, const std::vector<config::SlotPortMapping>& /*slotMap*/) {
    NOT_NULL(mRadioConfigResponse)->setSimSlotsMappingResponse(
        makeRadioResponseInfoNOP(serial));
    return ScopedAStatus::ok();
}

ScopedAStatus RadioConfig::getSimTypeInfo(int32_t serial) {
    config::SimTypeInfo sti = {
        .currentSimType = config::SimType::PHYSICAL,
        .supportedSimTypes = static_cast<int>(config::SimType::PHYSICAL),
    };

    NOT_NULL(mRadioConfigResponse)->getSimTypeInfoResponse(
        makeRadioResponseInfo(serial), {sti, sti});
    return ScopedAStatus::ok();
}

ScopedAStatus RadioConfig::setSimType(int32_t serial, const std::vector<config::SimType>& /*simTypes*/) {
    NOT_NULL(mRadioConfigResponse)->setSimTypeResponse(
        makeRadioResponseInfoUnsupported(
            serial, FAILURE_DEBUG_PREFIX, __func__));
    return ScopedAStatus::ok();
}

namespace {
bool slotStatusesEqual(const std::vector<config::SimSlotStatus>& a,
                     const std::vector<config::SimSlotStatus>& b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (a[i].cardState != b[i].cardState ||
            a[i].atr != b[i].atr ||
            a[i].eid != b[i].eid ||
            a[i].portInfo.size() != b[i].portInfo.size()) {
            return false;
        }
        for (size_t j = 0; j < a[i].portInfo.size(); ++j) {
            if (a[i].portInfo[j].iccId != b[i].portInfo[j].iccId ||
                a[i].portInfo[j].logicalSlotId != b[i].portInfo[j].logicalSlotId ||
                a[i].portInfo[j].portActive != b[i].portInfo[j].portActive) {
                return false;
            }
        }
    }
    return true;
}
}  // namespace

void RadioConfig::notifySimSlotsStatusChanged() {
    if (!mRadioConfigIndication || mRefreshPending.exchange(true)) {
        return;
    }
    static const char* const kFunc = __func__;
    mAtChannel->queueRequester(0, [this](const AtChannel::RequestPipe requestPipe) -> bool {
        mRefreshPending.store(false);
        std::vector<config::SimSlotStatus> statuses;
        if (!queryAllSlotsStatus(requestPipe, &statuses, kFunc)) {
            return false;
        }
        bool changed = false;
        {
            std::lock_guard<std::mutex> lock(mStateMtx);
            changed = !mHasLastSlotStatuses || !slotStatusesEqual(mLastSlotStatuses, statuses);
            if (changed) {
                mLastSlotStatuses = statuses;
                mHasLastSlotStatuses = true;
            }
        }
        if (changed && mRadioConfigIndication) {
            mRadioConfigIndication->simSlotsStatusChanged(
                    RadioIndicationType::UNSOLICITED, statuses);
        }
        return true;
    });
}

void RadioConfig::handleUnsolicited(const AtResponse::CFUN& cfun) {
    bool turnedOn = false;
    {
        std::lock_guard<std::mutex> lock(mStateMtx);
        turnedOn = (!mLastRadioState.has_value() || *mLastRadioState != cfun.state) &&
                   cfun.state == modem::RadioState::ON;
        mLastRadioState = cfun.state;
    }
    if (turnedOn) {
        notifySimSlotsStatusChanged();
    }
}

void RadioConfig::handleUnsolicited(const AtResponse::CPIN&) {
    // Solicited AT+CPIN? replies broadcast here from RadioSim/RadioConfig;
    // spontaneous SIM hotplug/state changes arrive via isMtkSimStatusUrc().
}

void RadioConfig::handleUnsolicited(const std::string& raw) {
    if (isMtkSimStatusUrc(raw)) {
        notifySimSlotsStatusChanged();
    }
}

void RadioConfig::atResponseSink(const AtResponsePtr& response) {
    if (!mAtConversation.send(response)) {
        response->visit([this](const auto& msg){ handleUnsolicited(msg); });
    }
}

ScopedAStatus RadioConfig::setResponseFunctions(
        const std::shared_ptr<config::IRadioConfigResponse>& radioConfigResponse,
        const std::shared_ptr<config::IRadioConfigIndication>& radioConfigIndication) {
    mRadioConfigResponse = NOT_NULL(radioConfigResponse);
    mRadioConfigIndication = NOT_NULL(radioConfigIndication);
    return ScopedAStatus::ok();
}

ScopedAStatus RadioConfig::rebootModem(int32_t serial) {
    NOT_NULL(mRadioConfigResponse)->rebootModemResponse(
            makeRadioResponseInfoUnsupported(serial, FAILURE_DEBUG_PREFIX, __func__));
    return ScopedAStatus::ok();
}

}  // namespace implementation
}  // namespace radio
}  // namespace hardware
}  // namespace android
}  // namespace aidl
