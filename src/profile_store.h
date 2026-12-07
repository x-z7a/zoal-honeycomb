#pragma once
//
// Migration step 8 of docs/migration-cgo-bridge.md — the C++ twin of
// pkg/profilestore/store.go: the dual-folder profile store (profiles/ +
// "user profiles/"), YAML marshalling, and the Reload / Save /
// CreateFromDefault / DeleteUserProfiles lifecycle.
//
// Shape of the Go API vs. this one:
//   - Go methods hang off *profilestore.Store behind a sync.Mutex; the C++
//     Store owns its state behind a std::shared_mutex. Same public surface,
//     same error texts.
//   - Go errors are strings built with %w/%v (os.PathError texts and errno
//     texts); the C++ side mirrors them with go_errno_text /
//     go_path_error_text (see the notes below).
//   - The Save index is std::size_t in C++, so "index < 0" is
//     unrepresentable; the "profile index out of range" check only fires on
//     the high side. Callers passing a negative index must clamp it first.
//   - sanitizeForSave is a JSON round-trip in Go — a structural no-op for
//     what yaml.Marshal then serializes. In C++ the runtime fields
//     (void* dataref/command, std::function on/off) are never serialized
//     by construction, so the "sanitize" step is structural, not a copy.
//
// The marshal contract (byte-compatibility with yaml.v3):
//   - Key order: metadata, buttons, knobs, leds, data, trim_wheels,
//     conditions — exactly the Profile field declaration order.
//   - metadata is always emitted (null when nullopt); the six optional
//     sections are emitted only when engaged; an engaged-but-empty section
//     emits as an empty map (yaml-cpp lays that out on its own line —
//     yaml.v3 emits `{}` inline; both round-trip identically).
//   - Within Leds, all 23 members are emitted unconditionally (Go's
//     isZero never reports a struct with func fields as zero), so empty
//     LED profiles appear as `hdg: {}`. Within Buttons (8), Knobs (5),
//     Data (3) and Conditions (2), each member is emitted only when
//     non-zero, matching Go's omitempty.
//   - Floats use go_format_float — the hand-rolled port of Go's
//     strconv.FormatFloat(v, 'g', -1, bitSize) — so 1/3 saves as
//     0.33333334 (f32) / 0.3333333333333333 (f64), not yaml-cpp's
//     6-digit default.
//
// Quirks mirrored from the Go side (each documented at its point of use):
//   - Error texts: Go's darwin errno table is the lowercase-first-letter
//     form of strerror; go_errno_text carries the common codes and falls
//     back to strerror with the first letter lowercased.
//   - The Store's load_error keeps the *last* failed read's text, cleared
//     on the next successful reload — same as Go.
//   - read_dir skips directories whose name ends in .yaml (d_type /
//     symlink_status) exactly like Go's d_type filter.

#include <optional>
#include <shared_mutex>
#include <string>
#include <vector>

#include "types.h"

