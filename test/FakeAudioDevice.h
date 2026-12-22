// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
/*
 * FakeAudioDevice.h — scriptable JUCE audio devices for hermetic engine tests.
 *
 * The seam is Config::drivers: the engine makes its device session's
 * drivers through it (boot AND recovery's fresh session), so a test hands
 * the engine a REAL session (smoothie_devices.h) whose only drivers are
 * fakes. Every line of the session — name validation, the rate and buffer
 * it chooses, driver changes, change reports — is its own; only the device
 * edge (open/start/callback) is simulated. That is deliberately the
 * opposite of mocking the session: its behaviour is part of what the engine
 * tests must exercise.
 *
 * A FakeAudioIODevice delivers real callbacks from its own thread at
 * roughly hardware cadence, so waitForBlocks / the watchdog / first-tick
 * barriers behave as they do against hardware.
 *
 * Hermeticity caveat (macOS): init()'s default-device pre-checks and the
 * aggregate-promotion block still call real CoreAudio when
 * cfg.numInputChannels != 0 and no -H device is given. Hermetic tests boot
 * with cfg.hardwareDevice = "<fake name>" and cfg.numInputChannels = 0,
 * which skips both. fakeEngineConfig() below encodes that recipe.
 */
#pragma once

#include "ClockworkEngine.h"
#include "smoothie_juce_drivers.h"
#include <atomic>
#include <chrono>
#include <algorithm>
#include <condition_variable>
#include <functional>
#include <memory>
#include <stdexcept>
#include <mutex>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

namespace fake_audio {

// One simulated hardware device. Tests mutate these (through the shared
// FakeSystem) to script failures; flags are read at open/start time.
struct FakeDeviceSpec {
    std::string name;
    int maxOutputChannels = 2;
    int maxInputChannels  = 2;
    std::vector<double> sampleRates { 44100.0, 48000.0 };
    std::vector<int>    bufferSizes { 64, 128, 256, 512 };

    bool failOpen      = false;  // open() errors outright
    bool failInputOpen = false;  // open() errors iff input channels requested
    // open() succeeds but callbacks never tick. Atomic: a case may flip it on
    // a running engine — the device comes back — and start() reads it on
    // whichever engine thread is reopening.
    std::atomic<bool> failStart { false };
    // A lying device: the rate its callbacks actually keep time at, whatever
    // rate it was opened at and reports. 0 = honest (ticks at the open rate).
    // E.g. a mixer that reports 48000 and delivers ~44100.
    double deliveredRate = 0;
    // Unplugged: absent from every device list and refused by name until it
    // comes back. Atomic: a case flips it on a running engine.
    std::atomic<bool> hidden { false };
    // Times the engine has tried to open it, failed or not.
    std::atomic<int> opens { 0 };
    // Called as the engine opens it, on the thread opening it, before the
    // open succeeds or fails: a moment inside a swap a case can act in,
    // between the old device's teardown and anything built for this one.
    std::function<void()> onOpen;
    // Dead in place: still listed, but its driver says it is no longer
    // alive, and it cannot be opened.
    std::atomic<bool> dead { false };
    // What its driver says it is (AudioIODeviceType::DeviceTraits): how it
    // is connected, in the driver's own word, and what that makes it.
    std::string kind;
    bool wireless = false, isVirtual = false, aggregateClass = false;
    // Plays as one with a different device: as CoreAudio says, not when
    // wireless or itself made of devices.
    bool pairs() const { return !(wireless || aggregateClass); }
    // The rate the system now runs the device at, set outside the engine
    // (Windows' sound settings, for a shared-mode device); 0 = unchanged.
    // A stream opened at another rate cannot carry on — its driver says it
    // must be opened again — and this is the only rate it offers.
    std::atomic<double> systemRate { 0 };
    // Held at another nominal rate by someone else (CoreAudio: one shared
    // device, the last request wins — Loopback's pass-through, another app):
    // its driver reports this rate, its callbacks keep time at it
    // (deliveredRate aside), and the stream carries on as opened — nothing
    // says it must be opened again. The engine's own reopen at another rate
    // is overridden straight back. 0 = no one else.
    std::atomic<double> heldRate { 0 };

