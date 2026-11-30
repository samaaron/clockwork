// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2025 Sam Aaron
#include "ClockworkEngine.h"
#include "HeadlessDriver.h"
#include "smoothie_devices.h"
#include "clockwork_product.h"
#include "clockwork_sys.h"
#include "clockwork_client.h"
#include "clockwork_config.h"   // clockwork_log
// MIDI clock out is ClockworkClock's, not the scheduler's: each tick carries its
// own time to its sink, so it is present whatever this build decided about
// the timed queue (matching audio_processor.cpp).
#include "clock/MidiClockOut.h"
#include "DevicePolicy.h"
#include "AsioDriverCheck.h"
#include "smoothie_pipewire.h"
#include "audio_processor.h"
#include "lanes/lanes.h"
#include "lanes/lanes_internal.h"   // clockwork_egress_nrt_room: the control pass's room check
#include "core_state.h"             // the core's Egress
#include "ring/ring.h"                // ring_free_bytes
#include "audio_config.h"
#include "shared_memory.h"
#include "osc_debug.h"
#include "clock/clock_math.h"
#include "osc/OscReceivedElements.h"
#include "OscBuilder.h"
#include "osc/OscOutboundPacketStream.h"
#include "RingBufferWriter.h"
#include "IngressCallCtx.h"
#include "params/params.h"
#include "workers/thread_name.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <future>
#include <thread>
#ifdef __APPLE__
#include "MicPermission.h"
#endif

namespace {
// Name published to OS registries (PipeWire nodes, ALSA seq MIDI clients,
// macOS aggregate devices, Link peers). Written once in init() from
// cfg.appName before any device manager or MIDI subsystem exists, read-only
// after; consumers declare `extern "C" const char* clockwork_app_name()`.
std::string& publishedAppName() {
    static std::string name = CLOCKWORK_PRODUCT_NAME;
    return name;
}
}

extern "C" const char* clockwork_app_name() { return publishedAppName().c_str(); }

namespace {
// Whether the peer's reply ring has room for `need` bytes of answers. Answers
// reach it through the NRT egress ring, and the next pass's egress drain
// moves them across, so the frames still waiting there take room too. When
// the room is not there, both readers that can make it are asked to wake the
// pass: the peer's read (shm_peer_reply_room), and the egress drain taking
// frames bound elsewhere (clockwork_egress_nrt_want_room).
bool peerAnswerRoom(ClockworkCore* core, ShmPeerPlaneHeader* plane, uint32_t need) {
    if (shm_peer_reply_room(plane, need + clockwork_egress_nrt_pending(core))) return true;
    clockwork_egress_nrt_want_room(core);
    return shm_peer_reply_room(plane, need + clockwork_egress_nrt_pending(core));
}

using clockwork::device::sameDeviceName;

}

ClockworkEngine::ClockworkEngine()
    : mHeadlessDriver(std::make_unique<HeadlessDriver>()) {}

void ClockworkEngine::recordSwapPreferences(const std::string& deviceName,
                                             const std::string& inputDeviceName,
                                             double sampleRate,
                                             SwapOrigin origin) {
    if (!deviceName.empty() && sampleRate > 0) {
        // Cap against unbounded growth over long sessions of hot-plug churn. 32 is
        // well above any realistic device set; forgotten entries get re-probed
        // next time the device is chosen.
        static constexpr size_t kMaxDeviceRateMemoryEntries = 32;
        if (mDeviceRateMemory.size() >= kMaxDeviceRateMemoryEntries
            && mDeviceRateMemory.find(deviceName) == mDeviceRateMemory.end())
            mDeviceRateMemory.clear();
        mDeviceRateMemory[deviceName] = static_cast<int>(sampleRate);
    }

    // Everything below is user-intent state. Internal swaps (recovery
    // reopen, hotplug re-attach) record only the rate memory above — a
    // recovery landing on the system default must not become the
    // "preferred" device, and must not consume a pending driver intent.
    if (origin != SwapOrigin::User)
        return;

    // Track the user's long-lived preferred device for hot-plug re-attach; an
    // explicit deviceName means the caller picked it, so remember it even
    // across cycles where the device disappears. inputDeviceName ==
    // "__none__" means disable inputs, so clear the preferred input.
    if (!deviceName.empty()) {
        mPreferredOutputDevice  = deviceName;
        mPreferredOutputIsWords = false;
    }
    if (inputDeviceName == "__none__")
        mPreferredInputDevice.clear();
    else if (!inputDeviceName.empty())
        mPreferredInputDevice = inputDeviceName;

    // Per-driver memory: record the just-opened device under the driver it
    // actually opened on. switchDriver reads this to delegate driver-only
    // picks to an explicit-name switchDevice, closing the
    // alphabetical-first-auto-pick hazard.
    if (!deviceName.empty() && mDevices && mDevices->isOpen()) {
        const std::string drv = mDevices->driver();
        if (!drv.empty())
            mPreferredDeviceByDriver[drv] = deviceName;
        mIntendedDriver.clear();
    }
}

std::string ClockworkEngine::refuseUnknownDeviceName(
        const std::string& deviceName,
        const std::string& inputDeviceName) {
    if (!mDevices) return {};
    if (deviceName.empty() && inputDeviceName.empty()) return {};
    std::vector<std::string> visibleNames;
    for (auto& d : listDevices(false)) visibleNames.push_back(d.name);
    return clockwork::device::validateSwapDeviceNames(
        deviceName, inputDeviceName, visibleNames);
}

std::string ClockworkEngine::refuseUnpairableInput(
        const std::string& deviceName,
        const std::string& inputDeviceName) {
    // Only applies to "add an input while keeping the current output" swaps.
    if (!deviceName.empty()) return {};
    if (inputDeviceName.empty() || inputDeviceName == "__none__") return {};
    if (!mDevices) return {};
    const auto cur = mDevices->current();
    if (!cur) return {};
    if (sameDeviceName(inputDeviceName, cur->name)) return {};
    const auto traits = mDevices->traits(cur->driver, cur->name);
    if (traits.pairs) return {};
    std::string err = "can't add input '" + inputDeviceName
                    + "' — current output '" + cur->name + "' is "
                    + (traits.wireless ? "wireless, and " : "")
                    + "can't be paired with another device's input";
    log("[switchDevice] %s", err.c_str());
    return err;
}

namespace {
std::mutex g_defaultDriversMutex;
std::shared_ptr<const smoothie::DriverFactory> g_defaultDrivers;
} // namespace

void ClockworkEngine::setDefaultDrivers(std::shared_ptr<const smoothie::DriverFactory> drivers) {
    std::lock_guard<std::mutex> lock(g_defaultDriversMutex);
    g_defaultDrivers = std::move(drivers);
}

std::shared_ptr<const smoothie::DriverFactory> ClockworkEngine::driverFactory() const {
    if (mCurrentConfig.drivers) return mCurrentConfig.drivers;
    std::lock_guard<std::mutex> lock(g_defaultDriversMutex);
    return g_defaultDrivers;
}

std::unique_ptr<smoothie::DeviceSession> ClockworkEngine::makeDeviceSession() {
    // The device layer's own diagnostics (JUCE's logger) on the console:
    // JUCE keeps one logger per process, so its lines are no one engine's.
    smoothie::routeDeviceLog([](const std::string& line) {
        clockwork_log(nullptr, "%s", line.c_str());   // no-core: JUCE's logger is the process's
    });
    smoothie::DeviceSession::Options options;
    // What the device layer names in the OS after the app: a CoreAudio
    // aggregate device pairing an output with an input, a PipeWire node.
    options.clientName = publishedAppName();
    // Device changes come to the engine, on whatever thread the OS reports
    // them, as a note for the device lane: nothing below acts on one itself.
    options.onChange = [this](smoothie::DeviceChange change) {
        devicesChanged(change == smoothie::DeviceChange::list          ? kListChanged
                     : change == smoothie::DeviceChange::systemDefault ? kDefaultChanged
                                                                       : kOpenDeviceChanged);
    };
    auto drivers = driverFactory();
#if defined(__linux__) && defined(CLOCKWORK_PIPEWIRE)
    // The platform's drivers and the PipeWire one beside them.
    if (!drivers) drivers = platformDriversWithPipeWire(clockwork_app_name());
#endif
    return std::make_unique<smoothie::DeviceSession>(std::move(options), drivers);
}

std::string ClockworkEngine::defaultOrFirst(const std::string& driver, bool input) const {
    const auto names = mDevices->deviceNames(driver, input);
    const std::string def = mDevices->defaultDevice(driver, input);
    for (const auto& n : names)
        if (n == def) return def;
    return names.empty() ? std::string() : names.front();
}

smoothie::DeviceRequest ClockworkEngine::defaultsRequest(int ins, int outs, std::string driver) const {
    if (driver.empty()) driver = mDevices->driver();
    auto listsAny = [this](const std::string& d) {
        return !mDevices->deviceNames(d, false).empty() || !mDevices->deviceNames(d, true).empty();
    };
    if (!listsAny(driver))
        for (const auto& d : mDevices->drivers())
            if (listsAny(d)) { driver = d; break; }
    smoothie::DeviceRequest request;
    request.driver = driver;
    request.output = defaultOrFirst(driver, false);
    request.input  = ins != 0 ? defaultOrFirst(driver, true) : std::string();
    request.outputChannels = outs;
    request.inputChannels  = request.input.empty() ? 0 : ins;
    return request;
}

std::string ClockworkEngine::openDefaults(int ins, int outs, std::string driver) {
    return mDevices->open(defaultsRequest(ins, outs, std::move(driver)));
}

std::string ClockworkEngine::probeDriverTypeName(
        const clockwork::device::SwapScope& scope) const {
    if (scope.crossDriver) return scope.targetDriver;
    return mDevices ? mDevices->driver() : std::string();
}

int ClockworkEngine::probeDeviceChannelCount(const std::string& name,
                                              bool isInput,
                                              const std::string& typeName) {
    if (name.empty() || name == "__none__") return -1;
    if (!mDevices) return -1;

    // The currently open device answers from its live handle: authoritative
    // and free. Its cache entry is never probed (listDevices must not
    // create a device that is already open), and creating a second instance
    // below can fail or disturb the live one on some drivers.
    if (const auto cur = mDevices->current()) {
        if (sameDeviceName(cur->name, name)
            && (typeName.empty() || cur->driver == typeName)) {
            const int n = isInput ? cur->inputs : cur->outputs;
            if (n > 0) return n;
        }
    }

    // Use the cached device list: a probe below costs a full driver init
    // (~0.7 s on ASIO, worse for registered-but-unplugged hardware).
    //
    // ONLY when typeName is known — one device name has different counts under
    // different drivers (a MOTU is 2-in on ASIO, 24-in on WASAPI) — and ONLY
    // when the count was genuinely probed, since unprobed entries carry
    // placeholders good enough for a list but not for a swap decision.
    if (!typeName.empty()) {
        for (const auto& dev : listDevices(false)) {
            if (dev.typeName != typeName) continue;
            if (!sameDeviceName(dev.name, name)) continue;
            if (!(isInput ? dev.inChannelsProbed : dev.outChannelsProbed)) continue;
            const int n = isInput ? dev.maxInputChannels : dev.maxOutputChannels;
            if (n > 0) return n;
        }
    }

    for (const auto& driver : mDevices->drivers()) {
        for (const auto& n : mDevices->deviceNames(driver, isInput)) {
            if (!sameDeviceName(n, name)) continue;
            if (const auto probe = mDevices->probe(driver, n, isInput))
                return isInput ? probe->inputChannels : probe->outputChannels;
        }
    }
    return -1;
}

std::vector<double> ClockworkEngine::probeDeviceSampleRates(
        const std::string& name, bool isInput) {
    // Serialise session access against swaps/recovery — the scan below
    // changes each driver's lists, which listDevices() readers iterate. Same
    // gate discipline as listDevices().
    std::lock_guard<std::recursive_timed_mutex> gate(mSwapMutex);
    if (name.empty() || !mDevices) return {};
    for (const auto& driver : mDevices->drivers()) {
        mDevices->scan(driver);
        for (const auto& n : mDevices->deviceNames(driver, isInput)) {
            if (!sameDeviceName(n, name)) continue;
            const auto probe = mDevices->probe(driver, n, isInput);
            return probe ? probe->sampleRates : std::vector<double>{};
        }
    }
    return {};
}


#if defined(__linux__) && defined(CLOCKWORK_PIPEWIRE)
// Prefer the native PipeWire driver whenever the daemon exposes devices:
// friendly names, follows the system default, and needs neither
// pipewire-alsa nor pipewire-jack.
static void preferPipeWireDriverIfAvailable(smoothie::DeviceSession& devices) {
    if (!devices.hasDriver("PipeWire")) return;
    devices.scan("PipeWire");
    if (!devices.deviceNames("PipeWire", false).empty())
        devices.selectDriver("PipeWire");
}
#endif

void ClockworkEngine::setEngineState(EngineState state, const std::string& reason) {
    if (state == EngineState::Error) {
        // Kept for a client that registers later: an error's reason is the
        // one thing it needs, and the transition has gone by.
        std::lock_guard<std::mutex> lock(mErrorReasonMutex);
        mErrorReason = reason;
    }
    EngineState prev = mEngineState.exchange(state);
    if (prev == state) return;  // no transition

    const char* stateStr = engineStateToString(state);
    log("[engine] state: %s -> %s (%s)",
                   engineStateToString(prev), stateStr,
                   reason.empty() ? "-" : reason.c_str());

    // /clockwork/setup is not sent with a state change: rebuild_dsp sends it
    // as the new instance's first message on its ring, ahead of anything
    // the instance answers.
    mEgress.sendStateChange(stateStr, reason.c_str());
}

uint32_t ClockworkEngine::generation() const {
    return mEgress.generationNow();
}

void ClockworkEngine::snapshotStateTo(uint32_t token) {
    // Statechange only: lifecycle state is idempotent display state, safe to
    // replay to a late registrant. /clockwork/setup is deliberately NOT
    // replayed — it is an EVENT ("the DSP was rebuilt; reset what you were
    // tracking") and a replay would make the client reinit with nothing
    // rebuilt. Late joiners query config instead (devices/report, shm metrics).
    //
    // An error replays with its reason rather than "snapshot": a client that
    // arrives after the transition has no other way to learn why.
    const EngineState state = mEngineState.load();
    if (state == EngineState::Error) {
        std::lock_guard<std::mutex> lock(mErrorReasonMutex);
        mEgress.sendStateChangeTo(token, engineStateToString(state), mErrorReason.c_str());
    } else {
        mEgress.sendStateChangeTo(token, engineStateToString(state), "snapshot");
    }
    // Send /clockwork/audio/source last, so a client that has received it has
    // the whole snapshot. Hold mAudioSourceReportMutex, the lock
    // reportAudioSource() takes, so a source change broadcast at the same time
    // reaches this client after the snapshot, not before it.
    std::lock_guard<std::mutex> lock(mAudioSourceReportMutex);
    mEgress.sendAudioSourceTo(token, audioSourceName());
}

ClockworkEngine::~ClockworkEngine() {
    // A destructor that throws ends the process: shutdown's failures are
    // logged and swallowed.
    try {
        shutdown();
    } catch (const std::exception& e) {
        log("[engine] shutdown threw in the destructor: %s", e.what());
    } catch (...) {
        log("[engine] shutdown threw in the destructor");
    }
}


void ClockworkEngine::log(const char* fmt, ...) const {
    va_list args;
    va_start(args, fmt);
    clockwork_log_va(mCore, fmt, args);
    va_end(args);
}

void ClockworkEngine::init(const Config& cfg) {
    if (mRunning.load()) return;
    // The platform services the devices depend on, started from the thread
    // that boots the engine (smoothie_worklet.h).
    smoothie::startPlatform();
    // This engine's core, first: what the processor boots, every driver
    // ticks and the boot's log is held by. A core the host passed is the
    // engine's from here, closed at shutdown whatever follows, and is laid
    // out from the profile the host gave it (clockwork_set_profile). Its
    // state now, not at the first build: the engine gives it its segment
    // and publishes its clocks into it before that build.
    if (!mCore) {
        mCore = cfg.core;
        if (!mCore) {
            ClockworkStatus st = CLOCKWORK_OK;
            mCore = clockwork_core_new(&st);
            if (!mCore)
                throw std::runtime_error(st == CLOCKWORK_E_PERM
                    ? "another engine in this process holds the core"
                    : "the engine's core could not be made");
        }
    }
    if (!clockwork::make_state(mCore))
        throw std::runtime_error("the engine's core state could not be made");
    if (mTransport) mTransport->bindCore(mCore);

    // The guest's config goes to it in a region of GUEST_CONFIG_SIZE bytes, its
    // NUL included. One that does not fit is refused here, before anything is
    // built, as the web side refuses it (writeGuestConfigToMemory): cut short
    // instead, it would boot a guest on a line sliced mid-value — the silent
    // misconfiguration the text block exists to rule out.
    if (cfg.guestConfig.size() + 1 > GUEST_CONFIG_SIZE) {
        throw std::runtime_error(
            "guest config is " + std::to_string(cfg.guestConfig.size() + 1)
            + " bytes with its NUL, but its region holds " + std::to_string(GUEST_CONFIG_SIZE)
            + ": raise GUEST_CONFIG_SIZE (shared_memory.h) or send less");
    }

    // Nothing logged during boot is lost: lines land on the core's debug
    // ring the moment init_memory has built it (see clockwork_log). The
    // guard covers every way out of here, including a throw before the ring
    // exists.
    clockwork_log_hold(mCore);
    struct ReleaseLog {
        explicit ReleaseLog(ClockworkCore* c) : core(c) {}
        ~ReleaseLog() { clockwork_log_release(core); }
        ReleaseLog(const ReleaseLog&) = delete;
        ReleaseLog& operator=(const ReleaseLog&) = delete;
        ClockworkCore* const core;
    } releaseLog(mCore);
    setEngineState(EngineState::Booting, "init");

    if (!cfg.appName.empty())
        publishedAppName() = cfg.appName;

    // Config::manualAudioPump implies headless: with it set, the caller renders
    // every block, so don't open a device. Opening one changes the machine's
    // output settings under every other app using it.
    const bool headless = cfg.headless || cfg.manualAudioPump;
    mHeadless = headless;
    mClockworkClock.setFreewheelClock(cfg.freewheelClock, cfg.freewheelOriginNtp);
    mCurrentConfig = cfg;
    mCurrentConfig.headless = headless;
    // mBootInputChannels may be kAutoChannelCount (-1) here — resolved to a
    // concrete count when enableInputChannels() is eventually called.
    mBootInputChannels = cfg.numInputChannels;

    // Seed the pre-wireless rate from the boot config, so a user who boots
    // straight into a wireless default still has a rate to restore later.
    // Without it the first non-wireless switch has mPreWirelessRate=0 and the
    // AirPlay-negotiated 44.1 kHz sticks onto the new device.
    mPreWirelessRate = cfg.sampleRate;

    // Seed the preferred output from -H / sound_card_name so a boot with the
    // device absent still remembers the user's intent — the device-list
    // listener auto-switches to it when it reappears. "__system__" means
    // follow the macOS default; leave the preferred empty.
    if (!cfg.hardwareDevice.empty() && cfg.hardwareDevice != "__system__") {
        mPreferredOutputDevice  = cfg.hardwareDevice;
        mPreferredOutputIsWords = true;   // until boot or a device list finds it
    }
    // -H's input name, remembered so boot pairing and hotplug both honour it.
    // ONLY when inputs are enabled: with -i 0, or the macOS mic-permission
    // guard's zeroing, a seeded preference lets decideHotplugAction reopen the
    // very stream the disable exists to avoid.
    if (cfg.numInputChannels != 0
        && !cfg.inputDevice.empty() && cfg.inputDevice != "__none__")
        mPreferredInputDevice = cfg.inputDevice;

    // The device lane opens boot's device, as it opens every other.
    if (!headless) runOnDeviceLane([this, &cfg] { initAudioDevice(cfg); });
    initEngine(cfg);
}

// Boot half 1: open the audio device. Device-side only — driver selection, the
// -H named open, the default open with its wireless-avoiding fallback, input
// pairing, aggregate promotion, rate/buffer negotiation. No DSP, no rings, so
// initEngine can assume whatever device (or none) this settled on.
void ClockworkEngine::initAudioDevice(const Config& cfg) {
#ifdef __APPLE__
    // Mic-permission diagnostics, once per boot, on the log like the rest of
    // device setup: essential for triaging "live_audio is silent" reports.
    MicPermission::logDiagnostics(mCore);
#endif

    // Map -1 (auto/max) to a large request count: the device opens all the
    // channels it has up to it, and the callback reads the real count back.
    auto resolveReq = [](int n) -> int {
        return n < 0 ? kRequestMaxChannels : n;
    };
    int reqIn  = resolveReq(cfg.numInputChannels);
    int reqOut = resolveReq(cfg.numOutputChannels);

    mDevices = makeDeviceSession();
#if defined(__linux__) || defined(_WIN32)
    // Every platform-specific piece of bring-up below is skipped when the
    // drivers are a factory's — injected (fake) drivers must not touch real
    // PipeWire or DirectSound state. macOS has no such step: CoreAudio needs
    // nothing of the engine before a device opens.
    const bool platformSetup = !driverFactory();
#endif

    {
        std::string drivers;
        for (const auto& d : mDevices->drivers())
            drivers += " [" + d + "]";
        log("[device-setup] available drivers:%s", drivers.c_str());
    }

#if defined(__linux__) && defined(CLOCKWORK_PIPEWIRE)
    if (platformSetup) {
        preferPipeWireDriverIfAvailable(*mDevices);
        if (mDevices->driver() == "PipeWire")
            mBootDriver = "PipeWire";
    }
#endif

#ifdef _WIN32
    // Default to WASAPI shared mode ("Windows Audio") on Windows when no
    // driver preference is supplied, DirectSound only if WASAPI is absent.
    // DirectSound runs its input and output as two streams whose clocks
    // skew against each other, which puts audible discontinuities into
    // duplex output at its 2560-frame buffer; WASAPI shared mode on the
    // same device plays as cleanly as the OS does. A --audio-driver
    // request overrides this below.
    if (platformSetup) {
        for (const char* preferred : { "Windows Audio", "DirectSound" }) {
            if (mDevices->selectDriver(preferred)) {
                mBootDriver = preferred;
                break;
            }
        }
    }
#endif

    // Honour --audio-driver, so the engine opens on the saved preference rather
    // than booting the platform default and being cold-swapped after the
    // handshake. Resolution is resolveBootDriver: exact type name, then unique
    // case-insensitive. ASIO IS REFUSED WITHOUT A -H DEVICE — it has no default
    // device and probing one can hang in IASIO::init. An unresolvable name keeps
    // the platform default with a warning.
    //
    // The platform's own choice is kept so a requested driver that opens nothing
    // can fall back to it rather than leaving the engine deaf.
    const std::string platformDefaultDriver = mBootDriver;
    bool bootDriverRequested = false;
    if (!cfg.audioDriver.empty()) {
        const bool hasDeviceRequest = !cfg.hardwareDevice.empty()
                                   && cfg.hardwareDevice != "__system__";
        auto choice = clockwork::device::resolveBootDriver(
            cfg.audioDriver, mDevices->drivers(), hasDeviceRequest);
        if (!choice.warning.empty()) {
            log("[device-setup] %s", choice.warning.c_str());
        }
        if (!choice.driver.empty()) {
            mDevices->selectDriver(choice.driver);
            mBootDriver = choice.driver;
            bootDriverRequested = true;
            log("[device-setup] boot driver: '%s'",
                           choice.driver.c_str());
        }
    }

    // Decide what boot opens before opening anything, and open it once:
    // every open is audible (a click, a gap in whatever else plays through
    // the device, on CoreAudio an aggregate created and torn down). The
    // output is -H's device, else the default (a wired one in place of a
    // wireless default); the input is the user's when it can pair with that
    // output, else the default input when inputs are wanted and -H named
    // none; the rate and buffer are the session's. Whatever fails to open
    // is dropped a part at a time: the input, then -H's device, then the
    // default's input, then the driver.

    // The session's rate and buffer, on whatever request boot makes. Auto
    // buffer: the smallest the device offers from 128 up — asked for as 128,
    // which is that whenever offered (the rare device without it is put
    // right once open, below). The block size follows the hardware buffer on
    // native (chooseBlockSize), so any size works; below 128 mostly adds
    // callback overhead without a latency win. DirectSound keeps its own.
    constexpr int kAutoBufferFloor = 128;
    auto atSessionRate = [&](smoothie::DeviceRequest request) {
        const std::string driver = request.driver.empty() ? mDevices->driver() : request.driver;
        if (cfg.sampleRate > 0) request.sampleRate = cfg.sampleRate;
        if (cfg.bufferSize > 0)             request.bufferFrames = cfg.bufferSize;
        else if (driver != "DirectSound")   request.bufferFrames = kAutoBufferFloor;
        return request;
    };

    // The input the user chose, when its driver can play it with `output`:
    // the output itself (one duplex device: no aggregate, and no transient
    // default input for the GUI to correct with a cold swap), or another
    // that pairs with it (not one its driver won't — a wireless one on
    // CoreAudio: tried, it is refused with the output already closed).
    // Scoped to `driver`: Windows lists the same hardware under each driver
    // with a different name, so a choice saved under another driver is not
    // tried here (scopeInputsToDriver). Resolution is exact-or-"(N)": with
    // "USB Audio Device" and "USB Audio Device (2)" both attached, opening
    // box 2 never swallows box 1's input. "" when it can't be.
    auto chosenInputFor = [&](const std::string& driver, const std::string& output) -> std::string {
        if (cfg.numInputChannels == 0 || mPreferredInputDevice.empty()) return {};
        const bool outputPairs = mDevices->traits(driver, output).pairs;
        std::vector<std::string> inputs;
        for (const auto& name : mDevices->deviceNames(driver, true))
            if (sameDeviceName(name, output)
                || (outputPairs && mDevices->traits(driver, name).pairs))
                inputs.push_back(name);
        return clockwork::device::chooseBootInputDevice(mPreferredInputDevice, {}, inputs);
    };

    // Open `request`, and when its input won't open, its output alone: a
    // bad input never costs the output.
    auto openGivingWayOnInput = [&](smoothie::DeviceRequest request) {
        std::string err = mDevices->open(request);
        if (!err.empty() && !request.input.empty()) {
            log("[device-setup] '%s' with input '%s' failed (%s) — "
                    "opening the output alone",
                    request.output.c_str(), request.input.c_str(), err.c_str());
            request.input.clear();
            request.inputChannels = 0;
            err = mDevices->open(request);
        }
        return err;
    };

    // -H "__system__" is the GUI sentinel for "follow macOS default".
    // Skip fuzzy-match and go straight to the default devices.
    std::string initError;
    bool openedByHardwareFlag = false;

    if (!cfg.hardwareDevice.empty() && cfg.hardwareDevice != "__system__") {
        struct DevEntry { std::string combined, typeName, devName; };
        std::vector<DevEntry> entries;

        for (const auto& driver : mDevices->drivers()) {
            mDevices->scan(driver);
            for (const auto& name : mDevices->deviceNames(driver, false)) {
                DevEntry e;
                e.typeName = driver;
                e.devName  = name;
                e.combined = e.typeName + " : " + e.devName;
                entries.push_back(e);
            }
        }

#ifdef __APPLE__
        // Filter wireless (AirPlay/Bluetooth) from fuzzy-match candidates.
        // These can't be opened via HAL — the route is only warmed up when
        // the device becomes the macOS system default via System Settings.
        {
            auto allDevs = listDevices();
            std::set<std::string> wirelessNames;
            for (auto& d : allDevs)
                if (d.wireless) wirelessNames.insert(d.name);

            entries.erase(std::remove_if(entries.begin(), entries.end(),
                [&wirelessNames](const DevEntry& e) {
                    for (auto& w : wirelessNames)
                        if (sameDeviceName(e.devName, w)) return true;
                    return false;
                }), entries.end());
        }
#endif

        // Resolve the requested device SCOPED to the requested driver. An unscoped
        // match resolves by shortest combined name, landing a bare device name on
        // whichever driver has the shortest NAME rather than the one the user
        // chose (resolveBootHardwareMatch).
        std::vector<std::pair<std::string, std::string>> deviceTable;
        for (auto& e : entries)
            deviceTable.emplace_back(e.typeName, e.devName);
        std::string matched = clockwork::device::resolveBootHardwareMatch(
            cfg.hardwareDevice,
            bootDriverRequested ? mBootDriver : std::string(),
            deviceTable);
        if (matched.empty()) {
            log(
                    "[device-setup] WARNING: requested output device '%s' not found. "
                    "Falling back to system default. Available outputs:",
                    cfg.hardwareDevice.c_str());
            for (auto& e : entries)
                log("    %s", e.combined.c_str());
        } else {
            for (auto& e : entries) {
                if (e.combined != matched) continue;
                // What -H's words found is the device, by its name.
                mPreferredOutputDevice  = e.devName;
                mPreferredOutputIsWords = false;

                smoothie::DeviceRequest request;
                request.driver = e.typeName;   // the driver from here on, opened or not
                request.output = e.devName;
                request.outputChannels = reqOut;
                // No input but the user's: an output with inputs enabled
                // activates none of its own accord.
                request.input = chosenInputFor(e.typeName, e.devName);
                request.inputChannels = request.input.empty() ? 0 : reqIn;
                initError = openGivingWayOnInput(atSessionRate(request));

                if (!initError.empty()) {
                    log("[device-setup] -H '%s' matched '%s' but failed: %s",
                            cfg.hardwareDevice.c_str(), e.combined.c_str(),
                            initError.c_str());
                } else {
                    log("  -H '%s' -> %s",
                            cfg.hardwareDevice.c_str(), e.combined.c_str());
                    mDeviceMode = e.devName;
                    mBootDriver = e.typeName;
                    openedByHardwareFlag = true;
                }
                break;
            }
        }
    }

    if (!openedByHardwareFlag) {
        // The default output, with the user's input or else the default one
        // when inputs are wanted: the driver pairs the two (CoreAudio on an
        // aggregate device of them).
        //
        // NEVER OPEN A WIRELESS DEFAULT (AirPlay, Bluetooth) at boot on
        // macOS: opening wireless and then moving to a wired device for the
        // aggregate a microphone needs halts CoreAudio's IOProc for ~15 s.
        // Pick a wired output up front.
        std::string bootFallback;
#ifdef __APPLE__
        if (const SystemDefaultOutput def = systemDefaultOutput();
            def.wireless && !def.name.empty()) {
            std::vector<std::string> names;
            std::vector<bool> wirelessFlags;
            for (auto& d : listDevices()) {
                names.push_back(d.name);
                wirelessFlags.push_back(d.wireless);
            }
            bootFallback = clockwork::device::selectBootOutputDevice(
                def.name, def.wireless, names, wirelessFlags);
            if (!bootFallback.empty()) {
                log("[device-setup] boot: default '%s' "
                        "is wireless; using non-wireless fallback '%s'",
                        def.name.c_str(), bootFallback.c_str());
            } else {
                log("[device-setup] boot: default '%s' "
                        "is wireless and no non-wireless fallback "
                        "available — opening wireless default may "
                        "silence audio for ~15 s during boot handshake",
                        def.name.c_str());
            }
        }

#endif
        smoothie::DeviceRequest request = defaultsRequest(reqIn, reqOut);
        if (!bootFallback.empty()) request.output = bootFallback;
        if (!request.output.empty() && reqIn != 0) {
            if (const std::string chosen = chosenInputFor(request.driver, request.output);
                !chosen.empty())
                request.input = chosen;
        }
        initError = openGivingWayOnInput(atSessionRate(request));
        if (initError.empty() && !bootFallback.empty()) mDeviceMode = bootFallback;
        if (!initError.empty()) {
            log("[device-setup] init with 0 in / %d out failed: %s",
                    reqOut, initError.c_str());
            initError = mDevices->open(atSessionRate(defaultsRequest(0, 2)));
        }
        if (!initError.empty()) {
            log("[device-setup] all init attempts failed: %s",
                    initError.c_str());
        }
    }

    // A requested driver can open nothing — exclusive-mode WASAPI refuses a
    // device another process holds, an ASIO box may be unplugged — and the
    // engine would come up headless with nothing to recover it. Fall back to the
    // platform's driver and run the ladder again. mBootDriver points at what was
    // actually opened; the GUI still shows the saved choice.
    if (!mDevices->isOpen()
        && bootDriverRequested
        && !platformDefaultDriver.empty()
        && platformDefaultDriver != mBootDriver) {
        log("[device-setup] requested driver '%s' opened no device "
                "— falling back to '%s'",
                mBootDriver.c_str(), platformDefaultDriver.c_str());
        mDevices->selectDriver(platformDefaultDriver);
        std::string fbErr = openGivingWayOnInput(atSessionRate(defaultsRequest(reqIn, reqOut)));
        if (!fbErr.empty())
            fbErr = mDevices->open(atSessionRate(defaultsRequest(0, 2)));
        if (fbErr.empty()) {
            mBootDriver = platformDefaultDriver;
            initError.clear();
            const auto opened = mDevices->current();
            log("[device-setup] fallback opened '%s' on '%s'",
                    opened ? opened->name.c_str() : "",
                    platformDefaultDriver.c_str());
        } else {
            log("[device-setup] fallback to '%s' also failed: %s",
                    platformDefaultDriver.c_str(), fbErr.c_str());
        }
    }

    if (const auto settled = mDevices->settled()) {
        if (!settled->input.empty() && settled->inputChannels > 0
            && sameDeviceName(settled->input, mPreferredInputDevice))
            mLastInputDeviceName = settled->input;
        // The session's rate, when the device offers it (a paired device
        // offers the rates both its devices share).
        if (cfg.sampleRate > 0 && static_cast<int>(settled->sampleRate) != cfg.sampleRate)
            log("[device-setup] requested sr %d not supported, "
                    "keeping %.0f", cfg.sampleRate, settled->sampleRate);
        // The rare device that has no 128-frame buffer opened at its
        // default: the smallest it offers from 128 up, once.
        const auto open = mDevices->current();
        if (open && cfg.bufferSize <= 0 && settled->driver != "DirectSound") {
            int best = 0;
            for (int size : open->bufferSizes)
                if (size >= kAutoBufferFloor && size <= clockwork::kMaxBlockSize) {
                    best = size;
                    break;   // sizes are sorted ascending
                }
            if (best > 0 && best != settled->bufferFrames) {
                smoothie::DeviceRequest request = *settled;
                request.bufferFrames = best;
                if (const auto err = mDevices->open(request); !err.empty()) {
                    log("[device-setup] reopening at a %d-frame buffer failed: %s "
                            "— back to its default", best, err.c_str());
                    mDevices->open(*settled);
                }
            }
        }
    }

    // Read what the device actually settled on and override config to match —
    // INCLUDING bufferSize: every pre-first-swap consumer (headless driver
    // configure, SwapResult.bufferSize, state events) reads the config, and
    // must see the real value, not the requested one.
    if (const auto dev = mDevices->current()) {
        mCurrentConfig.sampleRate        = static_cast<int>(dev->sampleRate);
        mCurrentConfig.bufferSize        = dev->bufferFrames;
        mCurrentConfig.numOutputChannels = dev->outputs;
        mCurrentConfig.numInputChannels  = dev->inputs;
    } else {
        log("[engine] warning: no audio device available");
    }
}

