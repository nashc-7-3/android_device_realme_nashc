// SPDX-License-Identifier: Apache-2.0
#define LOG_TAG "nashc-radio"

#include <fcntl.h>
#include <memory>
#include <string_view>
#include <vector>

#include <android/binder_interface_utils.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>

#include "AtChannel.h"
#include "RadioConfig.h"
#include "RadioData.h"
#include "RadioMessaging.h"
#include "RadioModem.h"
#include "RadioNetwork.h"
#include "RadioSim.h"
#include "RadioVoice.h"
#include "debug.h"

namespace {
using ::android::base::unique_fd;
namespace impl = ::aidl::android::hardware::radio::implementation;

template <class S, class C>
std::shared_ptr<S> registerService(std::string_view slotSuffix, std::shared_ptr<C> channel) {
    auto svc = ndk::SharedRefBase::make<S>(std::move(channel));
    std::string name(S::descriptor);
    name.push_back('/');
    name.append(slotSuffix);
    if (AServiceManager_addService(svc->asBinder().get(), name.c_str()) != STATUS_OK) {
        return FAILURE_V(nullptr, "Failed to register '%s'", name.c_str());
    }
    return svc;
}

template <class T, class C>
void hookSink(C& channel, const std::shared_ptr<T>& obj) {
    std::weak_ptr<T> weak(obj);
    channel.addResponseSink([weak = std::move(weak)](const impl::AtResponsePtr& resp) -> bool {
        if (auto strong = weak.lock()) {
            strong->atResponseSink(resp);
            return true;
        }
        return false;
    });
}
}  // namespace

int main() {
    using namespace impl;
    using namespace std::literals;

    auto initSequence = [](const AtChannel::RequestPipe pipe,
                           AtChannel::Conversation& conv) -> bool {
        static constexpr std::string_view required[] = {
            "ATE0Q0V1"sv,
            "AT+CMEE=1"sv,
        };
        static constexpr std::string_view bestEffort[] = {
            "AT+CREG=2"sv,
            "AT+CGREG=2"sv,
            "AT+CEREG=3"sv,
            "AT+ECEREG=1"sv,
            "AT+PSBEARER=1"sv,
            "AT+ECSQ=1"sv,
            "AT+EAPC=1,1,0"sv,
            "AT+ECELL=7,1"sv,
            "AT+EOPS=3,2"sv,
            "AT+EONS=1"sv,
            "AT+EDRAT=0"sv,
            "AT+EMODCFG=1"sv,
            "AT+EMCCMNC=0"sv,
            "AT+ECAMPUI=1"sv,
            "AT+ECAPABILITY=1"sv,
            "AT+ECAINFO=1"sv,
            "AT+EIAREG=1"sv,
            "AT+ECCAUSE=1"sv,
            "AT+ECPI=4294967295"sv,
            "AT+CEVDP=1"sv,
            "AT+CLIP=1"sv,
            "AT+COLP=1"sv,
            "AT+CCWA=1"sv,
            "AT+CSSN=0,1"sv,
            "AT+CSCS=\"HEX\""sv,
            "AT+CUSD=1"sv,
            "AT+CGEREP=1,0"sv,
            "AT+CMGF=0"sv,
            "AT+ESUO=4"sv,
            "AT+EDSBP=2"sv,
            "AT+ECNCFG=1,1,,0"sv,
            "AT+EGTP=1"sv,
            "AT+EMPPCH=1"sv,
            "AT+EDALLOW=2,0"sv,
            "AT+EDALLOW=1"sv,
            "AT+EGTYPE=4"sv,
            "AT+ESIMS=1"sv,
            "AT+EBOOT=0"sv,
            "AT+CFUN?"sv,
        };

        auto runCmd = [&](std::string_view cmd, bool acceptErr) -> bool {
            AtResponsePtr r = conv(pipe, cmd, [acceptErr](const AtResponse& resp) {
                return resp.isOK() ||
                       (acceptErr && (resp.isERROR() || resp.holds<AtResponse::CmeError>()));
            });
            return r != nullptr;
        };

        for (std::string_view cmd : required) {
            if (!runCmd(cmd, false)) return false;
        }
        for (std::string_view cmd : bestEffort) {
            runCmd(cmd, true);
        }
        return true;
    };

    auto atChannel = std::make_shared<AtChannel>(
        []() -> unique_fd {
            int fd = ::open("/dev/wwan0at0", O_RDWR | O_CLOEXEC);
            if (fd < 0) RLOGW("Waiting for /dev/wwan0at0: %s", ::strerror(errno));
            return unique_fd(fd);
        },
        std::move(initSequence));

    ABinderProcess_setThreadPoolMaxThreadCount(4);
    ABinderProcess_startThreadPool();

    auto radioConfig = registerService<RadioConfig>("default"sv, atChannel);
    if (!radioConfig) return EXIT_FAILURE;
    hookSink(*atChannel, radioConfig);

    struct SlotServices {
        std::shared_ptr<AtSlotChannel> slotCh;
        std::shared_ptr<RadioData> data;
        std::shared_ptr<RadioMessaging> msg;
        std::shared_ptr<RadioModem> modem;
        std::shared_ptr<RadioNetwork> net;
        std::shared_ptr<RadioSim> sim;
        std::shared_ptr<RadioVoice> voice;
    } slots[2];

    static constexpr std::string_view kSlots[2] = { "slot1"sv, "slot2"sv };
    for (int i = 0; i < 2; ++i) {
        auto sc = std::make_shared<AtSlotChannel>(atChannel, i);
        slots[i].slotCh = sc;
        slots[i].data = registerService<RadioData>(kSlots[i], sc);
        slots[i].msg = registerService<RadioMessaging>(kSlots[i], sc);
        slots[i].modem = registerService<RadioModem>(kSlots[i], sc);
        slots[i].net = registerService<RadioNetwork>(kSlots[i], sc);
        slots[i].sim = registerService<RadioSim>(kSlots[i], sc);
        slots[i].voice = registerService<RadioVoice>(kSlots[i], sc);
        if (!slots[i].data || !slots[i].msg || !slots[i].modem ||
            !slots[i].net || !slots[i].sim || !slots[i].voice) {
            return EXIT_FAILURE;
        }
        slots[i].data->setOnDataEnabledChanged(
            [net = slots[i].net](const bool enabled) {
                net->onUserDataEnabledChanged(enabled);
            });
        hookSink(*sc, slots[i].data);
        hookSink(*sc, slots[i].msg);
        hookSink(*sc, slots[i].modem);
        hookSink(*sc, slots[i].net);
        hookSink(*sc, slots[i].sim);
        hookSink(*sc, slots[i].voice);
    }

    ABinderProcess_joinThreadPool();
    return EXIT_FAILURE;
}