    // How its driver says it kept time (juce::AudioIODeviceCallbackContext::
    // deviceSampleTime, getXRunCount). Its sample clock goes with each buffer,
    // from 0 as it starts, moving by the frames it played. Atomic: a case sets
    // them on a running engine.
    // Frames the clock jumps before the next buffer, as hardware that missed
    // a cycle does (negative: replayed); taken by that buffer.
    std::atomic<int64_t> skipFrames { 0 };
    // Cycles its driver says the device missed since it opened.
    std::atomic<int> missedCycles { 0 };

    // Its thread is held up once, as a busy machine does: after this many
    // blocks, the next `heldUpFor` are late and come all at once. 0 = never.
    // On wall time only. Set before the device starts.
    int heldUpAfter = 0, heldUpFor = 0;

    // What the device played on its first output, when a case listens: every
    // block in the order played, and the sample count at each stop — where a
    // run of blocks ended. Null: nothing is kept.
    struct Played {
        std::mutex          m;
        std::vector<float>  samples;
        std::vector<size_t> stops;
    };
    std::shared_ptr<Played> played;
};

class FakeAudioIODevice;
class FakeAudioIODeviceType;

// How an OS tells a driver about one kind of change (TypeSpec).
enum class Says {
    itself,         // in a notification of its own
    asListChange,   // as a change to the device list (Windows, for its default)
    nothing,        // not at all (ALSA): only looking finds it
};

// The simulated machine: device types and their devices, shared between
// the test (which scripts it) and every session the factory makes drivers
// for — including the fresh one a recovery makes.
struct FakeSystem {
    struct TypeSpec {
        std::string typeName;
        std::vector<std::shared_ptr<FakeDeviceSpec>> devices;
        int defaultDeviceIndex = 0;

        // How the driver behaves where the engine asks it something or waits
        // to hear from it. Each real driver's are in behaveLike(Driver) below;
        // these defaults are CoreAudio's.
        bool namesDefault  = true;          // a default by name (ASIO has none)
        bool pairsDevices  = true;          // one device's output with another's input
        Says listChanges   = Says::itself;
        Says defaultMoves  = Says::itself;
        Says openDeviceChanges = Says::itself;
    };
    std::vector<TypeSpec> types;

    std::shared_ptr<FakeDeviceSpec> device(const std::string& name) {
        for (auto& t : types)
            for (auto& d : t.devices)
                if (d->name == name) return d;
        return nullptr;
    }
    // The device, which the case has made: a wrong name is the case's bug, said
    // at once rather than as a write through null (and GCC's warning of one).
    FakeDeviceSpec& at(const std::string& name) {
        auto d = device(name);
        if (!d) throw std::runtime_error("no fake device named " + name);
        return *d;
    }

    // The device types alive right now. Each session owns its own, and
    // recovery replaces the session, so a case delivers an OS notification
    // through whichever exists.
    std::mutex liveTypesMutex;
    std::vector<FakeAudioIODeviceType*> liveTypes;

    // The OS reporting "the device list changed": on the calling thread, at
    // the caller's moment, through whichever device type is alive. Fenced
    // against that type being destroyed mid-call, as CoreAudio's listener is
    // (LiveInternalRegistry). False when no session exists, or when the
    // driver hears nothing of it (TypeSpec::listChanges): the case then has
    // the engine look for itself (its watchdog) as it would on that driver.
    bool reportListChanged();
    // The OS reporting a change to an open device (its channels, whether it
    // is alive), the same way.
    bool reportOpenDeviceChanged();
    // The OS reporting that its default device moved (TypeSpec's
    // defaultDeviceIndex), the same way — in a notification of its own, or
    // as a change to the list, as the driver hears it.
    bool reportDefaultChanged();

    // ── Time the case keeps ──────────────────────────────────────────────
    // A device keeps wall time until the case takes the clock. From then on
    // each playing device delivers exactly the blocks due by the case's
    // clock, at its delivered rate — the first at once when it starts, as
    // hardware calls back promptly — and advanceTo() returns once every
    // playing device has delivered what is due. Frames and time move
    // together exactly, whatever the machine is doing; give the engine the
    // same clock (Config::watchdogClockMs = nowMs) and what the watchdog
    // measures is exact.
    void useVirtualTime();                  // from now; returns once every device has joined
    void useWallTime();                     // and back: devices keep wall time again
    void advanceTo(int64_t us);
    void advanceBy(int64_t us) { advanceTo(nowUs() + us); }
    int64_t nowUs() const { return mNowUs.load(); }
    int64_t nowMs() const { return mNowUs.load() / 1000; }