// Boot half 2: bring up the engine around whatever initAudioDevice
// settled on (or headless). Shared memory, the DSP instance, ClockworkClock
// + SHM binding, reader drains (registered here, where the ring pointers
// exist, before the reader threads start), transports, subsystem routes,
// workers, the audio source, and finally the watchdog.
void ClockworkEngine::initEngine(const Config& cfg) {
    // Resolve any remaining auto-max sentinels to concrete counts before the
    // DSP instance is built. This covers headless mode and any path where the
    // device failed to open (readback block above didn't run).
    if (mCurrentConfig.numOutputChannels < 0) mCurrentConfig.numOutputChannels = 2;
    if (mCurrentConfig.numInputChannels  < 0) mCurrentConfig.numInputChannels  = 0;

    ClockworkConfig& setup = *clockwork::config_of(mCore);

    // -- Create shared memory (owned by engine, survives cold swaps) --------
    // Anonymous: nothing is named, nothing is cleaned up. Readers get it from
    // the host's attach endpoint (shm_attach.hpp) via shmReaderHandle(); the
    // command segment, with the peer plane and the lanes, only when the host
    // asked for the plane (docs/SEGMENTS.md).
    if (cfg.shmSegment) {
        try {
            mShmemCreator = std::make_unique<shm_segment_creator>(clockwork::layout_of(mCore));
            // Point the engine's whole shared_memory.h arena at the published
            // segment: rings, control, metrics, node-tree, scope and taps all
            // live there, observable cross-process for free.
            setup.segment = mShmemCreator->get_base();
            if (cfg.shmCommands)
                mCommandCreator = std::make_unique<shm_command_segment_creator>(cfg.assetsBytes, cfg.returnsBytes);
        } catch (const std::exception& e) {
            log("[engine] shared memory creation failed: %s", e.what());
            mCommandCreator.reset();
            mShmemCreator.reset();
            setup.segment = nullptr;
        }
    } else {
        setup.segment = nullptr;
    }

    // -- Build the DSP instance --------------------------------------------
    // cfg.blockSize wins; otherwise match the device's callback buffer only when
    // it is SMALLER than the default (chooseBlockSize). NEVER RAISE ABOVE
    // kDefaultBlockSize — matching upward coarsens the control rate, so larger
    // buffers keep the default block and the decoupling machinery spans the
    // difference. Clamped to [32, kMaxBlockSize]. WASM has no knob: its block is
    // the 128-sample render quantum.
    int chosenBufLen = cfg.blockSize;
    if (chosenBufLen <= 0) {
        int hwBuf = 0;
        if (mDevices) {
            if (const auto dev = mDevices->current())
                hwBuf = dev->bufferFrames;
        } else {
            hwBuf = mCurrentConfig.bufferSize;  // headless: the manual pump size
        }
        chosenBufLen = clockwork::device::chooseBlockSize(
            hwBuf, clockwork::kDefaultBlockSize, 32,
            clockwork::kDefaultBlockSize);
    }
    log("[engine] DSP block size = %d samples", chosenBufLen);

    // The arena is the public segment when one exists, so the whole
    // shared_memory.h blob lives cross-process; else the core's own
    // (clockwork_local_arena). init_memory() resolves the same base from the
    // core's config, so both agree.
    uint8_t* arena = setup.segment ? setup.segment : clockwork_local_arena(mCore);

    // The guest's config block: whatever the host put in Config::guestConfig,
    // carried as opaque bytes with its terminating NUL so a guest that reads
    // text finds the end. Nothing here interprets it.
    //
    // Clockwork's own geometry is NOT in it — rate, block size and channel
    // counts go to initialiseDsp as arguments, because they are what the
    // device opened rather than what the guest asked for.
    const std::string& guestText  = cfg.guestConfig;
    const uint32_t     guestBytes = static_cast<uint32_t>(guestText.size() + 1);

    // The guest's working memory: clockwork reserves it from its fast tier,
    // sized to what the guest asks (DspInfo::memory_bytes_wanted and
    // dsp_memory_bytes), and keeps it across cold swaps. Nothing to pass.
    uint8_t* guestMemory      = nullptr;
    uint32_t guestMemoryBytes = 0u;

    // The bulk lanes. A client writes a sample into the assets area and sends a short
    // message saying where; a guest writes a rendered blob into the returns area and
    // does the same.
    //
    // THE SEGMENT PUBLISHES THESE, IT DOES NOT CREATE THEM, which is how the
    // rest of the layout works: shared_memory is the public segment when there
    // is one and the core's own arena when there is not, so
    // metrics, the taps and the node-tree window are there either way. An
    // engine embedded with no command transport still has a client — the host
    // application, in this process, reading in place — and a plugin's GUI
    // reads what the guest publishes through the returns area.
    // Sized by the host's config, like the segment's lanes; untouched here,
    // so the pages cost nothing until a client writes them.
    // The lanes live in the command segment when there is one — the peer
    // writes the assets area in place — and in this process otherwise.
    const auto laneGeom = detail_shm_segment::shm_lane_geometry::of(mCurrentConfig.assetsBytes, mCurrentConfig.returnsBytes);
    if (!mCommandCreator
        && (!mGuestLanes || mGuestLanesAssetsBytes != laneGeom.assets_size
                         || mGuestLanesReturnsBytes != laneGeom.returns_size)) {
        mGuestLanes.reset(new (std::nothrow) uint8_t[laneGeom.assets_size + laneGeom.returns_size]);   // NOLINT(cppcoreguidelines-owning-memory): nothrow new into the unique_ptr; make_unique cannot be nothrow
        mGuestLanesAssetsBytes  = mGuestLanes ? laneGeom.assets_size  : 0;
        mGuestLanesReturnsBytes = mGuestLanes ? laneGeom.returns_size : 0;
    }
    uint8_t* guestAssets      = mCommandCreator ? mCommandCreator->get_assets()
                                                : mGuestLanes.get();
    uint32_t guestAssetsBytes = mCommandCreator
        ? static_cast<uint32_t>(mCommandCreator->get_assets_size())
        : static_cast<uint32_t>(mGuestLanesAssetsBytes);
    mGuestAssets      = guestAssets;
    mGuestAssetsBytes = guestAssetsBytes;
    uint8_t* guestReturns      = mCommandCreator ? mCommandCreator->get_returns()
                                                 : (mGuestLanes ? mGuestLanes.get() + mGuestLanesAssetsBytes
                                                                : nullptr);
    uint32_t guestReturnsBytes = mCommandCreator
        ? static_cast<uint32_t>(mCommandCreator->get_returns_size())
        : static_cast<uint32_t>(mGuestLanesReturnsBytes);
    mGuestReturns      = guestReturns;
    mGuestReturnsBytes = guestReturnsBytes;
    // Where the arena's table says the lanes are: the command segment's
    // offsets, which every reader of the arena can see and only the peer
    // can reach; else this process's addresses (the guest build writes them).
    setup.lanes_space = mCommandCreator ? CLOCKWORK_SPACE_COMMAND_SEGMENT : CLOCKWORK_SPACE_UNKNOWN;
    setup.assets_at   = mCommandCreator ? mCommandCreator->assets_offset()  : 0;
    setup.returns_at  = mCommandCreator ? mCommandCreator->returns_offset() : 0;

    // The guest's memory is sized by the engine itself, every build, from
    // what the guest declares (dsp_memory_bytes, dsp_memory_bulk_bytes) and
    // the profile's defaults, with the host's floor under the bulk span.
    setup.guest_bulk_bytes = cfg.guestBulkBytes;
    // The host's lanes above the device, laid out with the memory.
    clockwork_reserve_lanes(mCore, cfg.reservedLanes);
    // The generation the host's last engine opened, which this one goes on from.
    if (cfg.carriedGeneration) clockwork_carry_generation(mCore, cfg.carriedGeneration);

    mProcessor.setCore(mCore);
    mEgress.setCore(mCore);

    // The engine's clock and its Link audio are its core's: published before
    // boot, so the processor binds the clock to the arena as it enters
    // service (audio_processor.cpp, clock_enter_service), in the one order
    // every target shares.
    if (clockwork::CoreClock* cc = clockwork::core_clock(mCore)) {
        cc->clock.store(&mClockworkClock, std::memory_order_release);
        cc->link_audio.store(&mLinkAudio, std::memory_order_release);
    }
    mProcessor.initialiseDsp(
        arena,
        mCurrentConfig.sampleRate,
        mCurrentConfig.numOutputChannels,
        mCurrentConfig.numInputChannels,
        guestText.c_str(),
        guestBytes,
        guestMemory,
        guestMemoryBytes,
        chosenBufLen,
        guestAssets,
        guestAssetsBytes,
        guestReturns,
        guestReturnsBytes
    );
    // The host's late limit, on the core the boot has just given its state.
    clockwork_set_timed_event_late_limit_ms(mCore, static_cast<uint32_t>(std::max(0, mCurrentConfig.schedulerLateLimitMs)));
    // Seed the session tempo before any consumer can read the clock and before the
    // tempo-changed callback is installed, so the engine opens at the embedder's
    // tempo with no notify and no transient.
    //
    // A later /clockwork/clock/tempo/set would mirror bpm immediately but
    // re-anchor beat_origin on Link's thread async, leaving a window where the two
    // disagree.
    if (cfg.defaultBpm != clockwork::kDefaultBpm)
        mClockworkClock.setBpm(cfg.defaultBpm);

    // The arena is populated by init_memory() (run synchronously inside
    // initialiseDsp). Publish the segment — store MAGIC last — so a
    // cross-process reader that observes MAGIC sees fully-initialised regions
    // (e.g. node-tree 0xFF empty markers), never the half-zeroed boot state.
    if (mShmemCreator)
        mShmemCreator->publish();

    // The engine's own client handle over the arena, opened once, here: the
    // gateway thread below and any caller's ingest both use it, so opening
    // it lazily from whichever came first would race.
    openClient();

    // Publish the peer command plane only when enabled: the gateway task below
    // drains its command ring and ShmTransport sends through this slot.
    // Disabled (or no segment) ⇒ the slot stays null and both sides are inert.
    if (cfg.shmCommands) {
        if (mCommandCreator) {
            mPeerPlane.store(mCommandCreator->get_peer_plane(), std::memory_order_release);
        } else {
            log("[engine] WARNING: shmCommands requested but there is "
                            "no SHM segment (!shmSegment) — command plane disabled");
        }
    }

    // The metrics live in the arena (the public segment when present), so
    // external observers read the same struct with no redirect.
    mMetrics = reinterpret_cast<PerformanceMetrics*>(arena + METRICS_START);

    // -- The control pass. Everything registered on mNrtGateway from here
    //    down is ONE pass, run in order by one thread: the engine's gateway
    //    thread, woken at the end of every block and by every write to a ring
    //    it drains — or the host's own, through controlPass(), when
    //    Config::hostDrivesControl says the host runs the control plane. The
    //    registry is the same either way; only whose thread walks it differs.
    //
    //    Drain #1 = the RT egress lane (OUT ring), through the CLIENT
    //    BOUNDARY. The pass is the ring's single consumer, so it holds the
    //    engine's handle and polls it; a remote peer's reply and an
    //    in-process client's therefore come off the ring by the same code, as
    //    they already go on by it (see ingest). (Drain #2 = the control ring,
    //    added with the NRT plane below.)
    // The pass sleeps on its own word until there is work. With the shared-memory
    // command plane that word lives in the command segment, so the peer in
    // another process wakes it after it writes (docs/SEGMENTS.md); every
    // other waker is in this process.
    if (mCommandCreator)
        mNrtGateway.setWake(mCommandCreator->wake_word(), clockwork::WaitScope::Shared,
                            mCommandCreator->wake_event());
    // The egress rings' consumer is EITHER this pass or the host
    // (Config::hostDrainsEgress). Draining here goes through the client API
    // like any client's would — one poll, both rings — and hands each frame
    // on by the rule a host uses (EgressRouter.h). The off-audio-thread
    // heap maintenance (interceptBufferFreed) runs here either way, since a
    // host that drains does not call it.
    if (cfg.hostDrainsEgress) {
        mNrtGateway.addTask([this]() { interceptBufferFreed(nullptr, 0); });
    } else {
        mNrtGateway.addTask([this]() { drainEgressNow(); });
    }

    // -- Control pass: peer command plane (SHM segment; shm_peer_plane.h) ----
    // One trusted external peer writes OSC frames into the plane's SPSC command
    // ring; this task feeds them into the ordinary ingest path, stamped with the
    // reserved SHM-peer token — IDENTITY IS ASSIGNED HERE, NEVER TRUSTED
    // FROM SHARED MEMORY. Registered before the control-ring drain so a forwarded
    // command is handled the same pass. Bounded per pass so a flooding peer cannot
    // starve the other drains, and a pass that stops at the bound asks for the
    // next; a full IN ring retains the frame, giving lossless backpressure
    // through to the peer's own ring-full signal.
    mNrtGateway.addTask([this]() {
        auto* plane = mPeerPlane.load(std::memory_order_acquire);
        if (!plane) return;
        // Another peer has taken the plane (each attach counts itself,
        // shm_peer_plane.h): the last one is gone, and what it asked to be
        // told with it (lanes.h). Before the drain, so what the new peer
        // asks for is its own.
        if (const uint32_t claim = plane->generation.load(std::memory_order_acquire); claim != mPeerClaim) {
            mPeerClaim = claim;
            clockwork_client_gone(mCore);
        }
        constexpr uint32_t kPeerDrainMaxFrames = 256;
        ClockworkDrainStop stop = ClockworkDrainStop::Empty;
        clockwork_drain_ring(
            shm_peer_cmd_ring(plane), SHM_PEER_CMD_RING_SIZE,
            &plane->cmd_head, &plane->cmd_tail, mPeerDrainState,
            ClockworkDrainMetrics{ nullptr, nullptr,
                            mMetrics ? &mMetrics->osc_in_corrupted : nullptr,
                            nullptr },
            kPeerDrainMaxFrames,
            [this, plane](uint32_t token, const uint8_t* d, uint32_t n, uint32_t seq) {
                // Written for an instance that has gone, or between instances
                // (mPeerMarks): refused to the peer, naming the generation that
                // closed, then consumed. Clockwork's verbs that need no guest are
                // not refused: the engine answers those with or without one.
                if (const RingMark* mark = mPeerMarks.of(seq);
                    mark && !clockwork_sys_answers_without_guest(d, n)) {
                    // Its refusal waits for room on both rings it passes through.
                    if (!clockwork_egress_nrt_room(mCore, 1024) || !peerAnswerRoom(mCore, plane, 1024))
                        return ClockworkDrainVerdict::Retain;
                    clockwork_sys_refuse(d, n, mark->reason, mark->generation,
                        [core = mCore, token](const uint8_t* r, uint32_t rn) {
                            clockwork_egress_nrt_write(core, token, r, rn);
                        });
                    return ClockworkDrainVerdict::Consume;
                }
                switch (clockwork_ingress_write_status(mCore, d, n, token)) {
                    case InRingWrite::Full:
                        return ClockworkDrainVerdict::Retain;   // IN ring full — retry next wake
                    case InRingWrite::NoInstance:
                    case InRingWrite::Unfilled:             // a frame of no bytes: nothing to write, ever
                        return ClockworkDrainVerdict::Consume;  // refused at the door, once: done with
                    case InRingWrite::TooBig:
                        // Larger than the IN ring always takes (a profile whose IN ring is smaller than the
                        // peer's): retried, it could wait for good. Refused to the peer once there is room to say so.
                        if (!clockwork_egress_nrt_room(mCore, 1024) || !peerAnswerRoom(mCore, plane, 1024))
                            return ClockworkDrainVerdict::Retain;
                        clockwork_sys_refuse(d, n, CLOCKWORK_REFUSED_TOO_BIG, arenaInstanceGeneration(clockwork_lanes_base(mCore)),
                            [core = mCore, token](const uint8_t* r, uint32_t rn) {
                                clockwork_egress_nrt_write(core, token, r, rn);
                            });
                        return ClockworkDrainVerdict::Consume;
                    case InRingWrite::Written:
                        break;
                }
                if (mMetrics) {
                    mMetrics->osc_out_messages_sent.fetch_add(1, std::memory_order_relaxed);
                    mMetrics->osc_out_bytes_sent.fetch_add(n, std::memory_order_relaxed);
                }
                return ClockworkDrainVerdict::Consume;
            },
            &stop);
        if (stop == ClockworkDrainStop::MaxFrames) mNrtGateway.wake();
    });

    // The engine owns no socket. By default egress is in-process (CallbackTransport
    // → onReply); an embedder injects a real transport via setTransport before
    // init() — a host that owns sockets, one from the comms client library.
    if (!mTransport)
        mTransport = &mDefaultTransport;

    // Egress is deferred: producers frame OSC into the NRT-out ring (via the
    // lanes producer, clockwork_egress_nrt_write); the gateway drains it and is the
    // sole transport caller. /clockwork/debug log lines surface via onDebug.
    mEgress.init(mTransport, &onDebug);

    // Pre-dispatch hook for both egress rings. It inspects nothing — it is
    // just a reliable off-audio-thread moment to drain the deferred-free
    // queue. See interceptBufferFreed for why it no longer matches a verb.
    mEgress.setInterceptor([this](const uint8_t* d, uint32_t n) { return interceptBufferFreed(d, n); });

    // -- The boundary, and clockwork's own dispatch behind it -----------------
    //
    // ONE predicate decides clockwork-vs-DSP and it is OscSplit's. The boundary has
    // no route table, so no subsystem can widen clockwork's share of the namespace;
    // and the two tables that DO exist take only the part of an address FOLLOWING
    // the prefix, so no verb can be spelled outside it either.
    mSplit.setDsp(&clockwork_dsp_default_route, mCore);
    mSplit.setSys(&ClockworkSysRoutes::route, &mAudioRoutes);

    // Audio-thread half: the two verbs answerable without leaving this thread
    // (the liveness surface — they must not depend on the NRT gateway being
    // alive, since proving it is alive is half of what they are for), plus the
    // schedule flush, which must run beside enqueue/tick. EVERYTHING else the
    // boundary claimed goes to the NRT command ring.
    mAudioRoutes.add("ping", &clockwork_clockwork_sys_route, mCore);
    mAudioRoutes.add("echo", &clockwork_clockwork_sys_route, mCore);
    // The barrier — on this thread, in the same drain as the guest's
    // messages, or it would answer before what it answers for.
    mAudioRoutes.add("sync", &clockwork_clockwork_sys_route, mCore);
    mAudioRoutes.add("sched/flush", &clockwork_sched_flush_route, mCore);
    // The parameter table (docs/PARAMS.md): held and answered on this thread, as on every host.
    mAudioRoutes.add("param/", &clockwork::params::route, mCore);
    // The clock snapshot, from the published mirror, as on every host
    // (clockwork_sys.h): a caller that wants the clock this block renders
    // against cannot wait for the control thread.
    mAudioRoutes.add("clock/state/get", &clockwork_clockwork_sys_route, mCore);
    // The asset hand-off (dsp_api.h, "Assets"): audio-thread work everywhere.
    mAudioRoutes.add("asset/", &clockwork_asset_route, mCore);
    // Inbound events (clockwork_sys.h, clockwork_event_route): a subsystem's
    // callback writes them into the IN ring, and from here they go to the
    // subsystem's audience over the egress and to the guest if it asked —
    // the same route the worklet runs, so neither can tell the host apart.
    // Longest match wins, so "midi/ports/list" and "midi/ports/get" — verbs,
    // not events — are not caught by "midi/ports": they are registered as
    // their own routes below, beside the control table's namespaces.
    mAudioRoutes.add("midi/in/",        &clockwork_event_route, mCore);
    mAudioRoutes.add("midi/in/enable",  &ClockworkEngine::nrtForwardSink, this);
    mAudioRoutes.add("midi/ports",      &clockwork_event_route, mCore);
    mAudioRoutes.add("midi/ports/list", &ClockworkEngine::nrtForwardSink, this);
    mAudioRoutes.add("midi/ports/get",  &ClockworkEngine::nrtForwardSink, this);
    mAudioRoutes.add("gamepad/in/",     &clockwork_event_route, mCore);
    mAudioRoutes.add("gamepad/devices", &clockwork_event_route, mCore);
    mAudioRoutes.add("gamepad/devices/list", &ClockworkEngine::nrtForwardSink, this);
    mAudioRoutes.add("gamepad/devices/get",  &ClockworkEngine::nrtForwardSink, this);
    // Registered in BOTH configurations. With no store the sink refuses and
    // says why; leaving the verb unregistered would let it fall through to the
    // NRT fallback and be answered as an unknown address, which tells a client
    // the verb was never real rather than that this build dropped it.
    mAudioRoutes.setFallback(&ClockworkEngine::nrtForwardSink, this);

    mEngineControl.init(this, &mEgress, &mClockworkClock, &mLinkAudio);

    // NRT half: by sub-namespace, with the engine's own top-level verbs
    // (devices, drivers, record, notify, …) as the fallback. An address under
    // the prefix that nobody recognises is refused there — the prefix is
    // claimed whole, so it never falls through to the DSP.
    mControlRoutes.add("clock/", &ClockworkEngine::routeTo<EngineControl, &EngineControl::handleLinkCommand>, &mEngineControl);
    mControlRoutes.setFallback(&ClockworkEngine::routeTo<EngineControl, &EngineControl::handleEngineCommand>, &mEngineControl);
#ifdef CLOCKWORK_MIDI
    mMidiClockOut.setSinks(clockwork_core_sinks(mCore));
    mMidiControl.init(&mEgress, &mClockworkClock, &mMidiClockOut);
    mControlRoutes.add("midi/", &ClockworkEngine::routeTo<MidiControl, &MidiControl::handleMidiCommand>, &mMidiControl);
#endif
#ifdef CLOCKWORK_GAMEPAD
    mGamepadControl.init(&mEgress);
    mControlRoutes.add("gamepad/", &ClockworkEngine::routeTo<GamepadControl, &GamepadControl::handleGamepadCommand>, &mGamepadControl);
#endif
#ifdef CLOCKWORK_OSC
    // The OSC cue server + outbound user OSC. All "/clockwork/osc/" verbs are
    // control (forwarded to the NRT thread); outbound user OSC is
    // "/clockwork/osc/send" (immediate, or wrapped in "/clockwork/schedule" for
    // timed sends).
    mOscControl.init(&mEgress, mMetrics, clockwork_core_sinks(mCore));
    mControlRoutes.add("osc/", &ClockworkEngine::routeTo<OscControl, &OscControl::handleOscCommand>, &mOscControl);
#endif
#if CLOCKWORK_HAS_PLUGIN_TRACKS
    // Tracks of hosted plugins, which live in the bridge process
    // (TrackControl.h). PLAYING one is an audio-thread route, so a note scheduled
    // through "/clockwork/schedule" fires inside its block and lands on its
    // sample. Everything that EDITS a track goes to the NRT gateway and from there
    // to the bridge's control ring. Longest match wins, so "plugin/params" is the
    // gateway's and not "plugin/param"'s. The gateway task relays the bridge's
    // answers and watches its life, once per block wake.
    mTrackControl.setBridgeExecutable(cfg.pluginBridgePath);
    mTrackControl.init(this, &mEgress, &mClockworkClock);
    mNrtGateway.addTask([this]() { mTrackControl.gatewayPass(); });
    mAudioRoutes.add("track/note",         &TrackControl::audioSink, &mTrackControl);
    mAudioRoutes.add("track/cc",           &TrackControl::audioSink, &mTrackControl);
    mAudioRoutes.add("track/bend",         &TrackControl::audioSink, &mTrackControl);
    mAudioRoutes.add("track/notes_off",    &TrackControl::audioSink, &mTrackControl);
    mAudioRoutes.add("track/param",        &TrackControl::audioSink, &mTrackControl);
    mAudioRoutes.add("track/plugin/param", &TrackControl::audioSink, &mTrackControl);
    mControlRoutes.add("track/", &ClockworkEngine::routeTo<TrackControl, &TrackControl::handleTrackCommand>, &mTrackControl);
#endif
    // "/clockwork/schedule" is handled in the shared drain (audio_processor.cpp),
    // beside timestamped-bundle scheduling, so it works identically on every
    // target — it never reaches these dispatchers.

    // Publish the boundary for the audio-thread drain to classify through: this
    // engine's split, over the core's own (Routing::split).
    if (clockwork::Routing* r = clockwork::routing(mCore))
        r->split.store(&mSplit, std::memory_order_release);

    // Publish the MIDI clock out for the render path to drain, on the core.
    // The ring starts empty: a fresh engine owns no clock-out ports and
    // follows nothing.
    if (clockwork::CoreClock* cc = clockwork::core_clock(mCore))
        cc->midi_clock_out.store(&mMidiClockOut, std::memory_order_release);

    // Control pass drain #2: the control ring. Thread the token to the
    // handler as call metadata (the egress resolves it via the transport at reply
    // time — no address touches the engine) and route the command by address to
    // its subsystem handler, off the audio thread. The control dispatcher takes
    // "clock/" to the Link surface and everything unclaimed to the engine's own.
    mNrtGateway.addDrain(
        mNrtBuffer->data(), kNrtRingSize, &mNrtHead, &mNrtTail,
        [this](uint32_t token, const uint8_t* d, uint32_t n, uint32_t) {
            // Thread the token AND the time to the handler as metadata: the
            // audio thread prefixed the frame with NrtEnvelope (nrtForwardSink).
            if (n < sizeof(NrtEnvelope)) return;
            NrtEnvelope env{};
            std::memcpy(&env, d, sizeof env);
            d += sizeof env;
            n -= static_cast<uint32_t>(sizeof env);
            DrainCallCtx cc{ token, env.when, env.blockTime };
            // Remember the address across the call so a pass that blocks can be
            // reported by name, not just duration.
            noteInFlightCommand(d, n);
            mControlRoutes.ingest(d, n, &cc);
            mInFlightCommand[0] = '\0';
        },
        {});
    // The control ring (lanes.h, docs/RESTARTS.md): clockwork's own control
    // verbs, written by every boundary — this engine's ingest, a client in
    // another process — with no audio block between them and this pass. An
    // immediate verb's time is now and it belongs to no block, so it has no
    // envelope. The NRT ring drain above carries the other kind: a control
    // verb fired by the scheduler on the audio thread.
    {
        uint8_t* const arena = clockwork::arena_base(mCore);
        const clockwork::Layout& L = clockwork::layout_of(mCore);
        auto* ctl   = reinterpret_cast<ControlRingCursors*>(arena + L.control_ring_start);
        // A verb's answers pass through two rings that refuse a frame with
        // no room: the engine's NRT egress ring, and, for a
        // peer, that peer's reply ring (ShmTransport). Nothing paces the
        // verbs in the control ring, so a run of verbs whose answers are
        // larger than they are can fill the first, and a peer that reads
        // slowly can fill the second; either way the answers (and the log
        // line reporting the loss) are dropped. So a verb stays in the
        // control ring while either ring lacks room for its answers
        // (ring_drain.h, Retain), and the read that makes the room wakes the
        // pass that handles it: the egress drain (clockwork_egress_nrt_room),
        // or the peer's (peerAnswerRoom). A peer's room counts the answers
        // still in the egress ring, which reach its reply ring next pass.
        // The room required for one verb's answers is 16 KB where the ring
        // has it; a smaller ring (a small profile) requires all it has, so a
        // verb then waits for an empty ring, which every pass drains to.
        static_assert(clockwork::answerRoom(clockwork::kMaxNrtRingBytes) + clockwork::kMaxNrtRingBytes
                          < SHM_PEER_REP_RING_SIZE,
                      "a peer's verb waits for its answers' room plus a full egress ring, "
                      "so a reply ring smaller than that would hold it forever");
        const uint32_t answerRoom = clockwork::answerRoom(L.profile.nrt_out_ring_bytes);
        mNrtGateway.addDrain(
            arena + L.control_ring_start + CONTROL_RING_HEADER_SIZE,
            CONTROL_RING_SIZE - CONTROL_RING_HEADER_SIZE, &ctl->head, &ctl->tail,
            RingReader::OnMessageVerdict(
            [this, answerRoom](uint32_t token, const uint8_t* d, uint32_t n, uint32_t) {
                if (!clockwork_egress_nrt_room(mCore, answerRoom)) return ClockworkDrainVerdict::Retain;
                // With a peer plane, the client is its peer and the answers
                // go on to its reply ring: they wait for room there too. A
                // plane nobody reads has the room.
                if (auto* plane = mPeerPlane.load(std::memory_order_acquire))
                    if (!peerAnswerRoom(mCore, plane, answerRoom))
                        return ClockworkDrainVerdict::Retain;
                DrainCallCtx cc{ token, {}, {} };
                noteInFlightCommand(d, n);
                mControlRoutes.ingest(d, n, &cc);
                mInFlightCommand[0] = '\0';
                return ClockworkDrainVerdict::Consume;
            }),
            {});
    }

    // MIDI clock out's periodic producer: every follower's pulses due within the
    // horizon, recorded once per pass. HERE rather than on ClockworkClock's session
    // worker, which exists only under CLOCKWORK_LINK — and because the pass's
    // thread is already MidiClockOut's one producer, so a second thread pushing
    // into the same SPSC ring is what the ring forbids. After the control drain,
    // so a follow handled this pass records its first pulses the same pass.
    mNrtGateway.addTask([this]() {
        mMidiClockOut.tick(mClockworkClock, mClockworkClock.now());
    });

    // Report a control pass that blocked its thread. Everything queued behind
    // it — later commands and the egress drains below — waited this long, so a
    // client's unanswered request is explained here rather than inferred from a
    // silence in the log.
    mNrtGateway.onSlowPass([this](uint32_t us) {
        log("[nrt] control drain blocked %.1fs%s%s", us / 1'000'000.0,
               mInFlightCommand[0] ? " handling " : "",
               mInFlightCommand[0] ? mInFlightCommand.data() : "");
    });

    // The NRT egress lane is taken by the same poll as the OUT ring (the
    // client API reads both), in the drain above or in the host's; it has
    // no separate drain here.

    // -- Audio callback wiring ---------------------------------------------
    mProcessor.setClockworkClock(&mClockworkClock);
    mProcessor.setLinkAudio(&mLinkAudio);
    mProcessor.setMetrics(mMetrics);
    // The Link input endpoint renders a peer's stream onto our timeline and needs to
    // know what a frame is worth.
    //
    // HERE, not in initialiseDsp or audioDeviceAboutToStart. initialiseDsp runs
    // BEFORE setClockworkClock above, so the callback has no clock yet; and
    // audioDeviceAboutToStart never runs at all on a headless engine driven by a
    // manual pump. This is the first point where both the clock and the rate exist.
    mLinkAudio.setAudioFormat(
        mCore, static_cast<uint32_t>(mCurrentConfig.sampleRate),
        clockworkLinkInputWidth(mCore, mCurrentConfig.numInputChannels));
    // Wire ClockworkClock's Link-event callbacks → OSC notify push.
    // Callbacks fire on Link's network thread; the egress serialises socket
    // writes via the transport's send().
    {
        OscEgress* egr = &mEgress;
        std::atomic<bool>* alive = &mLinkCallbacksAlive;
        clockwork::LogSpacing* tempoLog = &mTempoLog;
        mClockworkClock.setTempoChangedCallback([egr, alive, tempoLog](double bpm) {
            if (!alive->load(std::memory_order_acquire)) return;
            const auto now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
            if (tempoLog->say(static_cast<uint64_t>(now)))
                clockwork_log(egr->core(), "[link] tempo -> %.2f bpm", bpm);
            std::array<char, 64> buf{};
            osc::OutboundPacketStream s(buf.data(), buf.size());
            s << osc::BeginMessage(CLOCKWORK_SYS("clock/notify/tempo")) << bpm << osc::EndMessage;
            egr->broadcastClockNotify(
                reinterpret_cast<const uint8_t*>(s.Data()),
                static_cast<uint32_t>(s.Size()));
        });
        mClockworkClock.setNumPeersChangedCallback([egr, alive](std::size_t n) {
            if (!alive->load(std::memory_order_acquire)) return;
            clockwork_log(egr->core(), "[link] peers -> %zu", n);
            std::array<char, 64> buf{};
            osc::OutboundPacketStream s(buf.data(), buf.size());
            s << osc::BeginMessage(CLOCKWORK_SYS("clock/notify/peers"))
              << static_cast<int32_t>(n) << osc::EndMessage;
            egr->broadcastClockNotify(
                reinterpret_cast<const uint8_t*>(s.Data()),
                static_cast<uint32_t>(s.Size()));
        });
        mClockworkClock.setStartStopChangedCallback([egr, alive](bool playing, double atNtp) {
            if (!alive->load(std::memory_order_acquire)) return;
            clockwork_log(egr->core(), "[link] transport -> %s", playing ? "playing" : "stopped");
            std::array<char, 64> buf{};
            osc::OutboundPacketStream s(buf.data(), buf.size());
            // Timestamp in NTP micros, like every other /clock wire time.
            s << osc::BeginMessage(CLOCKWORK_SYS("clock/notify/transport"))
              << static_cast<int32_t>(playing ? 1 : 0)
              << static_cast<osc::int64>(std::llround(atNtp * 1e6))
              << osc::EndMessage;
            egr->broadcastClockNotify(
                reinterpret_cast<const uint8_t*>(s.Data()),
                static_cast<uint32_t>(s.Size()));
        });
    }

    // -- Start the control pass ----------------------------------------------
    // The pass must be running before the audio source starts, otherwise
    // OUT/NRT-out ring buffers can back up during the audio thread's first
    // few hundred ticks (~ms) before any reader is draining them. A host that
    // drives control calls controlPass() from here on: mControlOpen is set
    // and no engine thread is started for the pass. mControlOpen is set ONLY
    // then — with the engine's own thread on the pass, a host's
    // controlPass() is refused, so the two can never overlap.
    if (cfg.hostDrivesControl) {
        mControlOpen.store(true, std::memory_order_release);
    } else {
        mNrtGateway.start();
        // What wakes it: the end of every block, and a write to a ring it
        // drains from any thread in this process (lanes.h).
        mProcessor.setControlPass(&mNrtGateway);
        clockwork_control_waker(mCore, &mControlWaker);
    }
    // The pass drains the control ring from here: recorded in the arena, so
    // every boundary — this engine's ingest, a client in another process —
    // writes control verbs there from now on (lanes.h, clockwork_control_serve).
    clockwork_control_serve(mCore, 1);
    // The pass now drains NRT-out — off-audio-thread debug (clockwork_log) routes there
    // instead of the single-writer RT-out ring. Kept true through shutdown's thread
    // teardown so off-thread logging never falls back to racing RT-out; cleared
    // once every egress producer and the audio device are stopped (see shutdown).
    if (clockwork::CoreState* st = clockwork::state(mCore))
        st->egress.nrt_drained.store(true, std::memory_order_relaxed);

    // The egress has its core and its transport, so the audio source can be
    // reported from here on (mAudioSourceReports). A restarted engine reports
    // its source afresh.
    {
        std::lock_guard<std::mutex> lock(mAudioSourceReportMutex);
        mAudioSourceReports  = true;
        mReportedAudioSource = nullptr;
    }

    // -- Start the audio source (real callback or headless fallback) -------
    // Blocks until process_audio has ticked once, or 5 s with a warning. After this
    // returns the engine is fully responsive: OSC sent via sendOSC() or UDP is
    // drained on the next audio block. A device is started on the device lane,
    // which opened it.
    if (mDevices) runOnDeviceLane([this] {
        // Nothing is playing yet: a device run at another rate than the
        // boot asked for is opened at its own before anything is.
        if (startAudioSource())
            if (const double held = rateHeldElsewhere()) adoptHeldRate(held);
    });
    else          startAudioSource();


    if (testInitFailure) {
        auto msg = testInitFailure();
        if (!msg.empty()) throw std::runtime_error(msg);
    }

    mRunning.store(true);
    // A change to the devices that came while booting, looked at now (see
    // reconcileDevices).
    if (mReconcileAfterBoot.exchange(false)) devicesChanged(0);
    // An engine whose build left no guest is not running a guest, and says so:
    // in error, with the reason the build gave, which every client that
    // registers is told (snapshotStateTo). It stays up — its transport and its
    // own verbs still answer — so a client can learn why and choose what next.
    if (const char* why = clockwork_boot_error(mCore))
        setEngineState(EngineState::Error, why);
    else
        setEngineState(EngineState::Running, "boot");

    // Callback-starvation watchdog (see watchdogPoll). Pointless in manual-
    // pump mode, where the test owns process_audio and long gaps are normal.
    // A test that owns the watchdog's clock polls it itself.
    if (mCurrentConfig.callbackWatchdog && !mCurrentConfig.manualAudioPump) {
        mWatchdog = std::make_unique<WatchdogState>(mCurrentConfig);
        if (!mCurrentConfig.watchdogClockMs)
            mWatchdogThread = std::jthread([this](const std::stop_token& stop) { watchdogLoop(stop); });
    }
}


