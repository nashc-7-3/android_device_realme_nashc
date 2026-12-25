// SPDX-License-Identifier: Apache-2.0
#define LOG_TAG "sensors.nashc_iio"

#include <android-base/file.h>
#include <android-base/unique_fd.h>
#include <hardware/sensors.h>
#include <log/log.h>

#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace {
using android::base::unique_fd;

constexpr char kIioRoot[] = "/sys/bus/iio/devices/";
constexpr int kVectorCount = 3;
constexpr int kProximityFarCm = 5;

struct Descriptor {
    const char* iioName;
    const char* androidName;
    int type;
    const char* stringType;
    int axes;
    float factor;
    float range;
    float resolution;
};

constexpr Descriptor kSensors[] = {
        {"accel", "Accelerometer", SENSOR_TYPE_ACCELEROMETER,
         SENSOR_STRING_TYPE_ACCELEROMETER, 3, 0.001f, 156.9f, 0.001f},
        {"gyro", "Gyroscope", SENSOR_TYPE_GYROSCOPE,
         SENSOR_STRING_TYPE_GYROSCOPE, 3, 0.000001f, 34.9f, 0.000001f},
        {"mag", "Magnetic field", SENSOR_TYPE_MAGNETIC_FIELD,
         SENSOR_STRING_TYPE_MAGNETIC_FIELD, 3, 0.01f, 4912.0f, 0.01f},
        {"als", "Ambient light", SENSOR_TYPE_LIGHT,
         SENSOR_STRING_TYPE_LIGHT, 1, 1.0f, 65535.0f, 1.0f},
        {"ps", "Proximity", SENSOR_TYPE_PROXIMITY,
         SENSOR_STRING_TYPE_PROXIMITY, 1, 1.0f, kProximityFarCm, kProximityFarCm},
};

struct Sensor {
    std::string path;
    std::string dev;
    std::vector<std::string> scanElements;
    unique_fd fd;
    unsigned int flushes = 0;
    int rate = 20;
    float last = -1;
};

struct Hal {
    sensors_poll_device_1 device = {};
    std::mutex mutex;
    unique_fd wake{eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)};
    std::array<Sensor, std::size(kSensors)> sensors;
    std::vector<sensor_t> list;
};

std::unique_ptr<Hal> hal;

int writeAttribute(const Sensor& sensor, const std::string& attr, const std::string& value) {
    const std::string path = sensor.path + "/" + attr;
    unique_fd fd(TEMP_FAILURE_RETRY(open(path.c_str(), O_WRONLY | O_CLOEXEC)));
    if (fd < 0 || !android::base::WriteFully(fd, value.data(), value.size())) {
        const int error = errno;
        ALOGE("Cannot write %s: %s", path.c_str(), strerror(error));
        return -error;
    }
    return 0;
}

void wakePoll() {
    const uint64_t wake = 1;
    (void)TEMP_FAILURE_RETRY(write(hal->wake, &wake, sizeof(wake)));
}

Sensor* getSensor(int handle) {
    if (handle < 1 || static_cast<size_t>(handle) > hal->sensors.size()) return nullptr;
    Sensor& sensor = hal->sensors[handle - 1];
    return sensor.dev.empty() ? nullptr : &sensor;
}

int activate(sensors_poll_device_t*, int handle, int enabled) {
    std::lock_guard lock(hal->mutex);
    Sensor* sensor = getSensor(handle);
    if (!sensor) return -EINVAL;
    if (static_cast<bool>(sensor->fd.ok()) == (enabled != 0)) return 0;

    int rc;
    if (enabled) {
        unique_fd fd(TEMP_FAILURE_RETRY(open(sensor->dev.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC)));
        if (fd < 0) return -errno;
        for (const auto& attr : sensor->scanElements) {
            rc = writeAttribute(*sensor, attr, "1");
            if (rc < 0) return rc;
        }
        rc = writeAttribute(*sensor, "sampling_frequency", std::to_string(sensor->rate));
        if (rc < 0) return rc;
        rc = writeAttribute(*sensor, "buffer/enable", "1");
        if (rc < 0) return rc;
        sensor->fd = std::move(fd);
        sensor->last = -1;
    } else {
        rc = writeAttribute(*sensor, "buffer/enable", "0");
        if (rc < 0) return rc;
        sensor->fd.reset();
    }
    wakePoll();
    return 0;
}

