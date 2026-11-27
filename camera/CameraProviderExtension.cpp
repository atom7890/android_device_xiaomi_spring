/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

// Torch strength for spring.
//
// The camera HAL only reports one torch level, so the camera service never shows the strength
// slider. The torch LED is a GPIO flash driver (led:torch) that accepts exactly three values:
// 0 (off), 1 (low) and 2 (high). The camera service calls the functions below (see
// CameraProviderExtension.h in frameworks/av) after the HAL has switched the torch on or off.
//
// Level 1 is the HAL's own torch and is left alone unless high was applied before. Level 2 is
// written to the LED node and is held for at most kHighLimit, then the torch drops back to low.

#define LOG_TAG "CameraProviderExtensionSpring"

#include <errno.h>
#include <fcntl.h>
#include <log/log.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace {

constexpr const char* kTorchNode = "/sys/class/leds/led:torch/brightness";

constexpr int32_t kLevelLow = 1;
constexpr int32_t kLevelHigh = 2;
constexpr int32_t kDefaultLevel = kLevelLow;
constexpr int32_t kMaxLevel = kLevelHigh;

// The high level may be the flash current of the LED. Never hold it for long.
constexpr std::chrono::seconds kHighLimit(30);

std::mutex gLock;
std::condition_variable gCancel;
bool gTorchOn = false;
int32_t gLevel = kDefaultLevel;
bool gHighApplied = false;
uint64_t gGeneration = 0;

bool writeNode(int value) {
    int fd = open(kTorchNode, O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        ALOGE("Cannot open %s: %s", kTorchNode, strerror(errno));
        return false;
    }
    char buf[8];
    int len = snprintf(buf, sizeof(buf), "%d", value);
    ssize_t written = write(fd, buf, len);
    int err = errno;
    close(fd);
    if (written != len) {
        ALOGE("Cannot write %d to %s: %s", value, kTorchNode, strerror(err));
        return false;
    }
    return true;
}

// Drops high back to low when it was not changed within kHighLimit. gLock must not be held.
void startHighWatchdog(uint64_t generation) {
    std::thread([generation]() {
        std::unique_lock<std::mutex> lock(gLock);
        gCancel.wait_for(lock, kHighLimit, [generation]() { return gGeneration != generation; });
        if (gGeneration != generation || !gHighApplied || !gTorchOn) {
            return;
        }
        ALOGW("High torch held for %lld s, dropping back to low",
                static_cast<long long>(kHighLimit.count()));
        if (!writeNode(kLevelLow)) {
            writeNode(0);
            gTorchOn = false;
        }
        gHighApplied = false;
        gLevel = kLevelLow;
        gGeneration++;
    }).detach();
}

}  // anonymous namespace

bool supportsTorchStrengthControlExt() {
    // Without write access (init or SELinux not set up) the camera service falls back to the
    // single level of the HAL.
    return access(kTorchNode, W_OK) == 0;
}

int32_t getTorchDefaultStrengthLevelExt() {
    return kDefaultLevel;
}

int32_t getTorchMaxStrengthLevelExt() {
    // The camera service uses this for the characteristics even when the extension is not
    // supported, so report a single level then, or the UI offers a level that cannot be set.
    return supportsTorchStrengthControlExt() ? kMaxLevel : kLevelLow;
}

int32_t getTorchStrengthLevelExt() {
    std::lock_guard<std::mutex> lock(gLock);
    return gTorchOn ? gLevel : kDefaultLevel;
}

void setTorchStrengthLevelExt(int32_t torchStrength, bool enabled) {
    std::lock_guard<std::mutex> lock(gLock);

    // Any change cancels a running high watchdog.
    uint64_t generation = ++gGeneration;
    gCancel.notify_all();

    if (!enabled) {
        gTorchOn = false;
        gLevel = kDefaultLevel;
        if (gHighApplied) {
            writeNode(0);
            gHighApplied = false;
        }
        return;
    }

    gTorchOn = true;
    int32_t level = torchStrength < kLevelLow ? kLevelLow
            : (torchStrength > kMaxLevel ? kMaxLevel : torchStrength);

    if (level == kLevelHigh) {
        if (writeNode(kLevelHigh)) {
            gHighApplied = true;
            gLevel = kLevelHigh;
            // The watchdog thread takes gLock, which is released when this function returns.
            startHighWatchdog(generation);
        } else {
            gLevel = kLevelLow;
        }
        return;
    }

    // Coming down from high: write low. Switched on straight at low: the HAL's own torch is
    // already lit, so nothing is written.
    if (gHighApplied && writeNode(kLevelLow)) {
        gHighApplied = false;
    }
    gLevel = kLevelLow;
}