void ClockworkEngine::shutdown() {
    // Don't early-out on !mRunning here: a partial init() (which
    // throws before mRunning becomes true) still needs the cleanup below
    // to run, particularly the macOS CoreAudio property listener removal,
    // which would otherwise fire against a destroyed `this`. Each cleanup
    // step below is individually guarded against missing resources.
    bool wasRunning = mRunning.exchange(false);
    if (wasRunning)
        setEngineState(EngineState::Stopped, "shutdown");

    // Stop reporting the audio source before anything is taken down: the
    // device lane reports after each task, including closeDevices below,
    // while this thread goes on to free the core the report reads.
    {
        std::lock_guard<std::mutex> lock(mAudioSourceReportMutex);
        mAudioSourceReports = false;
    }

    // Join the ClockworkClock session worker FIRST. It drives MIDI staleness every
    // ~250 ms and reaches both the SHM arena the clock binds into and the Link Audio
    // bus, freed below. It is otherwise only joined when mClockworkClock is
    // destroyed, which happens after this returns — leaving a window where it runs
    // against freed state.
    mClockworkClock.stopBackgroundWork();


    // Stop the control pass BEFORE the subsystems its drains call into: the control
    // drain routes midi/gamepad/osc commands straight to the Rust FFI boundaries, so a
    // clockwork_midi_handle_osc still running in a pass while
    // clockwork_midi_destroy frees what it reads is a use-after-free. The pass
    // also runs EngineControl, whose scheduleDeviceSwitch posts to the device task
    // lane joined below. Late notifications after this sit undrained in NRT-out —
    // acceptable, the consumer is going away.
    //
    // Two ways the pass may be running. The engine's own gateway thread is
    // joined. A host's thread cannot be: mControlOpen is cleared instead and
    // a pass already inside controlPass() is waited for — the same guarantee
    // as the join, that no pass runs past this line. A host that keeps
    // calling after this gets false and nothing else.
    // No pass drains the control ring from here: a boundary that writes a
    // control verb now writes it to the in ring, as a build with no control
    // pass always does, and the shutdown's own drain below is the last.
    clockwork_control_serve(mCore, 0);
    mControlOpen.store(false, std::memory_order_release);
    clockwork::wait_for_condition(mControlPassesInFlight, [this] {
        return mControlPassesInFlight.value.load(std::memory_order_acquire) == 0;
    });
    clockwork_control_waker(mCore, nullptr);
    mProcessor.setControlPass(nullptr);
    mNrtGateway.stop();

    // Tear down the MIDI subsystem before mEgress/mClockworkClock: clockwork_midi_destroy
    // closes its midir connections (stopping midir's input thread), so no MIDI
    // callback can fire into mEgress/mClockworkClock after this returns.
#ifdef CLOCKWORK_MIDI
    mMidiControl.shutdown();
#endif

    // Tear down the gamepad subsystem before mEgress for the same reason:
    // clockwork_gamepad_destroy deregisters the host callback (synchronising on the
    // emission lock), so no gamepad callback can fire into mEgress after this
    // returns. The subsystem's poll thread itself is process-global and parks.
#ifdef CLOCKWORK_GAMEPAD
    mGamepadControl.shutdown();
#endif

    // Order: signal alive=false, then disable Link (this joins the
    // network thread synchronously inside link.enable(false), so
    // in-flight callbacks complete), then clear the callback wrappers.
    // Clearing earlier leaves the wrapper closure installed during the
    // brief window before Link quiesces.
    mLinkCallbacksAlive.store(false, std::memory_order_release);
    mClockworkClock.setLinkVisibility(ClockworkClock::LinkVisibility::Off);
    mClockworkClock.setTempoChangedCallback({});
    mClockworkClock.setNumPeersChangedCallback({});
    mClockworkClock.setStartStopChangedCallback({});

    // Tear down the OSC cue server (joins its recv thread, closes the socket). The
    // gateway reader is already joined: it drains inbound commands into
    // OscControl::handleOscCommand, which reads mOsc, so destroying mOsc under a
    // running reader would race. Still before mEgress, so no inbound cue can fire
    // into it after this.
#ifdef CLOCKWORK_OSC
    mOscControl.shutdown();
#endif

    // Stop the plugin bridge and take its ports out of the bus. Safe with
    // the audio thread still running — the bindings go first — and before
    // mEgress, so nothing relayed from the bridge can reach it after this.
#if CLOCKWORK_HAS_PLUGIN_TRACKS
    mTrackControl.shutdown();
#endif

    // Stop the watchdog before tearing down — it can launch a recovery right up
    // until it observes its stop, and the device task lane that runs recovery
    // is freed below. The NRT gateway, the other requester, is already stopped, so
    // once the watchdog joins no new recovery can start; one already past its
    // mRunning check runs to completion and is waited on here.
    mWatchdogThread.request_stop();
    if (mWatchdogThread.joinable()) mWatchdogThread.join();
    mWatchdog.reset();   // a poll after this does nothing

    // No control command can run now. The device lane closes the devices it
    // opened, as its last work, and stops: nothing after this touches the
    // device session or the egress it reports through.
    mDebounceSwitchStop.store(true);
    clockwork::bump(mDebounceSwitchWake);
    if (mDevices) runOnDeviceLane([this] { closeDevices(); });
    mDeviceTaskStop.store(true);   // no more work accepted
    mDeviceTaskThread.request_stop();   // the lane wakes through the loop's stop_callback
    if (mDeviceTaskThread.joinable()) mDeviceTaskThread.join();

    mHeadlessDriver->stop();

    // Withdraw the clock and the Link audio from the core: nothing renders
    // now.
    if (clockwork::CoreClock* cc = clockwork::core_clock(mCore)) {
        cc->clock.store(nullptr, std::memory_order_release);
        cc->link_audio.store(nullptr, std::memory_order_release);
    }

    // Unpublish the audio-thread ingress.
    if (clockwork::Routing* r = clockwork::routing(mCore)) {
        OscSplit* expected = &mSplit;
        r->split.compare_exchange_strong(expected, nullptr, std::memory_order_release);
    }

    // And the clock out. The render path can no longer reach it, so the ring
    // is emptied here for the next boot of this engine object: the audio
    // device and the gateway are both stopped above, so nothing is producing
    // or consuming while it is cleared.
    if (clockwork::CoreClock* cc = clockwork::core_clock(mCore))
        cc->midi_clock_out.store(nullptr, std::memory_order_release);
    mMidiClockOut.reset();

    // NRT-out is no longer drained (gateway stopped above) and every egress
    // producer plus the audio device are now stopped, so off-thread debug can
    // safely fall back to RT-out again — and the flag is reset for the next engine.
    if (clockwork::CoreState* st = clockwork::state(mCore))
        st->egress.nrt_drained.store(false, std::memory_order_relaxed);

    // Everything that points into the arena lets go of it before the core
    // closes: closing the core frees the arena when it is the core's own
    // (clockwork_local_arena), and a segment's goes below. The client handle
    // addresses it. The peer plane lives in the command segment: its slot is
    // nulled so a late ShmTransport send observes null rather than an
    // unmapped plane. The sample-clock binding and the metrics go, so a late
    // pumpAudioBlock publishes into nothing. The clock's state is copied
    // back into its own, or the next boot of this engine object reads freed
    // memory.
    if (mClientHandle) { clockwork_client_close(mClientHandle); mClientHandle = nullptr; }
    mClockworkClock.bindSampleClockToShm(nullptr);
    mProcessor.setMetrics(nullptr);
    mHeadlessDriver->setMetrics(nullptr);
    mPeerPlane.store(nullptr, std::memory_order_release);
    mClockworkClock.unbindStateFromShm();

    // Closing the core ends its engine (docs/ENGINES.md): the DSP
    // instance and the arena view go while the segment is still mapped, and
    // after this the lanes entry points reject. Nothing ticks the core now:
    // the device and every driver are stopped. The transport gives the core
    // up first: a thread of its own may be telling the core its client has
    // gone (StreamOscTransport::onClosed), and bindCore waits for it.
    mProcessor.setCore(nullptr);
    if (mTransport) mTransport->bindCore(nullptr);
    clockwork_core_close(mCore);
    mCore = nullptr;

    // Engine-owned shared memory, after the DSP is gone.
    mCommandCreator.reset();
    mShmemCreator.reset();
}

// --- OSC send ---
//
// Nothing parses an outgoing message on the way past. A guest that wants to
// survive a rebuild writes what it needs into DspConfig::persistent, so
// clockwork never has to know which of a guest's messages carry state worth
// keeping.

void ClockworkEngine::sendOSC(const uint8_t* data, uint32_t size) {
    // The in-process entry point: token 0, a caller that does not tell its
    // answers apart. One that does sends through ingest with a token.
    ingest(data, size, 0);
}

void ClockworkEngine::pumpAudioBlock() {
    // One block of the DSP's size: the size is read under the pump gate,
    // where a swap cannot be changing it.
    pumpAudioCallback(0);
}

uint32_t ClockworkEngine::renderFrames(uint32_t frames) {
    using namespace std::chrono;
    // Waits until the control pass has nothing running or pending, and returns false if it is still busy after
    // 30 s (a stuck engine). Rendering on regardless would put commands sent before the render into a later block,
    // and a run would no longer give the same audio every time. With hostDrivesControl the host runs the pass on
    // its own thread, so there is nothing here to wait for.
    const auto controlSettles = [this] {
        if (mCurrentConfig.hostDrivesControl) return true;
        const auto giveUp = steady_clock::now() + seconds(30);
        while (!mNrtGateway.idle()) {
            if (steady_clock::now() >= giveUp) return false;
            std::this_thread::sleep_for(microseconds(50));
        }
        return true;
    };
    uint32_t rendered = 0;
    // A dropped block (a cold swap has the DSP down) is retried for up to 5 s, about as long as a swap takes; after
    // that, reply with what was rendered.
    auto dropsUntil = steady_clock::now() + seconds(5);
    while (rendered < frames) {
        if (!controlSettles()) break;
        if (mCurrentConfig.beforeRenderedBlock) mCurrentConfig.beforeRenderedBlock();
        const uint32_t before = mProcessor.processCount.value.load(std::memory_order_acquire);
        const uint32_t block  = clockwork_block_size(mCore);
        pumpAudioBlock();
        if (mProcessor.processCount.value.load(std::memory_order_acquire) == before) {
            if (steady_clock::now() >= dropsUntil) break;
            std::this_thread::sleep_for(milliseconds(1));
            continue;
        }
        rendered += block;
        dropsUntil = steady_clock::now() + seconds(5);
    }
    controlSettles();   // let the control pass deliver what the last block produced before the reply goes out
    return rendered;
}

uint32_t ClockworkEngine::blocksBusy() const {
    return clockwork_core_gate_busy(mCore);
}

void ClockworkEngine::pumpAudioCallback(uint32_t frames,
                                        const std::function<void()>& afterEachBlock) {
    // A cold swap holds the core's gate while the DSP is down. A block that
    // lands then is dropped and counted, as a device callback is while its
    // device is stopped.
    const clockwork::GateHold gate(mCore, CLOCKWORK_ENTRY_RENDER, clockwork::GateHold::Take::Try);
    if (!gate.held()) return;

    // One renderer at a time. With a source active — the device callback or
    // the headless driver on its own thread — a block rendered here would be
    // a second concurrent caller of process_audio, a data race across the
    // whole engine. Refused and said; a caller that wants to pump stops the
    // source first or boots with manualAudioPump.
    const AudioSource active = mActiveSource.load(std::memory_order_acquire);
    if (active != AudioSource::None) {
        log("[engine] manual pump refused: the %s is rendering — stop it first, "
                      "or boot with manualAudioPump",
                      active == AudioSource::RealCallback ? "device callback" : "headless driver");
        return;
    }
    if (mPumpedDevice) {
        log("[engine] manual pump refused: the engine is pumped as a device");
        return;
    }

    // Anchor the audio-thread clock on the first manual block (mirrors what
    // HeadlessDriver::run does at thread start). Safe to call after stopping the
    // HeadlessDriver — picks up rendering from a clean time base.
    if (!mManualPumpStarted) {
        mManualSamplePos = 0.0;
        mManualWall      = wallClockNTP();
        clockwork_audio_starts(mCore, mManualWall, 0.0);   // the pump's audio starts now: anchored at its first block
        mManualPumpStarted = true;
    }

    // The manual pump renders with no live device (idle / device-loss), so
    // "audible" == render time (latency 0). The pump has no wall clock: it
    // passes its own time, the wall clock at start advanced by the audio it
    // has rendered, so it never sees a gap (a test on a virtual clock, a
    // debugger pause). The tick keeps the clock.
    const uint32_t blockSize = clockwork_block_size(mCore);
    const uint32_t nOut = mCurrentConfig.numOutputChannels > 0
                              ? static_cast<uint32_t>(mCurrentConfig.numOutputChannels) : 2;
    const uint32_t nIn  = mCurrentConfig.numInputChannels  > 0
                              ? static_cast<uint32_t>(mCurrentConfig.numInputChannels)  : 0;
    const double   blockSeconds = static_cast<double>(blockSize) / mCurrentConfig.sampleRate;
    for (uint32_t rendered = 0; rendered < std::max(frames, blockSize); rendered += blockSize) {
        ClockworkBlockTime time {};
        time.audio_frames   = static_cast<uint64_t>(mManualSamplePos);
        time.wall_ntp       = mManualWall;
        time.monotonic_secs = 0.0;
        renderAudioBlock(mCore, mLinkAudio, blockSize, nOut, nIn,
                         static_cast<uint32_t>(mCurrentConfig.sampleRate), time);
        mManualSamplePos += blockSize;
        mManualWall      += blockSeconds;
        mProcessor.blockDone();
        if (afterEachBlock) afterEachBlock();
    }
}

void ClockworkEngine::pumpDevice(const float* const* inputs, int numInputs,
                                 float* const* outputs, int numOutputs, int frames) {
    if (!mCurrentConfig.manualAudioPump) {
        log("[engine] pumpDevice refused: the engine was not booted with manualAudioPump");
        return;
    }
    if (frames <= 0) return;
    // A cold swap holds the core's gate while the DSP is down: this callback
    // is dropped and counted, and the device hears silence, as from a device
    // that is stopped.
    const clockwork::GateHold gate(mCore, CLOCKWORK_ENTRY_RENDER, clockwork::GateHold::Take::Try);
    if (!gate.held()) {
        for (int ch = 0; ch < numOutputs; ++ch)
            if (outputs[ch]) std::fill_n(outputs[ch], frames, 0.0f);
        return;
    }
    if (!mPumpedDevice) {
        mPumpedBufferFrames = mCurrentConfig.bufferSize > 0 ? mCurrentConfig.bufferSize : frames;
        smoothie::DeviceInfo device;
        device.driver         = "pump";
        device.name           = "pumped device";
        device.sampleRate     = static_cast<double>(mCurrentConfig.sampleRate);
        device.bufferFrames   = mPumpedBufferFrames;
        device.inputChannels  = numInputs;
        device.outputChannels = numOutputs;
        mProcessor.deviceStarting(device);
        mProcessor.leaveThreadPriority();
        mPumpedDevice = true;
    }
    if (frames > mPumpedBufferFrames) {
        log("[engine] pumpDevice refused: %d frames is more than the device's %d-frame buffer",
                      frames, mPumpedBufferFrames);
        return;
    }
    mProcessor.process(inputs, numInputs, outputs, numOutputs, frames, smoothie::BlockTime{});
}

// Copy the OSC address of the command about to be handled. Bounded copy off the
// raw packet: an address is NUL-terminated at the head of the message, so no
// decode is needed on this path.
void ClockworkEngine::noteInFlightCommand(const uint8_t* data, uint32_t size) {
    mInFlightCommand[0] = '\0';
    if (!data || size == 0 || data[0] != '/') return;
    const uint32_t max = std::min<uint32_t>(size, static_cast<uint32_t>(mInFlightCommand.size()) - 1);
    uint32_t i = 0;
    for (; i < max && data[i] != '\0'; ++i)
        mInFlightCommand[i] = static_cast<char>(data[i]);
    mInFlightCommand[i] = '\0';
}

ClockworkClient* ClockworkEngine::newClient() {
    uint8_t* const arena = clockwork::arena_base(mCore);
    if (!mRunning.load() || !arena) return nullptr;
    ClockworkStatus st = CLOCKWORK_OK;
    return clockwork_client_open_memory(arena, clockwork::layout_of(mCore).arena_bytes, &st);
}

