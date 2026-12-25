// hyprtail lifecycle smoke test for Hyprland's hyprtester.
//
// Not built in this repo: `make smoke` copies this file into
// external/Hyprland/hyprtester/src/tests/main/ (hyprtester globs its sources,
// hyprtester/CMakeLists.txt:14), builds hyprtester, runs only this test
// against a headless Hyprland started with smoke.lua appended to
// hyprtester/test.lua, and removes the copies again.
//
// Environment (set by `make smoke`, inherited by the Hyprland it starts: the
// hyprutils CProcess only adds variables before execvp, Process.cpp:183-234):
//   HYPRTAIL_SO      the plugin to test
//   XDG_STATE_HOME   scratch dir; the plugin writes hyprtail/errors.log there
//   XDG_CONFIG_HOME  scratch dir; the fixtures are copied to hypr/hyprtail/ there
//   HYPRTAIL_FIXTURES  tests/hyprtester/fixtures (presets/ and shaders/)
//
// Checks after every step: the compositor still answers IPC (getFromSocket
// returns "" once it can't connect, hyprctlCompat.cpp:82-103) and errors.log
// has nothing past its header line. Once, after the first trail: the
// RENDER_POST screenshare self-check reports that it ran (step 2b).
//
// State only, no rendering checks: the instanced-topology step (4b) loads
// an instanced trail, changes K and the fade (retention) live, unplugs an output
// while it draws, stacks path, quad and instanced layers and switches trails
// mid-run, and asks only that the compositor lives, errors.log stays clean
// and `hyprctl hyprtail` reports the layers compiled and not disabled. The
// spring-chain step (4c) does the same for continuous upload and for switching
// the trail's source at runtime, and also asks that the chain comes to rest.
//
// Trails are fixture presets with fixture shaders (see the rules at the top of
// tests/unit/unit.cpp), so renaming or retuning shipped presets or shaders can't break this test.
// One step loads the shipped default, builtin:ink, to cover the embedded
// path.
//
// Settings the test changes at runtime: it writes key=value lines to
// $XDG_STATE_HOME/hyprtail-smoke-plugin.conf and sends /reload, and
// smoke.lua's plugin_settings() reads them. That is a Lua pattern, not a
// regex: %w has no "_", so keys are matched with [%w_]+. Only trail, params
// and cursor_timeout are taken; any other line is dropped without an error and
// the default stays, so a new key has to be added there too.
//
// IPC warps are not real input (line numbers at the Makefile's HYPRLAND_PIN).
// moveAlong warps through hl.dsp.cursor.move: it moves the pointer, but does
// not restart the cursor inactivity timer (m_lastCursorMovement). Pointer
// motion and button events do (InputManager.cpp:162, 762). The
// cursor:inactive_timeout check compares against that timer
// (Renderer.cpp:2930-2931), so warps alone neither keep the cursor shown nor
// bring a timed-out one back: the mouse.move listener recomputes the
// condition from the same timer (Renderer.cpp:154-163). A step that depends
// on idle time calls click() first (a button event from hyprtester's test
// plugin, hyprtester/plugin/src/main.cpp:359-379), then warps.

#include "tests.hpp"
#include "../shared.hpp"
#include "../../shared.hpp"
#include "../../hyprctlCompat.hpp"

#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <cstdint>
#include <functional>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>

#include <sys/wait.h>
#include <unistd.h>

namespace {
    // Output added and removed by the hotplug rounds. Its monitor rule (mode,
    // position far right of everything else) is in smoke.lua: a rule set with
    // /eval would be dropped by the config reload every plugin load triggers
    // (PluginSystem.cpp:135).
    constexpr const char* TEST_OUTPUT = "HYPRTAIL-TEST";
    constexpr int         OUT_X       = 20000;
    constexpr int         OUT_Y       = 0;

    // Matches trail:fade_ms in the plugin.hyprtail.params string in smoke.lua.
    // Every fixture has a layer called "trail".
    constexpr int FADE_MS = 500;

    // Marker of our entry in `/plugin list` (HyprCtl.cpp dispatchPlugin).
    constexpr const char* LISTED = "Plugin hyprtail ";

    void                  sleepMs(int ms) {
        std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    }

    std::string env(const char* name) {
        const char* v = std::getenv(name);
        return v ? v : "";
    }

    // Hyprland's pid: line 1 of the newest instance's lock file under
    // $XDG_RUNTIME_DIR/hypr (Compositor.cpp:766-770). 0 if not found.
    pid_t hyprlandPid() {
        std::filesystem::path newest;
        std::error_code       ec;
        for (const auto& dir : std::filesystem::directory_iterator(std::filesystem::path{env("XDG_RUNTIME_DIR")} / "hypr", ec)) {
            if (std::filesystem::exists(dir.path() / "hyprland.lock") &&
                (newest.empty() || std::filesystem::last_write_time(dir.path(), ec) > std::filesystem::last_write_time(newest, ec)))
                newest = dir.path();
        }
        if (newest.empty())
            return 0;
        std::ifstream in(newest / "hyprland.lock");
        pid_t         pid = 0;
        in >> pid;
        return pid;
    }