int setDelay(sensors_poll_device_t*, int handle, int64_t ns) {
    std::lock_guard lock(hal->mutex);
    Sensor* sensor = getSensor(handle);
    if (!sensor || ns <= 0) return -EINVAL;
    const int hz = 1000000000LL / std::clamp<int64_t>(ns, 10000000, 1000000000);
    if (sensor->fd.ok()) {
        int rc = writeAttribute(*sensor, "sampling_frequency", std::to_string(hz));
        if (rc < 0) return rc;
    }
    sensor->rate = hz;
    return 0;
}

int batch(sensors_poll_device_1*, int handle, int, int64_t period, int64_t) {
    return setDelay(nullptr, handle, period);
}

int flush(sensors_poll_device_1*, int handle) {
    std::lock_guard lock(hal->mutex);
    Sensor* sensor = getSensor(handle);
    if (!sensor || !sensor->fd.ok()) return -EINVAL;
    ++sensor->flushes;
    wakePoll();
    return 0;
}

bool readSample(size_t i, sensors_event_t* event) {
    Sensor& sensor = hal->sensors[i];
    const auto& desc = kSensors[i];
    const size_t timestampOffset = desc.axes == kVectorCount ? 16 : 8;
    unsigned char bytes[24];
    if (sensor.fd.ok() &&
        TEMP_FAILURE_RETRY(read(sensor.fd, bytes, timestampOffset + sizeof(int64_t))) ==
                static_cast<ssize_t>(timestampOffset + sizeof(int64_t))) {
        *event = {};
        event->version = sizeof(*event);
        event->sensor = i + 1;
        event->type = desc.type;
        std::memcpy(&event->timestamp, bytes + timestampOffset, sizeof(event->timestamp));
        for (int axis = 0; axis < desc.axes; ++axis) {
            int32_t sample;
            std::memcpy(&sample, bytes + axis * sizeof(sample), sizeof(sample));
            event->data[axis] = sample * desc.factor;
        }
        if (desc.type == SENSOR_TYPE_PROXIMITY) {
            event->distance = event->distance ? 0 : kProximityFarCm;
        }
        if (desc.axes == 1) {
            if (event->data[0] == sensor.last) return false;
            sensor.last = event->data[0];
        } else {
            event->acceleration.status = SENSOR_STATUS_UNRELIABLE;
        }
        return true;
    }

    if (!sensor.flushes) return false;
    --sensor.flushes;
    *event = {};
    event->version = META_DATA_VERSION;
    event->type = SENSOR_TYPE_META_DATA;
    event->meta_data.what = META_DATA_FLUSH_COMPLETE;
    event->meta_data.sensor = i + 1;
    return true;
}

int pollEvents(sensors_poll_device_t*, sensors_event_t* events, int count) {
    if (count <= 0) return -EINVAL;
    std::array<pollfd, std::size(kSensors) + 1> fds;
    fds[0] = {hal->wake.get(), POLLIN, 0};
    while (true) {
        {
            std::lock_guard lock(hal->mutex);
            int written = 0;
            for (size_t i = 0; i < hal->sensors.size() && written < count; ++i) {
                if (readSample(i, &events[written])) ++written;
            }
            if (written) return written;
            for (size_t i = 0; i < hal->sensors.size(); ++i) {
                fds[i + 1] = {hal->sensors[i].fd.get(), POLLIN, 0};
            }
        }
        if (TEMP_FAILURE_RETRY(poll(fds.data(), fds.size(), -1)) < 0) return -errno;
        if (fds[0].revents & POLLIN) {
            uint64_t pending;
            (void)TEMP_FAILURE_RETRY(read(hal->wake, &pending, sizeof(pending)));
        }
    }
}

