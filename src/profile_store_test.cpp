// Unit tests for src/profile_store.cpp — the C++ twin of
// pkg/profilestore/store.go.
//
// Plain asserts, no framework; built and run by the makefile's test
// target. The first eleven tests mirror pkg/profilestore/store_test.go one
// for one; the rest cover the
// port-specific surface:
//
//   * read_dir / combine error texts (missing folder, empty folder)
//   * Store::save error texts ("no profiles are loaded", "profile index out
//     of range")
//   * go_format_float's byte-compatibility with Go's strconv.FormatFloat
//     (the values verified against Go by the probe)
//   * the round-trip contract: load → save → reload, semantic equality of
//     the re-parsed profile, plus the marshal quirks (metadata: null when
//     nil, all 23 LED members always emitted, runtime fields never
//     serialized)
//   * concurrency: save/reload from multiple threads (run under TSan to
//     validate the shared_mutex)

#include "profile_store.h"

#include "profile_loader.h"

#include <yaml-cpp/yaml.h>

#include <atomic>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <limits>
#include <thread>
#include <vector>

namespace {

using zoal::CreateResult;
using zoal::DeleteResult;
using zoal::DirRead;
using zoal::Profile;
using zoal::Store;
using zoal::StoreStatus;
using zoal::go_format_float;
using zoal::marshal_profile;
using zoal::parse_profile_text;
using zoal::read_dir;
using zoal::combine;

// A temp root; the caller decides which subdirs exist. Removed on destruction.
struct TempRoot {
    std::filesystem::path root;