namespace zoal {

// Go: profilestore constants (store.go:12-17).
inline constexpr const char* k_folder_name = "profiles";
inline constexpr const char* k_user_folder_name = "user profiles";
inline constexpr const char* k_source_user = "user";
inline constexpr const char* k_source_default = "default";
inline constexpr const char* k_default_template = "default.yaml";

// Go: profilestore.Status (store.go:180).
struct StoreStatus {
    std::string profiles_dir;
    std::string user_profiles_dir;
    std::size_t profiles_count;
    std::string load_error;  // last failed reload; "" after a good one
    std::size_t parse_errors;  // count of non-empty per-file error entries
};

// The result of read_dir / combine — the four parallel slices Go returns,
// plus the folder-level error (Go's ReadDir 4th return value). The error is
// set when the directory itself could not be listed (missing, or not a
// directory); profiles/files/errors are then empty.
struct DirRead {
    std::vector<Profile> profiles;
    std::vector<std::string> files;
    std::vector<std::string> errors;  // per-file Go error text; "" when parsed
    std::optional<std::string> error;  // folder-level failure; nullopt on success
};

struct CombineResult {
    std::vector<Profile> profiles;
    std::vector<std::string> files;
    std::vector<std::string> errors;
    std::vector<std::string> sources;  // k_source_user / k_source_default
};

// Go: createFromDefault returns (string, error) — the saved path, or the
// error text. C++: path is "" when error is set.
struct CreateResult {
    std::string path;
    std::optional<std::string> error;
};

// Go: deleteUserProfiles returns (int, error) — the deleted count, or the
// error text. C++: deleted is the count Go would have reported (0 when the
// batch was refused outright; the Go code returns 0 then too).
struct DeleteResult {
    std::size_t deleted;
    std::optional<std::string> error;
};

// Go: strconv.FormatFloat(v, 'g', -1, bitSize) — shortest round-trip form
// with Go's scientific-vs-fixed rule (scientific iff exp < -4 || exp >= 6).
// Exposed for the test suite's byte-compatibility checks.
std::string go_format_float(double value, int bit_size);

// Marshal a Profile with yaml.v3's layout (see the header comment). Exposed
// for the test suite's byte-compatibility checks.
std::string marshal_profile(const Profile& profile);

// Go: profilestore.ReadDir (store.go:259) — list <dir>, keep non-directories
// whose extension is .yaml (case-insensitive), sort by name, parse each file.
// errors[i] is the Go error text for profiles[i]; "" when it parsed. An empty
// folder is the "profiles folder does not contain any .yaml files" error.
DirRead read_dir(const std::string& profiles_dir);

// Go: profilestore.Combine (store.go:382) — merge the default and user
// listings, sorted by lowercase base filename (stable), tagging each row
// with its source.
CombineResult combine(const DirRead& defaults, const DirRead& users);

// Go: profilestore.Store — the dual-folder store. Thread-safe: every public
// method takes the mutex (Go uses a sync.Mutex; the C++ side uses a
// shared_mutex so status()/profiles()/files()/errors()/sources() reads can
// run concurrently with each other).
class Store {
public:
    // Go: New(profilesDir) — cleans the path and derives the "user profiles"
    // sibling directory from it. The empty string means "." (filepath.Clean).
    explicit Store(std::string profiles_dir);

    // Go: (*Store).Reload — rescan the profiles dir (and the user dir when
    // it exists and is a directory), combining both listings. Returns the Go
    // error text (stored as load_error) when the profiles dir read fails.
    std::optional<std::string> reload();

    // Go: (*Store).Status.
    StoreStatus status() const;

    // Go: (*Store).Profiles / .Files / .Errors / .Sources — the parallel
    // slices after the last reload. These return by value, mirroring Go's
    // copyOf: a caller's view must not be invalidated by a concurrent reload
    // (TSan found exactly that race when they returned references into the
    // internal vectors).
    std::vector<Profile> profiles() const;
    std::vector<std::string> files() const;
    std::vector<std::string> errors() const;
    std::vector<std::string> sources() const;

    // Go: (*Store).Profile(name) — the first loaded profile whose metadata
    // name matches; a zero Profile when none matches.
    Profile profile(const std::string& name) const;

    // Go: (*Store).Save(index, profile) — serialize and write the profile to
    // <user profiles>/<base name of files[index]>, then mark the row as user-
    // sourced. Returns the Go error text (index out of range, folder
    // creation, write failure) or nullopt on success.
    std::optional<std::string> save(std::size_t index, const Profile& profile);

    // Go: (*Store).CreateFromDefault — normalize the filename, validate,
    // copy the default.yaml template with the new name/description/
    // selectors, write it into the user folder, then reload.
    CreateResult create_from_default(const std::string& filename, const std::string& profile_name,
                                      const std::string& description, const std::vector<std::string>& selectors);

    // Go: (*Store).DeleteUserProfiles(files) — remove the listed files from
    // the user folder only (paths outside it are refused), then reload.
    DeleteResult delete_user_profiles(const std::vector<std::string>& files);

private:
    mutable std::shared_mutex mu_;
    std::string profiles_dir_;
    std::string user_dir_;
    std::string load_err_;
    std::vector<Profile> profiles_;
    std::vector<std::string> files_;
    std::vector<std::string> errors_;
    std::vector<std::string> sources_;
};

}  // namespace zoal