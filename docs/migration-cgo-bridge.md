# Migration Plan: Go → C++ via cgo Bridge (incremental)

> **Status**: Done (2026-12-06). Kept as a record: the sections below describe
> the plan and the code as they were during the migration. Comments in `src/`
> that say "Go: ..." or name a `.go` file refer to the Go sources as of commit
> `d1c3fde`.
> **Date**: 2026-12-05
> **Approach**: Convert one Go file at a time to C++. Use cgo as the bridge in
> both directions during the transition. SkyScript already exposes a C API
> (`skyscript_c.h`), so the GUI migration (React → ImGui) is deferred to the
> very end.
>
> **Progress**:
> - [x] Step 1 — logger: `src/logger.h` created; makefile gained `CGO_CXXFLAGS`;
>       `mac-test` dyld fix (X-Plane app Frameworks on `DYLD_LIBRARY_PATH`,
>       needed by XPLM.framework's `libfmod.dylib` dependency — without it
>       `pkg/xplane` tests aborted at baseline).
> - [x] Step 2 — types: `src/types.h` created (mechanical translation of
>       `pkg/shared.go`; `Expr`/`Env` dropped per plan, nil-able sections →
>       `std::optional`, embedded structs → public inheritance). Go `shared.go`
>       unchanged; both schemas coexist until steps 7–8 replace its users.
> - [x] Step 3 — leds: `src/led_state.h` + `src/led_state.cpp` (+
>       `src/led_state_test.cpp`). All 28 bit constants, 56 On/Off mutators,
>       gear composites, `AllOff`, `DebugPrintLEDStates` mirrored 1:1 (same
>       names, same report text). New `make cpp-test` target (plain-assert C++
>       tests, wired into `mac-test`). Deliberate improvement: every mutation
>       takes the mutex — the Go mutators write the globals unlocked (data
>       race); verified race-free under ThreadSanitizer.
> - [x] Step 4 — bravo: `src/hid_manager.h` + `src/hid_manager.cpp` (+
>       `src/hid_manager_test.cpp`; shared `src/test_logger.h` extracted from
>       led_state_test.cpp). Go's go-hid calls are replaced by direct hidapi
>       calls against vendored `third_party/hidapi/` — the same C sources
>       go-hid cgo-compiles (sstallion/go-hid v0.14.1, BSD-2-clause), so both
>       language paths run identical device code. `make cpp-test` compiles the
>       host backend as C (darwin: hid_darwin.c + IOKit/CoreFoundation/AppKit).
>       Quirks mirrored and deliberate improvements documented in the header
>       (atomic flags; Exit joins the thread; no nil-receiver panic path;
>       destructor safety net; no package singleton). Race-free under
>       ThreadSanitizer (test-side CapturingLogger made mutex-guarded;
>       `make cpp-test` gained a standalone syntax check for every src/*.h).
> - [x] Step 5 — screen: `src/xplm.h` created — the hand-written XPLM
>       wrapper (open question #2). First piece: `XPLMGetScreenSize`
>       (declared exactly like screen.go's hand-written extern; the repo ships
>       the framework binary without headers) + `zoal::xplane::ScreenSize()`.
>       Dual-language guard like logger.h. No headless caller until step 13,
>       mirroring Go's `//go:build !test`.
> - [x] Step 6 — utils: `src/condition_eval.h` + `src/condition_eval.cpp` (+
>       `src/condition_eval_test.cpp`). The expr-lang condition evaluator is
>       replaced by plain data (`CompiledCondition` + `evaluateCondition` fold),
>       and `utils.go`'s helpers port 1:1 (`isOperatorSupported`,
>       `getDataref`, `dataValue`, `assignOnAndOffFuncs`, plus the codegen
>       threshold formatter `normalize_threshold`). All XPLM access goes through
>       the `DatarefAccessors` seam — no XPLM symbol in src/*.cpp, so headless
>       tests inject fake datarefs and the real accessors are wired at step 12.
>       Equivalence notes verified empirically: expr-lang widens float32→float64
>       before comparing (double-based evaluator is exactly equivalent, NaN
>       included); Go `%f` is ties-to-even (mirrored via `std::nearbyint` on the
>       exact scaled value). `rangeStruct` (reflection-only) intentionally has
>       no C++ counterpart — step 7 iterates fields explicitly. Race-free under
>       ThreadSanitizer; `make cpp-test`, `make mac-test`, `make mac` green.
> - [x] Step 7 — profile: `src/profile_loader.h` + `src/profile_loader.cpp` (+
>       `src/profile_loader_test.cpp`). The expr-lang condition compilation is
>       replaced by the step 6 `CompiledCondition` data, and yaml.v3 by vendored
>       `third_party/yaml-cpp` 0.9.0 (MIT, built as a static archive with
>       `-fPIC`; linked into `make cpp-test` now, into the `.xpl` at step 12).
>       Go's log/error text mirrored verbatim (`profile %q not found…`,
>       `Condition missing operator: …`, `Unsupported operator found: …`,
>       `Dataref type not supported: …`, `Recovered from panic: …`, walk order
>       LEDs→Datas→Knobs→Conditions). Quirks mirrored and documented in the
>       header: try_load_profile's panic-recover discards its return value
>       (Go: unnamed results), `datarefs: []` fires the "no datarefs" line
>       (nil-vs-empty indistinguishable in C++), scalar-where-seq/map throws to
>       keep the skip-the-file outcome identical, setup_profile fills only the
>       four walked sections. Tests: 18 C++ tests — every load path, the
>       selector scan, the XP11/ui-name fallbacks, panic recovery, and all 67
>       shipped profiles load error-free (default.yaml name "Default"). No
>       threads → no TSan; `make cpp-test`, `make mac-test`, `make mac` green.
> - [x] Step 8 — profile store: `src/profile_store.h` + `src/profile_store.cpp`
>       (+ `src/profile_store_test.cpp`). The dual-folder store (Reload / Save /
>       CreateFromDefault / DeleteUserProfiles) and the yaml.v3 byte-compatible
>       marshalling. `cmd/yamlprobe` (the throwaway YAML probe used to pin the
>       format) deleted. Quirks mirrored and documented in the header: the
>       darwin errno table (Go's first is the lowercase-first-letter form of
>       strerror, with a `strerror(errno)` fallback), go_mkdir_all keeping
>       rooted paths rooted (a naive component walk would build ./tmp/... in the
>       CWD), go_format_float — the hand-rolled port of
>       strconv.FormatFloat(v, 'g', -1, bitSize) so 1/3 saves as 0.33333334
>       (f32) / 0.3333333333333333 (f64) instead of yaml-cpp's 6-digit form
>       (verified 15/15 against Go; yaml.v3 maps Go's Inf/NaN tokens to
>       .inf/-.inf/.nan), all 23 Leds members always emitted (yaml.v3's
>       isZero never reports a struct with func fields as zero), and the Store
>       ctor deriving "user profiles" as the sibling of the passed profiles dir.
>       TSan caught one real race — the C++ accessors returned references into
>       the internal vectors while Go's copyOf returns copies; fixed by returning
>       by value (header comment documents it). Tests: 16 C++ tests — every
>       reload/save/create/delete path, the error texts, float formatting, and
>       the round trip. Race-free under ThreadSanitizer; `make cpp-test`,
>       `make mac-test`, `make mac` green.
> - [x] Step 9 — flight loop: `src/flight_loop.h` + `src/flight_loop.cpp` (+
>       `src/flight_loop_test.cpp`). The ~100ms X-Plane flight loop that drives
>       LED updates and command processing; in the real plugin it is registered
>       via XPLMRegisterFlightLoopCallback (step 12). Every XPLM/goplane
>       dependency goes through the FlightLoopHooks seam (bravo_connected,
>       set_profile_loaded, try_load_profile, find_command, command_begin,
>       command_end, end_toliss_trim_command_if_idle — all optional, a null hook
>       is skipped), wired for real at step 12. Quirks mirrored and documented
>       in the header: the duplicate-command warning sets start_time=-9999
>       (ended the same tick), the command-states map iterates sorted here vs
>       Go's randomized order (same observable behavior), "Condition not OK for
>       LED: %s" logs the Go UPPERCASE reflect name, the GEAR on/off closures
>       are setters (the flight loop never calls them — the array path drives
>       the gear LEDs). Deliberate differences: the GEAR path guards
>       `datarefs: []` with empty() where Go panics on Datarefs[0] (yaml.v3
>       gives an empty non-nil slice, so Go's nil check lets it through); the
>       nil-section guards are defensive (setup_profile fills them); tick drops
>       the unused elapsedTimeSinceLastFlightLoop/ref params. Added
>       DatarefAccessors::get_float_array (the whole-array GEAR read). Tests: 13
>       C++ tests — disconnect early return, nil-profile reload success /
>       failure / null hook, global-time accumulation, the >200 counter latch,
>       bus-voltage AllOff, all three GEAR paths (retractable-false zeroing,
>       whole-array read, B772 output[3]), condition-driven On/Off + not-OK
>       logging, the command queue (begin / duplicate-warning / -9999 same-tick
>       end / 0.2s hold end / not-found / trim-every-tick), and a concurrent
>       queue_command-vs-tick race. Race-free under ThreadSanitizer; `make
>       cpp-test`, `make mac-test`, `make mac` green.
> - [x] Step 10 — cmd.go: `src/commands.h` + `src/commands.cpp` (+
>       `src/commands_test.cpp`). Knob acceleration (nextKnobFastStreak /
>       knobMultiplier — the 50ms-gap streak, direction reversal, 5-turn
>       multiplier ramp), AP mode selection (changeApValue/changeApMode), trim
>       wheels with the ToLiss hold path, and the AP button single/double-click
>       detection (Go's time.AfterFunc equivalent is a dedicated thread:
>       click_deadlines_ + condvar + timer thread; pending single-clicks are
>       dropped on destruction — same observable outcome as Go's never-drained
>       queue). Every goplane command call goes through the CommandHooks seam
>       (find_command, command_once, command_begin, command_end,
>       create_command, register_command_handler — all optional, a null hook is
>       skipped), wired for real at step 12. The clock is split: the injectable
>       now_ms_ clock drives the knob streak and the trim-wheel elapsed math
>       (tests inject one starting at 1_000_000 ms to dodge the 0-sentinel
>       collision); the timer thread uses the real steady clock for its
>       double-click deadlines so it wakes on its own. Quirks mirrored and
>       documented in the header: adjust()'s exact-equality switch on the raw
>       type bits with no default (combined bits fall through silently — must
>       NOT use resolve_dataref_type, that is dataValue's bitwise-& dispatch);
>       Go's fmt badVerb "%%!f(int=%d)" printed literally on the TypeInt knob
>       path (cmd.go formats int operands with %f); contains_toliss lowercases
>       only (Go's asymmetric TrimSpace — name trimmed, selectors not); the
>       change_ap_value nil-profile guard sits AFTER the Increase/Decrease log
>       to mirror Go's log-then-dereference order; change_ap_mode updates the
>       selector on every phase (no phase check in Go); last_click_time_ is
>       write-only dead state, mirrored. Deliberate differences: adjust() guards
>       `!commands.empty()` (covers nil AND Go's empty-but-non-nil slice that
>       panics at Commands[0]); getButtonCommands skips Go's unreachable
>       `if btn == nil` dead code; go_trim/go_lower are ASCII-only copies of
>       Go's Unicode-aware strings helpers. Tests: 28 C++ tests — all 5 knob
>       tests are 1:1 ports of knob_test.go, plus change_ap_value (float/int
>       types, Data-section step lookup, unknown-mode silence, nil-profile
>       guard, CommandOnce-per-multiplier, missing-dataref log), change_ap_mode
>       (every phase), trim wheel decay/window/clamps, ToLiss lifecycle
>       (begin/switch/end/reset, selector triggers hold, 199-vs-200ms idle
>       timeout), AP double-click + timer-fired single-click + per-button
>       independence, and setup wiring (exact command names/descriptions and
>       registration order: 7 knobs, 8 AP, 2 trim). Race-free under
>       ThreadSanitizer; `make cpp-test`, `make mac-test`, `make mac` green.
> - [x] Step 11 — menu.go: inlined into `src/plugin_manager.h` +
>       `src/plugin_manager.cpp` (+ `src/plugin_manager_test.cpp`), per the
>       plan's "Convert to: inline in the plugin manager". The plugin manager
>       file is created here with the menu surface; step 12 adds the plugin
>       lifecycle (XPluginStart/Stop/ReceiveMessage, the version check) to the
>       same file. All goplane menu calls (FindPluginsMenu, CreateMenu,
>       AppendMenuItem, AppendMenuSeparator, CheckMenuItem) go through the
>       MenuHooks seam — all optional, a null hook is skipped — wired for real
>       at step 12. menuHandler mirrored exactly: item id 1 toggles the debug
>       flag and the menu check state (Checked/Unchecked); item id 2 calls the
>       config UI toggle (seam, null when the configurator is unavailable —
>       Go's `if s.configUI != nil`); the "menu clicked: %d" log line fires
>       unconditionally. setup_menu() mirrors plugin.go:54-71's block (container
>       item, CreateMenu with the handler, optional Configurator item,
>       separator, Enable Debug item, initial Unchecked check). Quirks
>       documented in the header: Go's logging.MinLevel side effect has no C++
>       counterpart (the Logger interface has no level concept; MinLevel only
>       gates goplane's own log-file writes, not the app's ConsoleLogger); the
>       menuRef parameter is dropped (unused in Go); the two `if itemId ==`
>       tests are kept as two ifs. Tests: 6 C++ tests — setup wiring with and
>       without the configurator (exact call order, item refs, force-english
>       flags), debug toggle + check states, configurator toggle (incl. null),
>       unknown item ids log-only, and the create_menu handler trampoline
>       dispatching into menu_handler. `make cpp-test`, `make mac-test`,
>       `make mac` green.
> - [x] Step 12 — plugin.go lifecycle + entry point:
>       `src/plugin_manager.h` + `src/plugin_manager.cpp` + `src/main.cpp`.
>       plugin_manager.cpp carries the lifecycle (on_plugin_state_changed's
>       Start/Stop/Enable/Disable, on_plugin_start's Go order — "Plugin started"
>       → EnableFeature("XPLM_USE_NATIVE_PATHS") → GetSystemPath → "Plugin
>       path:" → RegisterFlightLoopCallback(5.0) → setup_menu → the 17 command
>       setups), on_plugin_stop (HidManager Exit → "Plugin stopped" → reset the
>       ToLiss trim hold only when the profile is a ToLiss one), and
>       on_message (only MSG_PLANE_LOADED: "Plane loaded", reset trim, clear
>       the loop profile, AllOff). main.cpp is the composition root: a struct
>       whose member declaration order is the wiring order and whose reverse
>       order is the destruction order (manager → commands → loop, per
>       commands.h's ownership rule) — namespace scope only allows declarations,
>       so the root lives in a struct constructor; the five extern "C" entry
>       points (XPluginStart/Enable/Disable/Stop/ReceiveMessage) mirror
>       goplane's signatures and dispatch into the manager. The XPLM-backed
>       seams (MakeDatarefAccessors/MakeCommandHooks/MakeMenuHooks/
>       MakeLifecycleHooks, SpeakString, XplaneLogger) are wired in
>       src/xplane_hooks.cpp. Deliberate differences: the version check
>       (checkForNewReleaseVersion) is DROPPED on the C++ side (no HTTP client;
>       the Go package keeps it for win/lin); Go's nil-bravo quirk (BRAVO_
>       CONNECTED stays true when hid_init fails) is unreachable here. The mac
>       makefile target now builds the .xpl from the C++ sources directly
>       (clang++ -dynamiclib, -DZOAL_VERSION, hidapi objects, yaml-cpp,
>       XPLM framework) instead of `go build -buildmode c-shared`; win/lin keep
>       the Go build. main.cpp + xplane_hooks.cpp are excluded from the test
>       binaries' link (XPLM symbols) but syntax-checked with -Werror in
>       cpp-test. Tests: 10 C++ tests — menu wiring with/without the
>       configurator (exact call order, item refs, force-english flags), debug
>       toggle + check states, configurator toggle (incl. null), unknown item
>       ids log-only, the create_menu handler trampoline, Enable/Disable log
>       lines, on_plugin_start order (incl. the 17 create_command calls and
>       registrations), on_plugin_stop ending the ToLiss hold, and
>       on_message(MSG_PLANE_LOADED) clearing profile/hold/LEDs. `make
>       cpp-test`, `make mac-test`, `make mac` green; nm confirms the five
>       entry points are exported from the new mac.xpl.
>       The mac build has no version check (it only wrote a log line).
>       **Follow-up fixes after the first X-Plane run:**
>       (1) `make dev` copied over the installed `mac.xpl` in place; macOS kept
>       the old code signature for that inode and killed X-Plane while it read
>       the file. It now removes the old binaries first.
>       (2) The profile loader used a path computed before
>       XPLM_USE_NATIVE_PATHS was enabled (an HFS path), so no profile was ever
>       found; it now uses the plugin manager's path.
>       (3) Go panics that goplane recovers from are crashes in C++: short gear
>       arrays and one-entry knob `commands` are now bounds-checked.
>       (4) The click timer thread read the profile while the main thread could
>       be destroying it; commands are now copied at press time.
>       (5) `make mac` builds yaml-cpp itself (a clean checkout failed), targets
>       macOS 12.0, and exports only the `XPlugin*` symbols.
>       Checked with a stub XPLM host (load, start, ticks, commands, aircraft
>       change, stop, unload) under ASan and TSan, then confirmed running in X-Plane.
> - [x] Step 13 — configui.go: `src/config_api.h/.cpp` (the message handlers
>       and their JSON; no SkyScript or XPLM, tested by
>       `src/config_api_test.cpp`) and `src/configui.h/.cpp` (the window, through
>       `skyscript_c.h`). The React app is unchanged. Compared with Go on all 67
>       shipped profiles: the JSON sent to the page is identical, and the saved
>       YAML differs only in indentation and quoting (Go reads both back equal).
>       Also fixed in the loader: `key:` with no value now reads as absent, as in
>       yaml.v3 (`AMF.yaml` got the description "null"; an empty section rejected
>       the whole file).
>
> - [x] Go removed. `win.xpl` and `lin.xpl` build from `src/` like `mac.xpl`
>       (one set of makefile rules, objects in `build/obj/<platform>/`), and
>       `pkg/`, `cmd/`, `plugin/` and `go.mod` are deleted.
>       - Paths are UTF-8 with `/` separators on every platform.
>       - The plugin's objects live from `XPluginStart` to `XPluginStop` instead
>         of being static: on Windows static constructors and destructors run
>         under the loader lock, where joining the HID thread can deadlock.
>       - `lin.xpl` is built in Debian 12 (glibc 2.36, what SkyScript needs) with
>         its own static C++ runtime.
>       - `frontend/src/models.ts` is written by hand, checked by
>         `src/config_api_test.cpp`; the supported-planes table comes from
>         `docs/generate-supported-planes.mjs`.
>       - `make test` replaces `cpp-test`, `mac-test` and `msys2-test`; CI runs it
>         on all three platforms.

## 1. Why cgo bridge works here

Go's cgo compiles C/C++ code that sits next to `.go` files in the same package.
When we add a `.cpp` file to a Go package, `go build` compiles it with the C++
compiler and links it into the shared object. This means:

- **Go → C++**: A Go file can call C++ functions declared in a header that the
  Go file `#include`s via `import "C"`.
- **C++ → Go**: A C++ file can call Go functions exported with `//export` via
  the `_cgo_export.h` header that cgo generates.

During the transition both languages coexist in the same binary. Each converted
file becomes C++; the remaining Go files still work. The bridge is used in
whichever direction is needed to keep the build green.

### Validated cgo mechanics (empirical, 2026-12-05)

All of the following were verified with throwaway builds before any repo change:

1. **cgo compiles `.cpp` files that sit next to a package's `.go` files**, with
   the C++ compiler, and links them into the package. No makefile change is
   needed to *pick up* C++ sources — only to pass C++ flags (see 2).
2. **`-std=c++17` belongs in `CGO_CXXFLAGS`, not `CGO_CFLAGS`.** clang rejects
   `-std=c++17` in `CGO_CFLAGS` (`invalid argument '-std=c++17' not allowed
   with 'C'`) because cgo's glue files are C. `CGO_CXXFLAGS` applies only to
   `.cpp` files (verified with an `#error` canary). The makefile now sets it
   for mac/win/lin.
3. **cgo cannot call variadic C functions from Go** (`cgo: unexpected type:
   ...`). Every `extern "C"` function exposed to Go must have a fixed
   signature; Go formats strings before crossing the bridge. Variadic methods
   *inside* C++ (e.g. `zoal::Logger::Infof`) are fine — clang++ compiles them.
4. **A Go file's cgo preamble is compiled as C.** You cannot write `extern "C"`
   or C++ types there. Headers meant for both sides use the dual-language
   pattern: `#ifdef __cplusplus` guards so C glue sees plain C declarations
   while C++ TUs see the full classes (`src/logger.h` is the first example).
5. Toolchain in use: go1.26.0 darwin/arm64, CC=clang, CXX=clang++;
   CGO_CFLAGS/CGO_CXXFLAGS default to `-O2 -g`.

## 2. Current dependency graph

```
plugin/plugin.go (entry)
  └── pkg/xplane/xplane.go (service struct, singleton)
        ├── pkg/honeycomb/bravo.go (HID bridge)
        │     ├── pkg/logger.go (Logger interface)
        │     └── goplane/xplm/utilities (SpeakString)
        ├── pkg/honeycomb/leds.go (LED bitmasks)
        │     └── (no internal deps — leaf)
        ├── pkg/shared.go (all YAML schema types)
        │     └── expr-lang/expr/vm (only for *vm.Program field)
        ├── pkg/xplane/profile.go (YAML loading, expr compilation)
        │     ├── pkg/shared.go
        │     ├── expr-lang/expr
        │     ├── goplane/xplm/dataAccess
        │     └── gopkg.in/yaml.v3
        ├── pkg/xplane/flight_loop.go (100ms loop, LED updates)
        │     ├── pkg/shared.go
        │     ├── pkg/honeycomb (global LED state)
        │     └── goplane/xplm/dataAccess, utilities
        ├── pkg/xplane/cmd.go (knob, AP, trim command handlers)
        │     ├── pkg/shared.go
        │     ├── pkg/honeycomb
        │     └── goplane/xplm/dataAccess, utilities
        ├── pkg/xplane/utils.go (condition eval, dataref helpers)
        │     ├── pkg/shared.go
        │     ├── pkg/honeycomb
        │     └── expr-lang/expr, goplane/xplm/dataAccess
        ├── pkg/xplane/menu.go (menu handler)
        │     └── goplane/extra/logging, xplm/menus
        ├── pkg/xplane/plugin.go (plugin lifecycle, version check)
        │     ├── pkg (Logger)
        │     └── goplane/xplm/*
        ├── pkg/xplane/configui.go (SkyScript configurator)
        │     ├── pkg/shared.go
        │     ├── pkg/profilestore
        │     ├── skyscript/go (cgo bindings)
        │     └── goplane/xplm/dataAccess
        ├── pkg/xplane/screen.go (XPLMGetScreenSize)
        │     └── (leaf — one C call)
        ├── pkg/xplane/logger.go (XPLM log adapter)
        │     └── goplane/extra/logging
        └── pkg/profilestore/store.go (dual-folder profile store)
              ├── pkg/shared.go
              └── gopkg.in/yaml.v3
```

**External deps to replace (in order of difficulty):**

| Dependency | Used by | C++ replacement | Difficulty |
|---|---|---|---|
| `goplane/xplm/*` | 8 files | Hand-written XPLM C wrappers (XPLM is already a C API) | Medium |
| `go-hid` | bravo.go | vendored hidapi C sources — `third_party/hidapi/` (done, step 4) | Easy |
| `expr-lang/expr` | profile.go, utils.go | Tiny condition evaluator (~150 LOC) | Easy |
| `yaml.v3` | profile.go, store.go | yaml-cpp or inline minimal parser | Medium |
| `skyscript/go` | configui.go | skyscript_c.h (already C API — use directly) | Easy |
| `goplane/extra/logging` | logger.go, plugin.go | XPLMDebugString-backed logger | Easy |

## 3. Migration order

Files are converted bottom-up: leaves first, so each step has fewer unresolved
dependencies. At every step the full build must work and all tests must pass.

### Step 1 — `pkg/logger.go` (12 lines) + `pkg/honeycomb/logger.go` (46 lines)

**Convert to:** `src/logger.h` (C++ header-only or simple .h/.cpp)

These are trivial interface + console implementation. The C++ version defines a
`Logger` abstract class (or a simple struct with function pointers). The Go
side keeps using its own interface; the C++ Logger is used by all C++ files
that follow.

**Bridge direction:** Go code can call C++ Logger via cgo if needed, but since
the Go Logger interface is independent, we just define the C++ equivalent and
both coexist.

### Step 2 — `pkg/shared.go` (138 lines)

**Convert to:** `src/types.h` (C++ header)

All YAML schema structs become C++ structs. The `Expr *vm.Program` and
`Env map[string]interface{}` fields on `DatarefCondition` become:
- `Expr` → removed (replaced by the tiny condition evaluator from Step 6)
- `Env` → removed (same reason)

The rest is a mechanical translation: `string` → `std::string`, `*float32` →
`std::optional<float>`, etc.

**Bridge direction:** Go code continues to use its own `pkg.Profile` type. The
C++ types are used by C++ code that follows. When both sides need to share a
profile object, we serialize through JSON/YAML as the bridge.

### Step 3 — `pkg/honeycomb/leds.go` (530 lines)

**Convert to:** `src/led_state.h` + `src/led_state.cpp`

All LED bitmask constants become `constexpr`. The global `On*/Off*` functions
become static methods on a `LedState` class (or free functions in a namespace).
The `AllOff()` function and `DebugPrintLEDStates` become methods.

**Bridge direction:** The Go `honeycomb` package globals (`ANUNCIATOR_W2`, etc.)
are still used by Go code. The C++ version maintains its own state. When the Go
flight loop calls into C++ LED code (or vice versa), we bridge through a thin
C header.

### Step 4 — `pkg/honeycomb/bravo.go` (146 lines) — DONE

**Converted to:** `src/hid_manager.h` + `src/hid_manager.cpp`

The Go side reaches the device through `github.com/sstallion/go-hid`, which
bundles (and cgo-compiles) a snapshot of hidapi. The C++ side calls the same
hidapi C sources directly — vendored verbatim into `third_party/hidapi/`
(BSD-2-clause, © 2023 Steven Stallion) so both language paths run identical
device code. No cgo bridge is needed for this file: Go's `bravo.go` keeps
working untouched, and the C++ twin (`zoal::HidManager`) is dormant until the
entry point converts (step 12). The `UpdateLeds` goroutine became a
`std::thread`; quirks are mirrored and deliberate improvements documented in
`src/hid_manager.h`.

### Step 5 — `pkg/xplane/screen.go` (18 lines) — DONE

**Converted to:** `src/xplm.h` (hand-written XPLM wrapper, open question #2).

The XPLM wrapper starts here: one dual-language header declaring the XPLM
entry points the C++ side uses (today: `XPLMGetScreenSize`, same hand-declared
extern the Go preamble uses) plus `zoal::xplane::ScreenSize()`. Later steps
extend this header with the dataref/command/menu entry points they need. Like
the Go file it has no headless caller until step 13 (configui positions the
configurator window); `make cpp-test` syntax-checks it standalone.

### Step 6 — `pkg/xplane/utils.go` (179 lines) — DONE

**Converted to:** `src/condition_eval.h` + `src/condition_eval.cpp`
(+ `src/condition_eval_test.cpp`)

This is where `expr-lang/expr` is replaced. As analyzed in the existing
migration plan, every condition is one of:
```
GetFloatData(ref) op threshold
GetIntData(ref) op threshold
GetFloatArrayData(ref)[i] op threshold
GetIntArrayData(ref)[i] op threshold
GetDoubleData(ref) op threshold
```

The C++ replacement is a tiny struct + evaluate function (~150 LOC). No VM, no
bytecode — just a parsed condition evaluated by calling XPLM dataref accessors
through function pointers.

**Done (2026-12-06):**

- `DatarefType` + `resolve_dataref_type` mirror goplane's dispatch order
  (Float, Int, FloatArray, IntArray, Double — first-match-wins on the bitmask).
  `Comparison` + `parse_comparison` / `isOperatorSupported` mirror the six
  YAML operators.
- `evaluateCondition` folds compiled entries with any/all semantics
  (`result` starts false and ORs, starts true and ANDs — same identity values
  as Go's `evaluateCondition`); out-of-range array indices log and skip, like
  Go's expr-runtime error → skip.
- All XPLM reads go through the `DatarefAccessors` seam (the migration plan's
  "function pointers"): `condition_eval.cpp` references no XPLM symbol, so
  `make cpp-test` runs headless with fake datarefs. Real XPLM-backed accessors
  are wired at step 12.
- `dataValue` reads only the first dataref and dispatches in Go's order; the
  array `[0]`-ignores-`index` quirk is mirrored (documented in the header).
  Empty array → `(0, false)` instead of Go's panic (deliberate difference).
- `assignOnAndOffFuncs` maps the UPPERCASE reflect field names (pkg/shared.go)
  to the honeycomb LED on/off pairs; quirks mirrored: `BUS_VOLTAGE` (on no-op,
  off = `AllOff`), `GEAR` (both functions are setters), unknown name →
  `Warningf` + empty pair.
- `normalize_threshold` mirrors profile.go's codegen exactly: `%f` is
  ties-to-even (verified empirically against Go's `strconv` fixed formatting),
  reproduced with `std::nearbyint` on the exact `v·10^6` scaling; `int()` is
  truncation toward zero for Int/IntArray.
- Equivalence proof for the expr-lang comparisons: expr-lang v1.17.7 widens
  float32 vs float64 to float64 on both sides
  (`vm/runtime/helpers[generated].go`), so a double-based evaluator is exactly
  equivalent for all six operators including NaN.
- `rangeStruct` (utils.go) is reflection-only and has no C++ counterpart; step
  7's loader iterates the profile fields explicitly.
- Test findings fixed during the port: cumulative call-counter assertions need
  `FakeDatarefs::reset_counters()`; `getDataref` logs Infof on every call
  (found: 1 msg; missing: Infof + Errorf = 2 more) — test expectation corrected.
- Race-free under ThreadSanitizer; `make cpp-test`, `make mac-test`, `make mac`
  green.

### Step 7 — `pkg/xplane/profile.go` (323 lines)

**Convert to:** `src/profile_loader.h` + `src/profile_loader.cpp`

YAML loading, IACO matching, profile setup. The `expr.Compile` calls are
replaced by the tiny condition evaluator from Step 6. The `yaml.Unmarshal`
calls are replaced by yaml-cpp (or an inline parser).

**Bridge direction:** The Go code still loads profiles for the Go-side tests.
The C++ code loads profiles for the C++ side. Both must produce identical
results — verified by test harness.

### Step 8 — `pkg/profilestore/store.go` (440 lines)

**Convert to:** `src/profile_store.h` + `src/profile_store.cpp`

Dual-folder profile store: Reload, Save, CreateFromDefault, DeleteUserProfiles.
This is mostly file I/O and YAML serialization. Straightforward port.

**Bridge direction:** The Go `configui.go` uses the Go store. The C++ version
is used by the C++ configurator (when it exists). During transition, the Go
store serves the React frontend.

### Step 9 — `pkg/xplane/flight_loop.go` (211 lines)

**Convert to:** `src/flight_loop.h` + `src/flight_loop.cpp`

The 100ms callback that drives LED updates and command processing. This is the
core runtime loop. In C++, it's registered via `XPLMRegisterFlightLoopCallback`.

**Bridge direction:** During transition, the Go flight loop may still be
registered. The C++ version is the one that ultimately runs. We can have both
registered temporarily if needed, but the goal is to switch over cleanly.

### Step 10 — `pkg/xplane/cmd.go` (478 lines)

**Convert to:** `src/commands.h` + `src/commands.cpp`

Knob acceleration, AP mode selection, trim wheel handling, button
single/double-click detection. All the command handler logic.

**Bridge direction:** XPLM command registration (`XPLMRegisterCommandCallback`)
is a C API. The C++ version registers commands directly. The Go version uses
`goplane/xplm/utilities` which wraps the same C API. Both can coexist during
transition (X-Plane allows multiple command handlers for the same command).

### Step 11 — `pkg/xplane/menu.go` (25 lines)

**Convert to:** inline in the plugin manager.

Trivial: two menu items (Configurator toggle, Enable Debug). Uses XPLM menu
API which is already C.

### Step 12 — `pkg/xplane/plugin.go` (151 lines) + `plugin/plugin.go` (22 lines)

**Convert to:** `src/plugin_manager.h` + `src/plugin_manager.cpp` + `src/main.cpp`

The plugin lifecycle: `XPluginStart`, `XPluginStop`, `XPluginReceiveMessage`.
The version check HTTP client becomes a simple `curl` or native HTTP call (or is
dropped — it's non-essential).

**Bridge direction:** This is the entry point. Once this is C++, the `.xpl` is
built from C++ directly, not from `go build -buildmode c-shared`. The Go code
is no longer needed at runtime.

### Step 13 — `pkg/xplane/configui.go` (356 lines) — LAST

**Convert to:** `src/configui.h` + `src/configui.cpp`

This is the SkyScript bridge. Since SkyScript already exposes a C API
(`skyscript_c.h`), the C++ version calls `skyscript_initialize`,
`skyscript_create_app_window`, `skyscript_app_on_message`, etc. directly — no
cgo needed.

The React frontend continues to work unchanged. The C++ code registers message
handlers via the SkyScript C API, which is the same path the Go cgo bindings
use.

**Why this is last:** The configurator depends on almost everything else
(profile store, profile types, dataref access). Converting it last means all
the foundations are already C++ by the time we touch the UI.

## 4. Build system evolution

### During transition (Steps 1–12) — DONE for mac

The makefile is updated to compile C++ files alongside Go files. cgo picks up
`.cpp` files next to a package's `.go` files automatically; the only flag that
needs to be added is the C++ standard:

```makefile
# -std=c++17 goes in CGO_CXXFLAGS, NOT CGO_CFLAGS (clang rejects it for the
# C glue files cgo also compiles — see "Validated cgo mechanics" above).
MAC_CGO_CXXFLAGS := -std=c++17   # done
```

`CGO_LDFLAGS` only needs `-lc++`/`-lstdc++` added if the C++ standard library
symbols aren't pulled in already; on mac the C++ runtime links via the existing
flags today (verified). Re-check win/lin when the first `.cpp` file lands in a
package those targets build.

C++ files are placed in the same Go package directory (or a `src/` subdirectory
that's included via `#cgo CFLAGS: -I${SRCDIR}/../src`).

### Test baseline (mac)

`make mac-test` runs `pkg/xplane` tests that load XPLM.framework, which needs
`libfmod.dylib` at runtime — that file only ships inside the X-Plane app
bundle. The makefile now puts `$(XPLANE_APP)/Contents/Frameworks`
(`$(HOME)/X-Plane 12/X-Plane.app` by default) on `DYLD_LIBRARY_PATH`, so
`make mac-test` is fully green on a machine with X-Plane 12 installed.

### After Step 12 (C++ entry point) — DONE

Done: the mac `.xpl` is built from the C++ sources in `src/` directly
(`clang++ -dynamiclib`, `-DZOAL_VERSION`, hidapi objects, yaml-cpp, the XPLM
framework) — no Go, no cgo, no Go runtime. The XPLM framework's install name
is `@executable_path/../../../Resources/plugins/XPLM.framework/XPLM`, so it
resolves through X-Plane's own executable path, not the `.xpl`'s rpath; the
`@loader_path` rpath is kept for the SkyScript dylib (step 13 links it). The
Go entry point (`plugin/plugin.go`) still serves the win/lin builds.

### After Step 13 (GUI migration — optional, future)

When the React frontend is replaced by ImGui, the SkyScript dependency is
removed entirely. The `.xpl` becomes a single C++ shared object with no Go, no
SkyScript, no Node.js build step.

## 5. Testing strategy

Each step must keep `go test ./...` green. For C++ code:

1. **Condition evaluator** (Step 6): Run every YAML profile's conditions
   through both the Go expr-lang evaluator and the C++ evaluator. They must
   produce identical boolean results for every dataref configuration.

2. **LED state** (Step 3): Unit test the bitmask operations — set, clear,
   AllOff, debug print. Same test cases as the Go version.

3. **Profile loader** (Step 7): Load every shipped profile YAML through both
   the Go and C++ parsers. Compare the resulting struct field by field.

4. **Profile store** (Step 8): Round-trip test: load → save → reload. Verify
   the saved YAML matches the original.

5. **Knob acceleration** (existing tests): The Go tests in `knob_test.go`
   already cover the acceleration logic. Port them to C++ (Google Test or
   catch2) and verify they produce the same multipliers.

## 6. What stays the same throughout

- All 50+ `.yaml` profile files — unchanged
- Plugin filename — `zoal-honeycomb.xpl`
- Hardware vid:pid — `0x294B:0x1901`
- HID report protocol — identical byte layout
- Profile directory structure — `profiles/` + `user profiles/`
- React frontend — unchanged until the final GUI migration
- SkyScript library — used the same way (C API from C++, or cgo from Go)

## 7. Effort estimate

| Step | Files | Lines Go | Est. C++ LOC | Difficulty |
|------|-------|----------|-------------|------------|
| 1 | logger | 58 | ~80 | Easy |
| 2 | types | 138 | ~200 | Easy (mechanical) |
| 3 | leds | 530 | ~400 | Easy (copy-paste + refactor) |
| 4 | bravo | 146 | ~200 | Easy (hidapi swap) |
| 5 | screen | 18 | ~10 | Trivial |
| 6 | utils (condition eval) | 179 | ~200 | Medium (expr replacement) |
| 7 | profile | 323 | ~400 | Medium (YAML + expr) |
| 8 | store | 440 | ~500 | Medium (file I/O + YAML) |
| 9 | flight_loop | 211 | ~250 | Medium (core loop) |
| 10 | cmd | 478 | ~500 | Medium (acceleration logic) |
| 11 | menu | 25 | ~30 | Trivial |
| 12 | plugin + entry | 173 | ~200 | Medium (lifecycle) |
| 13 | configui | 356 | ~400 | Medium (SkyScript C API) |
| | **Total** | **~2,940** | **~3,370** | |

## 8. Open questions

1. **YAML parser**: yaml-cpp (heavy, well-tested) vs inline minimal parser
   (~1000 LOC, only needs map/string/list for our predictable subset)?
   Recommendation: inline parser — the YAML profiles use a tiny, predictable
   subset of YAML.
   
   decision: yaml-cpp

2. **XPLM wrappers**: Hand-write thin C++ wrappers around XPLM C API, or use
   the existing `goplane` Go wrappers through cgo? Recommendation: hand-write —
   the XPLM API is stable and small (~20 functions we use).
   
   decision: use recommendation

3. **hidapi**: Vendor the MIT-licensed single .h/.c pair, or use a package
   manager? Recommendation: vendor it — it's two files, no dependencies.

   decision: vendor it — done (step 4): `third_party/hidapi/` holds go-hid
   v0.14.1's full C source set (15 files, BSD-2-clause), not just the
   upstream single .h/.c pair, so the Go and C++ paths compile identical
   device code.

4. **When to drop Go from the build**: After Step 12, the `.xpl` is built from
   C++ only. The Go test files can still run independently (they test the Go
   code path). After Step 13, Go is fully removed.

   decision: agreed