    // When IPC stops answering: every Hyprland thread's backtrace, once per
    // run, into $XDG_STATE_HOME/hang-backtrace.txt (make smoke keeps the
    // state dir on failure). gdb can attach because make smoke preloads
    // tests/hyprtester/ptracer.c into Hyprland: under Yama ptrace_scope 1
    // only an ancestor could otherwise, and Hyprland is hyprtester's sibling
    // from here. Without gdb (the CI VM) the file says why it is empty.
    void captureBacktrace(const std::string& why) {
        static bool captured = false;
        if (captured)
            return;
        captured        = true;
        const auto path = std::filesystem::path{env("XDG_STATE_HOME")} / "hang-backtrace.txt";
        const auto pid  = hyprlandPid();
        {
            std::ofstream out(path, std::ios::trunc);
            out << "IPC timed out: " << why << "\nHyprland pid: " << pid << "\n\n";
        }
        if (pid > 0)
            std::system(std::format("gdb -batch -p {} -ex 'info threads' -ex 'thread apply all bt' >> '{}' 2>&1", pid, path.string()).c_str());
        std::cout << "hang backtrace written to " << path.string() << "\n";
    }

    // getFromSocket, capturing a backtrace if Hyprland doesn't answer.
    std::string ipc(const std::string& cmd) {
        auto reply = getFromSocket(cmd);
        if (reply.empty())
            captureBacktrace(cmd);
        return reply;
    }

    bool alive() {
        return !ipc("/version").empty();
    }

    // Poll until pred holds, up to timeoutMs.
    bool waitFor(const std::function<bool()>& pred, int timeoutMs) {
        for (int waited = 0; waited < timeoutMs; waited += 20) {
            if (pred())
                return true;
            sleepMs(20);
        }
        return pred();
    }

    // Pointer from (x0, y0) to (x1, y1) in steps about a frame apart. Goes
    // through CPointerController::warpTo, i.e. our warp hook
    // (hl.dsp.cursor.move -> Actions::moveCursor, ConfigActions.cpp:1181-1185).
    // Returns "ok" or the first failing reply.
    std::string moveAlong(int x0, int y0, int x1, int y1, int steps) {
        for (int i = 0; i <= steps; ++i) {
            const int  x = x0 + (x1 - x0) * i / steps;
            const int  y = y0 + (y1 - y0) * i / steps;
            const auto r = getFromSocket(std::format("/dispatch hl.dsp.cursor.move({{ x = {}, y = {} }})", x, y));
            if (r != "ok")
                return r;
            sleepMs(16);
        }
        return "ok";
    }

    // Plugin settings smoke.lua reads when the config is (re)loaded; see
    // plugin_settings() there.
    std::filesystem::path pluginSettingsFile() {
        return std::filesystem::path{env("XDG_STATE_HOME")} / "hyprtail-smoke-plugin.conf";
    }

    // cursorTimeout is cursor:inactive_timeout in seconds ("0": never hide).
    void writePluginSettings(const std::string& trail, const std::string& params, const std::string& cursorTimeout = "0") {
        std::ofstream out(pluginSettingsFile(), std::ios::trunc);
        out << "trail=" << trail << "\nparams=" << params << "\ncursor_timeout=" << cursorTimeout << "\n";
    }

    // hyprtail's presets directory in the scratch XDG_CONFIG_HOME
    // (cfg::hyprtailRoot() / "presets").
    std::filesystem::path userPresetsDir() {
        return std::filesystem::path{env("XDG_CONFIG_HOME")} / "hypr" / "hyprtail" / "presets";
    }

    // Fixture trails (tests/hyprtester/fixtures/presets, with their own
    // shaders in ../shaders), copied into the scratch hyprtail root before
    // the plugin loads; smoke.lua's default trail is the first one. Every
    // one has a layer named "trail". make test-unit checks they parse, fit
    // and link.
    constexpr const char* FIXTURE_PATH         = "presets/smoke-path.conf";
    constexpr const char* FIXTURE_INSTANCED    = "presets/smoke-instanced.conf";
    constexpr const char* FIXTURE_SPRING       = "presets/smoke-spring.conf";
    constexpr const char* FIXTURE_STACK        = "presets/smoke-stack.conf";
    constexpr const char* FIXTURE_SPRING_STACK = "presets/smoke-spring-stack.conf";

    // Middle click on hyprtester's test mouse (hl.plugin.test.click,
    // hyprtester/plugin/src/main.cpp:359-379). A button event restarts the
    // cursor inactivity timer (InputManager.cpp:762 at the pin), which warps
    // don't. Returns "ok" or the first failing reply.
    std::string click() {
        for (const int pressed : {1, 0}) {
            const auto r = getFromSocket(std::format("/eval hl.plugin.test.click(274, {})", pressed));
            if (r != "ok")
                return r;
        }
        return "ok";
    }

    // Empty on success, else what went wrong.
    std::string copyFixtures() {
        const auto from = env("HYPRTAIL_FIXTURES");
        if (from.empty() || !std::filesystem::is_directory(from))
            return std::format("HYPRTAIL_FIXTURES must name tests/hyprtester/fixtures, got '{}'", from);
        if (env("XDG_CONFIG_HOME").empty())
            return "XDG_CONFIG_HOME is not set (run this through `make smoke`)";
        // By hand rather than copy(recursive): that gives directories the
        // source's mode, and under nix/smoke.nix the source is a read-only
        // store path, so nothing could be written into them.
        const auto      root = userPresetsDir().parent_path();
        std::error_code ec;
        std::filesystem::create_directories(root, ec);
        for (auto it = std::filesystem::recursive_directory_iterator(from, ec); !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
            const auto to = root / std::filesystem::relative(it->path(), from, ec);
            if (ec)
                break;
            if (it->is_directory())
                std::filesystem::create_directories(to, ec);
            else
                std::filesystem::copy_file(it->path(), to, std::filesystem::copy_options::overwrite_existing, ec);
        }
        if (ec)
            return std::format("can't copy {} to {}: {}", from, root.string(), ec.message());
        return "";
    }