    // When the last block a device delivered was due, on wall time or the
    // case's: moved by each block by exactly the time it plays for at the rate
    // the device keeps, however late its thread ran. What the engine counts
    // blocks against (Config::deviceClockUs).
    int64_t playedUs() const { return mPlayedUs.load(); }
    void blockDue(int64_t us) {
        int64_t was = mPlayedUs.load();
        while (us > was && !mPlayedUs.compare_exchange_weak(was, us)) {}
    }

    // The device side of the clock (FakeAudioIODevice), under clockMutex.
    std::mutex                      clockMutex;
    std::condition_variable         clockCv;
    bool                            virtualTime = false;
    std::vector<FakeAudioIODevice*> playing;

private:
    std::atomic<int64_t> mNowUs { 0 };
    std::atomic<int64_t> mPlayedUs { 0 };
};

class FakeAudioIODevice : public juce::AudioIODevice {
public:
    FakeAudioIODevice(std::shared_ptr<FakeSystem> system,
                      std::shared_ptr<FakeDeviceSpec> outSpec,
                      std::shared_ptr<FakeDeviceSpec> inSpec,
                      std::string typeName)
        : juce::AudioIODevice(outSpec ? outSpec->name : inSpec->name, std::move(typeName)),
          mSystem(std::move(system)), mOut(std::move(outSpec)), mIn(std::move(inSpec)) {}

    ~FakeAudioIODevice() override { close(); }

    // Open, the channels it was opened with — a driver's are read when it
    // opens, as CoreAudio's are — until it opens again.
    std::vector<std::string> getOutputChannelNames() override {
        return channelNames(mOpen ? mOpenOuts : liveOuts(), "Out");
    }
    std::vector<std::string> getInputChannelNames() override {
        return channelNames(mOpen ? mOpenIns : liveIns(), "In");
    }

    // What its driver says now (FakeDeviceSpec::dead, its channels).
    LiveState readLiveState() override {
        LiveState state;
        state.alive = !primary()->dead.load();
        if (state.alive) {
            const double systemRate = primary()->systemRate.load();
            const double heldRate   = primary()->heldRate.load();
            state.mustReopen        = systemRate > 0 && systemRate != mRate;
            state.sampleRate        = systemRate > 0 ? systemRate
                                    : heldRate   > 0 ? heldRate : mRate;
            state.numOutputChannels = liveOuts();
            state.numInputChannels  = liveIns();
        }
        return state;
    }
    juce::Array<double> getAvailableSampleRates() override {
        juce::Array<double> r;
        for (double sr : offeredRates()) r.add(sr);
        return r;
    }
    juce::Array<int> getAvailableBufferSizes() override {
        juce::Array<int> r;
        for (int b : primary()->bufferSizes) r.add(b);
        return r;
    }
    int getDefaultBufferSize() override { return 128; }

    std::string open(const juce::ChannelMask& inputChannels,
                      const juce::ChannelMask& outputChannels,
                      double sampleRate, int bufferSizeSamples) override {
        std::lock_guard<std::recursive_mutex> lk(mLifecycle);
        primary()->opens.fetch_add(1);
        if (primary()->onOpen) primary()->onOpen();
        // Error strings mimic real JUCE drivers, which name the device.
        // Nothing reads the wording: the engine attributes input-side
        // failures by retrying output-only, not by parsing these.
        if (primary()->failOpen || primary()->dead.load())
            return "Failed to open device: " + primary()->name;
        if (mIn && mIn->failInputOpen && inputChannels.countNumberOfSetBits() > 0)
            return "Failed to open input device: " + mIn->name;

        // Clamp requested bits to capacity — CoreAudio semantics.
        mOpenOuts = liveOuts();
        mOpenIns  = liveIns();
        mActiveOut = outputChannels;
        mActiveOut.setRange(mOpenOuts, 256, false);
        mActiveIn = inputChannels;
        mActiveIn.setRange(mOpenIns, 256, false);

        mRate = pickNearest(offeredRates(), sampleRate);
        mBufferSize = pickNearest(primary()->bufferSizes,
                                  bufferSizeSamples > 0 ? bufferSizeSamples
                                                        : getDefaultBufferSize());
        mOpen = true;
        return {};
    }