    explicit TempRoot(const std::string& name) {
        root = std::filesystem::temp_directory_path() / ("zoal_profile_store_test_" + name);
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
        std::filesystem::create_directories(root);
    }
    ~TempRoot() {
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    }
    TempRoot(const TempRoot&) = delete;
    TempRoot& operator=(const TempRoot&) = delete;
};

void write_file(const std::filesystem::path& path, const std::string& content) {
    std::ofstream out(path);
    out << content;
}

std::string read_file(const std::filesystem::path& path) {
    std::ifstream in(path);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

void ensure_dir(const std::filesystem::path& path) {
    std::error_code ec;
    std::filesystem::create_directories(path, ec);
}

// Go: store_test.go's writeProfileYAML helper.
void write_profile_yaml(const std::filesystem::path& dir, const std::string& filename,
                        const std::string& profile_name) {
    write_file(dir / filename, "metadata:\n  name: " + profile_name + "\n");
}

bool file_exists(const std::filesystem::path& path) {
    std::error_code ec;
    return std::filesystem::exists(path, ec);
}

bool contains(const std::string& haystack, const std::string& needle) {
    return haystack.find(needle) != std::string::npos;
}

// True when needle appears at the start of a line — used for the top-level
// section keys, where a plain substring check would also match inside
// longer keys (e.g. "data:" inside "metadata:").
bool contains_line(const std::string& haystack, const std::string& needle) {
    std::size_t pos = 0;
    while ((pos = haystack.find(needle, pos)) != std::string::npos) {
        if (pos == 0 || haystack[pos - 1] == '\n') return true;
        pos += needle.size();
    }
    return false;
}

// ---------------------------------------------------------------------------
// Mirror of pkg/profilestore/store_test.go (11 tests)
// ---------------------------------------------------------------------------

void test_reload_loads_yaml_and_ignores_non_yaml() {
    TempRoot root("reload_non_yaml");
    const std::filesystem::path profiles_dir = root.root / "profiles";
    ensure_dir(profiles_dir);
    write_profile_yaml(profiles_dir, "default.yaml", "Default");
    write_profile_yaml(profiles_dir, "A319.yaml", "A319");
    write_file(profiles_dir / "notes.txt", "ignore me");

    Store store(profiles_dir.string());
    const auto reload_err = store.reload();
    assert(!reload_err);

    const auto& files = store.files();
    assert(files.size() == 2);
    for (const auto& file : files) {
        assert(std::filesystem::path(file).extension() == ".yaml");
    }

    const StoreStatus status = store.status();
    assert(status.profiles_count == 2);
}

void test_save_does_not_marshal_runtime_function_fields() {
    TempRoot root("save_no_runtime_fields");
    const std::filesystem::path profiles_dir = root.root / "profiles";
    ensure_dir(profiles_dir);
    const std::string content =
        "metadata:\n"
        "  name: A319\n"
        "leds:\n"
        "  hdg:\n"
        "    datarefs:\n"
        "      - dataref_str: \"sim/cockpit2/autopilot/heading_mode\"\n"
        "        operator: \"==\"\n"
        "        threshold: 1\n";
    write_file(profiles_dir / "A319.yaml", content);

    Store store(profiles_dir.string());
    const auto reload_err = store.reload();
    assert(!reload_err);

    // Go's store.Profiles() returns a copy of the slice; the test mutates the
    // copy before saving.
    Profile profile = store.profiles()[0];
    assert(profile.leds.has_value());
    // Runtime-only function fields must never leak into saved YAML.
    profile.leds->hdg.on = [] {};
    profile.leds->hdg.off = [] {};

    const auto save_err = store.save(0, profile);
    assert(!save_err);

    const std::string saved_text = read_file(root.root / "user profiles" / "A319.yaml");
    assert(!contains(saved_text, "On:") && !contains(saved_text, "Off:"));
}

void test_save_persists_zero_threshold() {
    TempRoot root("save_zero_threshold");
    const std::filesystem::path profiles_dir = root.root / "profiles";
    ensure_dir(profiles_dir);
    const std::string content =
        "metadata:\n"
        "  name: A319\n"
        "leds:\n"
        "  gear:\n"
        "    datarefs:\n"
        "      - dataref_str: \"sim/flightmodel2/gear/deploy_ratio\"\n"
        "        operator: \"!=\"\n";
    write_file(profiles_dir / "A319.yaml", content);

    Store store(profiles_dir.string());
    assert(!store.reload());

    // Go's store.Profiles() returns a copy of the slice; the test mutates the
    // copy before saving.
    Profile profile = store.profiles()[0];
    assert(profile.leds.has_value());
    assert(!profile.leds->gear.datarefs.empty());

    profile.leds->gear.datarefs[0].threshold = 0.0f;

    const auto save_err = store.save(0, profile);
    assert(!save_err);

    const Profile saved = parse_profile_text(read_file(root.root / "user profiles" / "A319.yaml"));
    assert(saved.leds.has_value());
    assert(!saved.leds->gear.datarefs.empty());
    assert(saved.leds->gear.datarefs[0].threshold.has_value());
    assert(*saved.leds->gear.datarefs[0].threshold == 0.0f);
}

void test_create_from_default_creates_profile_from_template() {
    TempRoot root("create_from_default");
    const std::filesystem::path profiles_dir = root.root / "profiles";
    ensure_dir(profiles_dir);
    const std::string default_content =
        "metadata:\n"
        "  name: Default Profile\n"
        "  description: Template profile\n"
        "  selectors:\n"
        "    - default selector\n"
        "buttons:\n"
        "  hdg:\n"
        "    single_click:\n"
        "      - command_str: \"sim/autopilot/heading\"\n";
    write_file(profiles_dir / "default.yaml", default_content);

    Store store(profiles_dir.string());
    assert(!store.reload());

    const CreateResult created = store.create_from_default(
        "A320", "My A320", "Custom A320 profile", {"A320 Neo", "A320 Neo", "", "A320 CEO"});
    assert(!created.error);
    assert(std::filesystem::path(created.path).filename() == "A320.yaml");
    assert(std::filesystem::path(created.path).parent_path() ==
           std::filesystem::path((root.root / "user profiles").string()));

    const Profile saved = parse_profile_text(read_file(created.path));
    assert(saved.metadata.has_value());
    assert(saved.metadata->name == "My A320");
    assert(saved.metadata->description == "Custom A320 profile");
    assert(saved.metadata->selectors.size() == 2);
    assert(saved.metadata->selectors[0] == "A320 Neo");
    assert(saved.metadata->selectors[1] == "A320 CEO");
    assert(saved.buttons.has_value());
    assert(saved.buttons->hdg.single_click.size() == 1);
    assert(saved.buttons->hdg.single_click[0].command_str == "sim/autopilot/heading");
}

void test_reload_skips_broken_yaml_and_loads_rest() {
    TempRoot root("broken_yaml");
    const std::filesystem::path profiles_dir = root.root / "profiles";
    ensure_dir(profiles_dir);
    write_profile_yaml(profiles_dir, "A319.yaml", "A319");
    write_file(profiles_dir / "Broken.yaml", "bad: [unclosed");
    write_profile_yaml(profiles_dir, "default.yaml", "Default");

    Store store(profiles_dir.string());
    assert(!store.reload());

    const auto& profiles = store.profiles();
    const auto& files = store.files();
    const auto& errors = store.errors();
    assert(profiles.size() == 3);
    assert(files.size() == 3);
    assert(errors.size() == 3);

    // A319.yaml is OK
    assert(errors[0].empty());
    assert(profiles[0].metadata.has_value());
    assert(profiles[0].metadata->name == "A319");

    // Broken.yaml has a parse error
    assert(!errors[1].empty());
    assert(contains(errors[1], "YAML syntax error"));

    // default.yaml is OK
    assert(errors[2].empty());

    const StoreStatus status = store.status();
    assert(status.parse_errors == 1);
    assert(status.profiles_count == 3);
}

void test_create_from_default_errors_when_template_missing() {
    TempRoot root("template_missing");
    const std::filesystem::path profiles_dir = root.root / "profiles";
    ensure_dir(profiles_dir);
    write_profile_yaml(profiles_dir, "A319.yaml", "A319");

    Store store(profiles_dir.string());
    assert(!store.reload());

    const CreateResult created = store.create_from_default("A320", "My A320", "", {"A320"});
    assert(created.error.has_value());
    assert(contains(*created.error, "default.yaml"));
}

void test_user_and_default_profiles_both_appear() {
    TempRoot root("both_sources");
    const std::filesystem::path profiles_dir = root.root / "profiles";
    const std::filesystem::path user_dir = root.root / "user profiles";
    ensure_dir(profiles_dir);
    ensure_dir(user_dir);

    write_profile_yaml(profiles_dir, "A319.yaml", "Default A319");
    write_profile_yaml(profiles_dir, "default.yaml", "Default");
    write_profile_yaml(user_dir, "A319.yaml", "User A319");

    Store store(profiles_dir.string());
    assert(!store.reload());

    const auto& profiles = store.profiles();
    const auto& sources = store.sources();
    assert(profiles.size() == 3);

    bool default_a319_found = false;
    bool user_a319_found = false;
    for (std::size_t i = 0; i < profiles.size(); ++i) {
        if (!profiles[i].metadata) continue;
        if (profiles[i].metadata->name == "Default A319" && sources[i] == zoal::k_source_default) {
            default_a319_found = true;
        }
        if (profiles[i].metadata->name == "User A319" && sources[i] == zoal::k_source_user) {
            user_a319_found = true;
        }
    }
    assert(default_a319_found);
    assert(user_a319_found);
}

void test_user_profiles_only_in_user_dir() {
    TempRoot root("user_only");
    const std::filesystem::path profiles_dir = root.root / "profiles";
    const std::filesystem::path user_dir = root.root / "user profiles";
    ensure_dir(profiles_dir);
    ensure_dir(user_dir);

    write_profile_yaml(profiles_dir, "default.yaml", "Default");
    write_profile_yaml(user_dir, "Custom.yaml", "Custom User Profile");

    Store store(profiles_dir.string());
    assert(!store.reload());

    const auto& profiles = store.profiles();
    const auto& sources = store.sources();
    assert(profiles.size() == 2);

    bool found = false;
    for (std::size_t i = 0; i < profiles.size(); ++i) {
        if (profiles[i].metadata && profiles[i].metadata->name == "Custom User Profile") {
            found = true;
            assert(sources[i] == zoal::k_source_user);
        }
    }
    assert(found);
}

void test_save_writes_to_user_profiles_dir() {
    TempRoot root("save_writes_user_dir");
    const std::filesystem::path profiles_dir = root.root / "profiles";
    ensure_dir(profiles_dir);
    write_profile_yaml(profiles_dir, "A319.yaml", "A319");

    Store store(profiles_dir.string());
    assert(!store.reload());

    assert(store.sources()[0] == zoal::k_source_default);
    assert(!store.save(0, store.profiles()[0]));

    assert(file_exists(root.root / "user profiles" / "A319.yaml"));
    assert(store.sources()[0] == zoal::k_source_user);
    assert(contains(store.files()[0], "user profiles"));
}

void test_load_with_no_user_profiles_dir_still_works() {
    TempRoot root("no_user_dir");
    const std::filesystem::path profiles_dir = root.root / "profiles";
    ensure_dir(profiles_dir);
    write_profile_yaml(profiles_dir, "default.yaml", "Default");

    Store store(profiles_dir.string());
    assert(!store.reload());

    assert(store.profiles().size() == 1);
    assert(store.sources()[0] == zoal::k_source_default);
}

void test_delete_user_profiles_removes_user_files_only() {
    TempRoot root("delete_user_files");
    const std::filesystem::path profiles_dir = root.root / "profiles";
    const std::filesystem::path user_dir = root.root / "user profiles";
    ensure_dir(profiles_dir);
    ensure_dir(user_dir);
    write_profile_yaml(profiles_dir, "default.yaml", "Default");
    write_profile_yaml(profiles_dir, "A319.yaml", "Default A319");
    write_profile_yaml(user_dir, "A319.yaml", "User A319");
    write_profile_yaml(user_dir, "Custom.yaml", "Custom");

    Store store(profiles_dir.string());
    assert(!store.reload());

    // A shipped profile in the batch refuses the whole batch.
    const DeleteResult refused = store.delete_user_profiles({(user_dir / "Custom.yaml").string(),
                                                             (profiles_dir / "A319.yaml").string()});
    assert(refused.error.has_value());
    assert(file_exists(user_dir / "Custom.yaml"));

    // Paths that escape the user folder are refused too.
    const DeleteResult escaped =
        store.delete_user_profiles({(user_dir / ".." / "profiles" / "default.yaml").string()});
    assert(escaped.error.has_value());

    const DeleteResult deleted = store.delete_user_profiles(
        {(user_dir / "A319.yaml").string(), (user_dir / "Custom.yaml").string(),
         (user_dir / "Custom.yaml").string()});
    assert(!deleted.error);
    assert(deleted.deleted == 2);

    // The shipped A319 remains, and the list was reloaded.
    assert(file_exists(profiles_dir / "A319.yaml"));
    for (const auto& source : store.sources()) {
        assert(source != zoal::k_source_user);
    }
    assert(store.profiles().size() == 2);
}

// ---------------------------------------------------------------------------
// Port-specific surface
// ---------------------------------------------------------------------------

void test_read_dir_error_texts() {
    TempRoot root("read_dir_errors");

    // Missing folder: Go's ReadDir wraps the os.ReadDir failure as
    // "failed to read profiles folder %q: %w".
    const DirRead missing = read_dir((root.root / "nope").string());
    assert(missing.error.has_value());
    assert(contains(*missing.error, "failed to read profiles folder"));
    assert(contains(*missing.error, "no such file or directory"));

    // Empty folder: the Go error text.
    const std::filesystem::path empty = root.root / "empty";
    ensure_dir(empty);
    const DirRead none = read_dir(empty.string());
    assert(none.error.has_value());
    assert(*none.error == "profiles folder does not contain any .yaml files");

    // combine tags sources and sorts by lowercase base name (stable).
    write_profile_yaml(root.root, "b.yaml", "B");
    write_profile_yaml(root.root, "A.yaml", "A");
    const DirRead listing = read_dir(root.root.string());
    assert(!listing.error);
    const auto combined = combine(listing, DirRead{});
    assert(combined.sources.size() == 2);
    assert(combined.sources[0] == zoal::k_source_default);
    assert(combined.sources[1] == zoal::k_source_default);
    assert(combined.files[0].find("A.yaml") != std::string::npos);
    assert(combined.files[1].find("b.yaml") != std::string::npos);
}

void test_save_error_texts() {
    TempRoot root("save_errors");
    const std::filesystem::path profiles_dir = root.root / "profiles";
    Store store(profiles_dir.string());

    // No profiles loaded.
    const auto empty_err = store.save(0, Profile{});
    assert(empty_err.has_value());
    assert(*empty_err == "no profiles are loaded");

    ensure_dir(profiles_dir);
    write_profile_yaml(profiles_dir, "A319.yaml", "A319");
    assert(!store.reload());

    // Out-of-range index.
    const auto range_err = store.save(1, Profile{});
    assert(range_err.has_value());
    assert(*range_err == "profile index out of range");
}

void test_go_format_float() {
    struct Case {
        double value;
        int bit_size;
        const char* expected;
    };
    const Case cases[] = {
        // f32: the widened value must round-trip as float32.
        {0.1, 32, "0.1"},
        {1.0 / 3.0, 32, "0.33333334"},
        {1e10, 32, "1e+10"},
        {1e-10, 32, "1e-10"},
        {123456789.0, 32, "1.2345679e+08"},
        // f64.
        {0.1, 64, "0.1"},
        {1.0 / 3.0, 64, "0.3333333333333333"},
        {1e10, 64, "1e+10"},
        {1e-10, 64, "1e-10"},
        {0.0, 64, "0"},
        {-0.0, 64, "-0"},
        {123456.0, 64, "123456"},
        {1234567.0, 64, "1.234567e+06"},
        {0.0001, 64, "0.0001"},
        {1e21, 64, "1e+21"},
        // Special values: yaml.v3 maps Go's NaN/+Inf/-Inf to YAML tokens.
        {std::nan(""), 64, ".nan"},
        {std::numeric_limits<double>::infinity(), 64, ".inf"},
        {-std::numeric_limits<double>::infinity(), 64, "-.inf"},
    };
    for (const auto& c : cases) {
        const std::string got = go_format_float(c.value, c.bit_size);
        if (got != c.expected) {
            std::fprintf(stderr, "go_format_float(%a, %d) = %s, want %s\n", c.value, c.bit_size,
                         got.c_str(), c.expected);
            assert(false);
        }
    }
}

bool same_command(const zoal::Command& a, const zoal::Command& b) {
    return a.command_str == b.command_str;
}
bool same_dataref(const zoal::Dataref& a, const zoal::Dataref& b) {
    return a.dataref_str == b.dataref_str && a.index == b.index;
}
bool same_condition(const zoal::DatarefCondition& a, const zoal::DatarefCondition& b) {
    if (a.dataref_str != b.dataref_str || a.index != b.index || a.op != b.op) return false;
    if (a.threshold.has_value() != b.threshold.has_value()) return false;
    return !a.threshold.has_value() || *a.threshold == *b.threshold;
}
template <typename T, typename Eq>
bool same_vector(const std::vector<T>& a, const std::vector<T>& b, Eq eq) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (!eq(a[i], b[i])) return false;
    }
    return true;
}

