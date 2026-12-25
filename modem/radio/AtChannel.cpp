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

#define FAILURE_DEBUG_PREFIX "AtChannel"

#include <cstring>
#include <poll.h>
#include <string>
#include <sys/eventfd.h>
#include <unistd.h>

#include "AtChannel.h"
#include "debug.h"

namespace aidl {
namespace android {
namespace hardware {
namespace radio {
namespace implementation {
namespace {
int sendRequestImpl(const int fd, const char* data, size_t size) {
    while (size > 0) {
        const ssize_t written = ::write(fd, data, size);
        if (written >= 0) {
            data += written;
            size -= written;
        } else if (errno == EINTR) {
            continue;
        } else {
            return FAILURE(errno);
        }
    }

    return 0;
}
}  // namespace

#undef FAILURE_DEBUG_PREFIX
#define FAILURE_DEBUG_PREFIX "AtChannel::RequestPipe"

bool AtChannel::RequestPipe::operator()(const std::string_view request) const {
    if (mFd < 0) {
        return false;
    }
    // Send AT command and CR terminator in one write so packetized WWAN/CCCI
    // transports never split them across two doorbells.
    std::string payload;
    payload.reserve(request.size() + 1);
    payload.append(request);
    payload.push_back('\r');

    return sendRequestImpl(mFd, payload.data(), payload.size()) == 0;
}

#undef FAILURE_DEBUG_PREFIX
#define FAILURE_DEBUG_PREFIX "AtChannel"

AtChannel::AtChannel(HostChannelFactory hostChannelFactory,
                     InitSequence initSequence)
        : mHostChannelFactory(std::move(hostChannelFactory))
        , mInitSequence(std::move(initSequence))
        , mStopFd(::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)) {
    mRequestThread = std::thread(&AtChannel::requestLoop, this);
}

AtChannel::~AtChannel() {
    queueRequester({});
    mRequestThread.join();
    stopReaderThread();
    resetHostChannel();
}

void AtChannel::queueRequester(Requester requester) {
    queueRequester(-1, std::move(requester));
}

void AtChannel::queueRequester(const int slot, Requester requester) {
    std::lock_guard<std::mutex> lock(mRequestQueueMtx);
    mRequesterQueue.push_back({slot, std::move(requester)});
    mRequesterAvailable.notify_one();
}

void AtChannel::addResponseSink(ResponseSink responseSink) {
    addResponseSink(-1, std::move(responseSink));
}

void AtChannel::addResponseSink(const int slot, ResponseSink responseSink) {
    std::lock_guard<std::mutex> lock(mResponseSinksMtx);
    mResponseSinks.push_back({slot, std::move(responseSink)});
}

AtChannel::SlotSelectResult AtChannel::selectSlot(const RequestPipe pipe, const int slot) {
    if (slot < 0) {
        return SlotSelectResult::OK;
    }
    if (slot == 1 && mSlot2Supported.load() == 0) {
        return SlotSelectResult::UNSUPPORTED;
    }
    if (mActiveSlot.load() == slot) {
        if (slot == 0 || mSlot2Supported.load() == 1) {
            return SlotSelectResult::OK;
        }
    }
    using namespace std::chrono_literals;
    const std::string_view cmd = (slot == 0) ? "AT+ESUO=4" : "AT+ESUO=5";
    AtResponsePtr resp = mConversation(pipe, cmd, [](const AtResponse& r) {
        return r.isOK() || r.isERROR() || r.holds<AtResponse::CmeError>();
    }, 800ms);
    if (!resp) {
        return SlotSelectResult::IO_ERROR;
    }
    if (slot == 1) {
        if (resp->isOK()) {
            const int prevSlot2 = mSlot2Supported.exchange(1);
            mActiveSlot.store(1);
            if (prevSlot2 != 1) {
                mConversation(pipe, "AT+CMEE=1", [](const AtResponse& r) {
                    return r.isOK() || r.isERROR() || r.holds<AtResponse::CmeError>();
                }, 800ms);
            }
            return SlotSelectResult::OK;
        }
        mSlot2Supported.store(0);
        return SlotSelectResult::UNSUPPORTED;
    }
    mActiveSlot.store(0);
    return SlotSelectResult::OK;
}

bool AtChannel::ensureActiveSlot(const RequestPipe pipe, const int slot) {
    const SlotSelectResult res = selectSlot(pipe, slot);
    if (res == SlotSelectResult::OK) {
        return true;
    }
    // If AT+ESUO=5 is unsupported, keep the single AT channel on slot 0 without
    // tearing down the link so non-SIM queries (e.g. IMEI2) still run cleanly.
    return slot == 1 && res == SlotSelectResult::UNSUPPORTED;
}

void AtChannel::requestLoop() {
    while (true) {
        QueuedRequest req = getRequester();
        if (req.requester) {
            const RequestPipe pipe = getHostChannelPipe();
            if (!ensureActiveSlot(pipe, req.slot) || !req.requester(pipe)) {
                stopReaderThread();
                resetHostChannel();
            }
        } else {
            break;
        }
    }

    stopReaderThread();
    resetHostChannel();
}

void AtChannel::readingLoop(const int hostChannelFd) {
    std::vector<char> unconsumed;
    while (true) {
        struct pollfd pfds[2] = {
            { .fd = hostChannelFd, .events = POLLIN, .revents = 0 },
            { .fd = mStopFd.get(), .events = POLLIN, .revents = 0 },
        };
        const nfds_t nfds = (pfds[1].fd >= 0) ? 2 : 1;
        const int ready = ::poll(pfds, nfds, -1);
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            resetHostChannel();
            break;
        }
        if (nfds == 2 && (pfds[1].revents & (POLLIN | POLLERR | POLLHUP | POLLNVAL))) {
            break;
        }
        if (pfds[0].revents & POLLIN) {
            if (!receiveResponses(hostChannelFd, &unconsumed)) {
                resetHostChannel();
                break;
            }
        } else if (pfds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) {
            resetHostChannel();
            break;
        }
    }
}

AtChannel::QueuedRequest AtChannel::getRequester() {
    std::unique_lock<std::mutex> lock(mRequestQueueMtx);
    while (true) {
        if (!mRequesterQueue.empty()) {
            QueuedRequest req(std::move(mRequesterQueue.front()));
            mRequesterQueue.pop_front();
            return req;
        } else {
            mRequesterAvailable.wait(lock);
        }
    }
}

void AtChannel::broadcastResponse(const AtResponsePtr& response) {
    mConversation.send(response);

    std::lock_guard<std::mutex> lock(mResponseSinksMtx);
    const int activeSlot = mActiveSlot.load();

    const auto newEnd = std::remove_if(mResponseSinks.begin(), mResponseSinks.end(),
        [&response, activeSlot](const RegisteredSink& reg) -> bool {
            if (reg.slot >= 0 && reg.slot != activeSlot) {
                return false;
            }
            return !reg.sink(response);
        });

    mResponseSinks.erase(newEnd, mResponseSinks.end());
}

void AtChannel::resetHostChannel(unique_fd fd) {
    std::lock_guard<std::mutex> lock(mHostChannelMtx);
    mHostChannel = std::move(fd);
}

void AtChannel::stopReaderThread() {
    if (mStopFd.ok()) {
        const uint64_t one = 1;
        while (::write(mStopFd.get(), &one, sizeof(one)) < 0 && errno == EINTR) {}
    }
    if (mReaderThread.joinable()) {
        mReaderThread.join();
    }
    if (mStopFd.ok()) {
        uint64_t val = 0;
        while (true) {
            const ssize_t r = ::read(mStopFd.get(), &val, sizeof(val));
            if (r < 0 && errno == EINTR) {
                continue;
            }
            if (r <= 0) {
                break;
            }
        }
    }
}

int AtChannel::getHostChannelFd() const {
    std::lock_guard<std::mutex> lock(mHostChannelMtx);
    return mHostChannel.get();
}

AtChannel::RequestPipe AtChannel::getHostChannelPipe() {
    int hostChannelFd = getHostChannelFd();
    if (hostChannelFd < 0) {
        stopReaderThread();

        unique_fd newHostChannel;
        for (int attempt = 0; attempt < 15; ++attempt) {
            newHostChannel = mHostChannelFactory();
            if (newHostChannel.ok()) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        }
        if (!newHostChannel.ok()) {
            return RequestPipe(FAILURE_V(-1, "%s", "mHostChannelFactory failed"));
        }

        hostChannelFd = newHostChannel.get();
        resetHostChannel(std::move(newHostChannel));
        mActiveSlot.store(0);
        mSlot2Supported.store(-1);

        mReaderThread = std::thread([this, hostChannelFd](){
            readingLoop(hostChannelFd);
        });

        if (!mInitSequence(RequestPipe(hostChannelFd), mConversation)) {
            RLOGW("%s:%d: AT init sequence did not fully complete", __func__, __LINE__);
        }
    }

    return RequestPipe(hostChannelFd);
}

bool AtChannel::receiveResponses(const int hostChannelFd,
                                 std::vector<char>* unconsumed) {
    char buf[4096];
    const ssize_t len = ::read(hostChannelFd, buf, sizeof(buf));
    if (len > 0) {
        // Normalize CRLF to bare CR so AT parsers handle MTK CRLF framing uniformly
        // even when a CR/LF pair is split across two reads.
        unconsumed->reserve(unconsumed->size() + static_cast<size_t>(len));
        for (ssize_t i = 0; i < len; ++i) {
            if (buf[i] != '\n') {
                unconsumed->push_back(buf[i]);
            }
        }
        if (unconsumed->empty()) {
            return true;
        }
        const char* begin = unconsumed->data();
        const char* end = begin + unconsumed->size();
        return receiveResponsesImpl(begin, end, unconsumed);
    } else if (len < 0) {
        const int err = errno;
        if (err == EINTR || err == EAGAIN) {
            return true;
        } else {
            return FAILURE_V(false, "fd=%d, err=%s (%d)",
                             hostChannelFd, ::strerror(err), err);
        }
    } else {
        return false;
    }
}

// NOTE: [begin, end) could contain one or more requests,
// the last one might be incomplete
bool AtChannel::receiveResponsesImpl(const char* begin, const char* const end,
                                     std::vector<char>* unconsumed) {
    const char* const start = begin;
    while (begin < end) {
        const char* next = receiveOneResponse(begin, end);
        if (next == begin) {
            const size_t consumed = static_cast<size_t>(begin - start);
            if (consumed > 0) {
                unconsumed->erase(unconsumed->begin(),
                                  unconsumed->begin() + static_cast<ptrdiff_t>(consumed));
            }
            return true;
        } else if (next == nullptr) {
            RLOGW("Dropping unparseable AT chunk '%*.*s'", int(end - begin), int(end - begin), begin);
            unconsumed->clear();
            return true;
        } else {
            begin = next;
        }
    }

    unconsumed->clear();
    return true;
}

const char* AtChannel::receiveOneResponse(const char* const begin, const char* const end) {
    switch (*begin) {
    case '\0':
    case '\r':
    case '\n':
        return begin + 1;
    }

    auto [consumed, response] = AtResponse::parse(std::string_view(begin, end - begin));
    if (response) {
        broadcastResponse(response);
    }

    return (consumed >= 0) ? (begin + consumed) : nullptr;
}

AtResponsePtr AtChannel::Conversation::operator()(
        const RequestPipe requestPipe,
        const std::string_view request,
        const AtChannel::Conversation::FilterFunc& filter,
        const AtChannel::Conversation::Duration timeout) {
    std::future<AtResponsePtr> futureResponse;

    {
        std::lock_guard<std::mutex> lock(mMtx);
        mFilter = &filter;
        mSink = decltype(mSink)();
        futureResponse = mSink.get_future();
    }

    if (!requestPipe(request)) {
        std::lock_guard<std::mutex> lock(mMtx);
        mFilter = nullptr;
        return nullptr;
    } else if (futureResponse.wait_for(timeout) == std::future_status::ready) {
        return futureResponse.get();
    } else {
        {
            std::lock_guard<std::mutex> lock(mMtx);
            mFilter = nullptr;
        }

        const int requestLen = request.size();
        return FAILURE_V(nullptr, "Timeout for '%*.*s'",
                         requestLen, requestLen, request.data());
    }
}

AtResponsePtr AtChannel::Conversation::operator()(
        const RequestPipe requestPipe,
        const std::string_view request,
        const FilterFunc& filter) {
    using namespace std::chrono_literals;
    return (*this)(requestPipe, request, filter, 3s);
}

bool AtChannel::Conversation::send(const AtResponsePtr& response) {
    std::lock_guard<std::mutex> lock(mMtx);
    if (mFilter && (*mFilter)(*response)) {
        mFilter = nullptr;
        mSink.set_value(response);
        return true;
    } else {
        return false;
    }
}

}  // namespace implementation
}  // namespace radio
}  // namespace hardware
}  // namespace android
}  // namespace aidl