    std::string status() {
        return getFromSocket("/hyprtail");
    }

    bool statusHas(const std::string& needle) {
        return status().contains(needle);
    }

    // Whether the RENDER_POST screenshare self-check has run on any monitor:
    // a nonzero "postChecks" in `hyprctl -j hyprtail` (JSON numbers have no
    // leading zeros).
    bool postChecksRan() {
        const std::string          json = getFromSocket("j/hyprtail");
        constexpr std::string_view KEY  = "\"postChecks\": ";
        for (size_t at = json.find(KEY); at != std::string::npos; at = json.find(KEY, at + 1)) {
            const size_t value = at + KEY.size();
            if (value < json.size() && json[value] >= '1' && json[value] <= '9')
                return true;
        }
        return false;
    }

    // Sum of "fallbackRuns" over the monitors in `hyprctl -j hyprtail`: renders
    // where the cursor hook didn't run, so the lifecycle ran from
    // RENDER_LAST_MOMENT (Status.hpp's SMonitor). nullopt if the JSON has no
    // such field, so a status format change fails the step.
    std::optional<uint64_t> fallbackRunsTotal() {
        const std::string          json = getFromSocket("j/hyprtail");
        constexpr std::string_view KEY  = "\"fallbackRuns\": ";
        uint64_t                   sum  = 0;
        size_t                     seen = 0;
        for (size_t at = json.find(KEY); at != std::string::npos; at = json.find(KEY, at + 1)) {
            ++seen;
            sum += std::strtoull(json.c_str() + at + KEY.size(), nullptr, 10);
        }
        if (seen == 0)
            return std::nullopt;
        return sum;
    }

    std::filesystem::path errorsLog() {
        const auto state = env("XDG_STATE_HOME");
        return state.empty() ? std::filesystem::path{} : std::filesystem::path{state} / "hyprtail" / "errors.log";
    }

    // Everything in errors.log after its header line, or why it can't be
    // checked. Empty means clean.
    std::string errorEntries() {
        const auto path = errorsLog();
        if (path.empty())
            return "XDG_STATE_HOME is not set (run this through `make smoke`)";

        std::ifstream in(path);
        if (!in)
            return std::format("{} doesn't exist (the plugin never initialized?)", path.string());

        std::string header;
        std::getline(in, header);
        if (!header.starts_with("hyprtail "))
            return std::format("{} has an unexpected first line: {}", path.string(), header);

        std::stringstream rest;
        rest << in.rdbuf();
        const std::string entries = rest.str();
        return entries.find_first_not_of(" \t\n") == std::string::npos ? "" : entries;
    }
}

// Compositor still answering; fail the test here otherwise.
#define HYPRTAIL_ALIVE(step)                                                                                                                                                       \
    do {                                                                                                                                                                           \
        if (!alive())                                                                                                                                                              \
            FAIL_TEST("compositor died or stopped responding: {}", step);                                                                                                          \
        LOG_OK("compositor alive: {}", step);                                                                                                                                      \
    } while (0)

// Nothing reported by the plugin (errors or warnings) so far this load.
#define HYPRTAIL_NO_ERRORS(step)                                                                                                                                                   \
    do {                                                                                                                                                                           \
        if (const auto ENTRIES = errorEntries(); !ENTRIES.empty())                                                                                                                 \
            FAIL_TEST("errors.log after {}:\n{}", step, ENTRIES);                                                                                                                  \
        LOG_OK("errors.log clean: {}", step);                                                                                                                                      \
    } while (0)

// Apply new plugin settings through a config reload (smoke.lua re-reads
// them), and let the plugin settle.
#define HYPRTAIL_CONFIGURE(step, trail, params)                                                                                                                                    \
    do {                                                                                                                                                                           \
        writePluginSettings(trail, params);                                                                                                                                        \
        OK(getFromSocket("/reload"));                                                                                                                                              \
        sleepMs(300);                                                                                                                                                              \
        HYPRTAIL_ALIVE(step);                                                                                                                                                      \
    } while (0)

// Pointer motion so the output renders (rendering compiles the layers), then
// wait for the status to show `needle`.
#define HYPRTAIL_EXPECT_STATUS(step, needle)                                                                                                                                       \
    do {                                                                                                                                                                           \
        OK(moveAlong(700, 400, 1200, 700, 20));                                                                                                                                    \
        if (!waitFor([&] { return statusHas(needle); }, 3000))                                                                                                                     \
            FAIL_TEST("{}: `hyprctl hyprtail` never showed \"{}\":\n{}", step, needle, status());                                                                                  \
        LOG_OK("status shows {}: {}", needle, step);                                                                                                                               \
    } while (0)