bool same_profile(const Profile& a, const Profile& b) {
    if (a.metadata.has_value() != b.metadata.has_value()) return false;
    if (a.metadata && b.metadata) {
        if (a.metadata->name != b.metadata->name || a.metadata->description != b.metadata->description) {
            return false;
        }
        if (!same_vector(a.metadata->selectors, b.metadata->selectors,
                         [](const std::string& x, const std::string& y) { return x == y; })) {
            return false;
        }
    }
    if (a.buttons.has_value() != b.buttons.has_value()) return false;
    if (a.buttons && b.buttons) {
        const zoal::Buttons& x = *a.buttons;
        const zoal::Buttons& y = *b.buttons;
        const zoal::ButtonProfile* xa[] = {&x.hdg, &x.nav, &x.alt, &x.apr, &x.vs, &x.ap, &x.ias, &x.rev};
        const zoal::ButtonProfile* ya[] = {&y.hdg, &y.nav, &y.alt, &y.apr, &y.vs, &y.ap, &y.ias, &y.rev};
        for (std::size_t i = 0; i < 8; ++i) {
            if (!same_vector(xa[i]->single_click, ya[i]->single_click, same_command) ||
                !same_vector(xa[i]->double_click, ya[i]->double_click, same_command)) {
                return false;
            }
        }
    }
    if (a.knobs.has_value() != b.knobs.has_value()) return false;
    if (a.knobs && b.knobs) {
        const zoal::KnobProfile* xa[] = {&a.knobs->ap_hdg, &a.knobs->ap_vs, &a.knobs->ap_alt,
                                         &a.knobs->ap_ias, &a.knobs->ap_crs};
        const zoal::KnobProfile* ya[] = {&b.knobs->ap_hdg, &b.knobs->ap_vs, &b.knobs->ap_alt,
                                         &b.knobs->ap_ias, &b.knobs->ap_crs};
        for (std::size_t i = 0; i < 5; ++i) {
            if (!same_vector(xa[i]->datarefs, ya[i]->datarefs, same_dataref) ||
                !same_vector(xa[i]->commands, ya[i]->commands, same_command)) {
                return false;
            }
        }
    }
    if (a.leds.has_value() != b.leds.has_value()) return false;
    if (a.leds && b.leds) {
        const zoal::LEDProfile* xa[] = {&a.leds->hdg,      &a.leds->nav,     &a.leds->alt,   &a.leds->apr,
                                        &a.leds->vs,       &a.leds->ap,      &a.leds->ias,   &a.leds->rev,
                                        &a.leds->gear,     &a.leds->master_warn, &a.leds->master_caution,
                                        &a.leds->fire,     &a.leds->oil_low_pressure, &a.leds->fuel_low_pressure,
                                        &a.leds->anti_ice, &a.leds->eng_starter, &a.leds->apu,
                                        &a.leds->vacuum,   &a.leds->hydro_low_pressure, &a.leds->aux_fuel_pump,
                                        &a.leds->parking_brake, &a.leds->volt_low, &a.leds->doors};
        const zoal::LEDProfile* ya[] = {&b.leds->hdg,      &b.leds->nav,     &b.leds->alt,   &b.leds->apr,
                                        &b.leds->vs,       &b.leds->ap,      &b.leds->ias,   &b.leds->rev,
                                        &b.leds->gear,     &b.leds->master_warn, &b.leds->master_caution,
                                        &b.leds->fire,     &b.leds->oil_low_pressure, &b.leds->fuel_low_pressure,
                                        &b.leds->anti_ice, &b.leds->eng_starter, &b.leds->apu,
                                        &b.leds->vacuum,   &b.leds->hydro_low_pressure, &b.leds->aux_fuel_pump,
                                        &b.leds->parking_brake, &b.leds->volt_low, &b.leds->doors};
        for (std::size_t i = 0; i < 23; ++i) {
            if (!same_vector(xa[i]->datarefs, ya[i]->datarefs, same_condition) ||
                xa[i]->condition != ya[i]->condition) {
                return false;
            }
        }
    }
    if (a.data.has_value() != b.data.has_value()) return false;
    if (a.data && b.data) {
        const zoal::DataProfile* xa[] = {&a.data->ap_alt_step, &a.data->ap_vs_step, &a.data->ap_ias_step,
                                         &a.data->double_click_threshold_ms};
        const zoal::DataProfile* ya[] = {&b.data->ap_alt_step, &b.data->ap_vs_step, &b.data->ap_ias_step,
                                         &b.data->double_click_threshold_ms};
        for (std::size_t i = 0; i < 4; ++i) {
            if (!same_vector(xa[i]->datarefs, ya[i]->datarefs, same_dataref)) return false;
            if (xa[i]->value.has_value() != ya[i]->value.has_value()) return false;
            if (xa[i]->value && *xa[i]->value != *ya[i]->value) return false;
        }
    }
    if (a.trim_wheels.has_value() != b.trim_wheels.has_value()) return false;
    if (a.trim_wheels && b.trim_wheels) {
        if (a.trim_wheels->up_cmd != b.trim_wheels->up_cmd ||
            a.trim_wheels->down_cmd != b.trim_wheels->down_cmd) {
            return false;
        }
        if (a.trim_wheels->sensitivity.has_value() != b.trim_wheels->sensitivity.has_value()) {
            return false;
        }
        if (a.trim_wheels->sensitivity && *a.trim_wheels->sensitivity != *b.trim_wheels->sensitivity) {
            return false;
        }
        if (a.trim_wheels->window_ms.has_value() != b.trim_wheels->window_ms.has_value()) {
            return false;
        }
        if (a.trim_wheels->window_ms && *a.trim_wheels->window_ms != *b.trim_wheels->window_ms) {
            return false;
        }
    }
    if (a.conditions.has_value() != b.conditions.has_value()) return false;
    if (a.conditions && b.conditions) {
        const zoal::ConditionProfile* xa[] = {&a.conditions->bus_voltage, &a.conditions->retractable_gear};
        const zoal::ConditionProfile* ya[] = {&b.conditions->bus_voltage, &b.conditions->retractable_gear};
        for (std::size_t i = 0; i < 2; ++i) {
            if (!same_vector(xa[i]->datarefs, ya[i]->datarefs, same_condition) ||
                xa[i]->condition != ya[i]->condition) {
                return false;
            }
        }
    }
    return true;
}