void ClockworkEngine::openClient() {
    uint8_t* const arena = clockwork::arena_base(mCore);
    if (mClientHandle || !arena) return;
    ClockworkStatus st = CLOCKWORK_OK;
    mClientHandle = clockwork_client_open_memory(arena, clockwork::layout_of(mCore).arena_bytes, &st);
    if (!mClientHandle)
        log("[engine] client boundary unavailable: %s",
                clockwork_client_status_text(st));
}

void ClockworkEngine::drainEgressNow() {
    ClockworkClient* client = mClientHandle;
    if (!client) return;
    // A batch at a time until the rings are empty. Bounded per call because
    // the array is the caller's, which is the ABI's rule.
    std::array<ClockworkClientMessage, 64> batch{};
    for (;;) {
        const uint32_t n = clockwork_client_poll(client, batch.data(), batch.size());
        for (uint32_t i = 0; i < n; ++i)
            mEgress.dispatchEgress(batch[i].token, batch[i].bytes, batch[i].length);
        if (n < batch.size()) break;
    }
}

ClockworkStatus ClockworkEngine::ingest(const uint8_t* data, uint32_t size, uint32_t originToken) {
    // THROUGH THE CLIENT BOUNDARY, not past it. A datagram from another machine
    // and a call from a GUI in this process arrive here alike, and both go on
    // through clockwork_client_send — so the ring arithmetic a remote peer's
    // traffic meets is the same code an embedder's client runs, rather than a
    // second copy that happens to agree today.
    //
    // The audio thread drains, classifies, and either performs the audio plane
    // inline or forwards control to the NRT thread, which resolves the token
    // back to a reply address. Token 0 is in-process and replies via onReply.
    ClockworkClient* client = mClientHandle;
    const ClockworkStatus status = client ? clockwork_client_send(client, data, size, originToken)
                                          : CLOCKWORK_E_CLOSED;
    const bool written = status == CLOCKWORK_OK;
    if (mMetrics) {
        if (written) {
            mMetrics->osc_out_messages_sent.fetch_add(1, std::memory_order_relaxed);
            mMetrics->osc_out_bytes_sent.fetch_add(size, std::memory_order_relaxed);
        } else {
            // Backpressure / oversize frame / no instance: the message is
            // gone — count it as a drop, never as sent.
            mMetrics->messages_dropped.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (!written) noteRefusedIn(data, size, clockwork_client_status_text(status));
    // No guest instance to take it: refuse it to the sender with the
    // standard refusal, so a transport's peer and an in-process caller get
    // the same reply as a sender on the lanes ABI does (docs/RESTARTS.md).
    // The status is returned too, for a caller that reads statuses.
    // A full ring or a message too big for it is NOT refused here, only
    // counted: a flooding sender would have its refusals crowd its real
    // answers out of the egress ring (test_ingest_overload.cpp), so it reads
    // its drops in the metrics instead (messages_dropped).
    if (status == CLOCKWORK_E_NO_INSTANCE)
        mEgress.refuse(originToken, data, size, CLOCKWORK_REFUSED_NO_INSTANCE);
    return status;
}

// --- The host's entry to the control pass (Config::hostDrivesControl). The
// pass itself is mNrtGateway's registry; this only guards it against
// shutdown, the way the gateway thread's join does. Open from the point
// init() would have started the thread; closed by shutdown(), which then
// waits for the count below to reach zero before tearing down what a pass
// reads. The re-check after the increment closes the race where shutdown
// clears the flag between a caller's first look and its increment.
//
// ONE THREAD, enforced rather than trusted: the pass is single-consumer
// through and through, so a second caller arriving while one is inside gets
// false and touches nothing; a host that calls from two threads gets a
// refusal, not a corrupted ring.
bool ClockworkEngine::controlPass() {
    if (!mControlOpen.load(std::memory_order_acquire)) return false;
    mControlPassesInFlight.value.fetch_add(1, std::memory_order_acq_rel);
    bool ran = false;
    // The pass is taken, then the park looked at — both seq_cst, against the
    // park's store-then-look (see parkControlPass).
    if (mControlOpen.load(std::memory_order_acquire) && mControlPassBusy.value.exchange(1) == 0) {
        if (!mControlParked.load()) {
            mControlPassThread.store(std::this_thread::get_id());
            mNrtGateway.pass();
            mControlPassThread.store(std::thread::id{});
            ran = true;
        }
        mControlPassBusy.value.store(0);
        clockwork::notify(mControlPassBusy);   // a park waiting for the pass to end
    }
    mControlPassesInFlight.value.fetch_sub(1, std::memory_order_acq_rel);
    clockwork::notify(mControlPassesInFlight);   // a shutdown waiting for the last pass
    return ran;
}

// A cold swap tears down and rebuilds the arena the control pass drains. The
// engine's own gateway thread parks between passes (RingReader::pause). A
// host's pass is held off by the flag controlPass() reads once it has taken
// the pass: the flag is stored and then the pass looked at here, the pass is
// taken and then the flag looked at there, all seq_cst, so either the pass
// sees the park or the park waits for the pass. Bounded as the reader's park
// is, for the same reason: a pass wedged behind a foreign lock must not hang
// the device switch.
bool ClockworkEngine::parkControlPass() {
    if (mNrtGateway.running()) {
        const bool parked = mNrtGateway.pause();
        if (!parked) log("[%s] pause: reader did not park within 2s — proceeding unparked", mNrtGateway.name());
        return parked;
    }
    mControlParked.store(true);
    // A swap run from inside a pass is not draining beside it.
    if (mControlPassThread.load() == std::this_thread::get_id()) return true;
    const bool ended = clockwork::wait_for_condition(
        mControlPassBusy, [this] { return mControlPassBusy.value.load() == 0; },
        clockwork::WaitClock::now() + std::chrono::seconds(2));
    if (!ended)
        log("[control] park: the host's pass did not finish within 2s — proceeding unparked");
    return ended;
}

void ClockworkEngine::resumeControlPass() {
    if (mNrtGateway.running()) {
        mNrtGateway.resume();
        return;
    }
    mControlParked.store(false);
}

// --- Audio-thread control route: forward clockwork's control verbs to the NRT
// ring. mAudioRoutes' fallback, so it takes everything under the reserved prefix
// the audio-thread half did not claim. Runs on the audio thread; the control
// pass drains the ring and runs the subsystems.
//
// THE FRAME CARRIES THE CALL'S TIME AS WELL AS ITS ORIGIN. The ring header has a
// slot for the token and none for `when`, so the message is prefixed with
// NrtEnvelope. A verb fired from the scheduler reaches the audio thread up to one
// block early; without the envelope the time is lost on this hop and every
// scheduled note leaves at block time (test_scheduled_out.cpp).
bool ClockworkEngine::nrtForwardSink(void* ctx, const void* callCtx,
                                      const uint8_t* data, std::size_t len) {
    auto* self = static_cast<ClockworkEngine*>(ctx);
    auto* cc   = static_cast<const DrainCallCtx*>(callCtx);
    bool ok = false;
    if (len <= kNrtMaxCommand) {
        // mNrtFrame is this thread's: the audio thread is the ring's only
        // producer (see the header), so filling it before the locked write
        // races nothing.
        uint8_t* frame = self->mNrtFrame->data();
        NrtEnvelope env{ cc ? cc->when : clockwork::Timetag(), cc ? cc->blockTime : clockwork::Timetag() };
        std::memcpy(frame, &env, sizeof env);
        std::memcpy(frame + sizeof env, data, len);
        ok = RingBufferWriter::write(
            self->mNrtBuffer->data(), kNrtRingSize,
            &self->mNrtHead, &self->mNrtTail, &self->mNrtSeq, &self->mNrtLock,
            frame, static_cast<uint32_t>(sizeof env + len), cc ? cc->token : 0);
    } else {
        // Wider than the hop carries. Say so, rate-limited: the sender gets no
        // reply, and a count alone does not name the message.
        if (self->mNrtOversizeLog.say()) {
            uint32_t a = 0; while (a < len && data[a] != '\0') ++a;
            self->log("WARNING: control message %.*s of %u bytes dropped — wider than the "
                          "audio-to-control hop carries (%u)",
                          static_cast<int>(a), reinterpret_cast<const char*>(data),
                          static_cast<unsigned>(len), static_cast<unsigned>(kNrtMaxCommand));
        }
    }
    // The control pass drains this ring — the gateway thread at the end of
    // this block (blockDone), a host whenever it passes — so no wake is needed
    // here. A full ring (or an oversize command) drops the
    // control message — count it rather than losing it silently (sender gets
    // no reply).
    if (!ok && self->mMetrics)
        self->mMetrics->messages_dropped.fetch_add(1, std::memory_order_relaxed);
    if (!ok && len <= kNrtMaxCommand)
        self->noteRefusedIn(data, static_cast<uint32_t>(len), "the audio-to-control ring was full");
    return true;  // consumed — control never falls through to the DSP
}

// A message refused on its way in (PerformanceMetrics::messages_dropped), said
// at most once a second with the count so far: the count alone says neither
// when nor which. Any thread, the audio thread too: log() only writes a ring.
void ClockworkEngine::noteRefusedIn(const uint8_t* data, uint32_t size, const char* why) {
    const auto nowNs = static_cast<uint64_t>(clockwork::monotonicSeconds() * 1e9);
    if (!mRefusedInLog.say(nowNs)) return;
    uint32_t a = 0;
    while (a < size && a < 64 && data[a] != '\0') ++a;
    log("[engine] a message was refused on its way in: %.*s (%u bytes): %s (%u refused since the engine started)",
        static_cast<int>(a), reinterpret_cast<const char*>(data), static_cast<unsigned>(size), why,
        mMetrics ? mMetrics->messages_dropped.load(std::memory_order_relaxed) : 0u);
}

// --- Device switch / reopen orchestration -------------------------------------

bool ClockworkEngine::postDeviceTask(std::function<void()> task) {
    if (!task) return false;
    {
        std::lock_guard<std::mutex> lock(mDeviceTaskMutex);
        if (mDeviceTaskStop.load()) return false;   // shutting down: drop rather than queue
        mDeviceTasks.push_back(std::move(task));
        if (!mDeviceTaskThread.joinable())
            mDeviceTaskThread = std::jthread([this](const std::stop_token& stop) { deviceTaskLoop(stop); });
    }
    mDeviceLane.wake();
    return true;
}

void ClockworkEngine::deviceTaskLoop(const std::stop_token& stop) {
    const std::stop_callback wake(stop, [this] { mDeviceLane.wake(); });
    mDeviceLane.enter();
    for (;;) {
        if (testDeviceLaneAboutToTake) testDeviceLaneAboutToTake();
        bool passDue = false;
        std::function<void()> task;
        {
            // A pass that is due runs before the next task, so a task posted
            // after a change was reported finds the change acted on. The
            // flag is read under the lock tasks are posted under: a change
            // sets it before the task after it is queued, so a task found
            // here comes with its change's flag. Read before the lock, a
            // change and a task could both arrive in between, and the task
            // would run first.
            std::lock_guard<std::mutex> lock(mDeviceTaskMutex);
            if (mDeviceChanges.load() & kPassQueued) {
                passDue = true;
            } else if (!mDeviceTasks.empty()) {
                task = std::move(mDeviceTasks.front());
                mDeviceTasks.pop_front();
            } else if (stop.stop_requested()) {
                // Drained: work accepted before shutdown has run, and replied.
                break;
            }
        }
        if (passDue)   reconcileDevices();
        else if (task) task();
        else         { mDeviceLane.sleep(); continue; }
        // Any swap, recovery or device pass that changed the audio source has
        // finished by this point, whether or not it opened a device.
        reportAudioSource();
    }
    mDeviceLane.leave();
}

void ClockworkEngine::runOnDeviceLane(const std::function<void()>& work) {
    std::promise<void> done;
    auto finished = done.get_future();
    const bool queued = postDeviceTask([&work, &done] {
        try {
            work();
            done.set_value();
        } catch (...) {
            done.set_exception(std::current_exception());
        }
    });
    if (!queued) {
        work();
        return;
    }
    finished.get();
}

void ClockworkEngine::scheduleDeviceSwitch(const std::string& devName,
                                            const std::string& inputDevName,
                                            double sampleRate, int bufferSize) {
    // Rapid picks replace the pending one; only the last is switched to, after
    // the debounce worker's quiet period, and only it ends in a switch.done.
    bool startWorker = false;
    {
        std::lock_guard<std::mutex> lock(mPendingSwitchMutex);
        mPendingSwitch = { devName, inputDevName, sampleRate, bufferSize,
                           std::chrono::steady_clock::now(), true };
        // Decided under the lock the worker stops under, so a pick is never
        // left to a worker that has already decided to stop.
        startWorker = !mDebounceSwitchRunning;
        mDebounceSwitchRunning = true;
    }
    if (startWorker) postDeviceTask([this] { executePendingSwitch(); });
}

void ClockworkEngine::executePendingSwitch() {
    constexpr auto kDebounce = std::chrono::milliseconds(500);

    // Until nothing is pending: a pick made while another is switching is
    // debounced and switched to in its turn.
    for (;;) {
        PendingSwitch pick;
        for (;;) {
            // A later pick only moves the deadline on, so the wait ends at the
            // deadline it was given or at shutdown, and looks again.
            const uint32_t seen = mDebounceSwitchWake.value.load(std::memory_order_seq_cst);
            std::chrono::steady_clock::time_point due;
            {
                std::lock_guard<std::mutex> lock(mPendingSwitchMutex);
                if (mDebounceSwitchStop.load() || !mPendingSwitch.active) {
                    mDebounceSwitchRunning = false;
                    return;
                }
                due = mPendingSwitch.timestamp + kDebounce;
                if (std::chrono::steady_clock::now() >= due) {
                    pick = mPendingSwitch;
                    mPendingSwitch.active = false;
                    break;
                }
            }
            clockwork::wait_until(mDebounceSwitchWake, seen, due);
        }

        log("[device-setup] debounced switch: out='%s' in='%s' sr=%.0f buf=%d",
                pick.devName.c_str(), pick.inputDevName.c_str(), pick.sampleRate, pick.bufferSize);

        // An explicit pick of a device leaves system mode: the default-output
        // listener must not take the engine off it.
        if (!pick.devName.empty())
            forceDeviceMode(pick.devName);

        // A swap already in progress (a cascade from a device-change
        // notification) is waited for, up to 3 seconds. The gate is
        // recursive, so switchDevice takes it again under this hold.
        SwapResult result;
        {
            std::unique_lock<std::recursive_timed_mutex> gate;
            if (tryAcquireSwapGate(gate, std::chrono::seconds(3)))
                result = switchDevice(pick.devName, pick.sampleRate, pick.bufferSize, false,
                                      pick.inputDevName);
            else
                result.error = "swap already in progress";
        }
        if (!result.success)
            log("[device-setup] debounced switch failed: %s", result.error.c_str());
        // No sendDeviceReport() here — switchDevice's printDeviceList already
        // broadcasts. A second call can race with the driver's post-switch
        // device-list rescan and report an empty snapshot. Push the truthful outcome instead.
        sendSwitchDone(result, pick.devName, pick.inputDevName);
    }
}

bool ClockworkEngine::tryAcquireSwapGate(std::unique_lock<std::recursive_timed_mutex>& lk,
                                          std::chrono::milliseconds wait) {
    lk = std::unique_lock<std::recursive_timed_mutex>(mSwapMutex, std::defer_lock);
    // try_lock_for even for a zero wait. libc++'s try_lock fails whenever
    // another thread is inside the mutex's internal lock, even for the thread
    // that already holds the gate, and every switch path re-takes it.
    return lk.try_lock_for(wait);
}

ClockworkEngine::TestSwapHold ClockworkEngine::testHoldSwapGate() {
    return TestSwapHold(mSwapMutex, mDevicePhase);
}

// Callback-starvation watchdog. The audio callback is the sole drain for synth
// commands, so a device whose callback thread wedges — DirectSound spinning in its
// cursor poll after a mid-reconfigure race — leaves the server deaf forever while
// its control socket stays up. Sample processCount; when it freezes past the stall
// window with a source nominally active and no swap in flight, restart the source
// or request a device reopen.
ClockworkEngine::WatchdogState::WatchdogState(const Config& cfg)
    : stallMs(std::max(1, cfg.watchdogStallMs)),
      pollMs(std::max(10, cfg.watchdogPollMs)),
      rateCheck(cfg.watchdogRateWindowMs > 0),
      liveness(stallMs, stallMs),
      rateSkew(cfg.watchdogRateWindowMs,
               /*maxGap*/ std::max<int64_t>(3LL * pollMs, 1000),
               cfg.watchdogRateTolerance,
               std::max(1, cfg.watchdogRateBadWindows)),
      skewPolicy(std::max(1, cfg.watchdogRateMaxRecoveries),
                 2.0 * cfg.watchdogRateTolerance),
      skewGoodRequired(std::max(1, cfg.watchdogRateBadWindows)) {}

int64_t ClockworkEngine::watchdogNowMs() const {
    if (mCurrentConfig.watchdogClockMs) return mCurrentConfig.watchdogClockMs();
    return (int64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

void ClockworkEngine::watchdogLoop(const std::stop_token& stop) {
    clockwork::name_this_thread("cw-watchdog");
    const auto poll = std::chrono::milliseconds(mWatchdog->pollMs);
    while (!clockwork::sleep_until(stop, std::chrono::steady_clock::now() + poll))
        watchdogPoll();
}

void ClockworkEngine::watchdogPoll() {
    if (!mWatchdog) return;
    WatchdogState& w = *mWatchdog;

    // Publish control-thread blocking from here, off the gateway: a gateway
    // stuck in a handler cannot report its own stall.
    // µs, not ms: healthy gateway passes are tens of µs, so integer ms
    // rounds every reading a user ever sees to 0.
    clockwork_publish_nrt_blocking(mCore, mNrtGateway.maxPassUs(),
                             mNrtGateway.recentMaxPassUs(),
                             mNrtGateway.inFlightUs());

    // Waiting for an audio device (no device open, not a headless / manual-
    // pump build). Keep trying to open one so the engine self-heals the
    // moment a device appears (plug in / wake). requestAudioRecovery is
    // cooldown-gated.
    if (waitingForAudioDevice() && !mReopenInProgress.load()) {
        // Skip while a swap holds the gate. A normal switchDevice passes through a
        // transient mActiveSource==None window with the gate held and brings a device up
        // itself; racing a recovery into that window would, on winning the gate, recreate
        // the device manager and revert to the system default — silently undoing the
        // switch. The next poll retries once the gate frees.
        const bool swapInFlight =
            mDevicePhase.load() != DevicePhase::Idle;
        if (!swapInFlight) {
            std::string reason;
            if (requestAudioRecovery(reason)) {
                mWatchdogRecoveries.fetch_add(1, std::memory_order_release);
                log("[watchdog] no audio device — attempting to open one");
            }
        }
        return;
    }

    // Skip sampling where a tick gap is expected — not running, no source,
    // recovery in flight, a swap holding the gate — so a paused callback
    // cannot drift the monitor to a false stall.
    bool benign = !mRunning.load()
               || mActiveSource.load() == AudioSource::None
               || mReopenInProgress.load();
    if (!benign && mDevicePhase.load() != DevicePhase::Idle)
        benign = true;  // mutation in flight — callbacks legitimately paused
    if (benign) return;

    const int64_t  t     = watchdogNowMs();
    const uint32_t count = mProcessor.processCount.value.load(std::memory_order_acquire);
    w.liveness.observe(count, t);
    const auto ph = w.liveness.phase(t);

    if (mActiveSource.load() == AudioSource::Headless) {
        // Explicit-headless build (tests, a host that drives no device). If its timer
        // thread died/wedged, restart it under the swap gate; otherwise it's
        // ticking fine and there's no real device to recover.
        if (ph == clockwork::audio::LivenessPhase::Stalled) {
            std::unique_lock<std::recursive_timed_mutex> lk;
            if (tryAcquireSwapGate(lk, std::chrono::milliseconds(0))
                && mActiveSource.load() == AudioSource::Headless) {
                mWatchdogRecoveries.fetch_add(1, std::memory_order_release);
                log("[watchdog] headless driver stalled — restarting");
                stopAudioSource();
                startAudioSource();
            }
        }
        return;
    }

    // Real device source.
    if (ph != clockwork::audio::LivenessPhase::Stalled) {
        // Ticking — but at the right rate? Only judge while Live (a
        // Confirming run is still settling) and not paused (stopRecording
        // pauses the callback briefly: ticks continue, frames freeze — a
        // false skew).
        if (w.rateCheck && ph == clockwork::audio::LivenessPhase::Live
            && !mProcessor.isPaused()) {
            const int nominal = mProcessor.nominalSampleRate();
            w.rateSkew.observe(mClockworkClock.engineFrames(),
                             static_cast<double>(nominal) / 1000.0, t);
            // Windows within tolerance end the skew episode for the
            // policy: a later verdict is a new fault, not the
            // continuation of this one. As many good windows in a row as
            // it takes bad ones to reach a verdict, for the same reason:
            // one window can be a transient. A skewed device can read one
            // window just after its reopen as healthy; ending the episode
            // on that one window restarts the streak and costs an extra
            // swap.
            if (w.rateSkew.windowsCompleted() != w.skewWindowsSeen) {
                w.skewWindowsSeen = w.rateSkew.windowsCompleted();
                w.skewGoodWindows = w.rateSkew.lastWindowGood() ? w.skewGoodWindows + 1 : 0;
                if (w.skewGoodWindows >= w.skewGoodRequired) w.skewPolicy.healthy();
            }
            if (w.rateSkew.skewed()) {
                const double ratio    = w.rateSkew.lastRatio();
                const double measured = ratio * static_cast<double>(nominal);
                clockwork::audio::RateSkewVerdict verdict;
                verdict.ratio        = ratio;
                verdict.reportedRate = mReportedDeviceRate.load(std::memory_order_acquire);
                verdict.sessionRate  = nominal;
                const auto   action   = w.skewPolicy.next(verdict);
                if (action == clockwork::audio::RateSkewAction::None) {
                    // Given up this session: keep playing, keep quiet.
                } else if (action == clockwork::audio::RateSkewAction::GiveUp) {
                    // Skewing at the very rate it was measured delivering:
                    // no rate request corrects this device, and another
                    // swap would only stop the client's jobs again.
                    if (!w.skewGiveUpLogged) {
                        w.skewGiveUpLogged = true;
                        log("[watchdog] rate skew persists at the adopted "
                               "rate (%.2fx of %d Hz) — no further recoveries this "
                               "session; playback continues at this rate",
                               ratio, nominal);
                    }
                    w.skewPolicy.acted(verdict);
                } else {
                    const bool adopt =
                        action == clockwork::audio::RateSkewAction::AdoptRate;
                    if (!w.rateSkewLogged) {
                        w.rateSkewLogged = true;
                        log("[watchdog] rate skew detected: device delivering "
                               "%.2fx real-time (nominal %d Hz) — clock cannot "
                               "converge, will %s",
                               ratio, nominal,
                               adopt ? "adopt the measured rate with a cold swap"
                                     : "recover with a cold swap");
                    }
                    RecoveryIntent intent;
                    intent.nominalRate   = nominal;
                    intent.measuredRate  = measured;
                    intent.heldElsewhere = verdict.heldElsewhere();
                    if (adopt) intent.adoptRate = verdict.adoptRate();
                    std::string reason;
                    if (requestAudioRecovery(reason, intent)) {
                        mWatchdogRecoveries.fetch_add(1, std::memory_order_release);
                        mRateSkewRecoveries.fetch_add(1, std::memory_order_release);
                        w.skewPolicy.acted(verdict);
                        if (adopt && intent.heldElsewhere)
                            log("[watchdog] the device is still reported at %d Hz "
                                   "after a reopen at %d Hz: cold swap requesting the "
                                   "reported rate (%.2fx measured)",
                                   verdict.reportedRate, nominal, ratio);
                        else if (adopt)
                            log("[watchdog] rate skew persisted through %d "
                                   "recoveries: cold swap requesting the measured "
                                   "rate, ~%.0f Hz (%.2fx of %d Hz)",
                                   w.skewPolicy.streak() - 1, measured, ratio, nominal);
                        else
                            log("[watchdog] rate skew: recovering with a cold "
                                   "swap (%.2fx real-time)", ratio);
                        w.rateSkew.reset();
                        w.skewGoodWindows = 0;
                        w.rateSkewLogged = false;
                    }
                }
            } else {
                w.rateSkewLogged = false;
            }
        }
        return;  // Live (healthy) or Confirming (give the ticks the window)
    }

    // The device stopped delivering. Recover with a cold swap on a fresh
    // connection. requestAudioRecovery is in-flight/cooldown gated, so only
    // log (and count) when one actually starts — not on every poll of the
    // stall.
    std::string reason;
    if (requestAudioRecovery(reason)) {
        mWatchdogRecoveries.fetch_add(1, std::memory_order_release);
        log("[watchdog] audio device stalled (processCount=%u) — recovering", count);
    }
}

bool ClockworkEngine::requestAudioRecovery(std::string& reason) {
    return requestAudioRecovery(reason, RecoveryIntent{});
}

bool ClockworkEngine::requestAudioRecovery(std::string& reason,
                                           const RecoveryIntent& intent) {
    // Space recoveries: the cooldown covers the client's re-init after a
    // successful promotion — it has to re-establish whatever state it was
    // holding in the DSP, which takes seconds, and a tighter cooldown would
    // race a reinit still in progress. Config, not a constant, so a test can
    // walk a device through several recoveries in seconds rather than tens.
    const int kRecoveryCooldownMs = std::max(0, mCurrentConfig.watchdogRecoveryCooldownMs);

    // Claim the in-flight slot atomically: the watchdog and the /reopen control
    // thread can both reach here, and a load-then-store would let both pass and
    // launch two recoveries back-to-back (the second interrupting the first's
    // client re-init — exactly what the cooldown exists to prevent).
    bool expected = false;
    if (!mReopenInProgress.compare_exchange_strong(expected, true)) {
        reason = "already in progress";
        return false;
    }

    const int64_t now = watchdogNowMs();
    const int64_t last = mLastReopenFinishedAtMs.load();
    const int64_t sinceLast = last != kNeverMs ? now - last : kRecoveryCooldownMs;
    if (sinceLast < kRecoveryCooldownMs) {
        mReopenInProgress.store(false);   // release the slot we just claimed
        std::array<char, 96> msg{};
        snprintf(msg.data(), msg.size(), "cooldown (%lld ms since last)",
                 (long long)sinceLast);
        reason = msg.data();
        return false;
    }

    // Run on the device task lane, not a message thread: the Linux standalone
    // loop pumps none, so a posted recovery would never run there. The
    // lane serialises recovery against every other deferred device mutation;
    // recoverAudio additionally holds the swap gate, which the message-thread device
    // handlers respect.
    postDeviceTask([this, intent]() { recoverAudio(intent); });
    reason = "started";
    return true;
}

void ClockworkEngine::recoverAudio(RecoveryIntent intent) {
    // A recovery can still be queued/starting when shutdown begins; skip rather
    // than operate on a torn-down engine. shutdown() sets mRunning=false and
    // then joins the device task lane: a recovery already past this check
    // completes and is waited on, while one that hasn't started yet
    // early-returns here.
    if (!mRunning.load()) {
        mReopenInProgress.store(false);
        return;
    }

    // Recovery is a full cold swap on a FRESH connection:
    //   1. recreateDeviceSession — a reopen reuses the hibernate-dead CoreAudio
    //      connection; only a brand-new session gets a live, coreaudiod-driven
    //      IO thread.
    //   2. openChosenDevices — the cold swap onto what the user chose (or the
    //      default) on that fresh session, rebuilding the DSP and emitting
    //      /clockwork/setup so a client drops the now-dead pre-outage
    //      timeline and re-establishes what it was tracking.
    //
    // Hold the swap gate across the whole swap. It is recursive, so the switches
    // under it re-taking it is fine — but it MUST be released before the
    // reopen.done broadcast, which re-takes it. Hence the inner scope.
    std::string err;
    bool restored = false;
    SwapResult swap;   // device name/rate/buffer from the cold swap — reused below
    {
        std::unique_lock<std::recursive_timed_mutex> lk;
        const bool gateFree = tryAcquireSwapGate(lk, std::chrono::milliseconds(0));
        if (!gateFree)
            log("[recover] a device change is in flight — waiting for it");
        if (!gateFree && !tryAcquireSwapGate(lk, std::chrono::seconds(1))) {
            // Another thread genuinely holds the gate (a swap in flight) — it will
            // re-establish audio. Tell any /reopen caller it didn't run (so it
            // isn't left waiting), but DON'T stamp the cooldown: no recovery
            // happened, so the watchdog must stay free to retry the moment the
            // gate frees rather than sitting out a 3 s window for nothing.
            broadcastReopenDone(false, {}, 0, 0,
                                "device busy — another swap in progress");
            mReopenInProgress.store(false);
            return;
        }
        PhaseGuard phase(mDevicePhase, DevicePhase::Recovering);
        try {
            // The one message a user gets about a device that keeps time at a
            // rate other than the one it reports. Said here, under the gate,
            // where the device's name can be read; said once, because the
            // policy adopts once — anything after this is a plain log line.
            if (intent.adoptRate > 0) {
                std::string name;
                if (mDevices)
                    if (const auto dev = mDevices->current())
                        name = dev->name;
                if (intent.heldElsewhere)
                    log("[watchdog] '%s' is run at %.0f Hz by another app or "
                           "the system, not the %.0f Hz the engine asked for. "
                           "Playback continues at %.0f Hz.",
                           name.empty() ? "audio device" : name.c_str(),
                           intent.adoptRate, intent.nominalRate, intent.adoptRate);
                else
                    log("[watchdog] '%s' reports %.0f Hz but is delivering "
                           "~%.0f Hz. Playback continues at the measured rate; pitch "
                           "and timing may be slightly off. This is a fault in the "
                           "device or its driver, not in the engine.",
                           name.empty() ? "audio device" : name.c_str(),
                           intent.nominalRate, intent.measuredRate);
            }
            stopAudioSource();                      // detach the dead callback
            recreateDeviceSession();
            swap = openChosenDevices(intent.adoptRate);
            // A chosen device that would not play, with the engine on the
            // default instead, is audio restored — there.
            restored = swap.success
                    && mActiveSource.load() == AudioSource::RealCallback;
            // What the device's driver says it runs at now, read here on the
            // lane rather than waited for from a change report: a device
            // someone else holds at their rate (reconcileOpenDevice logs it)
            // is reported so the watchdog's next verdict carries it, whether
            // or not the other party's re-assertion fires a report in time.
            if (restored && mDevices) {
                const auto live = mDevices->liveState();
                if (live.alive && live.sampleRate > 0)
                    mReportedDeviceRate.store(static_cast<int>(live.sampleRate),
                                              std::memory_order_release);
            }
        } catch (const std::exception& ex) {
            err = std::string("recovery exception: ") + ex.what();
        } catch (...) {
            err = "recovery exception (unknown)";
        }

        // If the swap couldn't bring a source up (recreate opened no device, or
        // an exception aborted mid-swap), run startAudioSource to settle into the
        // right idle state: an explicit-headless build restarts its driver; the
        // default build enters the "waiting for audio device" state, and the
        // watchdog keeps retrying until a device appears.
        if (mActiveSource.load() == AudioSource::None) {
            try {
                startAudioSource();
            } catch (const std::exception& e) {
                log("[recovery] no audio source after the failed recovery: %s", e.what());
            } catch (...) {
                log("[recovery] no audio source after the failed recovery");
            }
        }
    }   // release the gate before sendDeviceReport (which re-takes it)

    // The swap's own reason when the recreate went through: "No sound is coming
    // out of X…" says more than an empty err.
    if (err.empty() && !swap.success && !swap.error.empty())
        err = swap.error;
    log("[recover] %s (err='%s')",
           restored ? "restored real audio" : "device down — watchdog will retry",
           err.c_str());
    if (restored && intent.adoptRate > 0 && intent.heldElsewhere)
        log("[recover] session rate is now %.0f Hz (the rate the device is "
               "run at elsewhere; the engine had opened it at %.0f Hz)",
               swap.sampleRate, intent.nominalRate);
    else if (restored && intent.adoptRate > 0)
        log("[recover] session rate is now %.0f Hz (asked for the measured "
               "~%.0f Hz; the device reported %.0f Hz)",
               swap.sampleRate, intent.adoptRate, intent.nominalRate);

    // Report to the client/GUI over the reopen.done channel. On success a client runs
    // its cold-swap reinit; otherwise it's an informational failure. Report the
    // fields the cold swap already resolved (single source of truth, and no
    // ungated session read out here).
    if (restored)
        broadcastReopenDone(true, swap.deviceName, swap.sampleRate, swap.bufferSize, {});
    else
        broadcastReopenDone(false, {}, 0, 0,
                            err.empty() ? "audio device not yet recovered"
                                          : err);

    if (restored) sendDeviceReport();

    // ALWAYS clear the in-flight flag + stamp the cooldown, even after an
    // exception above — otherwise mReopenInProgress leaks true and the watchdog
    // (which treats it as benign) never recovers again for the rest of the session.
    mLastReopenFinishedAtMs.store(watchdogNowMs());
    mReopenInProgress.store(false);
}

void ClockworkEngine::broadcastReopenDone(bool success, const std::string& deviceName,
                                           double sampleRate, int bufferSize,
                                           const std::string& error) {
    const OscPacket packet = oscPacketOf(1024, [&](osc::OutboundPacketStream& s) {
        s << osc::BeginMessage(CLOCKWORK_SYS("devices/reopen.done"))
          << static_cast<osc::int32>(success ? 1 : 0)
          << deviceName.c_str()
          << static_cast<float>(sampleRate)
          << static_cast<osc::int32>(bufferSize)
          << (error.empty() ? "" : error.c_str())
          << osc::EndMessage;
    });
    mEgress.broadcastToTargets(packet.ptr(), packet.size());
}

void ClockworkEngine::sendSwitchDone(const SwapResult& result,
                                      const std::string& requestedOutput,
                                      const std::string& requestedInput) {
    if (!mEgress.wanted(CLOCKWORK_WANTS_NOTIFY)) return;

    // Wire format (all fields present on every emit):
    //   success(int32),
    //   requestedOutput(str),  requestedInput(str),
    //   actualOutput(str),     actualInput(str),
    //   error(str),                  ← top-level error, "" on success
    //   inputUnavailable(int32),     ← 1 = output opened, input fell back
    //   inputUnavailableReason(str)  ← the driver's words, "" otherwise
    //   sampleRate(int32),           ← the rate and buffer the engine is at
    //   bufferSize(int32)              now, which need not be those asked for
    const OscPacket packet = oscPacketOf(2048, [&](osc::OutboundPacketStream& s) {
        s << osc::BeginMessage(CLOCKWORK_SYS("devices/switch.done"))
          << static_cast<osc::int32>(result.success ? 1 : 0)
          << requestedOutput.c_str()
          << requestedInput.c_str()
          << result.deviceName.c_str()
          << result.inputDeviceName.c_str()
          << result.error.c_str()
          << static_cast<osc::int32>(result.inputUnavailable ? 1 : 0)
          << result.inputUnavailableReason.c_str()
          << static_cast<osc::int32>(result.sampleRate)
          << static_cast<osc::int32>(result.bufferSize)
          << osc::EndMessage;
    });
    mEgress.broadcastToTargets(packet.ptr(), packet.size());
}

void ClockworkEngine::sendDeviceReport(Report when) {
    if (!mEgress.wanted(CLOCKWORK_WANTS_NOTIFY)) return;
    // Serialise session access against device mutations / recovery's
    // recreate. Recursive: the mutation paths call this while holding the gate.
    std::lock_guard<std::recursive_timed_mutex> gate(mSwapMutex);

    // Skip rescan — sendDeviceReport() is usually called right after a
    // device switch, when rescanning would disrupt the freshly-opened device.
    auto allDevices = listDevices(false);
    auto current = currentDevice();
    auto mode    = deviceMode();

    // All list-shaping is policy: see selectReportedDevices for the filter order.
    std::vector<std::string> knownBadInputs;
    if (!current.name.empty())
        for (auto& dev : allDevices)
            if (dev.maxInputChannels > 0
                && isInputKnownBadFor(current.name, dev.name))
                knownBadInputs.push_back(dev.name);

    auto selection = clockwork::device::selectReportedDevices(
        allDevices, current.name, current.inputDeviceName,
        current.typeName, knownBadInputs);
    auto& outputDevices = selection.outputs;
    auto& inputDevices  = selection.inputs;

    // Per-driver device table: the same filtered devices grouped by driver and NOT
    // deduped, so a client can render any driver's list directly rather than inferring
    // it from the flat list below — whose dedupe keeps only the active driver's entry
    // for a shared name (Windows exposes identical endpoint names under WASAPI and
    // DirectSound). Group order follows enumeration order.
    struct DriverGroup {
        std::string driver;
        std::vector<std::string> outputs, inputs;
        std::vector<std::string> outputFlags, inputFlags;   // parallel, "" = none
    };
    std::vector<DriverGroup> deviceTable;
    {
        auto groupFor = [&](const std::string& t) -> DriverGroup& {
            for (auto& g : deviceTable)
                if (g.driver == t) return g;
            deviceTable.push_back({t, {}, {}, {}, {}});
            return deviceTable.back();
        };
        for (auto& dev : selection.outputsByDriver)
            groupFor(dev.typeName).outputs.push_back(dev.name);
        for (auto& dev : selection.inputsByDriver)
            groupFor(dev.typeName).inputs.push_back(dev.name);

        // Capability flags make the table the single source of truth for
        // client dropdowns: the GUI renders rows and their semantics from
        // here instead of synthesizing an "OS Default" entry client-side.
        // Drivers without a native default-follow device get a synthetic
        // flagged row; picking it is translated to system mode by
        // EngineControl (see isSyntheticDefaultPick).
#if defined(__linux__) && defined(CLOCKWORK_PIPEWIRE)
        const std::string nativeFollowDriver = "PipeWire";
        const std::string followName = pipeWireDefaultDeviceName();
        const std::string exclusiveName = pipeWirePatchbayDeviceName();
#else
        const std::string nativeFollowDriver;
        const std::string followName = clockwork::device::kSystemDefaultTableName;
        const std::string exclusiveName;
#endif
        for (auto& g : deviceTable) {
            auto out = clockwork::device::annotateDriverOutputs(
                g.driver, g.outputs, nativeFollowDriver, followName, exclusiveName);
            g.outputFlags = std::move(out.flags);
            if (out.insertSyntheticDefault) {
                g.outputs.insert(g.outputs.begin(), out.syntheticName);
                g.outputFlags.insert(g.outputFlags.begin(), out.syntheticFlags);
            }
            // Inputs carry the same per-device capabilities but never a
            // synthetic default row — "no input" is already an explicit
            // GUI choice, and input-follow semantics ride on the native
            // driver's own entry.
            auto in = clockwork::device::annotateDriverOutputs(
                g.driver, g.inputs, nativeFollowDriver, followName, exclusiveName);
            g.inputFlags = std::move(in.flags);
        }
    }

    // The flat lists (selection.outputs/inputs) arrive deduped by name,
    // active driver's entry winning — see selectReportedDevices step 6.
    log("[device-list] outputs=%zu inputs=%zu currentIn='%s' currentOut='%s'",
            outputDevices.size(), inputDevices.size(),
            current.inputDeviceName.c_str(), current.name.c_str());
    if (selection.suppressReport) {
        log("[device-list] skipping: currentIn set but inputDevices list empty "
                "(transient enumeration, probably mid-swap)");
        return;
    }

    // Build per-driver device table message
    // Format: currentDriver(str), intendedDriver(str), numDrivers(int32),
    //         then per driver: name(str),
    //         numOutputs(int32), then per output: name(str), flags(str),
    //         numInputs(int32),  then per input:  name(str), flags(str).
    //         Flags are comma-separated capability tokens
    //         ("follows-default", "exclusive-duplex", "synthetic"), "" = plain.
    // Counts-first throughout so parsers never type-sniff. The packet is the
    // size the table needs (oscPacketOf), so no table overflows a fixed
    // buffer.
    const OscPacket tablePacket = oscPacketOf(8192, [&](osc::OutboundPacketStream& tableMsg) {
        tableMsg << osc::BeginMessage(CLOCKWORK_SYS("device-table"))
                 << currentDriver().c_str()
                 << mIntendedDriver.c_str()
                 << static_cast<osc::int32>(deviceTable.size());
        for (auto& g : deviceTable) {
            tableMsg << g.driver.c_str()
                     << static_cast<osc::int32>(g.outputs.size());
            for (size_t i = 0; i < g.outputs.size(); ++i) {
                tableMsg << g.outputs[i].c_str();
                tableMsg << (i < g.outputFlags.size() ? g.outputFlags[i].c_str() : "");
            }
            tableMsg << static_cast<osc::int32>(g.inputs.size());
            for (size_t i = 0; i < g.inputs.size(); ++i) {
                tableMsg << g.inputs[i].c_str();
                tableMsg << (i < g.inputFlags.size() ? g.inputFlags[i].c_str() : "");
            }
        }
        tableMsg << osc::EndMessage;
    });

    // Build output device list message
    // Format: mode(str), current(str), device1(str), ..., deviceN(str),
    //         sampleRate(int32), compat1(int32), ..., compatN(int32),
    //         type1(str), ..., typeN(str)
    //   compat: 1 = device supports current rate, 0 = rate change needed
    //   type:   driver type per device, enables the GUI's per-driver
    //           dropdown filter
    const OscPacket devPacket = oscPacketOf(8192, [&](osc::OutboundPacketStream& devMsg) {
        devMsg << osc::BeginMessage(CLOCKWORK_SYS("devices"))
               << (mode.empty() ? "system" : mode.c_str())
               << current.name.c_str();
        for (auto& dev : outputDevices)
            devMsg << dev.name.c_str();
        devMsg << static_cast<osc::int32>(current.activeSampleRate);
        int curRate = static_cast<int>(current.activeSampleRate);
        for (auto& dev : outputDevices) {
            bool compat = false;
            for (auto r : dev.availableSampleRates)
                if (static_cast<int>(r) == curRate)
                    compat = true;
            devMsg << static_cast<osc::int32>(compat ? 1 : 0);
        }
        for (auto& dev : outputDevices)
            devMsg << dev.typeName.c_str();
        devMsg << osc::EndMessage;
    });

    // Build input device list message
    // Format: currentInput(str), numDevices(int32),
    //         name1(str), ..., nameN(str),
    //         type1(str), ..., typeN(str)
    const OscPacket inDevPacket = oscPacketOf(2048, [&](osc::OutboundPacketStream& inDevMsg) {
        inDevMsg << osc::BeginMessage(CLOCKWORK_SYS("input-devices"))
                 << current.inputDeviceName.c_str()
                 << static_cast<osc::int32>(inputDevices.size());
        for (auto& dev : inputDevices)
            inDevMsg << dev.name.c_str();
        for (auto& dev : inputDevices)
            inDevMsg << dev.typeName.c_str();
        inDevMsg << osc::EndMessage;
    });

    // Build hardware info message
    double sr = current.activeSampleRate;
    double outLatMs = sr > 0 ? (current.outputLatencySamples / sr) * 1000.0 : 0.0;
    double inLatMs  = sr > 0 ? (current.inputLatencySamples  / sr) * 1000.0 : 0.0;

    // The device's channel counts (maxOutputChannels / maxInputChannels),
    // falling back to the active ones when it gives none.
    int outCh = current.maxOutputChannels > 0 ? current.maxOutputChannels
                                              : current.activeOutputChannels;
    // Only report an input count when input channels are actually open —
    // maxInputChannels is the device's capability and is non-zero even
    // when inputs are disabled (the patchbay always exposes 16 port
    // names), which would show "in 16" on a device with no input active.
    int inCh  = current.activeInputChannels == 0 ? 0
              : current.maxInputChannels  > 0    ? current.maxInputChannels
                                                 : current.activeInputChannels;

    std::array<char, 1024> info{};
    if (!current.inputDeviceName.empty() && inCh > 0) {
        snprintf(info.data(), info.size(),
                 "Output:      %s (%d ch)\n"
                 "Input:       %s (%d ch)\n"
                 "Driver:      %s\n"
                 "Sample Rate: %.0f Hz\n"
                 "Buffer Size: %d samples\n"
                 "Latency:     %.1f / %.1f ms (out/in)",
                 current.name.c_str(), outCh,
                 current.inputDeviceName.c_str(), inCh,
                 current.typeName.c_str(),
                 sr,
                 current.activeBufferSize,
                 outLatMs, inLatMs);
    } else {
        snprintf(info.data(), info.size(),
                 "Output:      %s (%d ch)\n"
                 "Driver:      %s\n"
                 "Sample Rate: %.0f Hz\n"
                 "Buffer Size: %d samples\n"
                 "Latency:     %.1f ms",
                 current.name.c_str(), outCh,
                 current.typeName.c_str(),
                 sr,
                 current.activeBufferSize,
                 outLatMs);
    }

    // Info message with config data appended
    // Format: info_string, sampleRate(int32), bufferSize(int32),
    //         numRates(int32), rate1..rateN, numBufs(int32), buf1..bufN,
    //         numDrivers(int32), driver1..driverN, currentDriver(str),
    //         outputChannels(int32), inputChannels(int32),
    //         outputLatencySamples(int32),
    //         intendedDriver(str — pending switchDriver pick, "" = none)
    // Trailing fields are positional and optional: parsers pop in this
    // exact order, so new fields append at the END only.
    auto drivers = listDrivers();
    auto curDriver = currentDriver();

    // The rates the output and the input both offer (a paired device offers
    // its pair's already); the output's alone when no input is open.
    std::vector<double> usableRates = current.availableSampleRates;
    if (!current.inputDeviceName.empty()) {
        for (auto& dev : allDevices) {
            if (dev.name == current.inputDeviceName) {
                std::vector<double> intersection;
                for (auto r : current.availableSampleRates)
                    for (auto ir : dev.availableSampleRates)
                        if (static_cast<int>(r) == static_cast<int>(ir))
                            intersection.push_back(r);
                if (!intersection.empty())
                    usableRates = intersection;
                break;
            }
        }
    }

    const OscPacket infoPacket = oscPacketOf(4096, [&](osc::OutboundPacketStream& infoMsg) {
        infoMsg << osc::BeginMessage(CLOCKWORK_SYS("info"))
                << info.data()
                << static_cast<osc::int32>(current.activeSampleRate)
                << static_cast<osc::int32>(current.activeBufferSize)
                << static_cast<osc::int32>(usableRates.size());
        for (auto r : usableRates)
            infoMsg << static_cast<osc::int32>(r);

        // Same intersection for buffer sizes.
        std::vector<int> usableBufferSizes = current.availableBufferSizes;
        if (!current.inputDeviceName.empty()) {
            for (auto& dev : allDevices) {
                if (dev.name == current.inputDeviceName) {
                    std::vector<int> intersection;
                    for (auto b : current.availableBufferSizes)
                        for (auto ib : dev.availableBufferSizes)
                            if (b == ib)
                                intersection.push_back(b);
                    if (!intersection.empty())
                        usableBufferSizes = intersection;
                    break;
                }
            }
        }

        // Raw CoreAudio lists non-powers-of-two (14, 24, 48, 96) and extremes
        // (16, 8192); the powers of two from 16 to 2048 are the useful ones. (A
        // drift-compensated pair offers none below 256 already.)
        //
        // A DISPLAY filter, not a safety net: -Z / -z and sound_card_buffer_size
        // still force any value.
        {
            static const std::set<int> canonical = {16, 32, 64, 128, 256, 512, 1024, 2048};
            std::vector<int> filtered;
            for (int b : usableBufferSizes)
                if (canonical.count(b)) filtered.push_back(b);
            if (!filtered.empty()) usableBufferSizes = std::move(filtered);
            // Also ensure the currently-active buffer size is represented so
            // the GUI dropdown can display the correct selection when a
            // non-canonical size was forced via CLI / TOML.
            if (current.activeBufferSize > 0) {
                bool present = false;
                for (int b : usableBufferSizes)
                    if (b == current.activeBufferSize) { present = true; break; }
                if (!present) {
                    usableBufferSizes.insert(usableBufferSizes.begin(), current.activeBufferSize);
                }
            }
        }

        infoMsg << static_cast<osc::int32>(usableBufferSizes.size());
        for (auto b : usableBufferSizes)
            infoMsg << static_cast<osc::int32>(b);
        infoMsg << static_cast<osc::int32>(drivers.size());
        for (auto& d : drivers)
            infoMsg << d.c_str();
        infoMsg << curDriver.c_str();
        // The device's counts (outCh/inCh), as the banner has them, so a GUI
        // can render them directly.
        infoMsg << static_cast<osc::int32>(outCh);
        infoMsg << static_cast<osc::int32>(inCh);
        // Device output latency: DSP-computed audio reaches the speaker this
        // many samples later.
        infoMsg << static_cast<osc::int32>(current.outputLatencySamples);
        // Pending driver pick (switchDriver with no openable device yet).
        // curDriver stays truthful about the audio path; this lets the GUI
        // keep its driver dropdown on the user's uncommitted choice — and,
        // when empty, tells it no pick is pending so a stale local override
        // must follow curDriver instead of pinning forever.
        infoMsg << mIntendedDriver.c_str();
        infoMsg << osc::EndMessage;
    });

    // A change to the list that the report does not show (a device it leaves
    // out coming and going) tells the clients nothing.
    std::string report;
    for (const OscPacket* p : { &tablePacket, &devPacket, &inDevPacket, &infoPacket })
        report.append(reinterpret_cast<const char*>(p->ptr()), p->size());
    if (when == Report::IfChanged && report == mLastDeviceReport) {
        log("[device-list] unchanged for clients — not reported");
        return;
    }
    mLastDeviceReport = std::move(report);

    // Fan out to all registered notify subscribers via the transport. The
    // table goes first so a client already holds the grouped lists when the
    // flat messages trigger its UI rebuild (relay order is not guaranteed;
    // clients must still tolerate either order).
    mEgress.broadcastToTargets(tablePacket.ptr(), tablePacket.size());
    mEgress.broadcastToTargets(devPacket.ptr(), devPacket.size());
    mEgress.broadcastToTargets(inDevPacket.ptr(), inDevPacket.size());
    mEgress.broadcastToTargets(infoPacket.ptr(), infoPacket.size());
}

bool ClockworkEngine::interceptBufferFreed(const uint8_t* /*data*/, uint32_t /*size*/) {
    /*
     * Off the audio thread, and nothing else: the frees of the host's memory
     * that a block parked go back (clockwork_heap.h).
     *
     * A guest hands blocks back through DspHost::free_bytes, which carries a
     * pointer and no name — nothing here parses a message to find one.
     */
    clockwork_release_parked_frees(mCore);
    return false;
}

// --- Purge ---

void ClockworkEngine::purge(const char* reason) {
    // Refuse pending IN-ring messages for the guest to their senders, with
    // the reason (docs/RESTARTS.md: nothing dropped without a word): marked,
    // here on the audio thread, before the block that follows the stall, and
    // refused by its drain. The schedule held for the moment that has gone
    // goes with them.
    clockwork_ingress_mark(mCore, reason);
    clear_scheduler(mCore);
}

// --- Variadic send helpers ---

void ClockworkEngine::sendBundle(double ntpTimeSec, std::initializer_list<OscPacket> messages) {
    const uint64_t tag = clockwork::Timetag::fromNtpSeconds(ntpTimeSec).ntp();
    auto pkt = OscBuilder::bundle(tag, messages);
    sendOSC(pkt.ptr(), pkt.size());
}

// --- Device management ---

std::vector<DeviceInfo> ClockworkEngine::listDevices(bool rescan) const {
    // Serialise session access against device mutations / recovery's
    // recreate (see mSwapMutex). Recursive: mutation paths call this under the
    // gate. Lock order is always gate-then-mListDevicesMutex.
    std::lock_guard<std::recursive_timed_mutex> gate(mSwapMutex);
    std::vector<DeviceInfo> result;
    if (!mDevices) return result;

    // Cache hit — see ClockworkEngine.h for the rationale (WASAPI probing is
    // ~10 s for a typical device set, called multiple times during boot).
    // rescan=true refreshes it.
    if (!rescan) {
        std::lock_guard<std::mutex> lk(mListDevicesMutex);
        if (!mCachedDevices.empty())
            return mCachedDevices;
    }

    // What the driver says of a device without opening it (its traits), and
    // its channels where no probe answered: the driver's count when it can
    // say, else a placeholder of 2 out / 1 in that decisions don't trust
    // (out/inChannelsProbed stay false).
    auto takeTraits = [](DeviceInfo& info, const smoothie::DeviceTraits& t) {
        info.wireless       = t.wireless;
        info.isVirtual      = t.isVirtual;
        info.aggregateClass = t.aggregateClass;
        info.pairs          = t.pairs;
        info.kind           = t.kind;
    };
    auto fillOutputs = [](DeviceInfo& info, const smoothie::DeviceTraits& t) {
        if (info.maxOutputChannels != 0) return;
        info.maxOutputChannels = t.outputChannels >= 0 ? t.outputChannels : 2;
        info.outChannelsProbed = t.outputChannels > 0;
    };
    auto takeTraitRates = [](DeviceInfo& info, const smoothie::DeviceTraits& t) {
        if (t.sampleRates.empty()) return false;
        info.availableSampleRates = t.sampleRates;
        info.availableBufferSizes = t.bufferSizes;
        return true;
    };
    auto fillInputs = [](DeviceInfo& info, const smoothie::DeviceTraits& t) {
        if (info.maxInputChannels != 0) return;
        info.maxInputChannels = t.inputChannels >= 0 ? t.inputChannels : 1;
        info.inChannelsProbed = t.inputChannels > 0;
    };

    // A device its driver describes without opening it (traits with its
    // rates — CoreAudio's do) is never opened to be asked: a probe of a
    // device a live aggregate holds can stop the aggregate. Others are
    // probed, once each, never the one open — its handle is live.
    std::string activeDeviceName;
    if (const auto dev = mDevices->current())
        activeDeviceName = dev->name;

    // A device's rates, buffer sizes and channels, from a device created to
    // be asked (a probe), kept by driver, name and direction (mDeviceProbes):
    // each is probed once, not on every rescan.
    auto takeProbe = [](DeviceInfo& info, const DeviceInfo& probe) {
        info.availableSampleRates = probe.availableSampleRates;
        info.availableBufferSizes = probe.availableBufferSizes;
        info.maxOutputChannels    = probe.maxOutputChannels;
        info.maxInputChannels     = probe.maxInputChannels;
        info.outChannelsProbed    = probe.outChannelsProbed;
        info.inChannelsProbed     = probe.inChannelsProbed;
    };
    std::set<std::string> probesListed;   // the rest are forgotten below
    auto probe = [&](const std::string& driver, const std::string& name,
                     bool asInput) -> const DeviceInfo* {
        const std::string key = driver + '\x1f' + name + (asInput ? "\x1fin" : "\x1fout");
        probesListed.insert(key);
        if (auto it = mDeviceProbes.find(key); it != mDeviceProbes.end())
            return &it->second;
        if (name == activeDeviceName) return nullptr;
        const auto asked = mDevices->probe(driver, name, asInput);
        if (!asked) return nullptr;              // asked again next time
        DeviceInfo probed;
        probed.availableSampleRates = asked->sampleRates;
        probed.availableBufferSizes = asked->bufferSizes;
        probed.maxOutputChannels    = asked->outputChannels;
        probed.maxInputChannels     = asked->inputChannels;
        // Only the side the device was created on is authoritative: one
        // created output-only reports no input channels even on a
        // full-duplex device (the input merge below probes that side).
        probed.outChannelsProbed = probed.maxOutputChannels > 0;
        probed.inChannelsProbed  = probed.maxInputChannels > 0;
        return &(mDeviceProbes[key] = std::move(probed));
    };

    for (const auto& driver : mDevices->drivers()) {
        if (rescan) mDevices->scan(driver);

        // ASIO names come from the registry, so an installed-but-unloadable
        // driver is listed exactly like a working one. Drop the ones the
        // Windows loader rejects outright — probing them yields no channels,
        // and the 0 -> 2/1 fallback below would dress them up as usable.
        const std::set<std::string> unloadable =
            driver == "ASIO" ? clockwork::device::unloadableAsioDrivers(mCore)
                             : std::set<std::string>{};

        for (const auto& name : mDevices->deviceNames(driver, false)) {
            if (unloadable.count(name)) continue;
            DeviceInfo info;
            info.name = name;
            info.typeName = driver;
            const auto traits = mDevices->traits(driver, name);
            takeTraits(info, traits);

            if (!takeTraitRates(info, traits))
                if (auto* probed = probe(driver, name, false))
                    takeProbe(info, *probed);
            fillOutputs(info, traits);

            result.push_back(std::move(info));
        }

        // Enumerate input devices. A full-duplex device (e.g. a MOTU
        // soundcard with both playback and capture) shows up in both the
        // output and input enumerations with the same name. Merge the
        // input-side info into the existing entry so full-duplex inputs are
        // recorded and the GUI's input dropdown shows them.
        for (const auto& name : mDevices->deviceNames(driver, true)) {
            if (unloadable.count(name)) continue;

            DeviceInfo* existing = nullptr;
            for (auto& e : result) {
                if (e.name == name && e.typeName == driver) {
                    existing = &e;
                    break;
                }
            }

            const auto traits = mDevices->traits(driver, name);
            if (existing) {
                if (traits.inputChannels < 0)
                    if (auto* probed = probe(driver, name, true)) {
                        existing->maxInputChannels = probed->maxInputChannels;
                        existing->inChannelsProbed = existing->maxInputChannels > 0;
                    }
                fillInputs(*existing, traits);
                continue;
            }

            // Input-only device (e.g. MacBook Pro Microphone).
            DeviceInfo info;
            info.name = name;
            info.typeName = driver;
            takeTraits(info, traits);

            if (!takeTraitRates(info, traits))
                if (auto* probed = probe(driver, name, true))
                    takeProbe(info, *probed);
            fillInputs(info, traits);

            result.push_back(std::move(info));
        }
    }

    // A device no longer listed is forgotten: plugged back in, it is
    // probed as it is then.
    for (auto it = mDeviceProbes.begin(); it != mDeviceProbes.end();)
        it = probesListed.count(it->first) ? std::next(it) : mDeviceProbes.erase(it);

    {
        std::lock_guard<std::mutex> lk(mListDevicesMutex);
        mCachedDevices = result;
    }
    return result;
}

bool ClockworkEngine::isSyntheticDefaultPick(const std::string& name) const {
    if (name != clockwork::device::kSystemDefaultTableName)
        return false;
    // A driver with a real device of this name (PipeWire) makes it a
    // literal pick; everywhere else the row exists only in the table.
    const std::string driver = currentDriver();
    for (const auto& dev : listDevices(false))
        if (dev.typeName == driver && dev.name == name)
            return false;
    return true;
}

CurrentDeviceInfo ClockworkEngine::currentDevice() const {
    // Serialise session access against device mutations / recovery's
    // recreate (see mSwapMutex). Recursive: mutation paths call this under gate.
    std::lock_guard<std::recursive_timed_mutex> gate(mSwapMutex);
    CurrentDeviceInfo info;
    if (!mDevices) return info;
    const auto dev = mDevices->current();
    if (!dev) return info;

    info.name     = dev->name;
    info.typeName = dev->driver;
    info.activeSampleRate     = dev->sampleRate;
    info.activeBufferSize     = dev->bufferFrames;
    info.controlBlockSize     = mProcessor.bufferLength();
    info.activeOutputChannels = dev->activeOutputs;
    info.activeInputChannels  = dev->activeInputs;
    info.outputLatencySamples = dev->outputLatencyFrames;
    info.inputLatencySamples  = dev->inputLatencyFrames;
    // Where the open inputs come from, and none with no input channel open
    // (smoothie_devices.h): an ASIO driver's one device carries both.
    info.inputDeviceName      = dev->inputName;
    info.availableSampleRates = dev->sampleRates;
    info.availableBufferSizes = dev->bufferSizes;
    info.maxOutputChannels    = dev->outputs;
    info.maxInputChannels     = dev->inputs;
    return info;
}

// ── Audio source state machine ──────────────────────────────────────────────
//
// See the contract on the enum/helpers in ClockworkEngine.h.

ClockworkEngine::AudioSource ClockworkEngine::desiredAudioSource() const {
    if (mDevices && mDevices->isOpen())
        return AudioSource::RealCallback;
    // Headless is an EXPLICIT mode only — the test harness and a host that
    // drives no device. For the default engine, no open device means None: a waiting
    // state the watchdog recovers from when a device appears.
    if (mHeadless)
        return AudioSource::Headless;
    return AudioSource::None;
}

bool ClockworkEngine::startAudioSource() {
    if (mActiveSource.load() != AudioSource::None) {
        // Should be unreachable: every caller stops before starting. Said
        // loudly, and not a crash in a user's session.
        log(
                "[engine] BUG: startAudioSource called while %s already active",
                mActiveSource.load() == AudioSource::RealCallback ? "RealCallback" : "Headless");
        return true;
    }

    // Manual-pump mode (tests): start no audio source at all. The caller owns
    // process_audio() on its own thread, and an autonomous source here would give two
    // concurrent callers — a data race on the whole engine state. mActiveSource stays
    // None so shutdown's stopAudioSource() no-ops.
    if (mCurrentConfig.manualAudioPump) {
        log(
                "[engine] manual audio pump — no audio source started; "
                "caller drives process_audio()");
        mActiveSource.store(AudioSource::None, std::memory_order_release);
        reportAudioSource();
        return true;
    }

    uint32_t before = mProcessor.processCount.value.load(std::memory_order_acquire);

    const AudioSource desired = desiredAudioSource();
    if (desired == AudioSource::RealCallback) {
        // Bracket the attach with log lines: a silent process death in this
        // window is only localisable if the log shows exactly how far the
        // attach got — nothing after
        // "attaching" = died inside the driver's start path; "attached" but no
        // "[smoothie] first audio callback" = died before the device's IO thread
        // reached our callback. The gateway thread drains the ring on its own,
        // so the lines reach the host even when this thread never returns.
        {
            const auto dev = mDevices->current();
            log("[engine] attaching audio callback to device '%s'",
                    dev ? dev->name.c_str() : "(none)");
        }
        mDevices->attach(mProcessor);
        log("[engine] audio callback attached — waiting for first tick");
        mActiveSource.store(AudioSource::RealCallback, std::memory_order_release);
    } else if (desired == AudioSource::Headless) {
        // Explicit headless (mHeadless): tests, and a host that drives no device.
        mHeadlessDriver->configure(&mProcessor,
                                   mCurrentConfig.sampleRate,
                                   mCurrentConfig.bufferSize,
                                   mCurrentConfig.numOutputChannels,
                                   mCurrentConfig.numInputChannels);
        mHeadlessDriver->setClockworkClock(&mClockworkClock);
        mHeadlessDriver->setLinkAudio(&mLinkAudio);
        mHeadlessDriver->setCore(mCore);
        mHeadlessDriver->setMetrics(mMetrics);
        mHeadlessDriver->setPacer(mCurrentConfig.headlessPacer);
        mHeadlessDriver->start();
        mActiveSource.store(AudioSource::Headless, std::memory_order_release);
    } else {
        // No audio device open: stay sourceless and surface it. The watchdog
        // keeps trying to open a device and cold-swaps in when one appears
        // (plug in / wake). audioSource()==None with a device session is the
        // "waiting for audio device" state.
        mActiveSource.store(AudioSource::None, std::memory_order_release);
        log("[engine] no audio device available — engine is idle and will "
               "recover when one appears");
        sendDeviceReport();   // GUI sees an empty current device
        reportAudioSource();
        return true;          // nothing will tick; don't wait for a first block
    }

    const bool ticked = waitForFirstAudioTick(before);
    reportAudioSource();
    return ticked;
}

const char* ClockworkEngine::audioSourceName() const {
    if (mCurrentConfig.manualAudioPump) return "requests";
    switch (mActiveSource.load(std::memory_order_acquire)) {
    case AudioSource::RealCallback: return "device";
    case AudioSource::Headless:     return "timer";
    case AudioSource::None:         break;
    }
    return "none";
}

void ClockworkEngine::reportAudioSource() {
    // snapshotStateTo() takes the same lock. If a client registers while the
    // source changes, it receives the snapshot and the change in the order
    // they happened, and the last value it receives is the current source.
    std::lock_guard<std::mutex> lock(mAudioSourceReportMutex);
    if (!mAudioSourceReports) return;
    const char* now = audioSourceName();
    if (mReportedAudioSource && std::strcmp(mReportedAudioSource, now) == 0) return;
    mReportedAudioSource = now;
    log("[engine] audio source: %s", now);
    mEgress.sendAudioSource(now);
}

void ClockworkEngine::stopAudioSource() {
    switch (mActiveSource.load()) {
    case AudioSource::None:
        return;
    case AudioSource::RealCallback:
        // The device keeps running, silent, until it is closed or another
        // opened; the session's change reports go on regardless.
        if (mDevices) mDevices->detach();
        break;
    case AudioSource::Headless:
        mHeadlessDriver->stop();
        break;
    }
    mActiveSource.store(AudioSource::None, std::memory_order_release);
}

void ClockworkEngine::fadeOutAndPause() {
    // Only a device the session runs is waited for. The headless driver is
    // heard by no one, and an embedder's pump may not call while a restart
    // waits: its blocks are dropped from the teardown on, silent.
    if (mActiveSource.load(std::memory_order_acquire) == AudioSource::RealCallback) {
        mProcessor.fadeOut();
        // Patience: three of the device's buffers without a block, and never
        // less than 250 ms, well past any stall a busy machine gives a thread;
        // a second in all, for a device that calls on but slowly. Only a
        // device that has stopped calling waits it out.
        using namespace std::chrono;
        const int rate   = std::max(1, mProcessor.nominalSampleRate());
        const int buffer = std::max(1, mProcessor.deviceBufferSize());
        const auto patience = std::max<microseconds>(milliseconds(250),
                                                     microseconds(3'000'000LL * buffer / rate));
        const auto start = steady_clock::now();
        auto lastBlock = start;
        uint32_t count = mProcessor.processCount.value.load(std::memory_order_acquire);
        while (!mProcessor.isPaused()) {
            const auto giveUp = std::min(lastBlock + patience, start + seconds(1));
            if (steady_clock::now() >= giveUp) {
                log("[engine] restart: the device stopped calling before its fade-out ended");
                break;
            }
            // Asleep until the next block: the audio thread pauses itself at
            // the fade's end before it counts that block.
            if (clockwork::wait_until(mProcessor.processCount, count, giveUp)) {
                count     = mProcessor.processCount.value.load(std::memory_order_acquire);
                lastBlock = steady_clock::now();
            }
        }
    }
    mProcessor.pause();
}

bool ClockworkEngine::waitForFirstAudioTick(uint32_t before) {
    constexpr int kTimeoutMs = 5000;
    const auto start = std::chrono::steady_clock::now();
    const bool ticked = clockwork::wait_until(mProcessor.processCount, before,
                                              start + std::chrono::milliseconds(kTimeoutMs));
    if (!ticked) {
        log(
                "[engine] WARNING: audio callbacks not firing after %d ms, "
                "engine is alive but the audio thread has not started", kTimeoutMs);
    } else {
        auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start).count();
        log("[engine] audio callbacks started (%lld ms)",
                       static_cast<long long>(elapsedMs));
    }
    return ticked;
}

std::string ClockworkEngine::driverWithADefault() {
    // The boot's driver when it has a default, otherwise the first that does:
    // on Windows, back from ASIO to the driver it booted on, or to WASAPI if it
    // booted on ASIO. A driver's names are only known once it has looked; the
    // current one has, and is not looked through again under its open device.
    const std::string current = mDevices->driver();
    auto namesADefault = [this, &current](const std::string& driver) {
        if (!mDevices->defaultDevice(driver, false).empty()) return true;
        if (driver == current) return false;
        mDevices->scan(driver);
        return !mDevices->defaultDevice(driver, false).empty();
    };
    const auto drivers = mDevices->drivers();
    for (const auto& driver : drivers)
        if (driver == mBootDriver && namesADefault(driver))
            return mBootDriver;
    for (const auto& driver : drivers)
        if (namesADefault(driver)) return driver;
    return {};
}

std::string ClockworkEngine::reinitialiseWithDefaultsPreservingConfig() {
    // The session's, from the engine's own record: recovery calls this on a
    // device session it has just made, which knows nothing of the engine's.
    int prevRate = mCurrentConfig.sampleRate;
    int prevBufSize = mCurrentConfig.bufferSize;

    // "System default" means nothing on a driver with none (ASIO). Ask a
    // driver that has one instead (driverWithADefault).
    std::string driver = mDevices->driver();
    if (mDevices->defaultDevice(driver, false).empty()) {
        const std::string target = driverWithADefault();
        if (!target.empty() && target != driver) {
            log("[device-setup] system default requested from %s, which "
                    "has none — using %s's", driver.c_str(), target.c_str());
            driver = target;
        }
    }

    if (const auto err = openDefaults(0, 2, driver); !err.empty()) return err;

    // Don't second-guess the negotiation on wireless devices. AirPlay and
    // Bluetooth negotiate a specific buffer size with the remote end; the driver reports
    // many as available but only the negotiated one delivers audio, and forcing
    // another runs the IOProc — scope stays happy — while the speakers are silent.
    // Non-wireless devices keep the user's previous rate and buffer so GUI selections
    // survive System Output toggles.
    const auto dev = mDevices->current();
    const auto settled = mDevices->settled();
    if (!dev || !settled) return "the default device closed as it opened";
    auto request = *settled;
    const bool isWireless = mDevices->traits(dev->driver, dev->name).wireless;
    if (!isWireless) {
        request.sampleRate = static_cast<double>(prevRate);
        request.bufferFrames = prevBufSize;
        mDevices->open(request);
    } else {
        // Wireless device now active. AirPlay 1 negotiates 44.1 kHz, but AirPlay 2
        // receivers commonly support 48. Probe the device's rates and force prevRate if
        // it is there, so a modern receiver does not downgrade a 48 kHz session.
        bool forcedPrev = false;
        bool prevSupported = false;
        for (auto r : dev->sampleRates) {
            if (static_cast<int>(r) == prevRate) {
                prevSupported = true;
                break;
            }
        }
        if (prevSupported && static_cast<int>(request.sampleRate) != prevRate) {
            const double negotiated = request.sampleRate;
            request.sampleRate = static_cast<double>(prevRate);
            const auto err2 = mDevices->open(request);
            if (err2.empty()) {
                forcedPrev = true;
                log("[device-setup] reinit: wireless device supports "
                        "prev rate %d — forcing it (was %.0f)",
                        prevRate, negotiated);
            } else {
                log("[device-setup] reinit: reopening at prev rate %d "
                        "failed on wireless (%s), keeping negotiated",
                        prevRate, err2.c_str());
            }
        }
        if (!forcedPrev) {
            log("[device-setup] reinit: keeping the negotiated rate=%.0f buf=%d "
                    "for wireless device (prev rate=%d buf=%d)",
                    dev->sampleRate, dev->bufferFrames, prevRate, prevBufSize);
        }
    }
    return {};
}

double ClockworkEngine::takeOpenDeviceGeometry(double fallbackRate, bool inputWasDropped) {
    const auto dev = mDevices ? mDevices->current() : std::nullopt;
    const double rate = dev ? dev->sampleRate : fallbackRate;
    sessionRateOpened(rate);

    // Aim the DSP's channel ceilings at the device. The rebuild is built at
    // whatever these say; without the update it stays at the boot-time count,
    // so audio written to a higher channel (e.g. channel 2 with 4-channel
    // Loopback) lands on an internal private channel instead of on hardware.
    if (dev) {
        const int newOut = dev->activeOutputs;
        const int newIn  = dev->activeInputs;
        if (newOut > 0) mCurrentConfig.numOutputChannels = newOut;
        // Respect inputWasDropped: when we've dropped input because the new
        // output doesn't pair with it, keep the previously-remembered input
        // count in config but build the DSP with zero inputs for this rebuild.
        if (!inputWasDropped || newIn > 0) mCurrentConfig.numInputChannels = newIn;
        clockwork_set_channel_ceilings(
            mCore, static_cast<uint32_t>(inputWasDropped ? 0 : newIn),
            static_cast<uint32_t>(mCurrentConfig.numOutputChannels));
    }
    return rate;
}

// ── One restart, whatever started it (ClockworkEngine.h) ─────────────────────

ClockworkEngine::Restart::Restart(ClockworkEngine& engine, bool cold)
    : mEngine(engine), mCold(cold) {}

ClockworkEngine::Restart::~Restart() {
    // An exit that never resumed audio: the pass is released here, and the
    // gate as mGate goes. The processor stays paused; the swap that
    // returned early reports what state the engine is in.
    if (mCold && !mResumed) mEngine.resumeControlPass();
}

void ClockworkEngine::Restart::announce() {
    if (mCold) mEngine.setEngineState(EngineState::Restarting, "rate-change");
}

// Where the peer's messages for a generation end in its command ring: the
// plane's sequence now (mPeerMarks). With the control pass parked, so its
// drain is not running; without the peer's writer lock, which a peer that
// died writing would hold for good — a frame mid-write lands either side,
// and is answered either way.
void ClockworkEngine::markPeerPlane(const char* reason) {
    if (auto* plane = mPeerPlane.load(std::memory_order_acquire))
        mPeerMarks.set(static_cast<uint32_t>(plane->cmd_sequence.load(std::memory_order_acquire)),
                       mPeerClosing, reason);
}

ClockworkEngine::Restart::Facts ClockworkEngine::Restart::deviceFacts() const {
    const auto dev = mEngine.mDevices ? mEngine.mDevices->current() : std::nullopt;
    if (dev) return { static_cast<int>(dev->sampleRate), dev->bufferFrames };
    return { mEngine.mCurrentConfig.sampleRate, mEngine.mCurrentConfig.bufferSize };
}

void ClockworkEngine::Restart::teardown() {
    mFactsBefore = deviceFacts();
    // The schedule is the instance's, and empty from restarting
    // (docs/RESTARTS.md, rule 6). Messages waiting in the in ring for the
    // instance are answered by the teardown's mark (destroy_dsp): until
    // then, a block of the fade takes them as any block would.
    if (mCold) clear_scheduler(mEngine.mCore);
    mEngine.fadeOutAndPause();
    // A cold restart re-inits the arena (destroy_dsp / rebuild_dsp →
    // init_memory) that the control pass works over — parked until the
    // arena is back, whoever runs it.
    if (mCold) {
        mParked = mEngine.parkControlPass();
        if (mEngine.testControlParked) mEngine.testControlParked();
    }
    mEngine.stopAudioSource();
    // A manual pump is not a source the engine can stop: it renders whenever
    // its caller's thread arrives. From here until audio resumes it tries
    // the core's gate and drops its block (pumpAudioCallback, pumpDevice),
    // so no pumped block renders against an instance being torn down or
    // built. Taken waiting, after the source has stopped: a block already
    // rendering finishes first.
    mGate = std::make_unique<clockwork::GateHold>(mEngine.mCore, CLOCKWORK_ENTRY_CONTROL, clockwork::GateHold::Take::Wait);
    // The instance goes first: its teardown answers what was still in the
    // in ring for it (destroy_dsp, docs/RESTARTS.md), and those answers
    // have to be on the rings before the drain.
    // And what a peer wrote for it in its own ring, which the parked pass
    // takes only once the swap is over: marked as the closing generation's.
    if (mCold) {
        mEngine.mPeerClosing = mEngine.generation();
        mEngine.markPeerPlane(CLOCKWORK_REFUSED_REBUILDING);
        destroy_dsp(mEngine.mCore);
    }
    // Deliver what is on the egress rings now, not when audio resumes: the
    // pass is parked for the whole swap, and a device can take seconds to
    // open. That includes the recovery notice, this swap's state change,
    // the old instance's last replies and the teardown's refusals. The
    // reply rings outlive the instance, so nothing is lost by waiting; it
    // is only late.
    if (mCold) drain();
}

void ClockworkEngine::Restart::drain() {
    // The pass is parked, so this thread is the rings' only reader. (A host
    // that drains the egress itself is a reader the engine cannot park, and
    // drains its own.)
    if (mParked && !mEngine.mCurrentConfig.hostDrainsEgress) mEngine.drainEgressNow();
}

void ClockworkEngine::Restart::build(double rate) {
    // What a peer wrote while there was no instance: marked as such, for the
    // pass to refuse when it takes the plane again.
    mEngine.markPeerPlane(CLOCKWORK_REFUSED_NO_INSTANCE);
    // The device's callback, which the new instance's setup names.
    const auto dev = mEngine.mDevices ? mEngine.mDevices->current() : std::nullopt;
    const int buffer = dev ? dev->bufferFrames : mEngine.mCurrentConfig.bufferSize;
    rebuild_dsp(mEngine.mCore, rate, static_cast<uint32_t>(buffer));
}

bool ClockworkEngine::Restart::resumeAudio() {
    // The instance survived; a fact its setup announced may have changed
    // (a bigger buffer, a rate it takes live): announce it on the ring
    // before the instance runs again.
    if (!mCold) {
        const Facts now = deviceFacts();
        if (now != mFactsBefore) clockwork_announce_facts(mEngine.mCore, now.rate, static_cast<uint32_t>(now.buffer));
    }
    if (mCold) mEngine.resumeControlPass();
    mResumed = true;
    const bool delivered = mEngine.startAudioSource();
    // Run at another rate than it was opened at: nothing is let out at the
    // wrong speed. The processor stays paused, and switchDevice opens the
    // device again at its own rate.
    mEngine.mHeldRateFound = delivered ? mEngine.rateHeldElsewhere() : 0.0;
    if (mEngine.mHeldRateFound == 0.0) mEngine.mProcessor.resume();
    mGate.reset();
    return delivered;
}

void ClockworkEngine::Restart::escalateToCold() {
    if (mCold) return;
    mCold = true;
    // Audio is stopped and the gate held (teardown); what a cold announce
    // and teardown add, in their order.
    mEngine.setEngineState(EngineState::Restarting, "rate-change");
    clear_scheduler(mEngine.mCore);
    mParked = mEngine.parkControlPass();
    if (mEngine.testControlParked) mEngine.testControlParked();
    mEngine.mPeerClosing = mEngine.generation();
    mEngine.markPeerPlane(CLOCKWORK_REFUSED_REBUILDING);
    destroy_dsp(mEngine.mCore);
    drain();
}

double ClockworkEngine::rateHeldElsewhere() {
    if (mAdoptingHeldRate || !mDevices
        || mActiveSource.load(std::memory_order_acquire) != AudioSource::RealCallback)
        return 0.0;
    const int session = mProcessor.nominalSampleRate();
    const int buffer  = mProcessor.deviceBufferSize();
    if (session <= 0 || buffer <= 0) return 0.0;

    // A third of a second of the device's blocks, counted whether or not the
    // processor is paused. A device that stops calling is not this
    // function's to judge: a second, and nothing is said.
    using namespace std::chrono;
    const uint32_t want = static_cast<uint32_t>(std::max(16, session / (3 * buffer)));
    const uint32_t first = mProcessor.processCount.value.load(std::memory_order_acquire);
    const auto start = steady_clock::now();
    const auto giveUp = start + seconds(1);
    uint32_t count = first;
    while (count - first < want && steady_clock::now() < giveUp) {
        clockwork::wait_until(mProcessor.processCount, count, giveUp);
        count = mProcessor.processCount.value.load(std::memory_order_acquire);
    }
    const double elapsed = duration<double>(steady_clock::now() - start).count();
    if (count - first < want || elapsed <= 0.0) return 0.0;
    const double ratio = static_cast<double>(count - first) * buffer / (elapsed * session);

    // The driver's word, read after the blocks: CoreAudio reports a rate
    // the engine has itself just set only some time later, so a report of
    // another rate is believed only when the blocks came at that rate and
    // not at the session's.
    const auto live = mDevices->liveState();
    const double reported = live.alive ? live.sampleRate : 0.0;
    mReportedDeviceRate.store(static_cast<int>(reported > 0 ? reported : session),
                              std::memory_order_release);
    if (reported <= 0.0 || static_cast<int>(reported) == session) return 0.0;
    const double held = reported / session;
    return std::abs(ratio - held) < std::abs(ratio - 1.0) ? reported : 0.0;
}

SwapResult ClockworkEngine::adoptHeldRate(double heldRate) {
    const auto dev = mDevices ? mDevices->current() : std::nullopt;
    const std::string name = dev ? dev->name : std::string("audio device");
    const int asked = mProcessor.nominalSampleRate();
    log("[device-setup] '%s' is run at %.0f Hz by another app or the system, "
            "not the %d Hz the engine asked for. Nothing has been played on it yet: "
            "opening it again at %.0f Hz.",
            name.c_str(), heldRate, asked, heldRate);
    mAdoptingHeldRate = true;
    SwapResult swap = reopenCurrentDevice(heldRate);
    mAdoptingHeldRate = false;
    // Whatever became of the reopen, the engine is not left silent.
    if (mProcessor.isPaused()) mProcessor.resume();
    if (swap.success) {
        log("[device-setup] session rate is now %.0f Hz (the rate the device is "
                "run at elsewhere; the engine had opened it at %d Hz)",
                swap.sampleRate, asked);
        mRefusedRate = { name, asked, watchdogNowMs() };
    }
    return swap;
}

SwapResult ClockworkEngine::switchDevice(const std::string& deviceName,
                                           double sampleRate,
                                           int bufferSize,
                                           bool forceCold,
                                           const std::string& inputDeviceName,
                                           SwapOrigin origin) {
    // Only its rate asked for, and that the rate this device refused a
    // moment ago: it is held at another, and opening it twice more would
    // end where things stand. Answered as a swap that changed nothing.
    if (!forceCold && sampleRate > 0 && bufferSize == 0 && inputDeviceName.empty()
        && static_cast<int>(sampleRate) == mRefusedRate.rate
        && watchdogNowMs() - mRefusedRate.atMs < kRefusedRateMemoryMs) {
        const auto dev = mDevices ? mDevices->current() : std::nullopt;
        if (dev && (deviceName.empty() || clockwork::device::sameDeviceName(deviceName, dev->name))
            && clockwork::device::sameDeviceName(mRefusedRate.device, dev->name)) {
            log("[device-setup] '%s' refused %d Hz a moment ago (it is run at %.0f Hz "
                    "elsewhere): not opened again", dev->name.c_str(), mRefusedRate.rate,
                    dev->sampleRate);
            SwapResult same;
            same.success    = true;
            same.deviceName = dev->name;
            same.sampleRate = dev->sampleRate;
            same.bufferSize = dev->bufferFrames;
            if (onSwapEvent) onSwapEvent("swap:start", same);
            if (onSwapEvent) onSwapEvent("swap:complete", same);
            return same;
        }
    }
    SwapResult result = switchDeviceAsAsked(deviceName, sampleRate, bufferSize, forceCold,
                                            inputDeviceName, origin);
    // The swap opened the device at the rate asked for and found it run at
    // another (Restart::resumeAudio): still silent, it is opened at that one.
    if (const double held = std::exchange(mHeldRateFound, 0.0)) {
        SwapResult adopted = adoptHeldRate(held);
        if (adopted.success) return adopted;
    }
    return result;
}

SwapResult ClockworkEngine::switchDeviceAsAsked(const std::string& rawOutputName,
                                           double sampleRate,
                                           int bufferSize,
                                           bool forceCold,
                                           const std::string& rawInputName,
                                           SwapOrigin origin) {
    // Normalise raw CoreAudio names to the driver's disambiguated form. A raw
    // name opened as it is errors "No such device" whenever CoreAudio has
    // duplicate base names — two identical USB interfaces, two AirPlay
    // endpoints. GUI names are already in that form and sentinels
    // ("__system__", "__none__") match nothing; both pass through.
    std::string deviceName = rawOutputName;
    std::string inputDeviceName = rawInputName;
    if (mDevices && (!deviceName.empty() || !inputDeviceName.empty())) {
        std::vector<std::string> visibleNames;
        for (auto& d : listDevices(false)) visibleNames.push_back(d.name);
        deviceName      = clockwork::device::resolveJuceDeviceName(deviceName, visibleNames);
        inputDeviceName = clockwork::device::resolveJuceDeviceName(inputDeviceName, visibleNames);
    }

#if defined(__linux__) && defined(CLOCKWORK_PIPEWIRE)
    // The patchbay's two sides live on one filter node, so a mixed patchbay/stream
    // pair can never open as requested — the driver would hand both sides to whichever
    // device it resolves, silently overriding the side the user changed.
    // Resolve the pair that will really open before any destructive work. Gated on a
    // NAMED request: rate/buffer-only swaps carry no pairing intent, and
    // currentDevice() takes the swap gate.
    if (!deviceName.empty() || !inputDeviceName.empty()) {
        auto cur = currentDevice();
        const auto resolved = clockwork::device::resolveExclusiveDuplexPair(
            deviceName, inputDeviceName, cur.name, cur.inputDeviceName,
            pipeWirePatchbayDeviceName(), pipeWireDefaultDeviceName());
        if (resolved.output != deviceName || resolved.input != inputDeviceName) {
            log(
                    "[device-setup] exclusive-pair resolve: out '%s' -> '%s', in '%s' -> '%s'",
                    deviceName.c_str(), resolved.output.c_str(),
                    inputDeviceName.c_str(), resolved.input.c_str());
            deviceName = resolved.output;
            inputDeviceName = resolved.input;
        }
    }
#endif

    SwapResult result;
    result.deviceName = deviceName;
    bool recovered = false;

    // No-op detection: destroying and recreating an identical device is
    // fragile — CoreAudio sometimes stops a recreated aggregate device within
    // a callback or two, and on Linux the ALSA close+reopen races PipeWire's
    // client-side node setup and can SIGSEGV inside libspa-audioconvert
    // (a GUI's boot-time saved-prefs restore sends exactly
    // such a same-device switch). If the caller asked for exactly what we
    // already have, short-circuit. A requested input counts as satisfied
    // only when it names the input that is currently open — enabling a
    // closed input is a real change and must reopen.
    if (!deviceName.empty() && sampleRate <= 0 && bufferSize <= 0 && !forceCold) {
        const auto open = mDevices ? mDevices->current() : std::nullopt;
        const std::string activeReal = open ? open->name : std::string();
        bool inputSatisfied = inputDeviceName.empty();
        if (!inputSatisfied) {
            auto cur = currentDevice();
            inputSatisfied = cur.activeInputChannels > 0
                          && !cur.inputDeviceName.empty()
                          && cur.inputDeviceName == inputDeviceName;
        }
        if (activeReal == deviceName && inputSatisfied) {
            result.success = true;
            result.type = SwapType::Hot;
            result.deviceName = deviceName;
            result.sampleRate = mCurrentConfig.sampleRate;
            result.bufferSize = mCurrentConfig.bufferSize;
            // Nothing to open, but a user's pick of the device already
            // playing is their pick all the same: hot-plug follows it.
            recordSwapPreferences(deviceName, inputDeviceName, result.sampleRate, origin);
            return result;
        }
    }

    // Refuse "add an input to an output that plays alone" upfront, BEFORE
    // any cold-swap work: the pairing check later in this function would
    // drop the input anyway, after a cold swap for nothing.
    if (auto err = refuseUnpairableInput(deviceName, inputDeviceName);
        !err.empty()) {
        result.error = err;
        return result;
    }

    // Reject swap with an unknown output / input device name BEFORE any
    // destructive state mutation. Without this, switchDevice mutates
    // mCurrentConfig.numInputChannels, tears down the DSP instance and
    // pauses the audio callback before discovering at the open that the
    // name doesn't resolve — leaving half-built state that the client's
    // next cold-swap re-init then inherits.
    if (auto err = refuseUnknownDeviceName(deviceName, inputDeviceName);
        !err.empty()) {
        result.error = err;
        log("[switchDevice] refused: %s", err.c_str());
        return result;
    }

    // Acquire the swap gate (non-blocking) — tryAcquireSwapGate is the
    // single way any code takes it.
    std::unique_lock<std::recursive_timed_mutex> guard;
    if (!tryAcquireSwapGate(guard, std::chrono::milliseconds(0))) {
        result.error = "swap already in progress";
        log("[switchDevice] refused: %s", result.error.c_str());
        return result;
    }
    PhaseGuard phase(mDevicePhase, DevicePhase::Swapping);

    // ── Plan ────────────────────────────────────────────────────────────
    // All decisions live in DevicePolicy::planSwap; this function gathers the
    // snapshot the planner asks for and executes the plan. Two passes: the first
    // resolves names and scope so the probes can target the right devices, and is
    // skipped when the first pass already forced a cold swap or decided a rate.
    clockwork::device::SwapSnapshot snap;
    snap.hasDevices = mDevices != nullptr;
    const auto playingNow = mDevices ? mDevices->current() : std::nullopt;
    if (mDevices) {
        snap.currentDriver = mDevices->driver();
        if (playingNow) {
            snap.currentOutputName = playingNow->name;
            snap.currentRate       = playingNow->sampleRate;
        }
        for (auto& d : listDevices(false)) {
            snap.deviceTable.emplace_back(d.typeName, d.name);
            if (d.wireless)
                snap.wirelessDeviceNames.push_back(d.name);
        }
    } else {
        snap.currentRate = static_cast<double>(mCurrentConfig.sampleRate);
    }
    snap.intendedDriver        = mIntendedDriver;
    snap.deviceMode            = mDeviceMode;
    snap.currentOutputChannels = mCurrentConfig.numOutputChannels;
    snap.currentInputChannels  = mCurrentConfig.numInputChannels;
    snap.bootInputChannels     = mBootInputChannels;
    snap.preWirelessRate       = mPreWirelessRate;
    snap.guestSurvives         = clockwork_guest_survives();
    if (auto it = mDeviceRateMemory.find(deviceName);
        it != mDeviceRateMemory.end())
        snap.rememberedRate = it->second;

    // Where to go back to if the target opens but never delivers a block: the
    // device playing now, at its rate and buffer.
    struct { std::string output, input; double rate = 0; int buffer = 0; } playing;
    if (playingNow) {
        playing.output = snap.currentOutputName;
        playing.rate   = snap.currentRate;
        playing.buffer = playingNow->bufferFrames;
        if (const auto settled = mDevices->settled();
            settled && mCurrentConfig.numInputChannels > 0)
            playing.input = settled->input;
    }
    if (playing.input.empty()) playing.input = "__none__";

    clockwork::device::SwapPlanRequest planReq;
    planReq.outputName    = deviceName;
    planReq.inputName     = inputDeviceName;
    planReq.sampleRate    = sampleRate;
    planReq.bufferSize    = bufferSize;
    planReq.forceCold     = forceCold;
    planReq.userInitiated = origin == SwapOrigin::User;

    auto plan = clockwork::device::planSwap(planReq, snap);
    if (plan.error.empty()) {
        // Fill in the probes the first pass showed we need, then re-plan.
        if (sampleRate <= 0 && !plan.restoredPreWirelessRate) {
            snap.outputDeviceRates = probeDeviceSampleRates(deviceName, false);
            snap.inputDeviceRates  = probeDeviceSampleRates(plan.inputName, true);
        }
        if (plan.enableInputWidth >= 0)
            snap.probedInputChannels = probeDeviceChannelCount(
                plan.inputName, true, probeDriverTypeName(plan.scope));
        else if (mDevices && !forceCold) {
            const std::string probeType = probeDriverTypeName(plan.scope);
            snap.probedTargetOut =
                probeDeviceChannelCount(deviceName, false, probeType);
            snap.probedTargetIn =
                probeDeviceChannelCount(plan.inputName, true, probeType);
        }
        plan = clockwork::device::planSwap(planReq, snap);
    }
    if (!plan.error.empty()) {
        result.error = plan.error;
        // Every way out of here logs why: the client's log pane sees it, and
        // so does a test's captured debug stream, so a refused swap is
        // distinguishable from a flake.
        log("[switchDevice] refused: %s", result.error.c_str());
        return result;
    }

    // Execute the plan's bookkeeping decisions and log each one (the plan's
    // provenance flags exist for exactly this).
    if (plan.abandonDriverIntent) {
        log(
            "[device-setup] abandoning pending driver intent '%s' "
            "— picks resolve under '%s'",
            mIntendedDriver.c_str(), snap.currentDriver.c_str());
        mIntendedDriver.clear();
    }
    clockwork::device::SwapScope scope = plan.scope;
    if (scope.crossDriver) {
        log(
            "[device-setup] cross-driver: '%s' -> '%s' (device '%s')",
            snap.currentDriver.c_str(), scope.targetDriver.c_str(),
            scope.targetDevice.c_str());
    }
    if (plan.inputName != inputDeviceName) {
        log(
            "[device-setup] ASIO full-duplex: mirroring '%s' to input",
            plan.inputName.c_str());
    }
    inputDeviceName = plan.inputName;
    if (plan.restoredPreWirelessRate) {
        log("[device-setup] restoring pre-wireless rate %d "
                "(current=%.0f)", mPreWirelessRate, snap.currentRate);
    }
    if (plan.rateAdjustedToNearest) {
        log(
            "[device-setup] current rate %.0f not supported "
            "by the target device, will use %.0f (cold swap)",
            snap.currentRate, plan.sampleRate);
    }
    sampleRate = plan.sampleRate;

    if (plan.enableInputWidth >= 0) {
#ifdef __APPLE__
        // Log mic permission status for diagnostics — but don't refuse
        // enabling inputs. Our TCC query may return notDetermined
        // when launched as a child of the GUI, while CoreAudio's actual
        // mic stream honours the GUI's grant via responsible-process
        // attribution. Trying anyway may work; if buffers come back zero,
        // we'll know TCC really is denying.
        std::string micStat = MicPermission::status();
        if (micStat != "authorized") {
            log("[device-setup] mic permission status=%s (proceeding anyway; "
                    "CoreAudio may still grant via GUI's responsible process)",
                    micStat.c_str());
        }
#endif
        if (plan.enableInputWidth != plan.enableInputRequested) {
            log("[device-setup] auto-enabling %d input channels for '%s' "
                    "(requested %d, device max %d)",
                    plan.enableInputWidth, inputDeviceName.c_str(),
                    plan.enableInputRequested, plan.enableInputProbed);
        } else {
            log("[device-setup] auto-enabling %d input channels for '%s'",
                    plan.enableInputWidth, inputDeviceName.c_str());
        }
        mCurrentConfig.numInputChannels = plan.enableInputWidth;
        clockwork_set_channel_ceilings(mCore, static_cast<uint32_t>(plan.enableInputWidth),
                                       static_cast<uint32_t>(mCurrentConfig.numOutputChannels));
    }

    if (plan.coldForChannels) {
        log("[device-setup] channel-count change detected "
                "(probedOut=%d probedIn=%d currentOut=%d currentIn=%d) "
                "— forcing cold swap so the DSP rebuilds at the new count",
                snap.probedTargetOut, snap.probedTargetIn,
                snap.currentOutputChannels, snap.currentInputChannels);
    }

    bool inputWasDropped = false;
    // Not const: a hot swap whose guest refuses to be told the new device
    // facts becomes cold where it refuses (Restart::escalateToCold).
    bool         isCold      = plan.isCold;
    const double currentRate = snap.currentRate;
    result.type = isCold ? SwapType::Cold : SwapType::Hot;

    // The restart around the device work below: said first, then done, and
    // its holds released by every way out of here (Restart, ClockworkEngine.h).
    Restart restart(*this, isCold);
    restart.announce();
    if (onSwapEvent) onSwapEvent("swap:start", result);
    restart.teardown();

    // Where to go back to when the open fails: a failed open leaves nothing
    // open, and the rollback below would otherwise attach the callback to no
    // device at all. Symptom is currentIn=''/currentOut='', prefs reading
    // 0hz | 0buf | 0out | 0in, and every DSP reply timing out because the
    // audio thread is not ticking.
    const std::optional<smoothie::DeviceRequest> prevRequest =
        mDevices ? mDevices->settled() : std::nullopt;

    // --- Apply new device configuration ---
    std::string errStr;
    if (mDevices) {
        // What is open now, changed below into what to open. With nothing
        // open, the session's rate and buffer.
        smoothie::DeviceRequest setup;
        if (prevRequest) {
            setup = *prevRequest;
        } else {
            setup.sampleRate   = mCurrentConfig.sampleRate;
            setup.bufferFrames = mCurrentConfig.bufferSize;
        }
        setup.driver = mDevices->driver();

        // Cross-driver: the target driver's device, opened on it directly.
        // On Windows ASIO an unplugged-but-registered driver can hang in
        // IASIO::init() opening it.
        if (scope.crossDriver) {
            setup.driver = scope.targetDriver;
            setup.output = scope.targetDevice;
            setup.input  = (inputDeviceName.empty() || inputDeviceName == "__none__")
                               ? std::string() : inputDeviceName;
        }

        if (!deviceName.empty()) {
            setup.output = deviceName;
        } else if (!mDeviceMode.empty()) {
            // An input-only switch re-asserts the user's chosen output — when
            // it is there. Gone (unplugged, the engine fallen back to another),
            // the input joins what is playing, and the chosen output's return
            // is the hot-plug pass's to act on.
            if (clockwork::device::deviceNameVisible(
                    mDeviceMode, mDevices->deviceNames(setup.driver, false)))
                setup.output = mDeviceMode;
        }
        // "__none__" can arrive here with numInputChannels still > 0 (the
        // exclusive-pair resolver yields a carried-over patchbay input when
        // the output moves away) — it is a disable request, never a device
        // name, so it must take the disable branch below.
        if (mCurrentConfig.numInputChannels > 0 && inputDeviceName != "__none__") {
            setup.inputChannels = mCurrentConfig.numInputChannels;
            if (!inputDeviceName.empty()) {
                // Explicit input device requested — save for future re-enable
                setup.input = inputDeviceName;
                mLastInputDeviceName = inputDeviceName;
            } else if (setup.input.empty()) {
                // Re-enable inputs: the input played with last, else the
                // driver's first.
                if (!mLastInputDeviceName.empty()) {
                    setup.input = mLastInputDeviceName;
                } else {
                    const auto inputNames = mDevices->deviceNames(setup.driver, true);
                    if (!inputNames.empty()) setup.input = inputNames.front();
                }
            }
        } else {
            // Disable inputs — save the current input device name, then release
            if (!setup.input.empty())
                mLastInputDeviceName = setup.input;
            setup.input.clear();
            setup.inputChannels = 0;
        }
        // Every output the device has, up to the most ever asked for.
        setup.outputChannels = kRequestMaxChannels;
        if (sampleRate > 0) setup.sampleRate = sampleRate;
        if (bufferSize > 0) setup.bufferFrames = bufferSize;

        // Two devices play as one only when both pair (the driver's word —
        // CoreAudio won't aggregate a wireless device, whose codec would drop
        // the pair to 16 kHz, #3555). Otherwise the output plays alone and
        // the input is remembered for the next output that pairs.
        if (!setup.output.empty() && !setup.input.empty() && setup.output != setup.input) {
            for (const auto& name : { setup.output, setup.input }) {
                if (mDevices->traits(setup.driver, name).pairs) continue;
                log("[device-setup] '%s' plays only on its own — "
                        "clearing input (was '%s')",
                        name.c_str(), setup.input.c_str());
                mLastInputDeviceName = setup.input;
                setup.input.clear();
                setup.inputChannels = 0;
                inputWasDropped = true;
                break;
            }
        }

        log("[device-setup] opening: driver='%s' out='%s' in='%s' sr=%.0f buf=%d",
                setup.driver.c_str(), setup.output.c_str(), setup.input.c_str(),
                setup.sampleRate, setup.bufferFrames);
        errStr = mDevices->open(setup);
        log("[device-setup] open returned: '%s'",
                errStr.empty() ? "OK" : errStr.c_str());

        // Input-fallback: the open failed while an input was requested
        // (Windows mic privacy denied, exclusive-mode contention, …) —
        // retry with the input cleared and let the RETRY attribute the
        // fault: success means the input was the problem (output keeps
        // working, prefs show an empty input instead of the whole rate
        // change rolling back into a cold-swap rebuild loop); failure
        // propagates the original class of error. NOT by substring-matching
        // the device name inside the driver's error text: that breaks
        // silently whenever the wording changes.
        if (!errStr.empty() && !setup.input.empty()) {
            const std::string firstError = errStr;
            const std::string failedInputName = setup.input;
            const std::string pairedOutputName = setup.output;
            smoothie::DeviceRequest outOnly = setup;
            outOnly.input.clear();
            outOnly.inputChannels = 0;
            log(
                    "[device-setup] input '%s' failed when paired with output '%s' "
                    "(%s) — retrying output-only",
                    failedInputName.c_str(), pairedOutputName.c_str(),
                    firstError.c_str());
            const std::string retryErr = mDevices->open(outOnly);
            if (retryErr.empty()) {
                errStr.clear();
                result.inputUnavailable = true;
                result.inputUnavailableReason = firstError;
                // Remember the (output, input) pair as known-bad so
                // sendDeviceReport hides this input from the dropdown
                // while pairedOutputName is the active output. Per-
                // output scoping: the same input can pair fine with a
                // different output (typical with WASAPI Shared vs
                // ASIO on the same hardware).
                {
                    std::lock_guard<std::mutex> lock(mUngatableInputPairsMutex);
                    mUngatableInputPairs.emplace(pairedOutputName, failedInputName);
                }
            } else {
                errStr = retryErr;
                log(
                        "[device-setup] output-only retry also failed: %s",
                        errStr.c_str());
            }
        }

    } else {
        // Headless: no real device to configure; use failure hook for testing.
        // Mirrors the real-device input-fallback above so the same code path
        // can be exercised by unit tests via the testSwapFailure hook.
        if (testSwapFailure) {
            const bool inputRequested = !inputDeviceName.empty();
            errStr = testSwapFailure(inputRequested);
            // Same retry-attributes-the-fault contract as the real path.
            if (!errStr.empty() && inputRequested) {
                const std::string firstError = errStr;
                std::string retryErr = testSwapFailure(false);
                if (retryErr.empty()) {
                    errStr.clear();
                    result.inputUnavailable = true;
                    result.inputUnavailableReason = firstError;
                } else {
                    errStr = retryErr;
                }
            }
        }
    }

    if (!errStr.empty()) {
        // --- Restart audio (failure path) ---
        if (mDevices) {
            // Back to what was open: a failed open leaves nothing open. If
            // that can't be done (and the default-device fallback below
            // fails too), startAudioSource() finds no device and the engine
            // waits for one, its control plane answering, rather than
            // silently dead with the audio thread never ticking. With
            // nothing open before, there is nothing to go back to.
            std::string restoreErr;
            if (prevRequest) {
                log(
                        "[device-setup] swap failed (%s), going back to: driver='%s' out='%s' in='%s' sr=%.0f buf=%d",
                        errStr.c_str(), prevRequest->driver.c_str(),
                        prevRequest->output.c_str(), prevRequest->input.c_str(),
                        prevRequest->sampleRate, prevRequest->bufferFrames);
                restoreErr = mDevices->open(*prevRequest);
            }
            if (!restoreErr.empty()) {
                log(
                        "[device-setup] WARNING: failed to go back to the previous device: %s",
                        restoreErr.c_str());
                // Last-resort recovery: the system default, output-only. If
                // even this fails, startAudioSource() finds no device and the
                // engine waits for one; the next user-driven swap can take it
                // from there.
                const std::string fallbackErr =
                    openDefaults(0, mCurrentConfig.numOutputChannels);
                if (!fallbackErr.empty()) {
                    log(
                            "[device-setup] WARNING: default-device fallback also failed: %s",
                            fallbackErr.c_str());
                } else {
                    log(
                            "[device-setup] recovered to system default after rollback failure");
                    // Drop input — fallback is output-only. Caller can
                    // re-enable inputs explicitly afterward.
                    mCurrentConfig.numInputChannels = 0;
                    clockwork_set_channel_ceilings(
                        mCore, 0, static_cast<uint32_t>(mCurrentConfig.numOutputChannels));
                }
            }
        }
        // Built for whatever is open now: the device that was playing, put
        // back, or the default when that has gone too, which can run at
        // another rate. A DSP built at the old rate on a default at another
        // plays everything at the wrong speed and pitch.
        if (isCold) restart.build(takeOpenDeviceGeometry(currentRate, false));
        restart.resumeAudio();
        result.error = errStr;
        if (isCold) {
            // The rollback rebuilt the guest too, and that can fail like any build.
            if (const char* why = clockwork_boot_error(mCore))
                setEngineState(EngineState::Error, why);
            else
                setEngineState(EngineState::Running, "swap-failed-rollback");
        }
        if (onSwapEvent) onSwapEvent("swap:failed", result);

        // A hot swap keeps the DSP as it was, so a way back that ended on a
        // device at another rate is a rate change still to make.
        if (!isCold) {
            const auto dev = mDevices ? mDevices->current() : std::nullopt;
            if (dev && dev->sampleRate != clockwork_sample_rate(mCore)) {
                log("[device-setup] '%s' plays at %.0f Hz, the DSP at %.0f Hz "
                        "— rebuilding it at the device's rate",
                        dev->name.c_str(), dev->sampleRate, clockwork_sample_rate(mCore));
                reopenCurrentDevice(dev->sampleRate);
            }
        }
        return result;
    }

    // Hot only because the instance declared it survives the change the
    // open device makes (DspInfo::survives): told now, with audio stopped,
    // the device's real rate and channel counts. A refusal is a cold
    // restart from here — what the swap would have been otherwise — and
    // the instance is destroyed and built again below.
    if (!isCold && plan.reconfigureGuest) {
        const double openRate = takeOpenDeviceGeometry(
            (sampleRate > 0) ? sampleRate : currentRate, inputWasDropped);
        if (!clockwork_guest_reconfigure(mCore, openRate,
                                         static_cast<uint32_t>(inputWasDropped ? 0 : mCurrentConfig.numInputChannels),
                                         static_cast<uint32_t>(mCurrentConfig.numOutputChannels))) {
            log("[device-setup] the guest refused the new device facts "
                          "(%.0f Hz, %d in, %d out): rebuilding it instead",
                          openRate, mCurrentConfig.numInputChannels, mCurrentConfig.numOutputChannels);
            restart.escalateToCold();
            isCold = true;
            result.type = SwapType::Cold;
        }
    }

    if (isCold) {
        const double newRate = takeOpenDeviceGeometry(
            (sampleRate > 0) ? sampleRate : currentRate, inputWasDropped);

        try {
            if (testRebuildFailure) {
                std::string failMsg = testRebuildFailure();
                if (!failMsg.empty())
                    throw std::runtime_error(failMsg);
            }
            restart.build(newRate);
        } catch (const std::exception& e) {
            log("[engine] rebuild_dsp failed: %s — recovering with safe defaults",
                    e.what());

            double safeRate = currentRate;
            int safeBuffer = 128;
            sessionRateOpened(safeRate);
            mCurrentConfig.bufferSize = safeBuffer;

            try {
                restart.build(safeRate);
                recovered = true;
                result.error = std::string("rebuild failed (") + e.what()
                             + "), recovered at safe defaults";
                result.sampleRate = safeRate;
                result.bufferSize = safeBuffer;
            } catch (const std::exception& e2) {
                log("[engine] rebuild recovery ALSO failed: %s", e2.what());
                result.error = std::string("rebuild failed and recovery failed: ") + e2.what();
                setEngineState(EngineState::Error, "rebuild-failed");
                if (onSwapEvent) onSwapEvent("swap:failed", result);
                return result;
            }
        }
    }

    // --- Restart audio (success path) ---
    const bool delivered = restart.resumeAudio();

    // A device that opened and started but never delivered a block is a failed
    // swap, as one that refused to open is: nothing is playing on it, whatever
    // the device manager says, and while nothing ticks the engine hears no
    // commands. Go back to the device that was playing — unless that is this
    // device at this rate (a recovery reopening it: the watchdog retries), or
    // this swap is itself the way back.
    if (!delivered && mActiveSource.load() == AudioSource::RealCallback) {
        const auto dead = mDevices ? mDevices->current() : std::nullopt;
        const std::string deadName = dead ? dead->name : deviceName;
        const double deadRate = dead ? dead->sampleRate : sampleRate;
        const bool goBack = !mNoAudioRollbackInFlight && !playing.output.empty()
            && !(sameDeviceName(playing.output, deadName)
                 && std::abs(playing.rate - deadRate) < 1.0);
        result.success = false;
        // The error is what a person who picked the device reads: what they
        // heard, where the sound is now, and what to try. Detail is the log's.
        log("[switchDevice] '%s' started but delivered no audio in 5 s%s",
                deadName.c_str(),
                goBack ? (" — going back to '" + playing.output + "'").c_str() : "");
        result.error = "No sound is coming out of " + deadName
                     + ". Try choosing it again, or pick another output.";
        if (goBack) {
            mNoAudioRollbackInFlight = true;
            auto back = switchDevice(playing.output, playing.rate, playing.buffer,
                                     false, playing.input, SwapOrigin::Internal);
            mNoAudioRollbackInFlight = false;
            if (back.success) {
                result.fellBack   = true;
                result.deviceName = back.deviceName;
                result.sampleRate = back.sampleRate;
                result.bufferSize = back.bufferSize;
                result.error = "No sound came out of " + deadName
                             + ", so audio has gone back to " + back.deviceName + ".";
            } else {
                log("[switchDevice] going back to '%s' failed: %s",
                        playing.output.c_str(), back.error.c_str());
                result.error = "No sound is coming out of " + deadName
                             + ", and switching back to " + playing.output
                             + " didn't work. Try choosing an output again.";
            }
        }
        // A cold swap left Restarting; the way back, when it was cold too, has
        // already said Running (this is then no transition).
        if (isCold) {
            if (const char* why = clockwork_boot_error(mCore))
                setEngineState(EngineState::Error, why);
            else
                setEngineState(EngineState::Running, "swap-no-audio");
        }
        if (onSwapEvent) onSwapEvent("swap:failed", result);
        log("[switchDevice] EXIT success=0 type=%s err='%s'",
                (result.type == SwapType::Cold) ? "Cold" : "Hot", result.error.c_str());
        return result;
    }

    // On a cold swap, don't restore definitions, buffers, or module state
    // here. The client receives /clockwork/setup and handles
    // all reinitialisation — reloading definitions, clearing sample
    // caches, recreating groups/mixer/scope.  Restoring from the
    // StateCache would create duplicate state and cause distortion.

    if (mDevices) {
        if (const auto finalDev = mDevices->current()) {
            result.sampleRate = finalDev->sampleRate;
            result.bufferSize = finalDev->bufferFrames;
            sessionRateOpened(result.sampleRate);
            mCurrentConfig.bufferSize = result.bufferSize;
            mCurrentConfig.numOutputChannels = finalDev->activeOutputs;
            // Preserve the user's desired input channel count when we had to
            // drop inputs for an output that doesn't pair. Without this, a
            // detour through e.g. AirPlay would permanently erase the mic
            // setting — switching back to speakers wouldn't pair it again.
            if (!inputWasDropped || finalDev->activeInputs > 0) {
                mCurrentConfig.numInputChannels = finalDev->activeInputs;
            }
            if (const auto settled = mDevices->settled())
                result.inputDeviceName = settled->input;

            // Report the device that actually opened, not the request:
            // subscribers (the GUI) must never be told a fiction.
            result.deviceName = finalDev->name;

            log("[device-setup] switched to %s: %s %.0fHz buf=%d %dch",
                    finalDev->driver.c_str(), finalDev->name.c_str(),
                    result.sampleRate, result.bufferSize,
                    mCurrentConfig.numOutputChannels);

            // Taps draw the window being heard, which this device's output
            // latency puts behind the writer. A ring that cannot hold that
            // window leaves every scope flat while the audio is fine — say
            // so here, where the latency is first known, rather than let it
            // read as a scope bug.
            {
                const int outLat = finalDev->outputLatencyFrames;
                const uint32_t ringFrames = clockwork::layout_of(mCore).profile.tap_ring_frames;
                if (outLat > 0 && result.sampleRate > 0
                    && !shm_tap_ring_covers(ringFrames, static_cast<uint32_t>(outLat), result.sampleRate))
                    log("[device-setup] WARNING: output latency %d frames (%.0f ms) "
                            "is more than the tap ring covers (%u frames): scopes "
                            "will show nothing on this device",
                            outLat, outLat * 1000.0 / result.sampleRate,
                            static_cast<unsigned>(ringFrames));
            }

            // Remember the rate of the last non-wireless settle so a
            // future detour through AirPlay/Bluetooth doesn't leave the
            // engine stuck at the wireless receiver's negotiated rate.
            if (result.sampleRate > 0
                && !mDevices->traits(finalDev->driver, finalDev->name).wireless)
                mPreWirelessRate = static_cast<int>(result.sampleRate);
        }
    } else {
        if (!recovered) {
            result.sampleRate = isCold ? sampleRate : currentRate;
        }
        result.bufferSize = mCurrentConfig.bufferSize;
    }
    result.success = true;
    recordSwapPreferences(deviceName, inputDeviceName, result.sampleRate, origin);
    if (isCold) {
        if (const char* why = clockwork_boot_error(mCore)) {
            // The device swap went through; the guest did not come back on
            // it. The same failure as a boot's, reported the same way.
            result.error = why;
            setEngineState(EngineState::Error, why);
            if (onSwapEvent) onSwapEvent("swap:complete", result);
        } else if (recovered) {
            setEngineState(EngineState::Running, "swap-recovered");
            if (onSwapEvent) onSwapEvent("swap:recovered", result);
        } else {
            setEngineState(EngineState::Running, "rate-change");
            if (onSwapEvent) onSwapEvent("swap:complete", result);
        }
    } else {
        if (onSwapEvent) onSwapEvent("swap:complete", result);
    }
    log("[switchDevice] EXIT success=%d type=%s sr=%.0f buf=%d out=%d in=%d err='%s'",
            result.success ? 1 : 0,
            (result.type == SwapType::Cold) ? "Cold" : "Hot",
            result.sampleRate, result.bufferSize,
            mCurrentConfig.numOutputChannels, mCurrentConfig.numInputChannels,
            result.error.c_str());
    printDeviceList();
    return result;
}

void ClockworkEngine::closeDevices() {
    if (!mDevices) return;
    // Changes are reported to the end: one while the session goes only notes
    // it for a pass on the lane, which finds no session.
    mDevices->detach();
    mDevices->close();
    mDevices.reset();
}

void ClockworkEngine::restoreBootDriver() {
    if (driverFactory() || !mDevices) return;
#if defined(__linux__) && defined(CLOCKWORK_PIPEWIRE)
    // As at boot: PipeWire preferred unless boot honoured another driver
    // (--audio-driver).
    if (mBootDriver.empty() || mBootDriver == "PipeWire")
        preferPipeWireDriverIfAvailable(*mDevices);
    else
        mDevices->selectDriver(mBootDriver);
#elif defined(_WIN32)
    // A fresh session starts on WASAPI; boot's driver, or DirectSound when
    // boot named none.
    mDevices->selectDriver(!mBootDriver.empty() ? mBootDriver : std::string("DirectSound"));
#endif
}

void ClockworkEngine::sessionRateOpened(double rate) {
    mCurrentConfig.sampleRate = static_cast<int>(rate);
    mReportedDeviceRate.store(static_cast<int>(rate), std::memory_order_release);
}

void ClockworkEngine::recreateDeviceSession() {
    // Release the stale, hibernate-killed CoreAudio/HAL client completely, then
    // make a fresh session. A reopen keeps this same dead connection; only a
    // new session's drivers get a new IsolatedCoreAudioClient + AudioObjectIDs
    // that coreaudiod will actually drive with a live IO thread. Runs on the
    // device task lane (the recovery worker — see requestAudioRecovery),
    // holding the swap gate: the thread that made the old one, on every
    // platform. Opens nothing: what to open is the recovery's to say.
    closeDevices();
    mDevices = makeDeviceSession();
    restoreBootDriver();
}

double ClockworkEngine::snapToAdvertisedRate(const std::string& output, double sampleRate) {
    // An explicit rate sits at the top of planSwap's precedence, above
    // "keep the session rate when the target advertises it" — which is what
    // a rate-skew recovery must get past: the device advertises the rate it
    // cannot deliver. Snap to what it advertises rather than asking for a
    // raw measurement (44,03x Hz), and log the list, because a driver can
    // back-fill the nominal rate into it whether or not the device claimed
    // it (Smoothie's CoreAudio does).
    if (sampleRate <= 0) return sampleRate;
    const auto rates = probeDeviceSampleRates(output, false);
    std::string advertised;
    for (double r : rates) advertised += (advertised.empty() ? "" : ", ")
                                      + std::to_string(static_cast<int>(r));
    const double snapped = clockwork::device::resolveTargetRate(rates, sampleRate);
    if (snapped != 0 && snapped != sampleRate) {
        log("[reopen] requested %.0f Hz snaps to %.0f Hz (device advertises: %s)",
                sampleRate, snapped, advertised.empty() ? "nothing" : advertised.c_str());
        return snapped;
    }
    log("[reopen] requesting %.0f Hz (device advertises: %s)",
            sampleRate, advertised.empty() ? "nothing" : advertised.c_str());
    return sampleRate;
}

std::string ClockworkEngine::inputToReopenWith() const {
    // The user's input while it is attached, else the input last played
    // with. Not whatever the session has open: after a recovery that can be
    // the default input rather than the one the user chose. None when no
    // inputs are open.
    if (mCurrentConfig.numInputChannels <= 0) return {};
    std::vector<std::string> inputNames;
    for (auto& d : listDevices(false))
        if (d.maxInputChannels > 0) inputNames.push_back(d.name);
    std::string in = clockwork::device::selectRecoveryTarget(mPreferredInputDevice, inputNames);
    if (in.empty())
        in = clockwork::device::selectRecoveryTarget(mLastInputDeviceName, inputNames);
    return in;
}

SwapResult ClockworkEngine::reopenCold(const std::string& output, double sampleRate) {
    // Always a cold switch, so the device opens afresh and picks up any
    // channel-count change, and the DSP is built again on it.
    sampleRate = snapToAdvertisedRate(output, sampleRate);
    const std::string input = inputToReopenWith();
    log("[reopen] forceCold switch out='%s' in='%s' mode='%s' rate=%.0f",
            output.c_str(), input.c_str(),
            mDeviceMode.empty() ? "system" : mDeviceMode.c_str(), sampleRate);
    return switchDevice(output, sampleRate, 0, /*forceCold=*/true, input, SwapOrigin::Internal);
}

SwapResult ClockworkEngine::reopenCurrentDevice(double sampleRate) {
    SwapResult result;
    if (!mDevices) {
        result.error = "no audio devices (headless)";
        return result;
    }
    const auto dev = mDevices->current();
    if (!dev) {
        result.error = "no current output device to reopen";
        return result;
    }
    return reopenCold(dev->name, sampleRate);
}

SwapResult ClockworkEngine::openChosenDevices(double sampleRate) {
    // The output the user chose, when it is there: opened directly, never
    // the system default first (every open is heard).
    const std::string chosen = [this] {
        if (mPreferredOutputDevice.empty()) return std::string();
        std::vector<std::string> outputNames;
        for (auto& d : listDevices(false))
            if (d.maxOutputChannels > 0) outputNames.push_back(d.name);
        return clockwork::device::selectRecoveryTarget(mPreferredOutputDevice, outputNames);
    }();
    SwapResult result;
    if (!chosen.empty()) {
        result = reopenCold(chosen, sampleRate);
        if (result.success) return result;
        log("[recover] '%s' did not come back (%s) — the system default instead",
                chosen.c_str(), result.error.c_str());
    }

    // None chosen, or it will not play: the system default. A wired one by
    // name, as any device; the driver opens a wireless one itself (opening
    // AirPlay by name is unreliable), and the default of a driver that
    // has one when this one has none (ASIO).
    const SystemDefaultOutput def = systemDefaultOutput();
    if (!def.name.empty() && !def.wireless && def.name != chosen)
        return reopenCold(def.name, sampleRate);
    if (const std::string err = reinitialiseWithDefaultsPreservingConfig(); !err.empty()) {
        result = {};
        result.error = err;
        return result;
    }
    return reopenCurrentDevice(sampleRate);
}

// --- Input channel management ---

SwapResult ClockworkEngine::enableInputChannels(int numChannels) {
    // Resolve WHICH input device before the channel width, so the width can be
    // clamped against that device's probed capacity. When enabling, prefer an
    // explicit name over switchDevice's "the driver's first input" fallback — that
    // can pick a virtual device over the real hardware mic and produce silent zeros.
    // Order: saved mLastInputDeviceName, the system default input, then empty.
    std::string inputName;
    const char* inputSource = "disable";
    if (numChannels != 0) {
        inputName = mLastInputDeviceName;
        inputSource = inputName.empty() ? "none" : "mLastInputDeviceName";
    }
    if (numChannels != 0 && inputName.empty() && mDevices) {
        inputName = mDevices->defaultDevice(mDevices->driver(), true);
        if (!inputName.empty()) inputSource = "the system default input";
    }

    // -1 means "re-enable inputs": resolved against the boot -i flag and
    // clamped to the device's probed input capacity. The clamp is what
    // keeps the auto-max request off WASAPI, which refuses an open asking
    // for more inputs than exist (CoreAudio silently clamps instead, so
    // the unclamped request only fails on Windows).
    if (numChannels != 0) {
        int probed = -1;
        if (mDevices && !inputName.empty())
            probed = probeDeviceChannelCount(inputName, true,
                                             probeDriverTypeName());
        numChannels = clockwork::device::resolveInputWidth(
            numChannels, mBootInputChannels, probed);
    }

    if (numChannels == mCurrentConfig.numInputChannels) {
        SwapResult result;
        result.success = true;
        result.type = SwapType::Hot;  // no-op
        result.sampleRate = mCurrentConfig.sampleRate;
        result.bufferSize = mCurrentConfig.bufferSize;
        return result;
    }

    // Refuse "disable inputs" on ASIO. ASIO drivers are full-duplex
    // single-device by spec — one stream owns both directions.
    // Reconfiguring with input=0 while keeping output crashes real
    // drivers. Output-only is served by switching driver to Windows
    // Audio / DirectSound.
    if (numChannels == 0 && mDevices) {
        if (const auto dev = mDevices->current()) {
            if (dev->driver == "ASIO") {
                SwapResult result;
                result.error = "Cannot disable input on ASIO — ASIO drivers "
                               "are full-duplex by spec. Switch driver to "
                               "Windows Audio / DirectSound to run output-only.";
                log("[enable-inputs] refusing disable on ASIO "
                        "(would crash the driver)");
                return result;
            }
        }
    }

    int oldNumInputChannels = mCurrentConfig.numInputChannels;

    // Aim the ceiling before the cold swap, so the rebuild is built at the
    // requested width.
    mCurrentConfig.numInputChannels = numChannels;
    clockwork_set_channel_ceilings(mCore, static_cast<uint32_t>(numChannels),
                                   static_cast<uint32_t>(mCurrentConfig.numOutputChannels));

    log("[enable-inputs] resolved input='%s' (source=%s) channels=%d",
            inputName.c_str(), inputSource, numChannels);
    // For disable, pass __none__ sentinel so switchDevice takes the disable
    // path (no input, no input channels) instead of trying
    // to treat an empty string as "re-enable with last known input".
    auto result = switchDevice("", 0, 0, true, numChannels > 0 ? inputName : std::string("__none__"));

    if (!result.success) {
        mCurrentConfig.numInputChannels = oldNumInputChannels;
        clockwork_set_channel_ceilings(mCore, static_cast<uint32_t>(oldNumInputChannels),
                                       static_cast<uint32_t>(mCurrentConfig.numOutputChannels));
    }

    return result;
}

// --- Audio driver management ---

std::vector<std::string> ClockworkEngine::listDrivers() const {
    // Serialise session access against device mutations / recovery's
    // recreate (see mSwapMutex). Recursive: mutation paths call this under the
    // gate. Lock order is always gate-then-mListDriversMutex.
    std::lock_guard<std::recursive_timed_mutex> gate(mSwapMutex);
    if (!mDevices) return {};

    // Cache hit — skip the rescan. sendDeviceReport() is called many
    // times during boot (notify registration, first info push, device
    // change settles, input pairing) and once per user-initiated
    // switch; re-running scanForDevices() on every call is wasteful
    // and on Linux without a JACK server produces libjack connect()
    // stderr spam. Short TTL so a freshly-started jackd shows up.
    {
        std::lock_guard<std::mutex> lk(mListDriversMutex);
        auto now = std::chrono::steady_clock::now();
        if (!mCachedDrivers.empty()
            && (now - mCachedDriversAt) < std::chrono::seconds(3))
            return mCachedDrivers;
    }

    std::vector<std::string> result;
    for (const auto& driver : mDevices->drivers()) {
        // Every compiled-in driver is there whether or not it can be used
        // now (JACK whenever it was built in, even with no jackd or
        // pipewire-jack server running). Offering a driver the user can't
        // switch to is worse than hiding it, so rescan and only advertise
        // drivers that list at least one output device right now. ALSA /
        // CoreAudio / WASAPI always have the hardware on their side so they
        // pass; JACK / ASIO only show when a server or driver is actually
        // reachable.
        mDevices->scan(driver);
        const auto names = mDevices->deviceNames(driver, false);
        if (names.empty()) continue;

        // Same rule as listDevices: an ASIO driver the loader rejects can
        // never be opened, so it doesn't count towards the type being
        // reachable. When every installed ASIO driver is unloadable (e.g.
        // x64-only drivers on an ARM64 host) the whole type is hidden
        // rather than offering a driver with nothing selectable under it.
        if (driver == "ASIO") {
            const auto unloadable = clockwork::device::unloadableAsioDrivers(mCore);
            bool anyUsable = false;
            for (const auto& n : names) {
                if (!unloadable.count(n)) { anyUsable = true; break; }
            }
            if (!anyUsable) continue;
        }

        result.push_back(driver);
    }

    {
        std::lock_guard<std::mutex> lk(mListDriversMutex);
        mCachedDrivers = result;
        mCachedDriversAt = std::chrono::steady_clock::now();
    }
    return result;
}

std::string ClockworkEngine::currentDriver() const {
    // Serialise session access against device mutations / recovery's
    // recreate (see mSwapMutex). Recursive: mutation paths call this under gate.
    std::lock_guard<std::recursive_timed_mutex> gate(mSwapMutex);
    // The open device's driver; with none open the session's, so the GUI's
    // driver dropdown stays on the right entry instead of going blank (after
    // an open that failed, it is the driver the open was on).
    return mDevices ? mDevices->driver() : std::string();
}

std::string ClockworkEngine::intendedDriver() const {
    return mIntendedDriver;
}

bool ClockworkEngine::isInputKnownBadFor(const std::string& outputName,
                                          const std::string& inputName) const {
    if (outputName.empty() || inputName.empty()) return false;
    std::lock_guard<std::mutex> lock(mUngatableInputPairsMutex);
    return mUngatableInputPairs.count({outputName, inputName}) > 0;
}

SwapResult ClockworkEngine::switchDriver(const std::string& driverName) {
    SwapResult result;
    result.deviceName = driverName;

    // ── Real-driver path ────────────────────────────────────────────────
    // Always open an explicit device: never the new driver's
    // alphabetical-first. On Windows ASIO that's the registered-but-
    // unplugged-driver hang hazard (IASIO::init() can block in COM);
    // on every driver it's a quiet UX surprise (the device dropdown
    // shows one thing, the audio is routed through another).
    if (mDevices) {
        // (a) Saved per-driver preference → delegate to switchDevice
        //     with the remembered name, which opens it on its driver.
        auto pref = mPreferredDeviceByDriver.find(driverName);
        if (pref != mPreferredDeviceByDriver.end() && !pref->second.empty()) {
            log("[device-setup] switchDriver('%s'): delegating to "
                    "switchDevice('%s') (saved preference)",
                    driverName.c_str(), pref->second.c_str());
            mIntendedDriver = driverName;
            return switchDevice(pref->second);
        }

        // (b) No saved preference, non-ASIO driver with at least one
        //     device visible → pick the driver's system-default device
        //     and delegate. Keeps the transition atomic (one cold swap)
        //     and avoids leaving the GUI in a "driver=X but no device"
        //     limbo for drivers that have a sensible default.
        if (driverName != "ASIO" && mDevices->hasDriver(driverName)) {
            mDevices->scan(driverName);
            const std::string defaultName = defaultOrFirst(driverName, false);
            if (!defaultName.empty()) {
                log("[device-setup] switchDriver('%s'): no saved pref, "
                        "auto-selecting default '%s'",
                        driverName.c_str(), defaultName.c_str());
                mIntendedDriver = driverName;
                return switchDevice(defaultName);
            }
        }

        // (c) ASIO with no saved preference, or any driver with no
        //     visible devices → open nothing. Closing the device stops
        //     the audio callback, so the DSP stops ticking, and anything
        //     awaiting a reply from it before a follow-up switchDevice
        //     would wait forever. Record intent and wait for the
        //     caller's explicit device pick.
        mIntendedDriver                 = driverName;
        result.success                  = true;
        result.requiresDeviceSelection  = true;
        log("[device-setup] switchDriver('%s'): intent recorded, "
                "no device opened — caller must follow with switchDevice",
                driverName.c_str());
        if (onSwapEvent) onSwapEvent("swap:complete", result);
        return result;
    }

    // ── Headless mode ───────────────────────────────────────────────────
    // No real audio driver to switch. If the test hook is set, simulate
    // the rate the new driver's default device would report.
    if (!testDriverSwitchRate) {
        result.error = "no audio device in headless mode";
        return result;
    }
    double newRate = testDriverSwitchRate();
    if (static_cast<int>(newRate) == mCurrentConfig.sampleRate) {
        result.success    = true;
        result.type       = SwapType::Hot;
        result.sampleRate = newRate;
        result.bufferSize = mCurrentConfig.bufferSize;
        if (onSwapEvent) onSwapEvent("swap:start", result);
        if (onSwapEvent) onSwapEvent("swap:complete", result);
        return result;
    }
    return switchDevice("", newRate);
}

// --- Device change detection ---

void ClockworkEngine::devicesChanged(unsigned changes) {
    // Any thread, at the OS's moment — a driver's own audio thread among
    // them: a note and a wake, no allocation. A pass already due has yet to
    // look, so it will see this change too.
    if (!(mDeviceChanges.fetch_or(changes | kPassQueued) & kPassQueued))
        mDeviceLane.wake();
}

void ClockworkEngine::reconcileDevices() {
    // Taken before looking: a change from here on queues another pass.
    const unsigned changes = mDeviceChanges.exchange(0) & ~kPassQueued;
    // Booting: init runs a pass once the engine is running, and the changes
    // wait for it. The flag is set before running is looked at again, and
    // init sets running before it reads the flag, so at least one of them
    // sees the other — both, at worst, and the second pass finds nothing to
    // do.
    if (!mRunning.load()) {
        mDeviceChanges.fetch_or(changes);
        mReconcileAfterBoot.store(true);
        if (!mRunning.load()) return;
    }

    // Held from looking through acting, so what is decided is what is done:
    // the swap and the reopen below take the gate again (it is recursive)
    // rather than racing a reader for it. Readers hold it only briefly; a
    // mutation outside the lane holding it for 3 s is a fault, and this
    // change must not be lost to it — look again once the lane comes round.
    std::unique_lock<std::recursive_timed_mutex> gate;
    if (!tryAcquireSwapGate(gate, std::chrono::seconds(3))) {
        log("[devices] changed, gate busy for 3 s — looking again");
        devicesChanged(changes);
        return;
    }
    if (!mDevices) return;

    // MIDI hot-plug is the MIDI subsystem's own (rust/clockwork-midi's
    // watcher); this is audio devices only. The lists are rescanned (they are
    // this thread's) when they changed, or the default moved: a device just
    // plugged in can become the default before the OS says the list changed,
    // and a default the lists don't have yet would be refused. Not for a
    // change to the open device alone.
    auto devices = listDevices((changes & (kListChanged | kDefaultChanged)) != 0);
    const auto dev = mDevices->current();

    const std::string currentOutput = dev ? dev->name : std::string();
    const int currentActiveIn = dev ? dev->activeInputs : 0;
    // What can play and what can record, apart: a preferred output is
    // looked for among the outputs only (decideHotplugAction).
    std::vector<std::string> outputNames, inputNames;
    for (auto& d : devices) {
        if (d.maxOutputChannels > 0) outputNames.push_back(d.name);
        if (d.maxInputChannels > 0)  inputNames.push_back(d.name);
    }

    // -H's words that have not found a device yet: matched as -H matches them,
    // against the outputs there now. A device they find is the preferred one
    // from here on, by its name.
    if (mPreferredOutputIsWords) {
        std::vector<std::pair<std::string, std::string>> outputs;
        for (auto& d : devices)
            if (d.maxOutputChannels > 0) outputs.emplace_back(d.typeName, d.name);
        const std::string matched = clockwork::device::resolveBootHardwareMatch(
            mPreferredOutputDevice, dev ? dev->driver : std::string(), outputs);
        if (const auto at = matched.find(" : "); at != std::string::npos) {
            mPreferredOutputDevice  = matched.substr(at + 3);
            mPreferredOutputIsWords = false;
            log("[hotplug] -H's '%s' found '%s'", matched.c_str(), mPreferredOutputDevice.c_str());
        }
    }

    const auto decision = clockwork::device::decideHotplugAction(
        mPreferredOutputDevice, mPreferredInputDevice,
        currentOutput, currentActiveIn, outputNames, inputNames);

    // The list as last seen, so a change that leaves it as it was is neither
    // logged nor reported. The field/record separators are control chars that
    // can't appear in a name.
    std::string fingerprint;
    for (auto& d : devices) {
        fingerprint += d.name;
        fingerprint += '\x1f' + std::to_string(d.maxOutputChannels);
        fingerprint += '\x1f' + std::to_string(d.maxInputChannels);
        fingerprint += '\x1f' + d.kind + '\x1e';
    }
    const bool listChanged = fingerprint != mLastAudioDeviceFingerprint;
    mLastAudioDeviceFingerprint = fingerprint;

    // A swap or a reopen reports for itself. An output the user chose comes
    // first; only without one does the system default decide.
    if (decision.reopen) {
        recoverLostDevice(currentOutput, "has gone from the list");
    } else if (decision.switchOutput) {
        log("[hotplug] preferred output '%s' is here — switching to it "
                "(preferred input='%s')", decision.outputName.c_str(),
                decision.inputName.c_str());
        switchDevice(decision.outputName, 0, 0, false, decision.inputName,
                     SwapOrigin::Internal);
    } else {
        bool acted = false;
        if (decision.switchInput) {
            log("[hotplug] preferred input '%s' is here — adding it",
                    decision.inputName.c_str());
            switchDevice("", 0, 0, false, decision.inputName, SwapOrigin::Internal);
            acted = true;
        }
        // A follow opens another device; only without one is the device
        // played on looked at as it stands.
        if (followDefaultOutput() || reconcileOpenDevice()) acted = true;
        if (!acted && listChanged) printDeviceList(Report::IfChanged);
    }
}

void ClockworkEngine::recoverLostDevice(const std::string& name, const char* how) {
    // A recovery already claimed is queued behind this pass and will find
    // the device gone itself.
    bool expected = false;
    if (mReopenInProgress.compare_exchange_strong(expected, true)) {
        log("[devices] '%s' %s — reopening", name.c_str(), how);
        recoverAudio({});
    }
}

bool ClockworkEngine::reconcileOpenDevice() {
    // A queued recovery opens a device anew anyway.
    if (!mDevices || mReopenInProgress.load()) return false;
    const auto dev = mDevices->current();
    if (!dev) return false;

    const std::string& name = dev->name;
    const auto live = mDevices->liveState();
    if (!live.alive) {
        recoverLostDevice(name, "has stopped where it stands");
        return true;
    }
    // Its driver says it cannot carry on as opened (a stream a format change
    // invalidated, a reset the driver asked for): the same device, opened
    // again, at a rate it offers now.
    if (live.mustReopen) {
        log("[devices] '%s' cannot carry on as opened — opening it again",
                name.c_str());
        reopenCurrentDevice(0);
        return true;
    }

    // Its channels as opened, against its driver's now (-1: can't say).
    const int outs = dev->outputs;
    const int ins  = dev->inputs;
    const bool channelsChanged =
        (live.outputs >= 0 && live.outputs != outs)
        || (live.inputs >= 0 && live.inputs != ins);

    // Its rate is not taken from the report: CoreAudio reports a rate the
    // engine has itself just set only some time later, and a report read
    // in between would switch the engine back to the rate it left. A rate
    // another app sets is caught by the watchdog, which measures the rate
    // the device delivers (rate skew) and reopens at it. Said here, for the
    // log.
    const int liveRate = static_cast<int>(live.sampleRate);
    if (liveRate > 0) mReportedDeviceRate.store(liveRate, std::memory_order_release);
    if (liveRate > 0 && liveRate != mCurrentConfig.sampleRate) {
        log("[devices] '%s' reports %d Hz; the engine runs at %d Hz",
                name.c_str(), liveRate, mCurrentConfig.sampleRate);
        // Someone else has just changed the rate of the device being played
        // on, or the report is a late one of the engine's own change: the
        // blocks say which, and only the first is acted on.
        if (const double held = rateHeldElsewhere()) {
            adoptHeldRate(held);
            return true;
        }
    }

    if (!channelsChanged) return false;
    log("[devices] '%s' now has %d out / %d in (opened with %d / %d) "
            "— opening it again", name.c_str(), live.outputs,
            live.inputs, outs, ins);
    reopenCurrentDevice(0);
    return true;
}

bool ClockworkEngine::followDefaultOutput() {
    if (!mDevices) return false;

    // Every pass records where the default is, so a default that moves away
    // and back while a recovery holds the slot still counts as a move. Only
    // the open below waits for the recovery.
    const SystemDefaultOutput def = systemDefaultOutput();
    const auto dev = mDevices->current();
    const std::string currentOutput = dev ? dev->name : std::string();
    const bool moved = def.name != mDefaultSeen;
    mDefaultSeen = def.name;
    if (def.name.empty() || def.name == currentOutput) {
        mUnopenableDefault.clear();
        return false;
    }
    if (def.name != mUnopenableDefault) mUnopenableDefault.clear();

    // A queued recovery opens the default itself.
    if (mReopenInProgress.load()) return false;

    // Not our own aggregates, not virtual devices (an app may spawn one and
    // macOS make it the default), and never away from a device the user
    // chose: following would turn a hardware event into a switch they never
    // asked for. A device mode with no pin is boot's stand-in for a wireless
    // default, which is not followed either.
    const std::string& chosen =
        mPreferredOutputDevice.empty() ? mDeviceMode : mPreferredOutputDevice;
    if (!clockwork::device::shouldFollowDefaultOutputChange(
            def.name, currentOutput, def.isVirtual, chosen)) {
        if (moved)
            log("[device-setup] system default is '%s' (virtual=%d, "
                    "pinned='%s'); not following (staying on '%s')",
                    def.name.c_str(), def.isVirtual ? 1 : 0, chosen.c_str(),
                    currentOutput.c_str());
        return false;
    }
    if (def.name == mUnopenableDefault) return false;   // tried since it moved here

    log("[device-setup] system default output is now '%s' — following "
            "(was '%s')", def.name.c_str(), currentOutput.c_str());
    const std::string err = openSystemDefault();
    if (!err.empty()) {
        mUnopenableDefault = def.name;
        log("[device-setup] could not open the default '%s' (%s) — "
                "trying again when the default moves", def.name.c_str(), err.c_str());
    }
    return true;
}

ClockworkEngine::SystemDefaultOutput ClockworkEngine::systemDefaultOutput() {
    // The current driver's word for it, and for what kind of device it is
    // (smoothie::DeviceTraits): CoreAudio asks the HAL, WASAPI lists the
    // default first, a driver with no default (ASIO) names none. Under the
    // gate, as every session read is: recovery's recreate replaces it.
    SystemDefaultOutput out;
    std::lock_guard<std::recursive_timed_mutex> gate(mSwapMutex);
    if (!mDevices) return out;
    const std::string driver = mDevices->driver();
    const std::string name = mDevices->defaultDevice(driver, false);
    if (!name.empty()) {
        const auto traits = mDevices->traits(driver, name);
        out.name      = name;
        out.wireless  = traits.wireless;
        out.isVirtual = traits.isVirtual;
    }
    return out;
}

std::string ClockworkEngine::openSystemDefault() {
    if (!mDevices) return {};
    // The default as its driver names it. A wired one is opened by that name,
    // like any device the engine switches to: switchDevice keeps the input,
    // rebuilds when the rate differs, and goes back when it won't open. The
    // driver opens a wireless one itself (AirPlay, Bluetooth): CoreAudio's
    // default route reaches AirPlay, which opening by name does not
    // reliably. The same path serves a driver that names no default (ASIO),
    // through a driver that has one. The driver's answer decides, on every
    // platform (test_no_audio_device.cpp).
    const SystemDefaultOutput def = systemDefaultOutput();
    if (!def.name.empty() && !def.wireless) {
        std::string inputName;
        if (mCurrentConfig.numInputChannels > 0)
            if (const auto settled = mDevices->settled()) inputName = settled->input;
        // Internal: following the default is not choosing it. A user-origin
        // swap would pin the default it landed on, and every later move of
        // the default would then be refused.
        const auto result = switchDevice(def.name, 0, 0, false, inputName,
                                         SwapOrigin::Internal);
        return result.success ? std::string() : result.error;
    }
    if (!def.name.empty())
        log("[device-setup] system default '%s' is wireless; its driver "
                "opens it", def.name.c_str());
    return openDriverDefault();
}

std::string ClockworkEngine::openDriverDefault() {
    // The init and what follows it are one mutation: under the gate
    // throughout, so no other swap drives the session in between (two at
    // once can wedge DirectSound's callback thread in its cursor poll).
    std::unique_lock<std::recursive_timed_mutex> swapGate;
    if (!tryAcquireSwapGate(swapGate, std::chrono::seconds(3))) {
        log("[device-setup] system mode init refused: "
                "swap already in progress");
        return "swap already in progress";
    }

    // What it plays on now, to go back to: the init stops it to try the
    // default.
    const auto wasOpen = mDevices->settled();

    auto err = reinitialiseWithDefaultsPreservingConfig();
    if (!err.empty()) {
        log("[device-setup] system mode init failed: %s",
                err.c_str());
        // Back on what it played on, as switchDevice goes back when a device
        // won't open: the device, its rate and buffer, and its driver.
        if (wasOpen) {
            const auto back = mDevices->open(*wasOpen);
            if (back.empty())
                log("[device-setup] back on '%s'", wasOpen->output.c_str());
            else
                log("[device-setup] could not go back to '%s': %s",
                        wasOpen->output.c_str(), back.c_str());
        }
        // The engine plays on what is open now: that device, or none, and then
        // it waits for one (waitingForAudioDevice).
        stopAudioSource();
        startAudioSource();
        return err;
    }

    std::string newDevName;
    double newRate = 0.0;
    if (const auto dev = mDevices->current()) {
        mCurrentConfig.numOutputChannels = dev->activeOutputs;
        mCurrentConfig.numInputChannels  = dev->activeInputs;
        newRate = dev->sampleRate;
        newDevName = dev->name;
    }

    // The engine plays on what the init opened: at its rate, and when it was
    // waiting for a device too, where nothing else would attach it.
    if (newRate > 0 && static_cast<int>(newRate) != mCurrentConfig.sampleRate) {
        log(
                "[device-setup] system default has different rate "
                "(%d -> %.0f Hz) — performing cold swap",
                mCurrentConfig.sampleRate, newRate);
        // Force cold even though the device is already at newRate (we
        // just opened it via reinitialiseWithDefaultsPreservingConfig).
        // Without forceCold, switchDevice sees currentRate ==
        // sampleRate and skips the rebuild, leaving the DSP
        // running at the old rate while the device delivers samples at
        // the new rate — mismatch, pitched-down audio. Internal, as
        // in openSystemDefault: the default it opened is not the user's pick.
        switchDevice(newDevName, newRate, 0, /*forceCold=*/true, "",
                     SwapOrigin::Internal);
    } else if (mActiveSource.load() == AudioSource::None) {
        log("[device-setup] playing on '%s'", newDevName.c_str());
        startAudioSource();
    }
    printDeviceList();
    return {};
}

std::string ClockworkEngine::setDeviceMode(const std::string& mode) {
    std::string previousMode = mDeviceMode;

    if (mode == "system" || mode.empty()) {
        mDeviceMode.clear();
        // Entering system mode means "follow the system default" — the user
        // has opted out of sticking to a specific hardware device, so drop
        // the hot-plug preference that would otherwise pull them back.
        mPreferredOutputDevice.clear();
    } else {
        mDeviceMode = mode;
        mPreferredOutputDevice = mode;
    }
    mPreferredOutputIsWords = false;

    if (!mRunning.load()) return "";

    if (mDeviceMode.empty()) {
        // System mode: the default output, keeping the input.
        log("[device-setup] switching to system default");
        return openSystemDefault();
    } else {
        // Manual mode: switch to the named device. setDeviceMode is called by clients
        // that cannot handle a cold swap, so pre-check whether the target supports the
        // current sample rate and reject if not. Callers that tolerate cold swaps should
        // use switchDevice() directly.
        if (mDevices) {
            const auto curDev = mDevices->current();
            const double curRate = curDev ? curDev->sampleRate : 0.0;
            if (curRate > 0) {
                auto rates = probeDeviceSampleRates(mDeviceMode, false);
                bool rateOk = false;
                for (auto r : rates)
                    if (static_cast<int>(r) == static_cast<int>(curRate))
                        rateOk = true;
                if (!rateOk) {
                    log(
                        "[device-setup] rejecting mode switch to %s: "
                        "current rate %.0f not supported — restart required",
                        mDeviceMode.c_str(), curRate);
                    mDeviceMode = previousMode;
                    printDeviceList();
                    return "device requires different sample rate — restart required";
                }
            }
        }

        auto result = switchDevice(mDeviceMode);
        if (!result.success) {
            mDeviceMode = previousMode;  // revert mode on failure
            printDeviceList();
            return result.error;
        }
    }

    printDeviceList();
    return "";
}

void ClockworkEngine::printDeviceList(Report when) {
    if (!mDevices) return;

    // Skip rescan — calling scanForDevices() right after a device switch
    // can close the just-opened CoreAudio device. The switch path already
    // rescanned when needed. This path only reports state.
    auto devices = listDevices(false);
    auto current = currentDevice();

    log("[audio-devices-start]");
    for (auto& dev : devices) {
        log("[audio-device-entry] %s|%s|%d|%d|%s",
                dev.name.c_str(), dev.typeName.c_str(),
                dev.maxOutputChannels, dev.maxInputChannels,
                dev.kind.empty() ? "?" : dev.kind.c_str());
    }
    log("[audio-device-current] %s|%s|%.0f|%d|%d|%d",
            current.name.c_str(), current.typeName.c_str(),
            current.activeSampleRate, current.activeBufferSize,
            current.activeOutputChannels, current.activeInputChannels);
    log("[audio-device-mode] %s",
            mDeviceMode.empty() ? "system" : mDeviceMode.c_str());
    log("[audio-devices-end]");

    sendDeviceReport(when);
}

// --- Recording ---