// Crash-loop guard round. Needs hyprtail loaded from `so`, and leaves it
// loaded. A marker for this exact build+Hyprland pair, naming a dead pid,
// refuses the next load; deleting the marker lets it through again. The
// loaded plugin's own marker already has the right rev/hyprland lines: read
// those back instead of deriving the expected values, and only tamper with
// the pid. IPC goes through ipc(), so a hang leaves a backtrace.
#define HYPRTAIL_CRASH_GUARD_ROUND(so, round)                                                                                                                                      \
    do {                                                                                                                                                                           \
        const auto  MARKER_PATH = std::filesystem::path{env("XDG_STATE_HOME")} / "hyprtail" / "crash-guard.marker";                                                                \
        std::string realMarker;                                                                                                                                                    \
        {                                                                                                                                                                          \
            std::ifstream in(MARKER_PATH);                                                                                                                                         \
            if (!in)                                                                                                                                                               \
                FAIL_TEST("round {}: no crash-guard marker at {} while hyprtail is loaded", round, MARKER_PATH.string());                                                          \
            std::stringstream ss;                                                                                                                                                  \
            ss << in.rdbuf();                                                                                                                                                      \
            realMarker = ss.str();                                                                                                                                                 \
        }                                                                                                                                                                          \
                                                                                                                                                                                   \
        /* Unload cleanly: teardown() removes the marker, as a normal unload does. It is replanted by hand below. */                                                               \
        OK(ipc("/plugin unload " + (so)));                                                                                                                                         \
        HYPRTAIL_ALIVE(std::format("round {}: unload before the crash-guard scenario", round));                                                                                    \
        ASSERT_NOT_CONTAINS(ipc("/plugin list"), LISTED);                                                                                                                          \
                                                                                                                                                                                   \
        /* A pid guaranteed dead: fork, exit immediately, reap it. */                                                                                                              \
        const pid_t deadChild = fork();                                                                                                                                            \
        if (deadChild == 0)                                                                                                                                                        \
            _exit(0);                                                                                                                                                              \
        if (deadChild < 0)                                                                                                                                                         \
            FAIL_TEST("round {}: fork() failed setting up the crash-guard scenario", round);                                                                                       \
        int waitStatus = 0;                                                                                                                                                        \
        waitpid(deadChild, &waitStatus, 0);                                                                                                                                        \
                                                                                                                                                                                   \
        std::istringstream inLines(realMarker);                                                                                                                                    \
        std::ostringstream tampered;                                                                                                                                               \
        std::string        line;                                                                                                                                                   \
        while (std::getline(inLines, line))                                                                                                                                        \
            tampered << (line.starts_with("pid=") ? std::format("pid={}", deadChild) : line) << "\n";                                                                              \
        {                                                                                                                                                                          \
            std::ofstream out(MARKER_PATH, std::ios::trunc);                                                                                                                       \
            out << tampered.str();                                                                                                                                                 \
        }                                                                                                                                                                          \
                                                                                                                                                                                   \
        /* Load must be refused: compositor stays alive, hyprtail never appears in the plugin list. */                                                                             \
        NOK(ipc("/plugin load " + (so)));                                                                                                                                          \
        HYPRTAIL_ALIVE(std::format("round {}: crash-guard refusal", round));                                                                                                       \
        ASSERT_NOT_CONTAINS(ipc("/plugin list"), LISTED);                                                                                                                          \
                                                                                                                                                                                   \
        /* Deleting the marker lets the next load through. */                                                                                                                      \
        std::filesystem::remove(MARKER_PATH);                                                                                                                                      \
        OK(ipc("/plugin load " + (so)));                                                                                                                                           \
        HYPRTAIL_ALIVE(std::format("round {}: load after deleting the crash-guard marker", round));                                                                                \
        ASSERT_COUNT_STRING(ipc("/plugin list"), LISTED, 1);                                                                                                                       \
        sleepMs(300);                                                                                                                                                              \
        HYPRTAIL_NO_ERRORS(std::format("round {}: load after deleting the crash-guard marker", round));                                                                            \
    } while (0)

// No layer or node buffer failed, and errors.log is clean.
#define HYPRTAIL_HEALTHY(step)                                                                                                                                                     \
    do {                                                                                                                                                                           \
        HYPRTAIL_ALIVE(step);                                                                                                                                                      \
        if (const auto S = status(); S.contains("DISABLED") || S.contains("NODE BUFFER FAILED"))                                                                                   \
            FAIL_TEST("a layer or the node buffer failed after {}:\n{}", step, S);                                                                                                 \
        HYPRTAIL_NO_ERRORS(step);                                                                                                                                                  \
    } while (0)