    // A real driver serialises its own open/close/start/stop, so the fake does
    // too: a race that remains is the caller's, not the harness's.
    void close() override {
        std::lock_guard<std::recursive_mutex> lk(mLifecycle);
        stop();
        mOpen = false;
    }
    bool isOpen() override { return mOpen; }

    void start(juce::AudioIODeviceCallback* callback) override {
        std::lock_guard<std::recursive_mutex> lk(mLifecycle);
        if (!mOpen || mPlaying.load()) return;
        mCallback = callback;
        if (callback) callback->audioDeviceAboutToStart(this);
        mPlaying.store(true);
        if (!primary()->failStart) {
            {
                std::lock_guard<std::mutex> clk(mSystem->clockMutex);
                mJoinedVirtual = false;
                mSystem->playing.push_back(this);
            }
            mThread = std::thread([this] { tickLoop(); });
        }
    }

    void stop() override {
        std::lock_guard<std::recursive_mutex> lk(mLifecycle);
        {
            std::lock_guard<std::mutex> clk(mSystem->clockMutex);
            if (!mPlaying.exchange(false)) return;
        }
        mSystem->clockCv.notify_all();
        if (mThread.joinable()) mThread.join();
        if (const auto& played = primary()->played) {
            std::lock_guard<std::mutex> pl(played->m);
            played->stops.push_back(played->samples.size());
        }
        {
            std::lock_guard<std::mutex> clk(mSystem->clockMutex);
            auto& v = mSystem->playing;
            v.erase(std::remove(v.begin(), v.end(), this), v.end());
        }
        mSystem->clockCv.notify_all();
        if (mCallback) mCallback->audioDeviceStopped();
        mCallback = nullptr;
    }

    // Under the system's clockMutex: delivered everything due by `us`, or
    // not playing.
    bool caughtUpTo(int64_t us) const {
        return !mPlaying.load() || (mJoinedVirtual && mNextUs > static_cast<double>(us));
    }
    bool joinedVirtualTime() const { return !mPlaying.load() || mJoinedVirtual; }

    bool isPlaying() override { return mPlaying.load(); }
    int getXRunCount() const noexcept override { return primary()->missedCycles.load(); }
    std::string getLastError() override { return {}; }
    int getCurrentBufferSizeSamples() override { return mBufferSize; }
    double getCurrentSampleRate() override { return mRate; }
    int getCurrentBitDepth() override { return 32; }
    juce::ChannelMask getActiveOutputChannels() const override { return mActiveOut; }
    juce::ChannelMask getActiveInputChannels() const override { return mActiveIn; }
    int getOutputLatencyInSamples() override { return 0; }
    int getInputLatencyInSamples() override { return 0; }

private:
    // The spec that answers rate/buffer/failure questions: the output side
    // when present (it is the clock master everywhere in the engine), else
    // the input side.
    const std::shared_ptr<FakeDeviceSpec>& primary() const {
        return mOut ? mOut : mIn;
    }

    std::vector<double> offeredRates() const {
        const double systemRate = primary()->systemRate.load();
        return systemRate > 0 ? std::vector<double>{ systemRate } : primary()->sampleRates;
    }
    int liveOuts() const { return mOut ? mOut->maxOutputChannels : 0; }
    int liveIns()  const { return mIn  ? mIn->maxInputChannels   : 0; }

    static std::vector<std::string> channelNames(int count, const char* stem) {
        std::vector<std::string> names;
        for (int i = 0; i < count; ++i)
            names.push_back(std::string(stem) + " " + std::to_string(i + 1));
        return names;
    }

    static double pickNearest(const std::vector<double>& xs, double want) {
        double best = xs.empty() ? want : xs.front();
        for (double x : xs)
            if (std::abs(x - want) < std::abs(best - want)) best = x;
        return best;
    }
    static int pickNearest(const std::vector<int>& xs, int want) {
        int best = xs.empty() ? want : xs.front();
        for (int x : xs)
            if (std::abs(x - want) < std::abs(best - want)) best = x;
        return best;
    }

