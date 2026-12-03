// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
/*
 * test_plugin_module.cpp — a host that loads two plugin binaries built on
 * Clockwork into one process (docs/ENGINES.md). Each module exports its
 * entry point and nothing else, so each runs the Clockwork inside it: the
 * first core either makes is its own Clockwork's first, and none of
 * Clockwork's own names can be found from outside.
 *
 * This executable links no Clockwork of its own: what it finds, it finds in
 * the modules. The first copy is loaded into the global scope, where a
 * symbol it exported would be what the second copy's calls bound to.
 */
#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <string>
#include <thread>

#if defined(_WIN32)
#include <windows.h>
#else
#include <dlfcn.h>
#include <unistd.h>
#endif

namespace {

namespace fs = std::filesystem;

struct Module {
    void* handle = nullptr;
    Module(const fs::path& path, bool global) {
#if defined(_WIN32)
        (void)global;
        handle = reinterpret_cast<void*>(LoadLibraryW(path.c_str()));
#else
        handle = dlopen(path.c_str(), RTLD_NOW | (global ? RTLD_GLOBAL : RTLD_LOCAL));
#endif
    }
    ~Module() {
        if (!handle) return;
#if defined(_WIN32)
        FreeLibrary(reinterpret_cast<HMODULE>(handle));
#else
        dlclose(handle);
#endif
    }
    void* find(const char* name) const {
#if defined(_WIN32)
        return reinterpret_cast<void*>(GetProcAddress(reinterpret_cast<HMODULE>(handle), name));
#else
        return dlsym(handle, name);
#endif
    }
};

// A second copy of the module under another name, so the loader maps a
// second image rather than handing the first back. The name is this
// process's own. The cases here are run as processes of their own, side by
// side (ctest), and with one name between them a case wrote its copy over
// the copy another had loaded: Windows refuses that, and elsewhere it
// changes a module under the process running it.
fs::path copyOf(const fs::path& module) {
#if defined(_WIN32)
    const unsigned long process = GetCurrentProcessId();
#else
    const unsigned long process = static_cast<unsigned long>(getpid());
#endif
    const fs::path copy = fs::temp_directory_path()
        / ("clockwork_test_plugin_copy_" + std::to_string(process) + module.extension().string());
    fs::copy_file(module, copy, fs::copy_options::overwrite_existing);
    return copy;
}

using Entry = int (*)();

} // namespace

TEST_CASE("plugin module: two loaded in one process each run their own Clockwork, and show nothing but their entry",
          "[plugin][module]") {
    const fs::path path = CLOCKWORK_TEST_PLUGIN;
    const fs::path copy = copyOf(path);
    {
        Module first(path, true), second(copy, false);
        REQUIRE(first.handle != nullptr);
        REQUIRE(second.handle != nullptr);
        for (const Module* m : { &first, &second }) {
            const auto entry = reinterpret_cast<Entry>(m->find("clockwork_test_plugin_entry"));
            REQUIRE(entry != nullptr);
            // 1 in each: two registries, two engines, each answering its pong.
            CHECK(entry() == 1);
            // Clockwork's own names, C++ and Rust, are not the host's to find.
            for (const char* name : { "clockwork_core_new", "clockwork_init", "clockwork_tick",
                                      "clockwork_embed_attach", "clockwork_client_open_memory",
                                      "clockwork_heap_take", "clockwork_profile_default",
                                      "dsp_new", "dsp_describe" }) {
                INFO(name);
                CHECK(m->find(name) == nullptr);
            }
        }
    }
    std::error_code ignored;
    fs::remove(copy, ignored);
}

// ── Two modules' engines in one clock group ────────────────────────────────────

namespace {
// A module's entry points for an engine in a clock group (plugin_module.cpp).
struct GroupSide {
    void* (*attach)(uint64_t, double) = nullptr;
    double (*render)(void*, double, uint32_t) = nullptr;
    void (*close)(void*) = nullptr;
    explicit GroupSide(const Module& m)
        : attach(reinterpret_cast<void* (*)(uint64_t, double)>(m.find("clockwork_test_plugin_group_attach"))),
          render(reinterpret_cast<double (*)(void*, double, uint32_t)>(m.find("clockwork_test_plugin_group_render"))),
          close(reinterpret_cast<void (*)(void*)>(m.find("clockwork_test_plugin_group_close"))) {}
    bool found() const { return attach && render && close; }
};
} // namespace

