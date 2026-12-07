// Tests for src/config_api.h: the configurator's message API against a
// temporary plugin folder. Plain asserts, run by `make test`.

#include "config_api.h"
#include "profile_loader.h"
#include "test_logger.h"

#include <cassert>
#include <cmath>
#include <cstdio>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>

namespace fs = std::filesystem;

namespace {

struct Fixture {
    zoal_test::CapturingLogger logger;
    fs::path root;
    std::map<std::string, int> types;  // dataref name -> type bits
    double scalar = 1.5;
    int changes = 0;

    Fixture() {
        // A space and a non-ASCII letter, as in a real install path.
        root = fs::temp_directory_path() / fs::u8path("zoal config \xC3\xA9");
        fs::remove_all(root);
        fs::create_directories(root / "profiles");
        write("profiles/default.yaml", "metadata:\n  name: Default\nknobs:\n  ap_hdg:\n    commands:\n      - command_str: a/b\n");
        write("profiles/B738.yaml", "metadata:\n  name: Seven\n  description:\nleds:\n  hdg:\n    datarefs:\n      - dataref_str: x/y\n        operator: '>'\n        threshold: 0.1\nbuttons:\n");
    }
    ~Fixture() { fs::remove_all(root); }

    void write(const std::string& file, const std::string& text) { std::ofstream(root / file) << text; }
    std::string read(const std::string& file) {
        std::ifstream in(root / file);
        return {std::istreambuf_iterator<char>(in), {}};
    }
    zoal::ConfigApi api() {
        zoal::DatarefAccessors a;
        a.find_dataref = [this](const std::string& n) -> void* {
            const auto it = types.find(n);
            return it == types.end() ? nullptr : &it->second;
        };
        a.get_types = [](void* ref) { return *static_cast<int*>(ref); };
        a.get_string = [](void*) { return std::string("B738"); };
        a.get_float = [this](void*) { return scalar; };
        a.get_double = [this](void*) { return scalar; };
        a.get_int = [](void*) { return 7.0; };
        a.get_float_array = [](void*) { return std::vector<double>{static_cast<double>(0.1f), 2.0}; };
        a.get_int_array_at = [](void*, int i) { return i < 3 ? std::optional<double>(i + 1) : std::nullopt; };
        return zoal::ConfigApi(logger, root.string(), a, [this] { ++changes; });
    }
};

std::string ok(zoal::ConfigApi& api, const std::string& method, const std::string& payload = "[]") {
    const auto reply = api.handle(method, payload);
    if (!reply.ok) std::fprintf(stderr, "%s: %s\n", method.c_str(), reply.body.c_str());
    assert(reply.ok);
    return reply.body;
}

void test_listing() {
    Fixture fx;
    auto api = fx.api();
    assert(ok(api, "GetProfiles") == "[]");
    api.reload();
    assert(ok(api, "GetProfileSources") == R"(["default","default"])");
    assert(ok(api, "GetProfileErrors", "") == R"(["",""])");
    const std::string profiles = ok(api, "GetProfiles", "null");
    // `description:` and `buttons:` without a value are absent, as in Go.
    assert(profiles.find(R"({"metadata":{"name":"Seven"},"leds":{"hdg":{"datarefs":[{"dataref_str":"x/y","operator":">","threshold":0.1}]},"nav":{})") == 1);
    assert(profiles.find("null") == std::string::npos);
    const std::string status = ok(api, "GetProfilesStatus");
    assert(status.find(R"("profilesCount":2,"loadError":"","parseErrors":0})") != std::string::npos);
}

void test_save_create_delete() {
    Fixture fx;
    auto api = fx.api();
    api.reload();
    const std::string text = "quote \\\" back \\\\ \\n \\ud83d\\ude00 \xC3\xA9 " + std::string(3000, 'x');
    assert(ok(api, "SaveProfileByIndex",
              "[0, {\"metadata\":{\"name\":\"null\",\"description\":\"" + text +
                  "\",\"selectors\":[\"12\",\"~\"]},\"trim_wheels\":{\"sensitivity\":2.5,\"window_ms\":null}}]") == "null");
    assert(fx.changes == 1);
    const zoal::Profile saved = zoal::parse_profile_text(fx.read("user profiles/B738.yaml"));
    assert(saved.metadata->name == "null");
    assert(saved.metadata->description == "quote \" back \\ \n \xF0\x9F\x98\x80 \xC3\xA9 " + std::string(3000, 'x'));
    assert((saved.metadata->selectors == std::vector<std::string>{"12", "~"}));
    assert(*saved.trim_wheels->sensitivity == 2.5 && !saved.trim_wheels->window_ms);

    const std::string path = ok(api, "CreateProfileFromDefault", R"(["C172","Cessna","",["Cessna 172"]])");
    assert(path == zoal::json_string((fx.root / "user profiles" / "C172.yaml").generic_string()));
    assert(fx.changes == 2);

    const std::string shipped = zoal::json_string((fx.root / "profiles" / "default.yaml").generic_string());
    assert(!api.handle("DeleteUserProfiles", "[[" + shipped + "]]").ok);
    assert(fs::exists(fx.root / "profiles" / "default.yaml"));
    assert(fx.changes == 2);
    assert(ok(api, "DeleteUserProfiles", "[[" + path + "]]") == "1");
    assert(!fs::exists(fx.root / "user profiles" / "C172.yaml"));
    assert(fx.changes == 3);
    ok(api, "ReloadProfiles");
    assert(fx.changes == 4);
}

void test_bad_requests() {
    Fixture fx;
    auto api = fx.api();
    api.reload();
    for (const char* payload : {"[", "{}", "[0", "[0,]", "[0] x", "[\"\\q\"]", "[0,{\"a\" 1}]", "[]", "[0]",
                                "[-1,{}]", "[99,{}]", "[\"x\",{}]", "[0,\"text\"]", "[0,{\"knobs\":5}]"}) {
        assert(!api.handle("SaveProfileByIndex", payload).ok);
    }
    assert(!api.handle("SaveProfileByIndex", std::string(100000, '[')).ok);
    assert(!api.handle("Nope", "[]").ok);
    assert(fx.changes == 0 && !fs::exists(fx.root / "user profiles"));
}

void test_datarefs() {
    Fixture fx;
    fx.types = {{"sim/aircraft/view/acf_ICAO", 32}, {"f", 2}, {"fd", 6}, {"i", 1}, {"fa", 8}, {"ia", 16}, {"none", 0}};
    auto api = fx.api();
    assert(ok(api, "GetXplane") == R"(["{\"data\":\"QjczOA==\"}",""])");
    const auto get = [&](const std::string& name) { return ok(api, "GetXplaneDataref", "[\"" + name + "\"]"); };
    assert(get("f") == R"("{\"data\":1.5}")");
    assert(get("fd") == R"("{\"data\":1.5}")");
    assert(get("i") == R"("{\"data\":7}")");
    assert(get("fa") == R"("{\"data\":[0.1,2]}")");
    assert(get("ia") == R"("{\"data\":[1,2,3]}")");
    assert(get("none") == "\"\"" && get("missing") == "\"\"" && get("") == "\"\"");
    fx.scalar = std::nan("");
    assert(get("f") == "\"\"");
}

void test_active_and_helpers() {
    Fixture fx;
    auto api = fx.api();
    assert(ok(api, "GetActiveProfile") == R"({"file":"","name":""})");
    api.set_active_profile("/a b.yaml", "N\"");
    assert(ok(api, "GetActiveProfile") == R"({"file":"/a b.yaml","name":"N\""})");
    assert(zoal::json_string("a\xFF\x01") == "\"a\\ufffd\\u0001\"");
    assert(zoal::file_url("C:/X-Plane 12/ui") == "file:///C:/X-Plane%2012/ui");
    assert(zoal::file_url("/Users/x/X-Plane 12/ui#1/\xC3\xA9.html") == "file:///Users/x/X-Plane%2012/ui%231/%C3%A9.html");
}

// frontend/src/models.ts is written by hand; fail when a field the plugin sends
// is missing from it. Run from the repo root, as make test does.
void test_models_ts() {
    std::ifstream in("frontend/src/models.ts");
    assert(in.good());
    const std::string models{std::istreambuf_iterator<char>(in), {}};

    zoal::Profile p;
    p.metadata = zoal::Metadata{"n", "d", {"s"}};
    p.buttons = zoal::Buttons{};
    p.buttons->hdg = {{{"c", nullptr}}, {{"c", nullptr}}};
    p.knobs = zoal::Knobs{};
    p.knobs->ap_hdg.datarefs = {{"r", nullptr, 1}};
    p.knobs->ap_hdg.commands = {{"c", nullptr}};
    p.leds = zoal::Leds{};
    zoal::DatarefCondition condition;
    condition.dataref_str = "r";
    condition.index = 1;
    condition.op = "==";
    condition.threshold = 1.0f;
    p.leds->hdg.datarefs = {condition};
    p.leds->hdg.condition = "any";
    p.data = zoal::Data{};
    p.data->ap_alt_step.value = 1.0f;
    p.trim_wheels = zoal::TrimWheels{"u", "d", 1.0, 1};
    p.conditions = zoal::Conditions{};

    Fixture fx;
    auto api = fx.api();
    const std::string json = zoal::profile_json(p) + ok(api, "GetProfilesStatus") + ok(api, "GetActiveProfile");
    int keys = 0;
    for (std::size_t colon = json.find("\":"); colon != std::string::npos; colon = json.find("\":", colon + 1)) {
        const std::size_t quote = json.rfind('"', colon - 1);
        const std::string key = json.substr(quote + 1, colon - quote - 1);
        const bool found = models.find("\t" + key + "?:") != std::string::npos ||
                           models.find("\t" + key + ":") != std::string::npos;
        if (!found) std::fprintf(stderr, "models.ts has no field %s\n", key.c_str());
        assert(found);
        ++keys;
    }
    assert(keys > 60);
}

}  // namespace

int main() {
    test_listing();
    test_save_create_delete();
    test_bad_requests();
    test_datarefs();
    test_active_and_helpers();
    test_models_ts();
    std::printf("config_api_test: OK\n");
}
