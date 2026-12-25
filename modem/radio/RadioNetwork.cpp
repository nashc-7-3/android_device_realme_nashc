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

#define FAILURE_DEBUG_PREFIX "RadioNetwork"

#include <chrono>
#include <cstdio>
#include <format>
#include <thread>
#include <utility>

#include <utils/SystemClock.h>

#include <aidl/android/hardware/radio/RadioConst.h>

#include "RadioNetwork.h"
#include "atCmds.h"
#include "debug.h"
#include "ratUtils.h"
#include "makeRadioResponseInfo.h"

namespace aidl {
namespace android {
namespace hardware {
namespace radio {
namespace implementation {
using network::AccessTechnologySpecificInfo;
using network::BarringInfo;
using network::EutranBands;
using network::EutranRegistrationInfo;
using network::Cdma2000RegistrationInfo;
using network::CellConnectionStatus;
using network::CellIdentity;
using network::CellIdentityCdma;
using network::CellIdentityGsm;
using network::CellIdentityLte;
using network::CellIdentityNr;
using network::CellIdentityTdscdma;
using network::CellIdentityWcdma;
using network::CellInfo;
using network::CellInfoCdma;
using network::CellInfoGsm;
using network::CellInfoLte;
using network::CellInfoNr;
using network::CellInfoTdscdma;
using network::CellInfoWcdma;
using network::CellInfoRatSpecificInfo;
using network::NgranBands;
using network::NrVopsInfo;
using network::OperatorInfo;
using network::RegStateResult;
using network::SignalStrength;

namespace {
CellIdentityCdma makeCellIdentityCdma(OperatorInfo operatorInfo) {
    CellIdentityCdma result = {
        .networkId = RadioConst::VALUE_UNAVAILABLE,
        .systemId = RadioConst::VALUE_UNAVAILABLE,
        .baseStationId = RadioConst::VALUE_UNAVAILABLE,
        .longitude = RadioConst::VALUE_UNAVAILABLE,
        .latitude = RadioConst::VALUE_UNAVAILABLE,
    };

    result.operatorNames = std::move(operatorInfo);

    return result;
}

std::string getMcc(const OperatorInfo& operatorInfo) {
    return operatorInfo.operatorNumeric.size() >= 3
        ? operatorInfo.operatorNumeric.substr(0, 3) : "";
}

std::string getMnc(const OperatorInfo& operatorInfo) {
    return operatorInfo.operatorNumeric.size() > 3
        ? operatorInfo.operatorNumeric.substr(3) : "";
}

ratUtils::ModemTechnology modemTechFromAtRat(int networkType,
                                               std::optional<ratUtils::ModemTechnology> cached) {
    switch (networkType) {
    case 0: case 1: case 3:
        return ratUtils::ModemTechnology::GSM;
    case 2: case 4: case 5: case 6: case 8:
        return ratUtils::ModemTechnology::WCDMA;
    case 7:
        return ratUtils::ModemTechnology::LTE;
    default:
        return cached.value_or(ratUtils::ModemTechnology::LTE);
    }
}

CellIdentityGsm makeCellIdentityGsm(OperatorInfo operatorInfo,
                                    const int areaCode, const int cellId) {
    CellIdentityGsm result = {
        .mcc = getMcc(operatorInfo),
        .mnc = getMnc(operatorInfo),
        .lac = areaCode,
        .cid = cellId,
        .arfcn = 42,
        .bsic = RadioConst::VALUE_UNAVAILABLE_BYTE,
    };

    result.additionalPlmns.push_back(operatorInfo.operatorNumeric);
    result.operatorNames = std::move(operatorInfo);

    return result;
}

CellIdentityLte makeCellIdentityLte(OperatorInfo operatorInfo,
                                    const int areaCode, const int cellId) {
    CellIdentityLte result = {
        .mcc = getMcc(operatorInfo),
        .mnc = getMnc(operatorInfo),
        .ci = cellId,
        .pci = 0,
        .tac = areaCode,
        .earfcn = 103,
        .bandwidth = 10000,
    };

    result.additionalPlmns.push_back(operatorInfo.operatorNumeric);
    result.operatorNames = std::move(operatorInfo);
    result.bands.push_back(EutranBands::BAND_42);

    return result;
}

CellIdentityNr makeCellIdentityNr(OperatorInfo operatorInfo, const int areaCode) {
    std::string plmn = operatorInfo.operatorNumeric;

    CellIdentityNr result = {
        .mcc = getMcc(operatorInfo),
        .mnc = getMnc(operatorInfo),
        .nci = 100500,
        .pci = 555,
        .tac = areaCode,
        .nrarfcn = 9000,
    };

    result.additionalPlmns.push_back(operatorInfo.operatorNumeric);
    result.operatorNames = std::move(operatorInfo);
    result.bands.push_back(NgranBands::BAND_41);

    return result;
}

CellIdentityTdscdma makeCellIdentityTdscdma(OperatorInfo operatorInfo,
                                            const int areaCode, const int cellId) {
    CellIdentityTdscdma result = {
        .mcc = getMcc(operatorInfo),
        .mnc = getMnc(operatorInfo),
        .lac = areaCode,
        .cid = cellId,
        .cpid = RadioConst::VALUE_UNAVAILABLE,
        .uarfcn = 777,
    };

    result.additionalPlmns.push_back(operatorInfo.operatorNumeric);
    result.operatorNames = std::move(operatorInfo);

    return result;
}

CellIdentityWcdma makeCellIdentityWcdma(OperatorInfo operatorInfo,
                                        const int areaCode, const int cellId) {
    CellIdentityWcdma result = {
        .mcc = getMcc(operatorInfo),
        .mnc = getMnc(operatorInfo),
        .lac = areaCode,
        .cid = cellId,
        .psc = 222,
        .uarfcn = 777,
    };

    result.additionalPlmns.push_back(operatorInfo.operatorNumeric);
    result.operatorNames = std::move(operatorInfo);

    return result;
}

OperatorInfo toOperatorInfo(AtResponse::COPS::OperatorInfo cops) {
    return {
        .alphaLong = std::move(cops.longName),
        .alphaShort = std::move(cops.shortName),
        .operatorNumeric = std::move(cops.numeric),
        .status = OperatorInfo::STATUS_CURRENT,
    };
}

using CellIdentityResult = std::pair<RadioError, CellIdentity>;

CellIdentityResult getCellIdentityImpl(OperatorInfo operatorInfo,
                                       const ratUtils::ModemTechnology mtech,
                                       const int areaCode, const int cellId,
                                       std::string* plmn) {
    using ratUtils::ModemTechnology;

    if (plmn) {
        *plmn = operatorInfo.operatorNumeric;
    }

    CellIdentity cellIdentity;

    switch (mtech) {
    case ModemTechnology::GSM:
        cellIdentity.set<CellIdentity::gsm>(makeCellIdentityGsm(std::move(operatorInfo),
                                                                areaCode, cellId));
        break;
    case ModemTechnology::WCDMA:
    case ModemTechnology::EVDO:
        cellIdentity.set<CellIdentity::wcdma>(makeCellIdentityWcdma(std::move(operatorInfo),
                                                                    areaCode, cellId));
        break;
    case ModemTechnology::CDMA:
        cellIdentity.set<CellIdentity::cdma>(makeCellIdentityCdma(std::move(operatorInfo)));
        break;
    case ModemTechnology::TDSCDMA:
        cellIdentity.set<CellIdentity::tdscdma>(makeCellIdentityTdscdma(std::move(operatorInfo),
                                                                        areaCode, cellId));
        break;
    case ModemTechnology::LTE:
        cellIdentity.set<CellIdentity::lte>(makeCellIdentityLte(std::move(operatorInfo),
                                                                areaCode, cellId));
        break;
    case ModemTechnology::NR:
        cellIdentity.set<CellIdentity::nr>(makeCellIdentityNr(std::move(operatorInfo), areaCode));
        break;
    default:
        return {FAILURE_V(RadioError::INTERNAL_ERR, "Unexpected radio technology: %u",
                          static_cast<unsigned>(mtech)), {}};
    };

    return {RadioError::NONE, std::move(cellIdentity)};
}

std::pair<RadioError, std::optional<AtResponse::COPS::OperatorInfo>> queryCurrentOperator(
        const AtChannel::RequestPipe requestPipe,
        AtChannel::Conversation& atConversation,
        const char* const caller) {
    using CmeError = AtResponse::CmeError;
    using COPS = AtResponse::COPS;

    auto runCops = [&](const std::string_view cmd) -> AtResponsePtr {
        return atConversation(requestPipe, cmd,
                              [](const AtResponse& response) -> bool {
                                  return response.holds<COPS>() ||
                                         response.isERROR() ||
                                         response.holds<CmeError>();
                              });
    };

    AtResponsePtr response = runCops(atCmds::getOperator);
    if (response && response->isERROR()) {
        // Fallback for modems that reject semicolon-chained COPS format changes.
        response = runCops(atCmds::getNetworkSelectionMode);
    }

    if (!response || response->isParseError()) {
        return {FAILURE(RadioError::INTERNAL_ERR), std::nullopt};
    } else if (const COPS* cops = response->get_if<COPS>()) {
        if ((cops->operators.size() == 1) && (cops->operators[0].isCurrent())) {
            return {RadioError::NONE, cops->operators[0]};
        }
        return {RadioError::NONE, std::nullopt};
    } else if (const CmeError* cmeError = response->get_if<CmeError>()) {
        const RadioError status =
            (cmeError->error == RadioError::OPERATION_NOT_ALLOWED) ?
                RadioError::RADIO_NOT_AVAILABLE : cmeError->error;
        return {FAILURE_V(status, "%s: %s", caller, toString(status).c_str()), std::nullopt};
    } else if (response->isERROR()) {
        return {RadioError::RADIO_NOT_AVAILABLE, std::nullopt};
    } else {
        response->unexpected(FAILURE_DEBUG_PREFIX, caller);
        return {FAILURE(RadioError::INTERNAL_ERR), std::nullopt};
    }
}

CellIdentityResult getCellIdentityImpl(const int areaCode, const int cellId, std::string* plmn,
                                       ratUtils::ModemTechnology mtech,
                                       AtChannel::Conversation& atConversation,
                                       const AtChannel::RequestPipe requestPipe) {
    static const auto fail = [](RadioError e) -> CellIdentityResult { return {e, {}}; };

    OperatorInfo operatorInfo;
    const auto [status, currentOp] =
        queryCurrentOperator(requestPipe, atConversation, __func__);
    if (status != RadioError::NONE) {
        return fail(status);
    }
    if (currentOp) {
        operatorInfo = toOperatorInfo(*currentOp);
    }

    return getCellIdentityImpl(std::move(operatorInfo), mtech,
                               areaCode, cellId, plmn);
}

std::pair<RadioError, CellInfo> buildCellInfo(const bool registered,
                                              CellIdentity cellIdentity,
                                              SignalStrength signalStrength) {
    CellInfo cellInfo = {
        .registered = registered,
        .connectionStatus = registered ?
            CellConnectionStatus::PRIMARY_SERVING : CellConnectionStatus::NONE,
    };

    switch (cellIdentity.getTag()) {
    default:
        return {FAILURE_V(RadioError::INTERNAL_ERR, "%s",
                          "unexpected getTag"), {}};

    case CellIdentity::gsm: {
            CellInfoGsm cellInfoGsm = {
                .cellIdentityGsm = std::move(cellIdentity.get<CellIdentity::gsm>()),
                .signalStrengthGsm = std::move(signalStrength.gsm),
            };
            cellInfo.ratSpecificInfo.set<CellInfoRatSpecificInfo::gsm>(std::move(cellInfoGsm));
        }
        break;

    case CellIdentity::wcdma: {
            CellInfoWcdma cellInfoWcdma = {
                .cellIdentityWcdma = std::move(cellIdentity.get<CellIdentity::wcdma>()),
                .signalStrengthWcdma = std::move(signalStrength.wcdma),
            };
            cellInfo.ratSpecificInfo.set<CellInfoRatSpecificInfo::wcdma>(std::move(cellInfoWcdma));
        }
        break;

    case CellIdentity::tdscdma: {
            CellInfoTdscdma cellInfoTdscdma = {
                .cellIdentityTdscdma = std::move(cellIdentity.get<CellIdentity::tdscdma>()),
                .signalStrengthTdscdma = std::move(signalStrength.tdscdma),
            };
            cellInfo.ratSpecificInfo.set<CellInfoRatSpecificInfo::tdscdma>(std::move(cellInfoTdscdma));
        }
        break;

    case CellIdentity::cdma: {
            CellInfoCdma cellInfoCdma = {
                .cellIdentityCdma = std::move(cellIdentity.get<CellIdentity::cdma>()),
                .signalStrengthCdma = std::move(signalStrength.cdma),
            };
            cellInfo.ratSpecificInfo.set<CellInfoRatSpecificInfo::cdma>(std::move(cellInfoCdma));
        }
        break;


    case CellIdentity::lte: {
            CellInfoLte cellInfoLte = {
                .cellIdentityLte = std::move(cellIdentity.get<CellIdentity::lte>()),
                .signalStrengthLte = std::move(signalStrength.lte),
            };
            cellInfo.ratSpecificInfo.set<CellInfoRatSpecificInfo::lte>(std::move(cellInfoLte));
        }
        break;

    case CellIdentity::nr: {
            CellInfoNr cellInfoNr = {
                .cellIdentityNr = std::move(cellIdentity.get<CellIdentity::nr>()),
                .signalStrengthNr = std::move(signalStrength.nr),
            };
            cellInfo.ratSpecificInfo.set<CellInfoRatSpecificInfo::nr>(std::move(cellInfoNr));
        }
        break;
    }

    return {RadioError::NONE, std::move(cellInfo)};
}

void setAccessTechnologySpecificInfo(
        AccessTechnologySpecificInfo* accessTechnologySpecificInfo,
        const RadioTechnology rat) {
    switch (rat) {
    case RadioTechnology::LTE:
    case RadioTechnology::LTE_CA: {
            EutranRegistrationInfo eri = {
                .lteVopsInfo = {
                    .isVopsSupported = false,
                    .isEmcBearerSupported = false,
                },
            };

            accessTechnologySpecificInfo->set<
                AccessTechnologySpecificInfo::eutranInfo>(std::move(eri));
        }
        break;

    case RadioTechnology::NR: {
            NrVopsInfo nr = {
                .vopsSupported = NrVopsInfo::VOPS_INDICATOR_VOPS_OVER_3GPP,
                .emcSupported = NrVopsInfo::EMC_INDICATOR_NR_CONNECTED_TO_5GCN,
                .emfSupported = NrVopsInfo::EMF_INDICATOR_NOT_SUPPORTED,
            };

            accessTechnologySpecificInfo->set<
                AccessTechnologySpecificInfo::ngranNrVopsInfo>(std::move(nr));
        }
        break;

    case RadioTechnology::HSUPA:
    case RadioTechnology::HSDPA:
    case RadioTechnology::HSPA:
    case RadioTechnology::HSPAP:
    case RadioTechnology::UMTS:
    case RadioTechnology::IS95A:
    case RadioTechnology::IS95B:
    case RadioTechnology::ONE_X_RTT:
    case RadioTechnology::EVDO_0:
    case RadioTechnology::EVDO_A:
    case RadioTechnology::EVDO_B:
    case RadioTechnology::EHRPD:
    case RadioTechnology::TD_SCDMA: {
            Cdma2000RegistrationInfo cri = {
                .systemIsInPrl = Cdma2000RegistrationInfo::PRL_INDICATOR_IN_PRL,
            };

            accessTechnologySpecificInfo->set<
                AccessTechnologySpecificInfo::cdmaInfo>(std::move(cri));
        }
        break;

    default:
        break;
    }
}

std::vector<BarringInfo> getBarringInfos() {
    BarringInfo cs = {
        .serviceType = BarringInfo::SERVICE_TYPE_CS_SERVICE,
        .barringType = BarringInfo::BARRING_TYPE_NONE,
    };

    BarringInfo ps = {
        .serviceType = BarringInfo::SERVICE_TYPE_PS_SERVICE,
        .barringType = BarringInfo::BARRING_TYPE_NONE,
    };

    BarringInfo csVoice = {
        .serviceType = BarringInfo::SERVICE_TYPE_CS_VOICE,
        .barringType = BarringInfo::BARRING_TYPE_NONE,
    };

    BarringInfo emergency = {
        .serviceType = BarringInfo::SERVICE_TYPE_EMERGENCY,
        .barringType = BarringInfo::BARRING_TYPE_NONE,
    };

    return { cs, ps, csVoice, emergency };
}

bool isRegistered(const network::RegState s) {
    return s == network::RegState::REG_HOME ||
           s == network::RegState::REG_ROAMING;
}

template <typename RegT>
bool regInfoChanged(const RegT& a, const RegT& b) {
    return a.state != b.state ||
           a.areaCode != b.areaCode ||
           a.cellId != b.cellId ||
           a.networkType != b.networkType;
}

int mtkEratFromBitmap(const uint32_t bitmap) {
    const bool hasLte =
        (bitmap & (ratUtils::kLTE | ratUtils::ratbit(RadioTechnology::LTE_CA))) != 0;
    const bool hasWcdma = (bitmap & ratUtils::kWCDMA) != 0;
    const bool hasGsm = (bitmap & ratUtils::kGSM) != 0;

    if (hasLte && hasWcdma && hasGsm) return 6;
    if (hasLte && hasWcdma) return 5;
    if (hasLte && hasGsm) return 4;
    if (hasLte) return 3;
    if (hasWcdma && hasGsm) return 2;
    if (hasWcdma) return 1;
    if (hasGsm) return 0;
    return -1;
}

AtResponsePtr applyMtkErat(const AtChannel::RequestPipe requestPipe,
                           AtChannel::Conversation& conv,
                           const int eratMode) {
    using CmeError = AtResponse::CmeError;
    const auto isFinal = [](const AtResponse& r) -> bool {
        return r.isOK() || r.isERROR() || r.holds<CmeError>();
    };
    const int preferRat = (eratMode == 6 || eratMode == 14) ? 4 : 0;
    const std::string cmd2 = std::format("AT+ERAT={0:d},{1:d}", eratMode, preferRat);
    AtResponsePtr resp = conv(requestPipe, cmd2, isFinal);
    if (!resp || !resp->isOK()) {
        const std::string cmd1 = std::format("AT+ERAT={0:d}", eratMode);
        resp = conv(requestPipe, cmd1, isFinal);
    }
    return resp;
}

}  // namespace

RadioNetwork::RadioNetwork(std::shared_ptr<AtSlotChannel> atChannel) : mAtChannel(std::move(atChannel)) {
    if (mAtChannel && mAtChannel->slot() == 0) {
        mMonitorThread = std::thread(&RadioNetwork::monitorLoop, this);
    }
}

RadioNetwork::~RadioNetwork() {
    {
        std::lock_guard<std::mutex> lock(mMtx);
        mMonitorStop = true;
    }
    mMonitorCv.notify_all();
    if (mMonitorThread.joinable()) {
        mMonitorThread.join();
    }
}

void RadioNetwork::onUserDataEnabledChanged(const bool enabled) {
    bool needWake = false;
    {
        std::lock_guard<std::mutex> lock(mMtx);
        mUserDataEnabled = enabled;
        if (enabled && mRadioState == modem::RadioState::ON) {
            mUnregPollCount = 0;
            mSawLtePsBearer = false;
            const int targetErat = (mAllowedBitmap != 0)
                ? mtkEratFromBitmap(static_cast<uint32_t>(mAllowedBitmap))
                : (mLastEratMode.load() >= 0 ? 6 : -1);
            if (targetErat >= 0 && mLastEratMode.load() != targetErat) {
                mOneShotDiagDone = false;
            }
            mMonitorPending = true;
            needWake = true;
        }
    }
    if (needWake) {
        mMonitorCv.notify_all();
    }
}

void RadioNetwork::wakeMonitor(const bool resetDiag) {
    {
        std::lock_guard<std::mutex> lock(mMtx);
        if (resetDiag) {
            mOneShotDiagDone = false;
            mUnregPollCount = 0;
            mSawLtePsBearer = false;
        }
        mMonitorPending = true;
    }
    mMonitorCv.notify_all();
}

void RadioNetwork::monitorLoop() {
    using namespace std::chrono_literals;

    std::unique_lock<std::mutex> lock(mMtx);
    while (!mMonitorStop) {
        if (mRadioState != modem::RadioState::ON) {
            mMonitorCv.wait(lock, [this]() {
                return mMonitorStop || mRadioState == modem::RadioState::ON;
            });
            continue;
        }

        const bool reg = isRegistered(mCereg.state) ||
                         isRegistered(mCgreg.state) ||
                         isRegistered(mCreg.state);
        const auto waitDur = reg ? 20s : 4s;
        if (!mMonitorPending) {
            mMonitorCv.wait_for(lock, waitDur, [this]() {
                return mMonitorStop || mMonitorPending || mRadioState != modem::RadioState::ON;
            });
        }
        if (mMonitorStop) {
            break;
        }
        if (mRadioState != modem::RadioState::ON) {
            continue;
        }
        if (mPollInFlight) {
            mMonitorPending = false;
            mMonitorCv.wait_for(lock, 1s, [this]() {
                return mMonitorStop || !mPollInFlight;
            });
            continue;
        }

        mPollInFlight = true;
        mMonitorPending = false;
        const bool runDiag = !std::exchange(mOneShotDiagDone, true);
        lock.unlock();

        mAtChannel->queueRequester([this, runDiag](const AtChannel::RequestPipe requestPipe) -> bool {
            const bool ok = runMonitorPoll(requestPipe, runDiag);
            {
                std::lock_guard<std::mutex> g(mMtx);
                mPollInFlight = false;
            }
            mMonitorCv.notify_all();
            return ok;
        });

        lock.lock();
    }
}

bool RadioNetwork::runMonitorPoll(const AtChannel::RequestPipe requestPipe,
                                  const bool runOneShotDiag) {
    if (!mAtChannel->isSlotAvailable()) {
        return true;
    }

    int32_t allowedBitmap = 0;
    AtResponse::CEREG prevCereg;
    AtResponse::CGREG prevCgreg;
    AtResponse::CREG prevCreg;
    int32_t prevCsqSignal = AtResponse::CSQ::kUnknown;
    std::string prevOp;
    {
        std::lock_guard<std::mutex> lock(mMtx);
        if (mRadioState != modem::RadioState::ON) {
            return true;
        }
        allowedBitmap = mAllowedBitmap;
        prevCereg = mCereg;
        prevCgreg = mCgreg;
        prevCreg = mCreg;
        prevCsqSignal = mCsq.gsm_signalStrength;
        if (mCurrentOperator) {
            prevOp = mCurrentOperator->numeric;
        }
    }

    using CmeError = AtResponse::CmeError;
    auto diagQuery = [&](const std::string_view cmd,
                         std::optional<AtChannel::Conversation::Duration> timeout = std::nullopt) {
        std::string rawSummary;
        auto appendSummary = [&](const std::string& item) {
            if (!rawSummary.empty()) {
                rawSummary += " | ";
            }
            rawSummary += item;
        };
        auto filter = [&](const AtResponse& r) -> bool {
            if (const auto* s = r.get_if<std::string>()) {
                appendSummary(*s);
                return false;
            }
            if (const auto* cfun = r.get_if<AtResponse::CFUN>()) {
                appendSummary(std::format("CFUN={0:d}", static_cast<int>(cfun->state)));
                return false;
            }
            if (const auto* cops = r.get_if<AtResponse::COPS>()) {
                if (cops->operators.empty()) {
                    appendSummary(std::format("COPS(mode={0:d},empty)",
                                              static_cast<int>(cops->networkSelectionMode)));
                } else {
                    for (const auto& op : cops->operators) {
                        appendSummary(std::format("({0:d},\"{1:s}\",\"{2:s}\",act={3:s})",
                                                  static_cast<int>(op.state), op.longName,
                                                  op.numeric, op.act.empty() ? "-" : op.act.c_str()));
                    }
                }
                // parseCmds(..., multiline=true) already consumed the trailing OK.
                return true;
            }
            if (const auto* pe = r.get_if<AtResponse::ParseError>()) {
                appendSummary("ParseError(" + std::string(pe->cmd) + ")");
                return pe->cmd == AtResponse::COPS::id();
            }
            return r.isOK() || r.isERROR() || r.holds<CmeError>();
        };
        const AtResponsePtr resp = timeout
            ? mAtConversation(requestPipe, cmd, filter, *timeout)
            : mAtConversation(requestPipe, cmd, filter);
        RLOGI("RadioNetwork diag %.*s -> %s (final=%.*s)",
              static_cast<int>(cmd.size()), cmd.data(),
              rawSummary.empty() ? "-" : rawSummary.c_str(),
              resp ? static_cast<int>(resp->what().size()) : 4,
              resp ? resp->what().data() : "null");
        return std::pair<bool, std::string>(resp != nullptr, rawSummary);
    };

    const auto ensureSlot0RfOn = [&]() -> bool {
        const auto [ok, resp] = diagQuery("AT+EFUN?");
        if (!ok) return false;
        int efunMask = -1;
        const size_t pos = resp.find("+EFUN:");
        if (pos != std::string::npos &&
            std::sscanf(resp.c_str() + pos, "+EFUN: %d", &efunMask) == 1 &&
            efunMask >= 0 && (efunMask & 1) == 0) {
            if (!diagQuery(std::format("AT+EFUN={0:d}", efunMask | 1)).first) {
                return false;
            }
            diagQuery("AT+EDALLOW=2,0");
            diagQuery("AT+EDALLOW=1");
            diagQuery("AT+EGTYPE=4");
        }
        return true;
    };

    if (runOneShotDiag) {
        diagQuery("AT+CFUN?");
        if (!ensureSlot0RfOn()) return false;
        if (!diagQuery("AT+ERAT?").first) return false;
        diagQuery("AT+EDALLOW=2,0");
        diagQuery("AT+EDALLOW=1");
        const auto [egtypeOk, egtypeResp] = diagQuery("AT+EGTYPE?");
        if (!egtypeOk || egtypeResp.find("+EGTYPE: 4") == std::string::npos) {
            diagQuery("AT+EGTYPE=4");
        }
        diagQuery("AT+CEREG=3");
        diagQuery("AT+EDRAT=0");
        diagQuery("AT+EDSBP?");
        diagQuery("AT+CEMODE?");
        diagQuery("AT+CEVDP?");
        diagQuery("AT+EGTP=1");
        diagQuery("AT+EMPPCH=1");
        diagQuery("AT+EMODCFG=1");
        diagQuery("AT+EIAREG=1");
        diagQuery("AT+ECCAUSE=1");
        diagQuery("AT+ECAL?");
        diagQuery("AT+ES3G?");
        diagQuery("AT+EOPS=3,2");
        diagQuery("AT+EREGINFO=1");

        const int eratMode = (allowedBitmap != 0)
            ? mtkEratFromBitmap(static_cast<uint32_t>(allowedBitmap))
            : (mLastEratMode.load() >= 0 ? 6 : -1);
        if (eratMode >= 0 && mLastEratMode.load() != eratMode) {
            const AtResponsePtr eratResp = applyMtkErat(requestPipe, mAtConversation, eratMode);
            RLOGI("RadioNetwork diag apply AT+ERAT=%d -> %.*s", eratMode,
                  eratResp ? static_cast<int>(eratResp->what().size()) : 4,
                  eratResp ? eratResp->what().data() : "null");
            if (!eratResp) return false;
            if (eratResp->isOK()) {
                mLastEratMode.store(eratMode);
            }
        }
    }

    auto pollCmd = [&](const std::string_view cmd, auto pred) -> AtResponsePtr {
        return mAtConversation(requestPipe, cmd, pred);
    };

    if (!pollCmd(atCmds::getDataRegistrationState, [](const AtResponse& r) {
            return r.holds<AtResponse::CEREG>() || r.isERROR() || r.holds<CmeError>();
        })) return false;
    if (!pollCmd("AT+CGREG?", [](const AtResponse& r) {
            return r.holds<AtResponse::CGREG>() || r.isERROR() || r.holds<CmeError>();
        })) return false;
    if (!pollCmd(atCmds::getVoiceRegistrationState, [](const AtResponse& r) {
            return r.holds<AtResponse::CREG>() || r.isERROR() || r.holds<CmeError>();
        })) return false;
    if (!pollCmd(atCmds::getSignalStrength, [](const AtResponse& r) {
            return r.holds<AtResponse::CSQ>() || r.isERROR() || r.holds<CmeError>();
        })) return false;

    const AtResponsePtr copsResp =
        pollCmd(atCmds::getNetworkSelectionMode, [](const AtResponse& r) {
            return r.holds<AtResponse::COPS>() || r.isERROR() || r.holds<CmeError>();
        });
    if (!copsResp) return false;

    AtResponse::CEREG curCereg;
    AtResponse::CGREG curCgreg;
    AtResponse::CREG curCreg;
    int32_t curCsqSignal = AtResponse::CSQ::kUnknown;
    int32_t curCsqBer = AtResponse::CSQ::kUnknown;
    std::string curOp;
    {
        std::lock_guard<std::mutex> lock(mMtx);
        curCereg = mCereg;
        curCgreg = mCgreg;
        curCreg = mCreg;
        curCsqSignal = mCsq.gsm_signalStrength;
        curCsqBer = mCsq.gsm_bitErrorRate;
        if (mCurrentOperator) {
            curOp = mCurrentOperator->numeric;
        }
    }

    if (runOneShotDiag &&
            !isRegistered(curCereg.state) &&
            !isRegistered(curCgreg.state) &&
            !isRegistered(curCreg.state)) {
        if (const auto* cops = copsResp ? copsResp->get_if<AtResponse::COPS>() : nullptr) {
            if (cops->networkSelectionMode == AtResponse::COPS::NetworkSelectionMode::DEREGISTER) {
                const AtResponsePtr autoResp =
                    mAtConversation(requestPipe, atCmds::setNetworkSelectionModeAutomatic,
                                    [](const AtResponse& r) {
                                        return r.isOK() || r.isERROR() || r.holds<CmeError>();
                                    });
                RLOGI("RadioNetwork diag COPS=2->AT+COPS=0 -> %.*s",
                      autoResp ? static_cast<int>(autoResp->what().size()) : 4,
                      autoResp ? autoResp->what().data() : "null");
            }
        }
    }

    const bool reg = isRegistered(curCereg.state) ||
                     isRegistered(curCgreg.state) ||
                     isRegistered(curCreg.state);
    uint32_t unregCount = 0;
    bool periodicLog = false;
    bool userDataEnabled = false;
    bool sawLtePsBearer = false;
    {
        std::lock_guard<std::mutex> lock(mMtx);
        if (runOneShotDiag) {
            mUnregPollCount = 0;
            mSawLtePsBearer = false;
        }
        userDataEnabled = mUserDataEnabled;
        sawLtePsBearer = mSawLtePsBearer;
        if (reg) {
            mUnregPollCount = 0;
        } else {
            unregCount = ++mUnregPollCount;
            periodicLog = ((unregCount % 4) == 0);
        }
    }

    if (!reg) {
        const int allowedErat = (allowedBitmap != 0)
            ? mtkEratFromBitmap(static_cast<uint32_t>(allowedBitmap))
            : 6;
        // When mobile data is off and VoLTE is off, md1img disables E-UTRAN, so
        // drop to 3G/2G sooner (20s) for voice/SMS and restore 4G as soon as data turns on.
        const uint32_t fallback1At = userDataEnabled ? 15U : 5U;
        const uint32_t fallback2At = userDataEnabled ? 18U : 8U;
        auto tryFallbackErat = [&](const int fallbackMode, const std::string_view cmd) {
            {
                std::lock_guard<std::mutex> lock(mMtx);
                if (mSawLtePsBearer) {
                    return;
                }
            }
            diagQuery("AT+ECELL");
            if (diagQuery(cmd).first) {
                mLastEratMode.store(fallbackMode);
            }
        };
        if (unregCount == 2) {
            if (!ensureSlot0RfOn()) return false;
            diagQuery("AT+EOPS=0", std::chrono::seconds(5));
        } else if (unregCount == 3 || (unregCount % 6) == 0) {
            if (!ensureSlot0RfOn()) return false;
            diagQuery("AT+ECELL");
            diagQuery("AT+CGATT?");
            diagQuery("AT+COPS?");
            diagQuery("AT+EGTYPE?");
            diagQuery("AT+ERAT?");
            diagQuery("AT+EDSBP?");
            diagQuery("AT+CEMODE?");
            diagQuery("AT+CEVDP?");
        } else if (unregCount == fallback1At && !sawLtePsBearer) {
            if (allowedErat == 6 || allowedErat == 2) {
                tryFallbackErat(2, "AT+ERAT=2,0");
            } else if (allowedErat == 5 || allowedErat == 1) {
                tryFallbackErat(1, "AT+ERAT=1");
            } else if (allowedErat == 4 || allowedErat == 0) {
                tryFallbackErat(0, "AT+ERAT=0");
            }
        } else if (unregCount == fallback2At && !sawLtePsBearer) {
            if (allowedErat == 6 || allowedErat == 4 || allowedErat == 2 || allowedErat == 0) {
                tryFallbackErat(0, "AT+ERAT=0");
            }
        }
        if (periodicLog) {
            diagQuery("AT+CEER");
        }
    }

    if (runOneShotDiag || periodicLog ||
            regInfoChanged(prevCereg, curCereg) ||
            regInfoChanged(prevCgreg, curCgreg) ||
            regInfoChanged(prevCreg, curCreg) ||
            prevCsqSignal != curCsqSignal ||
            prevOp != curOp) {
        RLOGI("RadioNetwork poll[slot=%d]: cereg=%d(lac=%d,cid=%d,rat=%d) "
              "cgreg=%d(lac=%d,cid=%d,rat=%d) creg=%d(lac=%d,cid=%d,rat=%d) "
              "csq=(%d,%d) op='%s'",
              mAtChannel->slot(),
              static_cast<int>(curCereg.state), curCereg.areaCode, curCereg.cellId, curCereg.networkType,
              static_cast<int>(curCgreg.state), curCgreg.areaCode, curCgreg.cellId, curCgreg.networkType,
              static_cast<int>(curCreg.state), curCreg.areaCode, curCreg.cellId, curCreg.networkType,
              curCsqSignal, curCsqBer, curOp.c_str());
    }
    return true;
}

ScopedAStatus RadioNetwork::getAllowedNetworkTypesBitmap(const int32_t serial) {
    ratUtils::ModemTechnology mtech;
    {
        std::lock_guard<std::mutex> lock(mMtx);
        mtech = modemTechFromAtRat(mCereg.networkType >= 0 ? mCereg.networkType : mCreg.networkType,
                                   mCurrentModemTech);
    }
    const uint32_t networkTypeBitmap =
        ratUtils::supportedRadioTechBitmask(ratUtils::ModemTechnology::GSM) |
        ratUtils::supportedRadioTechBitmask(ratUtils::ModemTechnology::WCDMA) |
        ratUtils::supportedRadioTechBitmask(ratUtils::ModemTechnology::LTE) |
        ratUtils::supportedRadioTechBitmask(mtech);

    NOT_NULL(mRadioNetworkResponse)->getAllowedNetworkTypesBitmapResponse(
            makeRadioResponseInfo(serial, RadioError::NONE), networkTypeBitmap);
    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::getAvailableBandModes(const int32_t serial) {
    using network::RadioBandMode;

    NOT_NULL(mRadioNetworkResponse)->getAvailableBandModesResponse(
        makeRadioResponseInfo(serial), {
            RadioBandMode::BAND_MODE_UNSPECIFIED,
            RadioBandMode::BAND_MODE_EURO,
            RadioBandMode::BAND_MODE_USA,
            RadioBandMode::BAND_MODE_JPN,
            RadioBandMode::BAND_MODE_AUS,
            RadioBandMode::BAND_MODE_USA_2500M,
        });
    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::getAvailableNetworks(const int32_t serial) {
    NOT_NULL(mRadioNetworkResponse)->getAvailableNetworksResponse(
        makeRadioResponseInfoUnsupported(  // matches reference-ril.c
            serial, FAILURE_DEBUG_PREFIX, __func__), {});
    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::getBarringInfo(const int32_t serial) {
    mAtChannel->queueRequester([this, serial](const AtChannel::RequestPipe requestPipe) -> bool {
        int areaCode;
        int cellId;
        ratUtils::ModemTechnology mtech;
        {
            std::lock_guard<std::mutex> lock(mMtx);
            areaCode = mCreg.areaCode;
            cellId = mCreg.cellId;
            mtech = modemTechFromAtRat(mCereg.networkType ? mCereg.networkType : mCreg.networkType,
                                       mCurrentModemTech);
        }

        CellIdentityResult cellIdentityResult =
            getCellIdentityImpl(areaCode, cellId, nullptr, mtech, mAtConversation, requestPipe);
        if (cellIdentityResult.first == RadioError::NONE) {
            NOT_NULL(mRadioNetworkResponse)->getBarringInfoResponse(
                    makeRadioResponseInfo(serial),
                    std::move(cellIdentityResult.second),
                    getBarringInfos());
            return true;
        } else {
            NOT_NULL(mRadioNetworkResponse)->getBarringInfoResponse(
                    makeRadioResponseInfo(serial,
                                          FAILURE_V(cellIdentityResult.first, "%s",
                                                    toString(cellIdentityResult.first).c_str())),
                    {}, {});
            return cellIdentityResult.first != RadioError::INTERNAL_ERR;
        }
    });

    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::getCdmaRoamingPreference(const int32_t serial) {
    NOT_NULL(mRadioNetworkResponse)->getCdmaRoamingPreferenceResponse(
        makeRadioResponseInfoUnsupported(serial, FAILURE_DEBUG_PREFIX, __func__),
        network::CdmaRoamingType::HOME_NETWORK);
    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::getCellInfoList(const int32_t serial) {
    mAtChannel->queueRequester([this, serial](const AtChannel::RequestPipe requestPipe) -> bool {
        SignalStrength signalStrength;
        int areaCode;
        int cellId;
        bool registered;
        ratUtils::ModemTechnology mtech;
        {
            std::lock_guard<std::mutex> lock(mMtx);
            signalStrength = mCsq.toSignalStrength();
            areaCode = mCreg.areaCode;
            cellId = mCreg.cellId;
            registered = (mCreg.state == network::RegState::REG_HOME ||
                          mCereg.state == network::RegState::REG_HOME);
            mtech = modemTechFromAtRat(mCereg.networkType ? mCereg.networkType : mCreg.networkType,
                                       mCurrentModemTech);
        }

        RadioError status;
        CellIdentity cellIdentity;
        CellInfo cellInfo;

        std::tie(status, cellIdentity) =
            getCellIdentityImpl(areaCode, cellId, nullptr, mtech,
                                mAtConversation, requestPipe);
        if (status == RadioError::NONE) {
            std::tie(status, cellInfo) = buildCellInfo(registered,
                                                       std::move(cellIdentity),
                                                       std::move(signalStrength));

            if (status == RadioError::NONE) {
                NOT_NULL(mRadioNetworkResponse)->getCellInfoListResponse(
                    makeRadioResponseInfo(serial), { std::move(cellInfo) });
                return true;
            }
        }

        NOT_NULL(mRadioNetworkResponse)->getCellInfoListResponse(
            makeRadioResponseInfo(serial, status), {});
        return status != RadioError::INTERNAL_ERR;
    });

    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::getDataRegistrationState(const int32_t serial) {
    mAtChannel->queueRequester([this, serial](const AtChannel::RequestPipe requestPipe) -> bool {
        mAtConversation(requestPipe, atCmds::getDataRegistrationState,
                        [](const AtResponse& r) {
                            return r.holds<AtResponse::CEREG>() ||
                                   r.isERROR() || r.holds<AtResponse::CmeError>();
                        });
        bool needCgreg = false;
        {
            std::lock_guard<std::mutex> lock(mMtx);
            needCgreg = !isRegistered(mCereg.state);
        }
        if (needCgreg) {
            mAtConversation(requestPipe, "AT+CGREG?",
                            [](const AtResponse& r) {
                                return r.holds<AtResponse::CGREG>() ||
                                       r.isERROR() || r.holds<AtResponse::CmeError>();
                            });
        }

        RadioError status = RadioError::NONE;
        RegStateResult regStateResult;
        int areaCode;
        int cellId;
        ratUtils::ModemTechnology mtech;

        {
            std::lock_guard<std::mutex> lock(mMtx);
            const bool epsReg = isRegistered(mCereg.state);
            const bool gprsReg = isRegistered(mCgreg.state);
            const bool haveEps = epsReg ||
                (!gprsReg && mCereg.state != network::RegState::NOT_REG_MT_NOT_SEARCHING_OP);
            regStateResult.regState = haveEps ? mCereg.state : mCgreg.state;
            areaCode = haveEps ? mCereg.areaCode
                               : (mCgreg.areaCode >= 0 ? mCgreg.areaCode : mCreg.areaCode);
            cellId = haveEps ? mCereg.cellId
                             : (mCgreg.cellId >= 0 ? mCgreg.cellId : mCreg.cellId);
            const int rat = haveEps ? mCereg.networkType
                                    : (mCgreg.networkType >= 0 ? mCgreg.networkType : mCreg.networkType);
            mtech = modemTechFromAtRat(rat, mCurrentModemTech);
        }

        std::tie(status, regStateResult.cellIdentity) =
            getCellIdentityImpl(areaCode, cellId, &regStateResult.registeredPlmn,
                                mtech, mAtConversation, requestPipe);
        if (status != RadioError::NONE) {
            NOT_NULL(mRadioNetworkResponse)->getDataRegistrationStateResponse(
                makeRadioResponseInfo(serial, status), {});
            return status != RadioError::INTERNAL_ERR;
        }

        regStateResult.rat = ratUtils::currentRadioTechnology(mtech);
        setAccessTechnologySpecificInfo(
            &regStateResult.accessTechnologySpecificInfo,
            regStateResult.rat);

        NOT_NULL(mRadioNetworkResponse)->getDataRegistrationStateResponse(
            makeRadioResponseInfo(serial), std::move(regStateResult));
        return true;
    });

    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::getNetworkSelectionMode(const int32_t serial) {
    static const char* const kFunc = __func__;
    mAtChannel->queueRequester([this, serial](const AtChannel::RequestPipe requestPipe) -> bool {
        using CmeError = AtResponse::CmeError;
        using COPS = AtResponse::COPS;

        RadioError status = RadioError::NONE;
        bool manual = true;

        const AtResponsePtr response =
            mAtConversation(requestPipe, atCmds::getNetworkSelectionMode,
                            [](const AtResponse& response) -> bool {
                               return response.holds<COPS>() ||
                                      response.isERROR() ||
                                      response.holds<CmeError>();
                            });
        if (!response || response->isParseError()) {
            status = FAILURE(RadioError::INTERNAL_ERR);
        } else if (const COPS* cops = response->get_if<COPS>()) {
            manual = (cops->networkSelectionMode == COPS::NetworkSelectionMode::MANUAL);
        } else if (const CmeError* cmeError = response->get_if<CmeError>()) {
            status = cmeError->getErrorAndLog(FAILURE_DEBUG_PREFIX, kFunc, __LINE__);
        } else if (response->isERROR()) {
            status = FAILURE(RadioError::GENERIC_FAILURE);
        } else {
            response->unexpected(FAILURE_DEBUG_PREFIX, kFunc);
        }

        NOT_NULL(mRadioNetworkResponse)->getNetworkSelectionModeResponse(
                makeRadioResponseInfo(serial, status), manual);
        return status != RadioError::INTERNAL_ERR;
    });

    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::getOperator(const int32_t serial) {
    static const char* const kFunc = __func__;
    {
        std::lock_guard<std::mutex> lock(mMtx);
        if (mRadioState != modem::RadioState::ON) {
            NOT_NULL(mRadioNetworkResponse)->getOperatorResponse(
                    makeRadioResponseInfo(serial, RadioError::RADIO_NOT_AVAILABLE),
                    {}, {}, {});
            return ScopedAStatus::ok();
        }
    }

    mAtChannel->queueRequester([this, serial](const AtChannel::RequestPipe requestPipe) -> bool {
        std::string longName;
        std::string shortName;
        std::string numeric;

        const auto [status, currentOp] =
            queryCurrentOperator(requestPipe, mAtConversation, kFunc);
        if (status == RadioError::NONE && currentOp) {
            longName = currentOp->longName;
            shortName = currentOp->shortName;
            numeric = currentOp->numeric;
        }

        NOT_NULL(mRadioNetworkResponse)->getOperatorResponse(
                makeRadioResponseInfo(serial, status),
                std::move(longName), std::move(shortName), std::move(numeric));
        return status != RadioError::INTERNAL_ERR;
    });

    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::getSignalStrength(const int32_t serial) {
    static const char* const kFunc = __func__;
    {
        std::lock_guard<std::mutex> lock(mMtx);
        if (mRadioState != modem::RadioState::ON || !mAtChannel->isSlotAvailable()) {
            NOT_NULL(mRadioNetworkResponse)->getSignalStrengthResponse(
                    makeRadioResponseInfo(serial, FAILURE(RadioError::RADIO_NOT_AVAILABLE)),
                    mCsq.toSignalStrength());
            return ScopedAStatus::ok();
        }
    }

    mAtChannel->queueRequester([this, serial](const AtChannel::RequestPipe requestPipe) -> bool {
        using CmeError = AtResponse::CmeError;
        using CSQ = AtResponse::CSQ;

        RadioError status = RadioError::NONE;
        const AtResponsePtr response =
            mAtConversation(requestPipe, atCmds::getSignalStrength,
                            [](const AtResponse& r) -> bool {
                                return r.holds<CSQ>() ||
                                       r.isERROR() || r.holds<CmeError>();
                            });
        if (!response || response->isParseError()) {
            status = FAILURE(RadioError::INTERNAL_ERR);
        } else if (const CmeError* cmeError = response->get_if<CmeError>()) {
            status = cmeError->getErrorAndLog(FAILURE_DEBUG_PREFIX, kFunc, __LINE__);
        } else if (response->isERROR()) {
            status = FAILURE(RadioError::GENERIC_FAILURE);
        } else if (!response->holds<CSQ>()) {
            response->unexpected(FAILURE_DEBUG_PREFIX, kFunc);
            status = FAILURE(RadioError::INTERNAL_ERR);
        }

        network::SignalStrength signalStrength;
        {
            std::lock_guard<std::mutex> lock(mMtx);
            signalStrength = mCsq.toSignalStrength();
            if (status == RadioError::NONE && mRadioState != modem::RadioState::ON) {
                status = FAILURE(RadioError::RADIO_NOT_AVAILABLE);
            }
        }

        NOT_NULL(mRadioNetworkResponse)->getSignalStrengthResponse(
                makeRadioResponseInfo(serial, status), std::move(signalStrength));
        return status != RadioError::INTERNAL_ERR;
    });
    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::getSystemSelectionChannels(const int32_t serial) {
    NOT_NULL(mRadioNetworkResponse)->getSystemSelectionChannelsResponse(
            makeRadioResponseInfoNOP(serial), {});
    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::getVoiceRadioTechnology(const int32_t serial) {
    ratUtils::ModemTechnology mtech;
    {
        std::lock_guard<std::mutex> lock(mMtx);
        mtech = modemTechFromAtRat(mCreg.networkType >= 0 ? mCreg.networkType : mCereg.networkType,
                                   mCurrentModemTech);
    }
    NOT_NULL(mRadioNetworkResponse)->getVoiceRadioTechnologyResponse(
        makeRadioResponseInfo(serial),
        ratUtils::currentRadioTechnology(mtech));
    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::getVoiceRegistrationState(const int32_t serial) {
    mAtChannel->queueRequester([this, serial](const AtChannel::RequestPipe requestPipe) -> bool {
        mAtConversation(requestPipe, atCmds::getVoiceRegistrationState,
                        [](const AtResponse& r) {
                            return r.holds<AtResponse::CREG>() ||
                                   r.isERROR() || r.holds<AtResponse::CmeError>();
                        });

        RadioError status = RadioError::NONE;
        RegStateResult regStateResult;
        int areaCode;
        int cellId;
        ratUtils::ModemTechnology mtech;

        {
            std::lock_guard<std::mutex> lock(mMtx);
            regStateResult.regState = mCreg.state;
            areaCode = mCreg.areaCode;
            cellId = mCreg.cellId;
            mtech = modemTechFromAtRat(mCreg.networkType >= 0 ? mCreg.networkType : mCereg.networkType,
                                       mCurrentModemTech);
        }

        CellIdentityResult cellIdentityResult =
            getCellIdentityImpl(areaCode, cellId, &regStateResult.registeredPlmn,
                                mtech, mAtConversation, requestPipe);
        if (cellIdentityResult.first == RadioError::NONE) {
            regStateResult.cellIdentity = std::move(cellIdentityResult.second);
        } else {
            NOT_NULL(mRadioNetworkResponse)->getVoiceRegistrationStateResponse(
                makeRadioResponseInfo(serial, cellIdentityResult.first), {});
            return cellIdentityResult.first != RadioError::INTERNAL_ERR;
        }

        regStateResult.rat = ratUtils::currentRadioTechnology(mtech);
        setAccessTechnologySpecificInfo(
            &regStateResult.accessTechnologySpecificInfo,
            regStateResult.rat);

        NOT_NULL(mRadioNetworkResponse)->getVoiceRegistrationStateResponse(
            makeRadioResponseInfo(serial), std::move(regStateResult));
        return true;
    });

    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::isNrDualConnectivityEnabled(const int32_t serial) {
    bool enabled;
    {
        std::lock_guard<std::mutex> lock(mMtx);
        enabled = mIsNrDualConnectivityEnabled;
    }

    NOT_NULL(mRadioNetworkResponse)->isNrDualConnectivityEnabledResponse(
            makeRadioResponseInfo(serial), enabled);
    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::setAllowedNetworkTypesBitmap(const int32_t serial,
                                                         const int32_t networkTypeBitmap) {
    const ratUtils::ModemTechnology currentTech =
        ratUtils::modemTechnologyFromRadioTechnologyBitmask(networkTypeBitmap);
    const int eratMode = mtkEratFromBitmap(static_cast<uint32_t>(networkTypeBitmap));

    {
        std::lock_guard<std::mutex> lock(mMtx);
        if (mAllowedBitmap != networkTypeBitmap) {
            mUnregPollCount = 0;
            mSawLtePsBearer = false;
        }
        mAllowedBitmap = networkTypeBitmap;
        mCurrentModemTech = currentTech;
        mBarringInfoChanged = true;
    }

    auto notifyDone = [this, serial, currentTech]() {
        NOT_NULL(mRadioNetworkResponse)->setAllowedNetworkTypesBitmapResponse(
            makeRadioResponseInfo(serial, RadioError::NONE));

        if (mRadioNetworkIndication) {
            mRadioNetworkIndication->voiceRadioTechChanged(
                RadioIndicationType::UNSOLICITED,
                ratUtils::currentRadioTechnology(currentTech));
        }
    };

    if (!mAtChannel->isSlotAvailable() || eratMode < 0 || mLastEratMode.load() == eratMode) {
        notifyDone();
        return ScopedAStatus::ok();
    }

    mLastEratMode.store(eratMode);
    mAtChannel->queueRequester([this, networkTypeBitmap, eratMode, notifyDone]
                               (const AtChannel::RequestPipe requestPipe) -> bool {
        const AtResponsePtr response = applyMtkErat(requestPipe, mAtConversation, eratMode);
        RLOGI("RadioNetwork::setAllowedNetworkTypesBitmap(slot=%d, bitmap=0x%x) AT+ERAT=%d -> %.*s",
              mAtChannel->slot(), networkTypeBitmap, eratMode,
              response ? static_cast<int>(response->what().size()) : 4,
              response ? response->what().data() : "null");
        notifyDone();
        wakeMonitor(false);
        return true;
    });

    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::setBandMode(const int32_t serial,
                                        const network::RadioBandMode /*mode*/) {
    NOT_NULL(mRadioNetworkResponse)->setBandModeResponse(
        makeRadioResponseInfoNOP(serial));
    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::setBarringPassword(const int32_t serial,
                                               const std::string& facility,
                                               const std::string& oldPassword,
                                               const std::string& newPassword) {
    static const char* const kFunc = __func__;
    mAtChannel->queueRequester([this, serial, facility, oldPassword, newPassword]
                               (const AtChannel::RequestPipe requestPipe) -> bool {
        using CmeError = AtResponse::CmeError;
        RadioError status = RadioError::NONE;

        const std::string request =
            std::format("AT+CPWD=\"{0:s}\",\"{1:s}\",\"{2:s}\"",
                        facility, oldPassword, newPassword);

        const AtResponsePtr response =
            mAtConversation(requestPipe, request,
                            [](const AtResponse& response) -> bool {
                               return response.isOK() ||
                                      response.isERROR() ||
                                      response.holds<CmeError>();
                            });
        if (!response || response->isParseError()) {
            status = FAILURE(RadioError::INTERNAL_ERR);
        } else if (const CmeError* cmeError = response->get_if<CmeError>()) {
            status = cmeError->getErrorAndLog(FAILURE_DEBUG_PREFIX, kFunc, __LINE__);
        } else if (response->isERROR()) {
            status = FAILURE(RadioError::GENERIC_FAILURE);
        } else if (!response->isOK()) {
            response->unexpected(FAILURE_DEBUG_PREFIX, kFunc);
        }

        NOT_NULL(mRadioNetworkResponse)->setBarringPasswordResponse(
            makeRadioResponseInfo(serial, status));
        return status != RadioError::INTERNAL_ERR;
    });

    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::setCdmaRoamingPreference(const int32_t serial,
                                                     const network::CdmaRoamingType type) {
    static const char* const kFunc = __func__;
    mAtChannel->queueRequester([this, serial, type]
                               (const AtChannel::RequestPipe requestPipe) -> bool {
        RadioError status = RadioError::NONE;

        const std::string request =
            std::format("AT+WRMP={0:d}", static_cast<unsigned>(type));
        const AtResponsePtr response =
            mAtConversation(requestPipe, request,
                            [](const AtResponse& response) -> bool {
                               return response.isOK() || response.isERROR();
                            });
        if (!response || response->isParseError()) {
            status = FAILURE(RadioError::INTERNAL_ERR);
        } else if (response->isERROR()) {
            status = FAILURE(RadioError::GENERIC_FAILURE);
        } else if (!response->isOK()) {
            response->unexpected(FAILURE_DEBUG_PREFIX, kFunc);
        }

        NOT_NULL(mRadioNetworkResponse)->setCdmaRoamingPreferenceResponse(
            makeRadioResponseInfo(serial, status));
        return status != RadioError::INTERNAL_ERR;
    });

    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::setCellInfoListRate(const int32_t serial,
                                                const int32_t /*rate*/) {
    NOT_NULL(mRadioNetworkResponse)->setCellInfoListRateResponse(
        makeRadioResponseInfoNOP(serial));
    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::setIndicationFilter(const int32_t serial,
                                                const int32_t /*indicationFilter*/) {
    NOT_NULL(mRadioNetworkResponse)->setIndicationFilterResponse(
            makeRadioResponseInfoNOP(serial));
    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::setLinkCapacityReportingCriteria(const int32_t serial,
                                                             const int32_t /*hysteresisMs*/,
                                                             const int32_t hysteresisDlKbps,
                                                             const int32_t hysteresisUlKbps,
                                                             const std::vector<int32_t>& /*thresholdsDownlinkKbps*/,
                                                             const std::vector<int32_t>& /*thresholdsUplinkKbps*/,
                                                             const AccessNetwork /*accessNetwork*/) {
    RadioError result = RadioError::NONE;

    // This is what the previous HAL implementation did.
    if ((hysteresisDlKbps >= 5000) || (hysteresisUlKbps >= 1000)) {
        result = RadioError::INVALID_ARGUMENTS;
    }

    NOT_NULL(mRadioNetworkResponse)->setLinkCapacityReportingCriteriaResponse(
            makeRadioResponseInfo(serial, result));
    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::setLocationUpdates(const int32_t serial,
                                               const bool /*enable*/) {
    NOT_NULL(mRadioNetworkResponse)->setLocationUpdatesResponse(
        makeRadioResponseInfoNOP(serial));
    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::setNetworkSelectionModeAutomatic(const int32_t serial) {
    static const char* const kFunc = __func__;
    if (!mAtChannel->isSlotAvailable()) {
        NOT_NULL(mRadioNetworkResponse)->setNetworkSelectionModeAutomaticResponse(
            makeRadioResponseInfo(serial, RadioError::NONE));
        return ScopedAStatus::ok();
    }

    mAtChannel->queueRequester([this, serial]
                               (const AtChannel::RequestPipe requestPipe) -> bool {
        RadioError status = RadioError::NONE;

        AtResponsePtr response =
            mAtConversation(requestPipe, atCmds::setNetworkSelectionModeAutomatic,
                            [](const AtResponse& response) -> bool {
                               return response.isOK() || response.isERROR();
                            });
        if (!response || response->isParseError()) {
            status = FAILURE(RadioError::INTERNAL_ERR);
        } else if (response->isERROR()) {
            status = FAILURE(RadioError::GENERIC_FAILURE);
        } else if (!response->isOK()) {
            response->unexpected(FAILURE_DEBUG_PREFIX, kFunc);
        }

        NOT_NULL(mRadioNetworkResponse)->setNetworkSelectionModeAutomaticResponse(
            makeRadioResponseInfo(serial, status));
        if (status == RadioError::NONE) {
            wakeMonitor(false);
        }
        return status != RadioError::INTERNAL_ERR;
    });

    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::setNetworkSelectionModeManual(const int32_t serial,
                                                          const std::string& operatorNumeric,
                                                          const radio::AccessNetwork ran) {
    static const char* const kFunc = __func__;
    if (!mAtChannel->isSlotAvailable()) {
        NOT_NULL(mRadioNetworkResponse)->setNetworkSelectionModeManualResponse(
            makeRadioResponseInfo(serial, RadioError::OPERATION_NOT_ALLOWED));
        return ScopedAStatus::ok();
    }

    mAtChannel->queueRequester([this, serial, operatorNumeric, ran]
                               (const AtChannel::RequestPipe requestPipe) -> bool {
        using CmeError = AtResponse::CmeError;

        RadioError status = RadioError::NONE;

        std::string request;
        if (ran != radio::AccessNetwork::UNKNOWN) {
            request = std::format("AT+COPS={0:d},{1:d},\"{2:s}\",{3:d}",
                                  1, 2, operatorNumeric, static_cast<unsigned>(ran));
        } else {
            request = std::format("AT+COPS={0:d},{1:d},\"{2:s}\"",
                                  1, 2, operatorNumeric);
        }

        AtResponsePtr response =
            mAtConversation(requestPipe, request,
                            [](const AtResponse& response) -> bool {
                               return response.isOK() ||
                                      response.isERROR() ||
                                      response.holds<CmeError>();
                            });
        if (!response || response->isParseError()) {
            status = FAILURE(RadioError::INTERNAL_ERR);
        } else if (response->isOK()) {
            // good
        } else if (const CmeError* cmeError = response->get_if<CmeError>()) {
            status = cmeError->getErrorAndLog(FAILURE_DEBUG_PREFIX, kFunc, __LINE__);
        } else if (response->isERROR()) {
            status = FAILURE(RadioError::GENERIC_FAILURE);
        } else {
            response->unexpected(FAILURE_DEBUG_PREFIX, kFunc);
        }

        const RadioError responseStatus = (status == RadioError::NO_NETWORK_FOUND) ?
                RadioError::INVALID_ARGUMENTS : status;
        NOT_NULL(mRadioNetworkResponse)->setNetworkSelectionModeManualResponse(
            makeRadioResponseInfo(serial, responseStatus));
        if (status == RadioError::NONE) {
            wakeMonitor(false);
        }

        using namespace std::chrono_literals;

        switch (status) {
        case RadioError::NO_NETWORK_FOUND:
            // Put the modem back to automatic, VtsHalRadioTargetTest is not happy otherwise.
            requestPipe("AT+COPS=0");
            [[fallthrough]];

        case RadioError::INTERNAL_ERR:
            return false;

        default:
            return true;
        }
    });

    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::setNrDualConnectivityState(const int32_t serial,
                                                       const network::NrDualConnectivityState nrSt) {
    {
        std::lock_guard<std::mutex> lock(mMtx);
        mIsNrDualConnectivityEnabled =
            (nrSt == network::NrDualConnectivityState::ENABLE);
    }

    NOT_NULL(mRadioNetworkResponse)->setNrDualConnectivityStateResponse(
            makeRadioResponseInfo(serial));
    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::setSignalStrengthReportingCriteria(const int32_t serial,
                                                               const std::vector<network::SignalThresholdInfo>& signalThresholdInfos) {
    NOT_NULL(mRadioNetworkResponse)->setSignalStrengthReportingCriteriaResponse(
            makeRadioResponseInfo(serial,
                                  validateSignalStrengthReportingCriteria(signalThresholdInfos)));
    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::setSuppServiceNotifications(const int32_t serial,
                                                        const bool enable) {
    static const char* const kFunc = __func__;
    mAtChannel->queueRequester([this, serial, enable]
                               (const AtChannel::RequestPipe requestPipe) -> bool {
        RadioError status = RadioError::NONE;

        const int enableInt = enable ? 1 : 0;
        const std::string request = std::format("AT+CSSN={0:d},{1:d}",
            enableInt, enableInt);

        AtResponsePtr response =
            mAtConversation(requestPipe, request,
                            [](const AtResponse& response) -> bool {
                               return response.isOK() || response.isERROR();
                            });
        if (!response || response->isParseError()) {
            status = FAILURE(RadioError::INTERNAL_ERR);
        } else if (response->isERROR()) {
            status = FAILURE(RadioError::GENERIC_FAILURE);
        } else if (!response->isOK()) {
            response->unexpected(FAILURE_DEBUG_PREFIX, kFunc);
        }

        NOT_NULL(mRadioNetworkResponse)->setSuppServiceNotificationsResponse(
            makeRadioResponseInfo(serial, status));
        return status != RadioError::INTERNAL_ERR;
    });

    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::setSystemSelectionChannels(const int32_t serial,
                                                       const bool /*specifyChannels*/,
                                                       const std::vector<network::RadioAccessSpecifier>& /*specifiers*/) {
    NOT_NULL(mRadioNetworkResponse)->setSystemSelectionChannelsResponse(
            makeRadioResponseInfoNOP(serial));
    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::startNetworkScan(const int32_t serial,
                                             const network::NetworkScanRequest& request) {
    using network::NetworkScanResult;

    const RadioError result = validateNetworkScanRequest(request);

    NOT_NULL(mRadioNetworkResponse)->startNetworkScanResponse(
        makeRadioResponseInfo(serial, result));
    if ((result == RadioError::NONE) && mRadioNetworkIndication) {
        using namespace std::chrono_literals;
        std::this_thread::sleep_for(2000ms);

        mRadioNetworkIndication->networkScanResult(
            RadioIndicationType::UNSOLICITED,
            { .status = NetworkScanResult::SCAN_STATUS_COMPLETE });
    }
    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::stopNetworkScan(const int32_t serial) {
    NOT_NULL(mRadioNetworkResponse)->stopNetworkScanResponse(
        makeRadioResponseInfoNOP(serial));
    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::supplyNetworkDepersonalization(const int32_t serial,
                                                           const std::string& /*netPin*/) {
    NOT_NULL(mRadioNetworkResponse)->supplyNetworkDepersonalizationResponse(
        makeRadioResponseInfoNOP(serial), -1);
    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::setUsageSetting(const int32_t serial,
                                            const network::UsageSetting usageSetting) {
    using network::UsageSetting;

    RadioError result;
    switch (usageSetting) {
    case UsageSetting::VOICE_CENTRIC:
    case UsageSetting::DATA_CENTRIC:
        mUsageSetting = usageSetting;
        result = RadioError::NONE;
        break;

    default:
        result = RadioError::INVALID_ARGUMENTS;
        break;
    }

    NOT_NULL(mRadioNetworkResponse)->setUsageSettingResponse(
            makeRadioResponseInfo(serial, result));
    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::getUsageSetting(const int32_t serial) {
    NOT_NULL(mRadioNetworkResponse)->getUsageSettingResponse(
            makeRadioResponseInfo(serial), mUsageSetting);
    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::setEmergencyMode(const int32_t serial,
                                             const network::EmergencyMode /*emergencyMode*/) {
    using network::Domain;
    using network::EmergencyRegResult;
    using network::RegState;

    EmergencyRegResult emergencyRegResult = {
        .accessNetwork = AccessNetwork::EUTRAN,
        .regState = RegState::REG_HOME,
        .emcDomain = static_cast<Domain>(
            static_cast<uint32_t>(Domain::CS) |
            static_cast<uint32_t>(Domain::PS)),
    };

    NOT_NULL(mRadioNetworkResponse)->setEmergencyModeResponse(
        makeRadioResponseInfo(serial), std::move(emergencyRegResult));
    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::triggerEmergencyNetworkScan(const int32_t serial,
                                                        const network::EmergencyNetworkScanTrigger& /*scanTrigger*/) {
    NOT_NULL(mRadioNetworkResponse)->triggerEmergencyNetworkScanResponse(
        makeRadioResponseInfoNOP(serial));
    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::cancelEmergencyNetworkScan(const int32_t serial,
                                                       const bool /*resetScan*/) {
    NOT_NULL(mRadioNetworkResponse)->cancelEmergencyNetworkScanResponse(
        makeRadioResponseInfoNOP(serial));
    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::exitEmergencyMode(const int32_t serial) {
    NOT_NULL(mRadioNetworkResponse)->exitEmergencyModeResponse(
        makeRadioResponseInfoNOP(serial));
    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::isN1ModeEnabled(const int32_t serial) {
    bool enabled;
    {
        std::lock_guard<std::mutex> lock(mMtx);
        enabled = mIsN1ModeEnabled;
    }

    NOT_NULL(mRadioNetworkResponse)->isN1ModeEnabledResponse(
            makeRadioResponseInfo(serial), enabled);
    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::setN1ModeEnabled(const int32_t serial,
                                             const bool enable) {
    {
        std::lock_guard<std::mutex> lock(mMtx);
        mIsN1ModeEnabled = enable;
    }

    NOT_NULL(mRadioNetworkResponse)->setN1ModeEnabledResponse(
            makeRadioResponseInfo(serial));
    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::setNullCipherAndIntegrityEnabled(const int32_t serial,
                                                             const bool enabled) {
    {
        std::lock_guard<std::mutex> lock(mMtx);
        mNullCipherAndIntegrityEnabled = enabled;
    }

    NOT_NULL(mRadioNetworkResponse)->setNullCipherAndIntegrityEnabledResponse(
            makeRadioResponseInfo(serial, RadioError::NONE));
    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::isNullCipherAndIntegrityEnabled(const int32_t serial) {
    NOT_NULL(mRadioNetworkResponse)->isNullCipherAndIntegrityEnabledResponse(
            makeRadioResponseInfo(serial), mNullCipherAndIntegrityEnabled);
    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::isCellularIdentifierTransparencyEnabled(const int32_t serial) {
    bool enabled;
    {
        std::lock_guard<std::mutex> lock(mMtx);
        enabled = mIsCellularIdentifierTransparencyEnabled;
    }

    NOT_NULL(mRadioNetworkResponse)->isCellularIdentifierTransparencyEnabledResponse(
            makeRadioResponseInfo(serial), enabled);
    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::setCellularIdentifierTransparencyEnabled(const int32_t serial,
                                                                     const bool enabled) {
    {
        std::lock_guard<std::mutex> lock(mMtx);
        mIsCellularIdentifierTransparencyEnabled = enabled;
    }

    NOT_NULL(mRadioNetworkResponse)->setCellularIdentifierTransparencyEnabledResponse(
            makeRadioResponseInfo(serial));
    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::setSecurityAlgorithmsUpdatedEnabled(const int32_t serial,
                                                                const bool enabled) {
    {
        std::lock_guard<std::mutex> lock(mMtx);
        mSecurityAlgorithmsUpdatedEnabled = enabled;
    }

    NOT_NULL(mRadioNetworkResponse)->setSecurityAlgorithmsUpdatedEnabledResponse(
            makeRadioResponseInfo(serial));
    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::isSecurityAlgorithmsUpdatedEnabled(const int32_t serial) {
    bool enabled;
    {
        std::lock_guard<std::mutex> lock(mMtx);
        enabled = mSecurityAlgorithmsUpdatedEnabled;
    }

    NOT_NULL(mRadioNetworkResponse)->isSecurityAlgorithmsUpdatedEnabledResponse(
            makeRadioResponseInfo(serial), enabled);
    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::setSatellitePlmn(int32_t serial, const std::vector<std::string>& /*carrierPlmnArray*/,
                                             const std::vector<std::string>& /*allSatellitePlmnArray*/) {
    NOT_NULL(mRadioNetworkResponse)->setSatellitePlmnResponse(
        makeRadioResponseInfoUnsupported(
            serial, FAILURE_DEBUG_PREFIX, __func__));
    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::setSatelliteEnabledForCarrier(int32_t serial, bool /*satelliteEnabled*/) {
    NOT_NULL(mRadioNetworkResponse)->setSatelliteEnabledForCarrierResponse(
        makeRadioResponseInfoUnsupported(
            serial, FAILURE_DEBUG_PREFIX, __func__));
    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::isSatelliteEnabledForCarrier(int32_t serial) {
    NOT_NULL(mRadioNetworkResponse)->isSatelliteEnabledForCarrierResponse(
        makeRadioResponseInfo(serial), false);
    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::setSatelliteNetworkInfo(int32_t serial,
                                                    const network::SatelliteNetworkInfo & /*satelliteNetworkInfo*/) {
    NOT_NULL(mRadioNetworkResponse)->setSatelliteNetworkInfoResponse(
            makeRadioResponseInfo(serial));
    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::enablePrioritizedNetworkScan(int32_t serial,
                                                         const network::PrioritizedNetworkScanRequest & /*scanRequest*/) {
    NOT_NULL(mRadioNetworkResponse)->enablePrioritizedNetworkScanResponse(
            makeRadioResponseInfoUnsupported(serial, FAILURE_DEBUG_PREFIX,
                                             __func__));
    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::disablePrioritizedNetworkScan(int32_t serial) {
    NOT_NULL(mRadioNetworkResponse)->disablePrioritizedNetworkScanResponse(
            makeRadioResponseInfoUnsupported(serial, FAILURE_DEBUG_PREFIX,
                                             __func__));
    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::getSupportedNetworkAlertCategories(int32_t serial) {
    NOT_NULL(mRadioNetworkResponse)->getSupportedNetworkAlertCategoriesResponse(
        makeRadioResponseInfo(serial), {});
    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::responseAcknowledgement() {
    return ScopedAStatus::ok();
}

void RadioNetwork::atResponseSink(const AtResponsePtr& response) {
    response->visit([this](const auto& msg){ handleUnsolicited(msg); });
    mAtConversation.send(response);
}

void RadioNetwork::sendCellInfoList() {
    std::vector<network::CellInfo> cellInfos;
    {
        std::lock_guard<std::mutex> lock(mMtx);
        if (mRadioState != modem::RadioState::ON) return;

        if (mCurrentOperator && mCurrentModemTech) {
            CellIdentity cellIdentity;
            RadioError status;
            std::tie(status, cellIdentity) =
                getCellIdentityImpl(toOperatorInfo(mCurrentOperator.value()),
                                    mCurrentModemTech.value(),
                                    mCreg.areaCode, mCreg.cellId, nullptr);

            if (status == RadioError::NONE) {
                network::CellInfo cellinfo;
                const bool registered = isRegistered(mCereg.state) ||
                                        isRegistered(mCgreg.state) ||
                                        isRegistered(mCreg.state);
                std::tie(status, cellinfo) = buildCellInfo(registered, cellIdentity, mCsq.toSignalStrength());
                if (status == RadioError::NONE) {
                    cellInfos.push_back(std::move(cellinfo));
                }
            }
        }
    }

    if (!cellInfos.empty() && mRadioNetworkIndication) {
        mRadioNetworkIndication->cellInfoList(
            RadioIndicationType::UNSOLICITED, std::move(cellInfos));
    }
}

void RadioNetwork::handleUnsolicited(const AtResponse::CFUN& cfun) {
    bool changed;
    bool turnedOn;
    {
        std::lock_guard<std::mutex> lock(mMtx);
        turnedOn = (mRadioState != modem::RadioState::ON) &&
                   (cfun.state == modem::RadioState::ON);
        mRadioState = cfun.state;
        if (cfun.state == modem::RadioState::OFF) {
            changed = mCreg.state != network::RegState::NOT_REG_MT_NOT_SEARCHING_OP ||
                      mCgreg.state != network::RegState::NOT_REG_MT_NOT_SEARCHING_OP ||
                      mCereg.state != network::RegState::NOT_REG_MT_NOT_SEARCHING_OP;
            mCreg.state = network::RegState::NOT_REG_MT_NOT_SEARCHING_OP;
            mCgreg.state = network::RegState::NOT_REG_MT_NOT_SEARCHING_OP;
            mCereg.state = network::RegState::NOT_REG_MT_NOT_SEARCHING_OP;
        } else {
            changed = false;
        }
    }

    if (turnedOn) {
        wakeMonitor(true);
    }

    if (changed && mRadioNetworkIndication) {
        mRadioNetworkIndication->networkStateChanged(RadioIndicationType::UNSOLICITED);
        mRadioNetworkIndication->imsNetworkStateChanged(RadioIndicationType::UNSOLICITED);
    }
}

void RadioNetwork::handleUnsolicited(const AtResponse::CREG& creg) {
    bool changed;
    {
        std::lock_guard<std::mutex> lock(mMtx);
        changed = regInfoChanged(mCreg, creg);
        mCreg = creg;
        if (creg.networkType >= 0 && !isRegistered(mCereg.state)) {
            mCurrentModemTech = modemTechFromAtRat(creg.networkType, mCurrentModemTech);
        }
    }

    if (changed && mRadioNetworkIndication) {
        mRadioNetworkIndication->networkStateChanged(RadioIndicationType::UNSOLICITED);
        mRadioNetworkIndication->imsNetworkStateChanged(RadioIndicationType::UNSOLICITED);
        sendCellInfoList();
    }
}

void RadioNetwork::handleUnsolicited(const AtResponse::CGREG& cgreg) {
    bool changed;
    {
        std::lock_guard<std::mutex> lock(mMtx);
        changed = regInfoChanged(mCgreg, cgreg);
        mCgreg = cgreg;
        if (cgreg.networkType >= 0 && !isRegistered(mCereg.state)) {
            mCurrentModemTech = modemTechFromAtRat(cgreg.networkType, mCurrentModemTech);
        }
    }

    if (changed && mRadioNetworkIndication) {
        mRadioNetworkIndication->networkStateChanged(RadioIndicationType::UNSOLICITED);
        sendCellInfoList();
    }
}

void RadioNetwork::handleUnsolicited(const AtResponse::CEREG& cereg) {
    bool changed;
    {
        std::lock_guard<std::mutex> lock(mMtx);
        changed = regInfoChanged(mCereg, cereg);
        mCereg = cereg;
        if (cereg.networkType >= 0) {
            mCurrentModemTech = modemTechFromAtRat(cereg.networkType, mCurrentModemTech);
        }
    }

    if (changed && mRadioNetworkIndication) {
        mRadioNetworkIndication->networkStateChanged(RadioIndicationType::UNSOLICITED);
        mRadioNetworkIndication->imsNetworkStateChanged(RadioIndicationType::UNSOLICITED);
        sendCellInfoList();
    }
}

void RadioNetwork::handleUnsolicited(const AtResponse::CSQ& csq) {
    SignalStrength signalStrength;

    CellIdentity cellIdentity;
    bool poweredOn;
    bool barringInfoChanged;

    {
        std::lock_guard<std::mutex> lock(mMtx);
        mCsq = csq;
        poweredOn = (mRadioState == modem::RadioState::ON);
        barringInfoChanged = std::exchange(mBarringInfoChanged, false);

        if (poweredOn) {
            signalStrength = csq.toSignalStrength();

             if (barringInfoChanged && mCurrentOperator && mCurrentModemTech) {
                RadioError status;
                std::tie(status, cellIdentity) =
                    getCellIdentityImpl(toOperatorInfo(mCurrentOperator.value()),
                                        mCurrentModemTech.value(),
                                        mCreg.areaCode, mCreg.cellId,
                                        nullptr);
            }
        }
    }

    if (poweredOn && mRadioNetworkIndication) {
        mRadioNetworkIndication->currentSignalStrength(
            RadioIndicationType::UNSOLICITED, std::move(signalStrength));

        if (barringInfoChanged) {
            mRadioNetworkIndication->barringInfoChanged(
                RadioIndicationType::UNSOLICITED, std::move(cellIdentity), getBarringInfos());
        }
    }
}

void RadioNetwork::handleUnsolicited(const AtResponse::COPS& cops) {
    using COPS = AtResponse::COPS;

    if ((cops.operators.size() == 1) && (cops.operators[0].isCurrent())) {
        const COPS::OperatorInfo& current = cops.operators[0];

        std::lock_guard<std::mutex> lock(mMtx);
        mCurrentOperator = current;
    }
}

void RadioNetwork::handleUnsolicited(const AtResponse::CTEC& ctec) {
    auto currentModemTech = ctec.getCurrentModemTechnology();
    if (currentModemTech) {
        std::lock_guard<std::mutex> lock(mMtx);
        mCurrentModemTech = std::move(currentModemTech.value());
    }
}

void RadioNetwork::handleUnsolicited(const AtResponse::CGFPCCFG& cgfpccfg) {
    using network::CellConnectionStatus;
    using network::LinkCapacityEstimate;
    using network::PhysicalChannelConfig;

    bool registered;
    int cellId;
    int primaryBandwidth = 0;
    int secondaryBandwidth = 0;
    {
        std::lock_guard<std::mutex> lock(mMtx);
        registered = (mRadioState == modem::RadioState::ON) &&
            (mCreg.state == network::RegState::REG_HOME);
        cellId = mCreg.cellId;
        if (cgfpccfg.status == CellConnectionStatus::PRIMARY_SERVING) {
            mPrimaryBandwidth = cgfpccfg.bandwidth;
        } else {
            primaryBandwidth = mPrimaryBandwidth;
            secondaryBandwidth = cgfpccfg.bandwidth;
            mSecondaryBandwidth = cgfpccfg.bandwidth;
        }
    }

    if (registered && mRadioNetworkIndication) {
        {
            PhysicalChannelConfig physicalChannelConfig = {
                .status = cgfpccfg.status,
                .rat = ratUtils::currentRadioTechnology(cgfpccfg.mtech),
                .downlinkChannelNumber = 1,
                .uplinkChannelNumber = 2,
                .cellBandwidthDownlinkKhz = cgfpccfg.bandwidth,
                .cellBandwidthUplinkKhz = cgfpccfg.bandwidth / 2,
                .physicalCellId = cellId,
                // .band - TODO
            };

            physicalChannelConfig.contextIds.push_back(cgfpccfg.contextId);

            mRadioNetworkIndication->currentPhysicalChannelConfigs(
                RadioIndicationType::UNSOLICITED,
                { std::move(physicalChannelConfig) });
        }

        if (cgfpccfg.status == CellConnectionStatus::SECONDARY_SERVING) {
            LinkCapacityEstimate lce = {
                .downlinkCapacityKbps = primaryBandwidth * 3,
                .uplinkCapacityKbps = primaryBandwidth,
                .secondaryDownlinkCapacityKbps = secondaryBandwidth * 3,
                .secondaryUplinkCapacityKbps = secondaryBandwidth,
            };

            mRadioNetworkIndication->currentLinkCapacityEstimate(
                RadioIndicationType::UNSOLICITED, std::move(lce));
        }
    }
}

void RadioNetwork::handleUnsolicited(const AtResponse::CTZV& ctzv) {
    const int64_t now = ::android::elapsedRealtime();

    {
        std::lock_guard<std::mutex> lock(mMtx);
        mCtzv = ctzv;
        mCtzvTimestamp = now;
    }

    if (mRadioNetworkIndication) {
        mRadioNetworkIndication->nitzTimeReceived(
            RadioIndicationType::UNSOLICITED, ctzv.nitzString(), now, 0);
    }
}

void RadioNetwork::handleUnsolicited(const std::string& line) {
    if (mAtChannel->slot() != 0 || line.empty() || isMtkSimStatusUrc(line)) {
        return;
    }
    if (line.find("+PSBEARER: 4096") != std::string::npos) {
        std::lock_guard<std::mutex> lock(mMtx);
        if (!mSawLtePsBearer) {
            mSawLtePsBearer = true;
            mUnregPollCount = 0;
        }
    } else if (line.find("+PSBEARER: 0,") != std::string::npos) {
        std::lock_guard<std::mutex> lock(mMtx);
        mSawLtePsBearer = false;
    }
    RLOGI("RadioNetwork unsolicited[0]: %s", line.c_str());
}

ScopedAStatus RadioNetwork::setResponseFunctions(
        const std::shared_ptr<network::IRadioNetworkResponse>& radioNetworkResponse,
        const std::shared_ptr<network::IRadioNetworkIndication>& radioNetworkIndication) {
    mRadioNetworkResponse = NOT_NULL(radioNetworkResponse);
    mRadioNetworkIndication = NOT_NULL(radioNetworkIndication);

    AtResponse::CSQ csq;
    std::string nitz;
    int64_t nitzTs;
    bool poweredOn;

    {
        std::lock_guard<std::mutex> lock(mMtx);
        csq = mCsq;
        nitz = mCtzv.nitzString();
        nitzTs = mCtzvTimestamp;
        poweredOn = (mRadioState == modem::RadioState::ON);
    }

    if (poweredOn) {
        radioNetworkIndication->networkStateChanged(RadioIndicationType::UNSOLICITED);

        radioNetworkIndication->currentSignalStrength(
            RadioIndicationType::UNSOLICITED, csq.toSignalStrength());

        radioNetworkIndication->nitzTimeReceived(
            RadioIndicationType::UNSOLICITED, std::move(nitz), nitzTs, 0);
    }

    return ScopedAStatus::ok();
}

RadioError RadioNetwork::validateNetworkScanRequest(const network::NetworkScanRequest& req) {
    using network::NetworkScanRequest;

    switch (req.type) {
    case NetworkScanRequest::SCAN_TYPE_ONE_SHOT:
        break;

    case NetworkScanRequest::SCAN_TYPE_PERIODIC:
        if ((req.interval < NetworkScanRequest::SCAN_INTERVAL_RANGE_MIN) ||
                (req.interval > NetworkScanRequest::SCAN_INTERVAL_RANGE_MAX)) {
            return FAILURE(RadioError::INVALID_ARGUMENTS);
        }
        break;

    default:
        return FAILURE(RadioError::INVALID_ARGUMENTS);
    }

    if ((req.maxSearchTime < NetworkScanRequest::MAX_SEARCH_TIME_RANGE_MIN) ||
            (req.maxSearchTime > NetworkScanRequest::MAX_SEARCH_TIME_RANGE_MAX)) {
        return FAILURE(RadioError::INVALID_ARGUMENTS);
    }


    if (req.incrementalResults &&
            ((req.incrementalResultsPeriodicity < NetworkScanRequest::INCREMENTAL_RESULTS_PREIODICITY_RANGE_MIN) ||
            (req.incrementalResultsPeriodicity > NetworkScanRequest::INCREMENTAL_RESULTS_PREIODICITY_RANGE_MAX))) {
        return FAILURE(RadioError::INVALID_ARGUMENTS);
    }


    if (req.specifiers.empty()) {
        return FAILURE(RadioError::INVALID_ARGUMENTS);
    }

    using network::EutranBands;
    using network::RadioAccessSpecifier;
    using network::RadioAccessSpecifierBands;

    for (const RadioAccessSpecifier& specifier : req.specifiers) {
        switch (specifier.accessNetwork) {
        case AccessNetwork::GERAN:
            if (specifier.bands.getTag() != RadioAccessSpecifierBands::geranBands) {
                return FAILURE(RadioError::INVALID_ARGUMENTS);
            }
            break;

        case AccessNetwork::UTRAN:
            if (specifier.bands.getTag() != RadioAccessSpecifierBands::utranBands) {
                return FAILURE(RadioError::INVALID_ARGUMENTS);
            }
            break;

        case AccessNetwork::EUTRAN:
            if (specifier.bands.getTag() != RadioAccessSpecifierBands::eutranBands) {
                return FAILURE(RadioError::INVALID_ARGUMENTS);
            }
            for (const EutranBands band : specifier.bands.get<RadioAccessSpecifierBands::eutranBands>()) {
                // see radio_network_test.cpp
                switch (band) {
                case EutranBands::BAND_17:
                    for (const int channel : specifier.channels) {
                        switch (channel) {
                        case 1:
                        case 2:
                            return FAILURE(RadioError::INVALID_ARGUMENTS);

                        default:
                            break;
                        }
                    }
                    break;

                case EutranBands::BAND_20:
                    for (const int channel : specifier.channels) {
                        switch (channel) {
                        case 128:
                        case 129:
                            return FAILURE(RadioError::INVALID_ARGUMENTS);

                        default:
                            break;
                        }
                    }
                    break;

                default:
                    break;
                }
            }
            break;

        default:
            return FAILURE(RadioError::INVALID_ARGUMENTS);
        }
    }

    return RadioError::NONE;
}

RadioError RadioNetwork::validateSignalStrengthReportingCriteria(
        const std::vector<network::SignalThresholdInfo>& signalThresholdInfos) {
    using network::SignalThresholdInfo;

    for (const SignalThresholdInfo& sti : signalThresholdInfos) {
        // This is what the previous HAL implementation did.
        if (sti.hysteresisDb >= 10) {
            return RadioError::INVALID_ARGUMENTS;
        }
    }

    return RadioError::NONE;
}

/************************* deprecated *************************/
ScopedAStatus RadioNetwork::getImsRegistrationState(const int32_t serial) {
    NOT_NULL(mRadioNetworkResponse)->getImsRegistrationStateResponse(
        makeRadioResponseInfoDeprecated(serial), {}, {});
    return ScopedAStatus::ok();
}

}  // namespace implementation
}  // namespace radio
}  // namespace hardware
}  // namespace android
}  // namespace aidl