TEST_CASE(hyprtailLifecycle) {
    const auto so = env("HYPRTAIL_SO");
    if (so.empty() || !std::filesystem::is_regular_file(so))
        FAIL_TEST("HYPRTAIL_SO must name the plugin to test, got '{}'", so);

    ASSERT_NOT_CONTAINS(getFromSocket("/plugin list"), LISTED);

    // Before the load: smoke.lua's default trail is a fixture.
    if (const auto problem = copyFixtures(); !problem.empty())
        FAIL_TEST("fixtures: {}", problem);

    // 1. Load. The reply comes once loadPlugin has finished (HyprCtl.cpp:1824-1839).
    OK(getFromSocket("/plugin load " + so));
    HYPRTAIL_ALIVE("load");
    ASSERT_COUNT_STRING(getFromSocket("/plugin list"), LISTED, 1);
    // The config reload scheduled after a load (PluginSystem.cpp:135) applies
    // smoke.lua's plugin settings.
    sleepMs(300);
    HYPRTAIL_ALIVE("config reload after load");
    HYPRTAIL_NO_ERRORS("load");

    // `hyprctl hyprtail` answers in both formats (flags before '/', as
    // hyprctl sends them).
    ASSERT_STARTS_WITH(getFromSocket("/hyprtail"), "hyprtail ");
    ASSERT_STARTS_WITH(getFromSocket("j/hyprtail"), "{\"rev\"");
    HYPRTAIL_ALIVE("status command");

    // 2. Trail, then the idle effect (delay 50 ms, duration 200 ms in
    // smoke.lua) once the pointer stops, on an existing output.
    OK(moveAlong(700, 400, 1200, 700, 20));
    sleepMs(FADE_MS + 200);
    HYPRTAIL_ALIVE("trail and idle effect");
    HYPRTAIL_NO_ERRORS("trail and idle effect");

    // 2b. The screenshare-exclude self-check ran at RENDER_POST. It takes
    // the monitor from the render-stage event; read from the render context
    // instead, there is none at RENDER_POST on Hyprland main and the check
    // silently never runs.
    if (!waitFor([] { return postChecksRan(); }, 3000))
        FAIL_TEST("the RENDER_POST self-check never ran (postChecks 0 on every monitor):\n{}", getFromSocket("j/hyprtail"));
    LOG_OK("RENDER_POST self-check ran: {}", "trail and idle effect");

    // 3. A second copy from another path must be refused (duplicate check in
    // PLUGIN_INIT); the first stays loaded and untouched.
    {
        const auto      dup = std::filesystem::temp_directory_path() / "hyprtail-smoke-duplicate.so";
        std::error_code ec;
        std::filesystem::copy_file(so, dup, std::filesystem::copy_options::overwrite_existing, ec);
        if (ec)
            FAIL_TEST("can't copy the plugin to {}: {}", dup.string(), ec.message());

        const auto reply = getFromSocket("/plugin load " + dup.string());
        std::filesystem::remove(dup, ec);

        NOK(reply);
        HYPRTAIL_ALIVE("refused duplicate load");
        ASSERT_COUNT_STRING(getFromSocket("/plugin list"), LISTED, 1);
        HYPRTAIL_NO_ERRORS("refused duplicate load");
    }

    // 3b. The shipped default trail (embedded manifest and shaders) loads and
    // compiles. Its own values, untouched: nothing here depends on them.
    {
        HYPRTAIL_CONFIGURE("shipped default", "builtin:ink", "");
        HYPRTAIL_EXPECT_STATUS("shipped default", "trail: builtin:ink");
        if (!waitFor([] { return !statusHas("not compiled yet"); }, 3000))
            FAIL_TEST("shipped default: a layer never compiled:\n{}", status());
        HYPRTAIL_HEALTHY("shipped default");

        // Back to smoke.lua's own settings for the steps below.
        std::filesystem::remove(pluginSettingsFile());
        OK(getFromSocket("/reload"));
        sleepMs(300);
        HYPRTAIL_HEALTHY("back to the default fixture");
    }

    // 4. Hotplug. Several rounds, so a new CMonitor may land at a freed one's
    // address. Each round draws a trail on the new output and removes it
    // while that trail is still fading.
    for (int round = 1; round <= 3; ++round) {
        const auto step = std::format("hotplug round {}", round);

        OK(getFromSocket(std::format("/output create headless {}", TEST_OUTPUT)));
        HYPRTAIL_ALIVE(step + ": output added");
        // The monitor rule is applied on a deferred reload of the rules.
        if (!waitFor([] { return getFromSocket("/monitors").contains(std::format("at {}x{}", OUT_X, OUT_Y)); }, 2000))
            FAIL_TEST("{}: {} never got its smoke.lua position {}x{}:\n{}", step, TEST_OUTPUT, OUT_X, OUT_Y, getFromSocket("/monitors"));

        OK(moveAlong(OUT_X + 100, OUT_Y + 100, OUT_X + 1000, OUT_Y + 600, 15));
        OK(getFromSocket(std::format("/output remove {}", TEST_OUTPUT)));
        HYPRTAIL_ALIVE(step + ": output removed mid-fade");
        if (!waitFor([] { return !getFromSocket("/monitors").contains(TEST_OUTPUT); }, 2000))
            FAIL_TEST("{}: {} still listed after removal", step, TEST_OUTPUT);

        // Back on a remaining output, then let everything fade.
        OK(moveAlong(800, 400, 1100, 600, 10));
        sleepMs(FADE_MS + 100);
        HYPRTAIL_ALIVE(step + ": after fade");
        HYPRTAIL_NO_ERRORS(step);
    }

    // 4b. Instanced topology: new GL resource handling
    // (a second VAO on the node VBO with a divisor of K, integer attributes
    // re-pointed at the first visible node before every draw, up to 64 x 4096
    // instances in one draw). State only, see the header comment.
    {
        // Every step below keeps trail:fade_ms at FADE_MS so the waits hold.
        const std::string fade = std::format("trail:fade_ms={}", FADE_MS);

        // The instanced fixture loads, compiles and draws. The status names
        // the K param (smoke-instanced.vert's `copies`), so it only matches
        // once this trail's own program is active.
        HYPRTAIL_CONFIGURE("instanced trail", FIXTURE_INSTANCED, fade);
        HYPRTAIL_EXPECT_STATUS("instanced trail", "topology instanced copies");
        sleepMs(FADE_MS + 200);
        HYPRTAIL_HEALTHY("instanced trail");

        // K changes live through `params` on a config reload, across its
        // whole range, for a K param named in the pragma. The status lists
        // the layer's resolved values.
        for (const int k : {32, 64, 1, 8}) {
            const auto value = std::format("copies={}", k);
            const auto step  = "instanced trail " + value;
            HYPRTAIL_CONFIGURE(step, FIXTURE_INSTANCED, std::format("{} trail:{}", fade, value));
            HYPRTAIL_EXPECT_STATUS(step, value);
            HYPRTAIL_HEALTHY(step);
        }

        // Retention changes (fade_ms through `params`: the pointer source
        // keeps its points that long, plus 50 ms, in its fixed 4096-point
        // buffer) while an instanced layer is showing, at the largest K: the
        // longest fade keeps the most nodes, the biggest draw there is. Each
        // reload lands in the middle of a fading trail.
        for (const int fadeMs : {4000, 50, 1400, FADE_MS}) {
            const auto step = std::format("fade_ms {} under an instanced layer", fadeMs);
            OK(moveAlong(700, 400, 1200, 700, 20));
            HYPRTAIL_CONFIGURE(step, FIXTURE_INSTANCED, std::format("trail:fade_ms={} trail:copies=64", fadeMs));
            HYPRTAIL_EXPECT_STATUS(step, "topology instanced copies");
            HYPRTAIL_EXPECT_STATUS(step, std::format("/4096 points, kept {} ms", fadeMs + 50));
            HYPRTAIL_HEALTHY(step);
        }

        // An output unplugged while an instanced layer draws on it.
        HYPRTAIL_CONFIGURE("instanced trail before the hotplug rounds", FIXTURE_INSTANCED, fade + " trail:copies=16");
        for (int round = 1; round <= 2; ++round) {
            const auto step = std::format("instanced hotplug round {}", round);

            OK(getFromSocket(std::format("/output create headless {}", TEST_OUTPUT)));
            HYPRTAIL_ALIVE(step + ": output added");
            if (!waitFor([] { return getFromSocket("/monitors").contains(std::format("at {}x{}", OUT_X, OUT_Y)); }, 2000))
                FAIL_TEST("{}: {} never got its smoke.lua position {}x{}:\n{}", step, TEST_OUTPUT, OUT_X, OUT_Y, getFromSocket("/monitors"));

            OK(moveAlong(OUT_X + 100, OUT_Y + 100, OUT_X + 1000, OUT_Y + 600, 15));
            OK(getFromSocket(std::format("/output remove {}", TEST_OUTPUT)));
            HYPRTAIL_ALIVE(step + ": output removed mid-fade");
            if (!waitFor([] { return !getFromSocket("/monitors").contains(TEST_OUTPUT); }, 2000))
                FAIL_TEST("{}: {} still listed after removal", step, TEST_OUTPUT);

            OK(moveAlong(800, 400, 1100, 600, 10));
            sleepMs(FADE_MS + 100);
            HYPRTAIL_HEALTHY(step);
        }

        // Path, quad and instanced layers in one trail: the shared node
        // VAO, the quad VAO and the instanced VAO in one render.
        HYPRTAIL_CONFIGURE("stacked trail", FIXTURE_STACK, fade + " sparks:fade_ms=" + std::to_string(FADE_MS));
        HYPRTAIL_EXPECT_STATUS("stacked trail", "layer sparks");
        if (!statusHas("topology path") || !statusHas("topology quad") || !statusHas("topology instanced copies"))
            FAIL_TEST("stacked trail: expected a path, a quad and an instanced layer:\n{}", status());
        sleepMs(400); // through the idle window too
        HYPRTAIL_HEALTHY("stacked trail");

        // Trails switched while a trail is still on screen, in an order
        // that swaps instanced <-> path <-> quad state under the same VBO.
        for (const std::string trail : {FIXTURE_INSTANCED, FIXTURE_PATH, FIXTURE_STACK, FIXTURE_PATH, FIXTURE_INSTANCED}) {
            const auto step = "switch to " + trail;
            OK(moveAlong(700, 400, 1200, 700, 12));
            HYPRTAIL_CONFIGURE(step, trail, fade);
            OK(moveAlong(1200, 700, 800, 500, 12));
            HYPRTAIL_HEALTHY(step);
        }

        // Back to smoke.lua's own settings for the steps below.
        std::filesystem::remove(pluginSettingsFile());
        OK(getFromSocket("/reload"));
        sleepMs(300);
        OK(moveAlong(700, 400, 1200, 700, 20));
        sleepMs(FADE_MS + 200);
        HYPRTAIL_HEALTHY("instanced topology steps");
    }

    // 4c. Spring-chain source: continuous upload runs
    // for real (the node buffer is rewritten every frame the chain moves),
    // and a trail's source can change at runtime. State only, see the
    // header comment.
    {
        const std::string fade = std::format("trail:fade_ms={}", FADE_MS);

        // Loads, draws, moves, and once the pointer is still the chain comes
        // to rest: the status stops reporting its points as moving. (That
        // needs renders to keep coming while it moves: the tick only runs
        // inside one.)
        HYPRTAIL_CONFIGURE("spring trail", FIXTURE_SPRING, fade);
        HYPRTAIL_EXPECT_STATUS("spring trail", "source: spring");
        if (!waitFor([] { return statusHas("(moving)"); }, 1000))
            LOG_OK("{}", "spring trail: already at rest before the settle check");
        if (!waitFor([] { return !statusHas("(moving)"); }, 4000))
            FAIL_TEST("spring trail: the chain never came to rest:\n{}", status());
        sleepMs(FADE_MS + 200);
        HYPRTAIL_HEALTHY("spring trail at rest");

        // Path, instanced and quad layers over the one spring source.
        HYPRTAIL_CONFIGURE("spring stack", FIXTURE_SPRING_STACK, fade + " sparks:fade_ms=" + std::to_string(FADE_MS));
        HYPRTAIL_EXPECT_STATUS("spring stack", "layer sparks");
        if (!statusHas("source: spring") || !statusHas("topology path") || !statusHas("topology quad") || !statusHas("topology instanced copies"))
            FAIL_TEST("spring stack: expected a spring source under a path, a quad and an instanced layer:\n{}", status());
        sleepMs(400);
        HYPRTAIL_HEALTHY("spring stack");

        // Trails switched while the chain is moving, in and out of the
        // spring source (a new source replaces the old one, the same kind
        // keeps it). The spring stack fixture sets source:capacity = 48, the
        // other spring trail keeps the default 64: switching to it from a
        // pointer trail builds the new chain at 48, and the spring trail
        // after it resizes the kept chain back to 64. A pointer trail always
        // holds 4096.
        for (const std::string trail : {FIXTURE_PATH, FIXTURE_SPRING, FIXTURE_INSTANCED, FIXTURE_SPRING_STACK, FIXTURE_SPRING, FIXTURE_SPRING}) {
            const auto step = "switch to " + trail;
            OK(moveAlong(700, 400, 1200, 700, 12));
            HYPRTAIL_CONFIGURE(step, trail, fade);
            HYPRTAIL_EXPECT_STATUS(step, trail.contains("spring") ? "source: spring" : "source: pointer");
            HYPRTAIL_EXPECT_STATUS(step, trail == FIXTURE_SPRING_STACK ? "/48 points" : trail.contains("spring") ? "/64 points" : "/4096 points");
            OK(moveAlong(1200, 700, 800, 500, 12));
            HYPRTAIL_HEALTHY(step);
        }

        // Capacity (source:capacity through `params`: the chain's length,
        // the node buffer is recreated) changes while the chain is moving,
        // both ways.
        for (const int capacity : {512, 8, 4096, 2, 64}) {
            const auto step = std::format("capacity {} under a spring chain", capacity);
            OK(moveAlong(700, 400, 1200, 700, 20));
            HYPRTAIL_CONFIGURE(step, FIXTURE_SPRING, std::format("{} source:capacity={}", fade, capacity));
            HYPRTAIL_EXPECT_STATUS(step, std::format("/{} points", capacity));
            HYPRTAIL_HEALTHY(step);
        }

        // The source's settings change live through `params`; a bad one is
        // a warning, which HYPRTAIL_HEALTHY would catch.
        HYPRTAIL_CONFIGURE("spring params", FIXTURE_SPRING,
                           fade + " source:damping_ratio=0.75 source:age_step_ms=6 source:freq_hz=20 source:head_freq_hz=4 source:head_damping_ratio=0.3");
        HYPRTAIL_EXPECT_STATUS("spring params", "source: spring");
        HYPRTAIL_HEALTHY("spring params");

        // Back to smoke.lua's own settings for the steps below.
        std::filesystem::remove(pluginSettingsFile());
        OK(getFromSocket("/reload"));
        sleepMs(300);
        OK(moveAlong(700, 400, 1200, 700, 20));
        sleepMs(FADE_MS + 200);
        HYPRTAIL_HEALTHY("spring chain steps");
    }

    // Per-app suppression: smoke.lua's hyprtail:no_trail rule matches this
    // class. With the pointer over the window (the only one, tiled, so
    // HYPRTAIL_EXPECT_STATUS's path ends over it) the trail is suppressed by
    // the app rule; once the window is gone it is not.
    {
        const auto windowsBefore = Tests::windowCount();
        auto       kitty         = Tests::spawnKitty("hyprtail-no-trail");
        if (!kitty)
            FAIL_TEST("could not open the hyprtail:no_trail window");
        HYPRTAIL_EXPECT_STATUS("no_trail window", "suppressed: yes (app rule)");
        HYPRTAIL_HEALTHY("no_trail window");

        ::kill(kitty->pid(), SIGKILL);
        if (!waitFor([&] { return Tests::windowCount() == windowsBefore; }, 3000))
            FAIL_TEST("the hyprtail:no_trail window did not close");
        HYPRTAIL_EXPECT_STATUS("no_trail window closed", "suppressed: no");
        HYPRTAIL_HEALTHY("no_trail window closed");
    }

    // Hidden-cursor fallback. cursor:inactive_timeout (smoke.lua's
    // cursor_timeout, 1 s here) hides the cursor once it has been still that
    // long (hiddenOnTimeout, Renderer.cpp:2931 at the pin). The cursor hook
    // doesn't run while it is hidden (the pin's shouldRenderCursor, Renderer.cpp:2976-2978), so the
    // trail is drawn by the RENDER_LAST_MOMENT fallback and fallbackRuns
    // counts it. The 3 s fade keeps renders coming after the hide. The status
    // line "cursor: hidden" (compat::cursorHidden()) is the direct check, and
    // the counter must rise while it shows.
    //
    // Warps (moveAlong) don't restart the inactivity timer: onMouseMoved,
    // onMouseButton and the like do (InputManager.cpp:162, 762). Without a
    // click the cursor would already count as idle, and after hiding, a
    // warp's mouse.move would recompute it as still hidden
    // (Renderer.cpp:154-163, 2930-2931).
    {
        const auto step = std::string{"cursor hidden by timeout"};
        writePluginSettings(FIXTURE_PATH, "trail:fade_ms=3000", "1");
        OK(getFromSocket("/reload"));
        sleepMs(300);
        HYPRTAIL_ALIVE(step + ": reload");
        OK(click());
        // The first warp re-evaluates a cursor hidden before the click.
        OK(moveAlong(700, 400, 1200, 700, 20));
        if (!waitFor([&] { return statusHas("cursor: shown"); }, 500))
            FAIL_TEST("{}: the cursor isn't shown right after motion:\n{}", step, status());
        sleepMs(1500); // still for past the 1 s timeout, inside the 3 s fade
        if (!waitFor([&] { return statusHas("cursor: hidden"); }, 1500))
            FAIL_TEST("{}: `hyprctl hyprtail` never showed \"cursor: hidden\":\n{}", step, status());
        const auto before = fallbackRunsTotal();
        if (!before)
            FAIL_TEST("{}: hyprctl -j hyprtail has no fallbackRuns field", step);
        sleepMs(300);
        const auto after = fallbackRunsTotal();
        if (!after || *after <= *before)
            FAIL_TEST("{}: fallbackRuns didn't rise while the cursor is hidden ({} -> {})", step, before.value_or(0), after.value_or(0));
        LOG_OK("fallbackRuns {} -> {} while hidden: {}", *before, *after, step);
        HYPRTAIL_HEALTHY(step + ": hidden");

        OK(click());
        OK(moveAlong(1200, 700, 900, 500, 20));
        if (!waitFor([&] { return statusHas("cursor: shown"); }, 1000))
            FAIL_TEST("{}: motion didn't show the cursor again:\n{}", step, status());
        HYPRTAIL_HEALTHY(step + ": shown again");

        HYPRTAIL_CONFIGURE(step + ": restore", FIXTURE_PATH, "trail:fade_ms=500");
        HYPRTAIL_HEALTHY(step + ": restored");
    }

    // 5. Unload (synchronous, HyprCtl.cpp:1840-1849), then pointer motion
    // with the hooks gone.
    OK(getFromSocket("/plugin unload " + so));
    HYPRTAIL_ALIVE("unload");
    ASSERT_NOT_CONTAINS(getFromSocket("/plugin list"), LISTED);
    // The status command went with the plugin.
    EXPECT(getFromSocket("/hyprtail"), std::string{"unknown request"});
    OK(moveAlong(700, 400, 900, 500, 5));
    HYPRTAIL_ALIVE("pointer motion after unload");

    // 6. Load again: the previous load's errors.log is kept as errors.log.1.
    OK(getFromSocket("/plugin load " + so));
    HYPRTAIL_ALIVE("reload");
    ASSERT_COUNT_STRING(getFromSocket("/plugin list"), LISTED, 1);
    sleepMs(300);
    EXPECT(std::filesystem::exists(errorsLog().string() + ".1"), true);
    OK(moveAlong(700, 400, 1200, 700, 20));
    sleepMs(FADE_MS + 200);
    HYPRTAIL_ALIVE("trail after reload");
    HYPRTAIL_NO_ERRORS("reload");

    // 7. Crash-loop guard (HYPRTAIL_CRASH_GUARD_ROUND). The plugin is still
    // loaded from step 6.
    HYPRTAIL_CRASH_GUARD_ROUND(so, 1);

    // Leave Hyprland as we found it.
    OK(getFromSocket("/plugin unload " + so));
    HYPRTAIL_ALIVE("final unload");
    ASSERT_NOT_CONTAINS(getFromSocket("/plugin list"), LISTED);
}

// The crash-guard round alone, SMOKE_REPEAT times (make smoke SMOKE_REPEAT=N
// runs only this test): for reproducing the intermittent IPC hang after a
// refused load seen in CI. A hang leaves $XDG_STATE_HOME/hang-backtrace.txt.
TEST_CASE(hyprtailCrashGuardRepeat) {
    const auto so = env("HYPRTAIL_SO");
    if (so.empty() || !std::filesystem::is_regular_file(so))
        FAIL_TEST("HYPRTAIL_SO must name the plugin to test, got '{}'", so);
    const int rounds = std::atoi(env("SMOKE_REPEAT").c_str());
    if (rounds < 1)
        FAIL_TEST("SMOKE_REPEAT must be a positive count, got '{}'", env("SMOKE_REPEAT"));

    if (const auto problem = copyFixtures(); !problem.empty())
        FAIL_TEST("fixtures: {}", problem);
    OK(ipc("/plugin load " + so));
    HYPRTAIL_ALIVE("load");
    sleepMs(300);

    for (int round = 1; round <= rounds; ++round)
        HYPRTAIL_CRASH_GUARD_ROUND(so, round);

    OK(ipc("/plugin unload " + so));
    HYPRTAIL_ALIVE("final unload");
}