// The round-trip contract: load → save → reload, semantic equality.
void test_round_trip_load_save_reload() {
    TempRoot root("round_trip");
    const std::filesystem::path profiles_dir = root.root / "profiles";
    ensure_dir(profiles_dir);

    // A rich shipped profile exercising every section.
    const std::string shipped =
        "metadata:\n"
        "  name: A320\n"
        "  description: The A320\n"
        "  selectors:\n"
        "    - A320\n"
        "buttons:\n"
        "  hdg:\n"
        "    single_click:\n"
        "      - command_str: sim/autopilot/heading\n"
        "    double_click:\n"
        "      - command_str: sim/autopilot/hdg_hold\n"
        "knobs:\n"
        "  ap_hdg:\n"
        "    datarefs:\n"
        "      - dataref_str: sim/cockpit2/autopilot/heading_mode\n"
        "        index: 2\n"
        "    commands:\n"
        "      - command_str: sim/autopilot/heading\n"
        "leds:\n"
        "  hdg:\n"
        "    datarefs:\n"
        "      - dataref_str: sim/cockpit2/autopilot/heading_mode\n"
        "        operator: ==\n"
        "        threshold: 1\n"
        "  gear:\n"
        "    datarefs:\n"
        "      - dataref_str: sim/flightmodel2/gear/deploy_ratio\n"
        "        operator: !=\n"
        "data:\n"
        "  ap_alt_step:\n"
        "    datarefs:\n"
        "      - dataref_str: sim/cockpit/autopilot/altitude_set\n"
        "    value: 100\n"
        "  double_click_threshold_ms:\n"
        "    value: 250\n"
        "trim_wheels:\n"
        "  up_cmd: sim/flightmodel/winches/hoist/trigger\n"
        "  down_cmd: sim/flightmodel/winches/hoist/reset\n"
        "  sensitivity: 0.5\n"
        "  window_ms: 100\n"
        "conditions:\n"
        "  bus_voltage:\n"
        "    datarefs:\n"
        "      - dataref_str: sim/cockpit2/elec/bus_voltage\n"
        "        operator: <\n"
        "        threshold: 24\n"
        "    condition: bus_voltage < 24\n";
    write_file(profiles_dir / "A320.yaml", shipped);

    Store store(profiles_dir.string());
    assert(!store.reload());
    assert(store.profiles().size() == 1);

    // Save the loaded profile, then reload and compare semantically.
    const auto save_err = store.save(0, store.profiles()[0]);
    assert(!save_err);

    Store reloaded(profiles_dir.string());
    assert(!reloaded.reload());
    assert(reloaded.profiles().size() == 2);  // shipped + user copy
    assert(same_profile(store.profiles()[0], reloaded.profiles()[0]));
    assert(same_profile(store.profiles()[0], reloaded.profiles()[1]));
    assert(reloaded.sources()[1] == zoal::k_source_user);

    // The marshal quirks: metadata: null when nil; all 23 LED members
    // always emitted; an engaged-but-empty section emits as {} (yaml-cpp
    // lays that out on its own line).
    Profile empty_metadata;
    empty_metadata.buttons = zoal::Buttons{};
    empty_metadata.leds = zoal::Leds{};  // engage: all 23 members emitted as {}
    const std::string text = marshal_profile(empty_metadata);
    assert(contains(text, "metadata: null"));
    assert(contains(text, "hdg:"));
    for (const char* member : {"nav", "alt", "apr", "vs", "ap", "ias", "rev", "gear",
                               "master_warn", "master_caution", "fire", "oil_low_pressure",
                               "fuel_low_pressure", "anti_ice", "eng_starter", "apu", "vacuum",
                               "hydro_low_pressure", "aux_fuel_pump", "parking_brake", "volt_low",
                               "doors"}) {
        assert(contains(text, std::string(member) + ":"));
    }
    // An engaged-but-empty section is emitted (as {}), an unengaged one is not.
    assert(contains_line(text, "buttons:"));
    assert(!contains_line(text, "knobs:"));
    assert(!contains_line(text, "trim_wheels:"));
    assert(!contains_line(text, "conditions:"));
    assert(!contains_line(text, "data:"));
}