using Dir = std::unique_ptr<DIR, decltype(&closedir)>;

void discoverSensors(Hal& context) {
    Dir root(opendir(kIioRoot), closedir);
    if (!root) return;
    while (dirent* entry = readdir(root.get())) {
        const std::string node(entry->d_name);
        if (node.compare(0, 10, "iio:device") != 0) continue;
        const std::string path = kIioRoot + node;
        std::string name;
        if (!android::base::ReadFileToString(path + "/name", &name)) continue;

        for (size_t i = 0; i < std::size(kSensors); ++i) {
            const auto& desc = kSensors[i];
            if (name != std::string("mtk-sensorhub-") + desc.iioName + "\n") continue;
            Sensor& sensor = context.sensors[i];
            sensor.path = path;
            sensor.dev = "/dev/" + node;
            Dir scan(opendir((path + "/scan_elements").c_str()), closedir);
            if (!scan) {
                sensor.dev.clear();
                continue;
            }
            while (dirent* attribute = readdir(scan.get())) {
                std::string attr(attribute->d_name);
                if (attr.ends_with("_en")) sensor.scanElements.push_back("scan_elements/" + attr);
            }
            if (sensor.scanElements.size() != static_cast<size_t>(desc.axes + 1)) {
                sensor.dev.clear();
                continue;
            }

            sensor_t info = {};
            info.name = desc.androidName;
            info.vendor = "MediaTek";
            info.version = 1;
            info.handle = i + 1;
            info.type = desc.type;
            info.stringType = desc.stringType;
            info.maxRange = desc.range;
            info.resolution = desc.resolution;
            info.flags = desc.axes == 1 ? SENSOR_FLAG_ON_CHANGE_MODE : SENSOR_FLAG_CONTINUOUS_MODE;
            info.minDelay = desc.axes == 1 ? 0 : 10000;
            info.maxDelay = 1000000;
            context.list.push_back(info);
        }
    }
}

int closeDevice(hw_device_t*) {
    if (hal) {
        for (const auto& info : hal->list) activate(nullptr, info.handle, 0);
        hal.reset();
    }
    return 0;
}

int openDevice(const hw_module_t* module, const char* name, hw_device_t** device) {
    if (strcmp(name, SENSORS_HARDWARE_POLL) != 0) return -EINVAL;
    if (hal) return -EBUSY;
    auto context = std::make_unique<Hal>();
    if (!context->wake.ok()) return -errno;
    discoverSensors(*context);

    auto& dev = context->device;
    dev.common.tag = HARDWARE_DEVICE_TAG;
    dev.common.version = SENSORS_DEVICE_API_VERSION_1_3;
    dev.common.module = const_cast<hw_module_t*>(module);
    dev.common.close = closeDevice;
    dev.activate = activate;
    dev.setDelay = setDelay;
    dev.poll = pollEvents;
    dev.batch = batch;
    dev.flush = flush;
    *device = &dev.common;
    hal = std::move(context);
    return 0;
}

int getSensors(sensors_module_t*, const sensor_t** list) {
    if (!hal) return -ENODEV;
    *list = hal->list.data();
    return hal->list.size();
}

hw_module_methods_t methods = {.open = openDevice};
}  // namespace

sensors_module_t HAL_MODULE_INFO_SYM = {
        .common = {.tag = HARDWARE_MODULE_TAG,
                   .module_api_version = SENSORS_MODULE_API_VERSION_0_1,
                   .id = SENSORS_HARDWARE_MODULE_ID,
                   .name = "RMX3085 IIO Sensors",
                   .author = "missrais",
                   .methods = &methods},
        .get_sensors_list = getSensors,
};