    void tickLoop() {
        const int nOut = mActiveOut.countNumberOfSetBits();
        const int nIn  = mActiveIn.countNumberOfSetBits();
        std::vector<std::vector<float>> outBufs(
            static_cast<size_t>(std::max(nOut, 1)),
            std::vector<float>(static_cast<size_t>(mBufferSize), 0.0f));
        std::vector<std::vector<float>> inBufs(
            static_cast<size_t>(std::max(nIn, 1)),
            std::vector<float>(static_cast<size_t>(mBufferSize), 0.0f));
        std::vector<float*>       outPtrs;
        std::vector<const float*> inPtrs;
        for (auto& b : outBufs) outPtrs.push_back(b.data());
        for (auto& b : inBufs)  inPtrs.push_back(b.data());

        // Tick on an absolute schedule, as hardware does: sleeping a fixed
        // period AFTER each callback would add the callback's own duration
        // to every period, and the watchdog's rate-skew check (5% tolerance
        // by default) would read an honest device as slow.
        // The rate is read again for every block: someone else can take a
        // device that is playing to their rate (heldRate set mid-stream).
        auto tickRateNow = [this] {
            return primary()->deliveredRate > 0 ? primary()->deliveredRate
                 : primary()->heldRate > 0      ? primary()->heldRate.load()
                                                : mRate;
        };
        double periodUs = 1e6 * mBufferSize / tickRateNow();
        auto period = std::chrono::microseconds(static_cast<int64_t>(periodUs));
        auto next = std::chrono::steady_clock::now();
        FakeSystem& sys = *mSystem;
        double sampleTime = 0;   // the device's own clock, from 0 as it starts
        double dueUs = static_cast<double>(sys.playedUs());   // when this block is due (FakeSystem::playedUs)
        int blocks = 0;
        while (mPlaying.load()) {
            periodUs = 1e6 * mBufferSize / tickRateNow();
            period = std::chrono::microseconds(static_cast<int64_t>(periodUs));
            // On the case's clock: wait for this block to fall due (the first
            // is due as the device joins).
            bool onCaseClock = false;
            {
                std::unique_lock<std::mutex> clk(sys.clockMutex);
                if (sys.virtualTime) {
                    onCaseClock = true;
                    if (!mJoinedVirtual) {
                        mJoinedVirtual = true;
                        mNextUs = static_cast<double>(sys.nowUs());
                        sys.clockCv.notify_all();
                    }
                    sys.clockCv.wait(clk, [&] {
                        return !mPlaying.load() || !sys.virtualTime
                            || static_cast<double>(sys.nowUs()) >= mNextUs;
                    });
                    if (!mPlaying.load()) break;
                    if (!sys.virtualTime) {     // the case handed the clock back
                        onCaseClock = false;
                        mJoinedVirtual = false;
                        next = std::chrono::steady_clock::now();
                    }
                }
            }
            sys.blockDue(static_cast<int64_t>(dueUs));
            dueUs += periodUs;
            sampleTime += static_cast<double>(primary()->skipFrames.exchange(0));
            juce::AudioIODeviceCallbackContext context;
            context.deviceSampleTime = &sampleTime;
            if (mCallback)
                mCallback->audioDeviceIOCallbackWithContext(
                    nIn > 0 ? inPtrs.data() : nullptr, nIn,
                    outPtrs.data(), nOut, mBufferSize, context);
            sampleTime += mBufferSize;
            if (const auto& played = primary()->played; played && nOut > 0) {
                std::lock_guard<std::mutex> pl(played->m);
                played->samples.insert(played->samples.end(), outBufs[0].begin(), outBufs[0].end());
            }
            if (onCaseClock) {
                {
                    std::lock_guard<std::mutex> clk(sys.clockMutex);
                    mNextUs += periodUs;
                }
                sys.clockCv.notify_all();
            } else {
                next += period;
                if (++blocks == primary()->heldUpAfter) next -= period * primary()->heldUpFor;
                std::this_thread::sleep_until(next);
            }
        }
    }

    std::shared_ptr<FakeSystem> mSystem;
    std::shared_ptr<FakeDeviceSpec> mOut, mIn;
    juce::AudioIODeviceCallback* mCallback = nullptr;
    // On the case's clock (FakeSystem::useVirtualTime), under clockMutex:
    // whether this device has joined it, and when its next block falls due.
    bool   mJoinedVirtual = false;
    double mNextUs = 0;
    juce::ChannelMask mActiveOut, mActiveIn;
    int mOpenOuts = 0, mOpenIns = 0;
    std::thread mThread;
    std::recursive_mutex mLifecycle;
    std::atomic<bool> mPlaying { false };
    bool mOpen = false;
    double mRate = 48000.0;
    int mBufferSize = 128;
};

class FakeAudioIODeviceType : public juce::AudioIODeviceType {
public:
    FakeAudioIODeviceType(std::shared_ptr<FakeSystem> system, size_t typeIndex)
        : juce::AudioIODeviceType(system->types[typeIndex].typeName),
          mSystem(std::move(system)), mTypeIndex(typeIndex) {
        std::lock_guard<std::mutex> lk(mSystem->liveTypesMutex);
        mSystem->liveTypes.push_back(this);
    }