void test_concurrent_save_and_reload() {
    TempRoot root("concurrency");
    const std::filesystem::path profiles_dir = root.root / "profiles";
    ensure_dir(profiles_dir);
    write_profile_yaml(profiles_dir, "A319.yaml", "A319");

    Store store(profiles_dir.string());
    assert(!store.reload());

    std::atomic<int> saves_ok{0};
    std::atomic<int> reloads_ok{0};
    const int iterations = 200;
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&] {
            for (int i = 0; i < iterations; ++i) {
                if (!store.save(0, store.profiles()[0])) ++saves_ok;
                if (!store.reload()) ++reloads_ok;
            }
        });
    }
    for (auto& thread : threads) thread.join();
    assert(saves_ok == 4 * iterations);
    assert(reloads_ok == 4 * iterations);
    // Every save overwrites the same user file (A319.yaml), so the final
    // state is stable: the default listing plus one user copy.
    assert(store.profiles().size() == 2);
    assert(store.sources()[0] == zoal::k_source_default);
    assert(store.sources()[1] == zoal::k_source_user);
}

}  // namespace

int main() {
    test_reload_loads_yaml_and_ignores_non_yaml();
    test_save_does_not_marshal_runtime_function_fields();
    test_save_persists_zero_threshold();
    test_create_from_default_creates_profile_from_template();
    test_reload_skips_broken_yaml_and_loads_rest();
    test_create_from_default_errors_when_template_missing();
    test_user_and_default_profiles_both_appear();
    test_user_profiles_only_in_user_dir();
    test_save_writes_to_user_profiles_dir();
    test_load_with_no_user_profiles_dir_still_works();
    test_delete_user_profiles_removes_user_files_only();
    test_read_dir_error_texts();
    test_save_error_texts();
    test_go_format_float();
    test_round_trip_load_save_reload();
    test_concurrent_save_and_reload();
    std::printf("profile_store_test: OK\n");
    return 0;
}