// An Audio Unit and a VST3 of one plugin are two binaries, each with a
// Clockwork of its own, loaded into one DAW. Their engines name one clock
// group and have to keep one clock: the same time for the same frame, to the
// last bit, as engines in one binary do (test_embed.cpp).
TEST_CASE("plugin module: engines in two modules, each with a Clockwork of its own, keep one clock when they name one clock group",
          "[plugin][module][group]") {
    const fs::path path = CLOCKWORK_TEST_PLUGIN;
    const fs::path copy = copyOf(path);
    {
        Module first(path, false), second(copy, false);
        REQUIRE(first.handle != nullptr);
        REQUIRE(second.handle != nullptr);
        const GroupSide one(first), two(second);
        REQUIRE(one.found());
        REQUIRE(two.found());

        const uint64_t group = 0x51500001u;
        const uint32_t frames = 128;
        const double length = frames / 48000.0;
        double stamp = 300.0;   // the host's clock: every engine is handed the same stamp in a cycle
        double timeA = 0.0, timeB = 0.0, timeC = 0.0;

        void* a = one.attach(group, 1000.0);
        REQUIRE(a != nullptr);
        for (int cycle = 0; cycle < 40; ++cycle, stamp += length) timeA = one.render(a, stamp, frames);
        CHECK(timeA == 1000.0 + 40.0 * frames / 48000.0);

        void* b = two.attach(group, 5000.25);   // made later, in the other module, its own origin nowhere near
        REQUIRE(b != nullptr);
        for (int cycle = 0; cycle < 6; ++cycle, stamp += length) {
            timeA = one.render(a, stamp, frames);
            timeB = two.render(b, stamp, frames);
        }
        INFO("their times: " << timeA << " and " << timeB);
        CHECK(timeA == timeB);
        // rendered the other way round in a cycle, for many
        int apart = 0;
        for (int cycle = 0; cycle < 300; ++cycle, stamp += length) {
            timeB = two.render(b, stamp, frames);
            timeA = one.render(a, stamp, frames);
            apart += timeA == timeB ? 0 : 1;
        }
        CHECK(apart == 0);

        // One module's engine leaves, and another is made there: it joins the one still rendering.
        one.close(a);
        for (int cycle = 0; cycle < 10; ++cycle, stamp += length) timeB = two.render(b, stamp, frames);
        void* c = one.attach(group, 9000.5);
        REQUIRE(c != nullptr);
        for (int cycle = 0; cycle < 6; ++cycle, stamp += length) {
            timeB = two.render(b, stamp, frames);
            timeC = one.render(c, stamp, frames);
        }
        INFO("their times: " << timeB << " and " << timeC);
        CHECK(timeB == timeC);

        // All have left: the group is over, and the next engine starts another from its own origin.
        two.close(b);
        one.close(c);
        void* d = two.attach(group, 1234.5);
        REQUIRE(d != nullptr);
        CHECK(two.render(d, stamp, frames) == 1234.5 + static_cast<double>(frames) / 48000.0);
        two.close(d);
    }
    std::error_code ignored;
    fs::remove(copy, ignored);
}

// ── Unloading a module whose engine took game controllers ──────────────────────

// A host unloads a plugin's module once the plugin's instances are closed:
// pluginval does between its tests, and a DAW may when the last instance goes.
// Nothing the engine started may be running by then, since a thread still in
// the module's code faults when it next runs. An engine with game controllers
// used to leave three such threads on Windows: Clockwork's gamepad poll thread,
// which ran for the life of the process, and two of the gamepad library's. The
// host crashed 2 ms after the unload (pluginval, 3 December 2026).
//
// What this case can catch depends on the loader. Windows unmaps the module,
// and there the case crashes without the fix. macOS keeps an image that has
// thread-local variables mapped after dlclose, as this one has, so there the
// case shows only that the engine opens and closes inside a module. On Linux
// the gamepad library's hotplug thread stays (clockwork_embed.h), asleep in
// the kernel until a controller is plugged in, so the case cannot show that
// limit. That the poll thread has ended when the last engine closes is tested
// on every platform in rust/clockwork-gamepad/src/ffi.rs.
TEST_CASE("plugin module: a module can be unloaded after its engine with game controllers is closed",
          "[plugin][module][gamepad]") {
    const fs::path copy = copyOf(CLOCKWORK_TEST_PLUGIN);
    int made = -100;
    {
        Module module(copy, false);
        REQUIRE(module.handle != nullptr);
        const auto engine = reinterpret_cast<int (*)()>(module.find("clockwork_test_plugin_gamepad_engine"));
        REQUIRE(engine != nullptr);
        made = engine();
    }   // the module is closed here, and unloaded where the loader does that
    std::error_code ignored;
    fs::remove(copy, ignored);
    if (made == 0) SKIP("this build has no gamepad subsystem");
    REQUIRE(made == 1);
    // A thread left behind runs again when its sleep ends: the gamepad poll
    // thread's longest was 250 ms. Past that, with nothing faulting, none is left.
    std::this_thread::sleep_for(std::chrono::milliseconds(600));
    SUCCEED("the process is still running after the module was unloaded");
}