    ~FakeAudioIODeviceType() override {
        std::lock_guard<std::mutex> lk(mSystem->liveTypesMutex);
        auto& v = mSystem->liveTypes;
        v.erase(std::remove(v.begin(), v.end(), this), v.end());
    }

    // What a real type does when the OS tells it the list changed, that an
    // open device changed where it stands, or that its default moved: as the
    // driver hears of it (TypeSpec), if it does. False when it hears nothing.
    bool reportListChanged() { return deliver(spec().listChanges, DeviceChange::list); }
    bool reportOpenDeviceChanged() {
        return deliver(spec().openDeviceChanges, DeviceChange::openDevice);
    }
    bool reportDefaultChanged() {
        return deliver(spec().defaultMoves, DeviceChange::systemDefault);
    }

    // The default by name, or none (ASIO).
    std::string getSystemDefaultDeviceName(bool forInput) const override {
        if (!spec().namesDefault) return {};
        return juce::AudioIODeviceType::getSystemDefaultDeviceName(forInput);
    }

    DeviceTraits getDeviceTraits(const std::string& deviceName) const override {
        DeviceTraits t;
        for (auto& d : spec().devices) {
            if (d->hidden.load() || d->name != deviceName) continue;
            t.wireless          = d->wireless;
            t.isVirtual         = d->isVirtual;
            t.aggregateClass    = d->aggregateClass;
            t.pairs             = spec().pairsDevices && d->pairs();
            t.numOutputChannels = d->maxOutputChannels;
            t.numInputChannels  = d->maxInputChannels;
            t.kind              = d->kind;
        }
        return t;
    }

    void scanForDevices() override { mScanned = true; }

    std::vector<std::string> getDeviceNames(bool wantInputNames) const override {
        std::vector<std::string> names;
        for (auto& d : spec().devices) {
            if (d->hidden.load()) continue;
            if (wantInputNames ? d->maxInputChannels > 0
                               : d->maxOutputChannels > 0)
                names.push_back(d->name);
        }
        return names;
    }

    int getDefaultDeviceIndex(bool) const override {
        return spec().defaultDeviceIndex;
    }

    int getIndexOfDevice(juce::AudioIODevice* device, bool asInput) const override {
        if (!device) return -1;
        return juce::indexOfName(getDeviceNames(asInput), device->getName());
    }

    bool hasSeparateInputsAndOutputs() const override { return true; }

    juce::AudioIODevice* createDevice(const std::string& outputDeviceName,
                                      const std::string& inputDeviceName) override {
        auto out = find(outputDeviceName);
        auto in  = find(inputDeviceName);
        if (!out && !in) return nullptr;
        // Two devices that don't both pair are refused, as CoreAudio does,
        // and any two where the driver pairs none (ASIO).
        if (out && in && out != in
            && !(spec().pairsDevices && out->pairs() && in->pairs())) return nullptr;
        return new FakeAudioIODevice(mSystem, out, in, getTypeName());
    }

private:
    const FakeSystem::TypeSpec& spec() const {
        return mSystem->types[mTypeIndex];
    }
    bool deliver(Says how, DeviceChange change) {
        switch (how) {
        case Says::itself:       reportDeviceChange(change); return true;
        case Says::asListChange: reportDeviceChange(DeviceChange::list); return true;
        case Says::nothing:      return false;
        }
        return false;
    }
    std::shared_ptr<FakeDeviceSpec> find(const std::string& name) const {
        if (name.empty()) return nullptr;
        for (auto& d : spec().devices)
            if (d->name == name && !d->hidden.load()) return d;
        return nullptr;
    }

    std::shared_ptr<FakeSystem> mSystem;
    size_t mTypeIndex;
    bool mScanned = false;
};

inline void FakeSystem::useVirtualTime() {
    std::unique_lock<std::mutex> lk(clockMutex);
    virtualTime = true;
    clockCv.notify_all();
    // A device mid-way through a wall-clock period joins when it wakes.
    clockCv.wait(lk, [&] {
        for (auto* d : playing) if (!d->joinedVirtualTime()) return false;
        return true;
    });
}

inline void FakeSystem::useWallTime() {
    {
        std::lock_guard<std::mutex> lk(clockMutex);
        virtualTime = false;
    }
    clockCv.notify_all();
}

inline void FakeSystem::advanceTo(int64_t us) {
    std::unique_lock<std::mutex> lk(clockMutex);
    if (us > mNowUs.load()) mNowUs.store(us);
    clockCv.notify_all();
    clockCv.wait(lk, [&] {
        for (auto* d : playing) if (!d->caughtUpTo(us)) return false;
        return true;
    });
}

inline bool FakeSystem::reportListChanged() {
    std::lock_guard<std::mutex> lk(liveTypesMutex);
    return !liveTypes.empty() && liveTypes.back()->reportListChanged();
}

inline bool FakeSystem::reportOpenDeviceChanged() {
    std::lock_guard<std::mutex> lk(liveTypesMutex);
    return !liveTypes.empty() && liveTypes.back()->reportOpenDeviceChanged();
}

inline bool FakeSystem::reportDefaultChanged() {
    std::lock_guard<std::mutex> lk(liveTypesMutex);
    return !liveTypes.empty() && liveTypes.back()->reportDefaultChanged();
}

// The engine's watchdog on the case's clock (FakeSystem::useVirtualTime,
// Config::watchdogClockMs = the system's nowMs): polled every `pollMs` of it,
// while every playing device delivers what falls due, until `done` or `forMs`
// of it have passed. A device change in flight is not polled through (the
// watchdog does not measure during one): the clock creeps a millisecond per
// millisecond of wall time, so the devices the change opens deliver as it
// waits for them. How much of the case's clock a change takes then varies
// with the machine; what the watchdog measures never does — frames and time
// still move together, and nothing it judges spans a change. False if a
// change never finished (30 s of wall time), or `done` never came.
inline bool runWatchdogUntil(ClockworkEngine& engine, FakeSystem& sys, int pollMs,
                             int64_t forMs, const std::function<bool()>& done) {
    const int64_t end = sys.nowMs() + forMs;
    for (;;) {
        // Time the engine spends switching a device, recovering or
        // restarting the instance is not charged to the poll budget: virtual
        // time advances freely until the engine is idle again.
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        while (engine.devicePhase() != ClockworkEngine::DevicePhase::Idle
               || engine.recoveryInFlight()
               || engine.engineState() == EngineState::Restarting) {
            if (std::chrono::steady_clock::now() > deadline) return false;
            sys.advanceBy(1000);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (done && done()) return true;
        if (sys.nowMs() >= end) return !done;
        sys.advanceBy(int64_t(pollMs) * 1000);
        engine.watchdogPoll();
    }
}

inline bool runWatchdogFor(ClockworkEngine& engine, FakeSystem& sys, int pollMs, int64_t forMs) {
    return runWatchdogUntil(engine, sys, pollMs, forMs, nullptr);
}

// A one-output-one-input machine on a single driver — the common case.
inline std::shared_ptr<FakeSystem> makeSimpleSystem() {
    auto sys = std::make_shared<FakeSystem>();
    auto out = std::make_shared<FakeDeviceSpec>();
    out->name = "Fake Speakers";
    out->maxInputChannels = 0;
    auto duplex = std::make_shared<FakeDeviceSpec>();
    duplex->name = "Fake Interface";
    duplex->maxOutputChannels = 2;
    duplex->maxInputChannels  = 2;
    auto mic = std::make_shared<FakeDeviceSpec>();
    mic->name = "Fake Microphone";
    mic->maxOutputChannels = 0;
    sys->types.push_back({ "FakeDriver", { out, duplex, mic }, 0 });
    return sys;
}

// ── The drivers the engine runs on ──────────────────────────────────────────
// What each real driver does where the engine asks it something or waits to
// hear from it, read from its code (smoothie's native types, PipeWireAudio).
// A case run against the drivers that differ in what it depends on
// (GENERATE(from_range(onePerWay(...)))) covers, on whatever machine runs it,
// what each platform's driver does: a Mac run is not only a CoreAudio run,
// and the engine's choices are the driver's answers, not the platform it was
// built for.
enum class Driver { CoreAudio, Wasapi, Asio, Alsa, Jack, PipeWire };

inline const char* driverName(Driver d) {
    switch (d) {
    case Driver::CoreAudio: return "CoreAudio";
    case Driver::Wasapi:    return "WASAPI";
    case Driver::Asio:      return "ASIO";
    case Driver::Alsa:      return "ALSA";
    case Driver::Jack:      return "JACK";
    case Driver::PipeWire:  return "PipeWire";
    }
    return "?";
}

inline std::vector<Driver> drivers() {
    return { Driver::CoreAudio, Driver::Wasapi, Driver::Asio,
             Driver::Alsa, Driver::Jack, Driver::PipeWire };
}

inline void behaveLike(FakeSystem::TypeSpec& t, Driver d) {
    t.namesDefault = true;
    t.pairsDevices = true;
    switch (d) {
    case Driver::CoreAudio:     // a HAL listener for each
        t.listChanges = t.defaultMoves = t.openDeviceChanges = Says::itself;
        break;
    case Driver::Wasapi:        // one notifier for the endpoints, the default among them
        t.listChanges       = Says::itself;
        t.defaultMoves      = Says::asListChange;
        t.openDeviceChanges = Says::itself;
        break;
    case Driver::Asio:          // one driver, no default, and only its reset request
        t.namesDefault      = false;
        t.pairsDevices      = false;
        t.listChanges = t.defaultMoves = Says::nothing;
        t.openDeviceChanges = Says::itself;
        break;
    case Driver::Alsa:          // nothing at all
        t.listChanges = t.defaultMoves = t.openDeviceChanges = Says::nothing;
        break;
    case Driver::Jack:          // ports come and go; no default to move
        t.listChanges = Says::itself;
        t.defaultMoves = t.openDeviceChanges = Says::nothing;
        break;
    case Driver::PipeWire:      // its registry, the default's metadata among it
        t.listChanges       = Says::itself;
        t.defaultMoves      = Says::asListChange;
        t.openDeviceChanges = Says::nothing;
        break;
    }
}

inline bool anyDriver(const FakeSystem::TypeSpec&) { return true; }

// The drivers `keep` accepts, one for each different `way` among them. A case
// runs once for each way drivers differ in what decides its outcome (how a
// list change is heard, whether there is a default), not once per driver: the
// drivers that hear a list change the same way give it the same run. The
// first in drivers() stands for its way.
template <typename Keep, typename Way>
std::vector<Driver> onePerWay(Keep keep, Way way) {
    std::vector<Driver> out;
    std::vector<decltype(way(std::declval<const FakeSystem::TypeSpec&>()))> seen;
    for (Driver d : drivers()) {
        FakeSystem::TypeSpec t;
        behaveLike(t, d);
        if (!keep(t)) continue;
        auto w = way(t);
        if (std::find(seen.begin(), seen.end(), w) != seen.end()) continue;
        seen.push_back(w);
        out.push_back(d);
    }
    return out;
}

// The system's drivers, made afresh for each session that asks.
inline std::shared_ptr<const smoothie::DriverFactory>
makeDrivers(std::shared_ptr<FakeSystem> system) {
    auto factory = std::make_shared<smoothie::DriverFactory>();
    factory->make = [system] {
        smoothie::Drivers types;
        for (size_t i = 0; i < system->types.size(); ++i)
            types.push_back(std::make_unique<FakeAudioIODeviceType>(system, i));
        return types;
    };
    return factory;
}

// The hermetic boot recipe (see header comment): a named -H open of a
// fake device with inputs disabled, real device paths active, watchdog
// off unless the test opts in.
inline ClockworkEngine::Config fakeEngineConfig(
        std::shared_ptr<FakeSystem> system,
        const std::string& bootOutput) {
    ClockworkEngine::Config cfg;
    cfg.sampleRate           = 48000;
    cfg.shmSegment              = false;
    cfg.headless             = false;
    cfg.numOutputChannels    = 2;
    cfg.numInputChannels     = 0;   // skip mac aggregate-promotion CoreAudio reads
    cfg.hardwareDevice       = bootOutput;  // skip mac default-output CoreAudio reads
    cfg.deviceClockUs        = [system] { return system->playedUs(); };
    cfg.drivers              = makeDrivers(std::move(system));
    return cfg;
}

} // namespace fake_audio
