// SPDX-License-Identifier: Apache-2.0
// Studio colour rules and validated local media copies.
#include <OpenColorIO/OpenColorIO.h>
#include <sys/stat.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <map>
#include <optional>
#include <regex>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "xstudio/media_hook/media_hook.hpp"
#include "xstudio/utility/helpers.hpp"
#include "xstudio/utility/json_store.hpp"
#include "xstudio/utility/string_helpers.hpp"
#include "xstudio/utility/logging.hpp"

namespace fs = std::filesystem;
using namespace xstudio;
using namespace xstudio::media_hook;
using namespace xstudio::utility;

namespace {

struct ShowRule {
    std::string code;
    std::regex shot_re;
    std::string ocio_comp;
    std::string ocio_encode;
    std::string ocio_view;   // review view for scene-linear media -> automatic_view
    // Per-show review settings (utils/show_ocio <- <show>/LUTS/show_ocio.json)
    std::string ocio_review;  // xStudio-only show config, wins over comp/encode
    std::string review_view;  // view when the show config is in use
    std::string exr_input;    // input_colorspace candidates for EXRs
    std::regex view_re;       // group 1 in the media's metadata names its view
    bool has_view_re = false;
};

auto file_identity(const struct stat &st) {
#ifdef __APPLE__
    const auto modified = st.st_mtimespec;
    const auto changed = st.st_ctimespec;
#else
    const auto modified = st.st_mtim;
    const auto changed = st.st_ctim;
#endif
    return std::make_tuple(st.st_dev, st.st_ino, st.st_size, modified.tv_sec,
                           modified.tv_nsec, changed.tv_sec, changed.tv_nsec);
}

using FileIdentity = decltype(file_identity(std::declval<const struct stat &>()));

struct Config {
    FileIdentity identity{};
    std::string base_ocio;
    std::string studio_ocio;        // stock studio config for every show without one
    std::string studio_view;        // its view for scene-linear media (stock displays default to Raw)
    std::string default_exr_input;  // EXRs that match no show
    std::vector<ShowRule> shows;
    std::vector<std::string> movie_exts, still_exts, stores;
    std::vector<std::string> shared_roots; // only media under these gets a local copy
    double mtime_tolerance = 2.0;
};

// The build sets the site's path with -DSKF_MEDIA_HOOK_JSON_DEFAULT=<file>.
#ifndef SKF_MEDIA_HOOK_JSON_DEFAULT
#define SKF_MEDIA_HOOK_JSON_DEFAULT "/opt/xstudio/etc/skf_media_hook.json"
#endif

std::string config_path() {
    if (const char *e = getenv("SKF_MEDIA_HOOK_JSON"); e && *e)
        return e;
    return SKF_MEDIA_HOOK_JSON_DEFAULT;
}

bool stat_of(const std::string &p, struct stat *st) { return ::stat(p.c_str(), st) == 0; }

using ConfigPtr = std::shared_ptr<const Config>;

ConfigPtr config() {
    using Clock = std::chrono::steady_clock;
    struct Entry {
        ConfigPtr good;
        std::optional<FileIdentity> failed;
        Clock::time_point retry{};
    };
    static std::mutex mx;
    static std::map<std::string, Entry> entries;
    std::lock_guard<std::mutex> lock(mx);
    const std::string path = config_path();
    auto &entry = entries[path];
    struct stat st;
    const bool exists = stat_of(path, &st);
    const auto identity = exists ? std::optional(file_identity(st)) : std::nullopt;
    if (entry.good && identity == entry.good->identity)
        return entry.good;
    if (identity == entry.failed && Clock::now() < entry.retry)
        return entry.good;
    bool transient = true;
    auto fresh_ptr = std::make_shared<Config>();
    Config &fresh = *fresh_ptr;
    try {
        if (!exists)
            throw std::runtime_error("registry unavailable");
        fresh.identity = file_identity(st);
        std::ifstream in(path);
        if (!in)
            throw std::runtime_error("registry unavailable");
        std::string contents(static_cast<size_t>(st.st_size), '\0');
        if (!in.read(contents.data(), st.st_size))
            throw std::runtime_error("registry read failed");
        transient = false;
        const auto j = nlohmann::json::parse(contents);
        const auto shows = j.value("shows", nlohmann::json::array());
        if (!shows.is_array())
            throw std::runtime_error("expected a list of show rules");
        fresh.base_ocio         = j.value("base_ocio", "");
        fresh.studio_ocio       = j.value("studio_ocio", "");
        fresh.studio_view       = j.value("studio_view", "");
        fresh.default_exr_input = j.value("default_exr_input", "");
        fresh.mtime_tolerance = j.value("mtime_tolerance", 2.0);
        for (const auto &s : shows) {
            try {
                ShowRule r;
                r.code = s.at("code").get<std::string>();
                const auto pattern = s.at("shot_regex").get<std::string>();
                if (r.code.empty() || pattern.empty())
                    throw std::runtime_error("empty code or shot pattern");
                r.shot_re = std::regex(pattern, std::regex::ECMAScript | std::regex::optimize);
                if (s.contains("ocio")) {
                    r.ocio_comp   = s["ocio"].value("comp", "");
                    r.ocio_encode = s["ocio"].value("encode", "");
                    r.ocio_view   = s["ocio"].value("view", "");
                    r.ocio_review = s["ocio"].value("review", "");
                    r.review_view = s["ocio"].value("review_view", "");
                    r.exr_input   = s["ocio"].value("exr_input", "");
                    const std::string vre = s["ocio"].value("view_regex", "");
                    if (!vre.empty()) {
                        try {
                            r.view_re = std::regex(vre, std::regex::ECMAScript);
                            r.has_view_re = true;
                        } catch (const std::regex_error &e) {
                            spdlog::warn("SKF media hook: invalid view rule: {}", e.what());
                        }
                    }
                }
                fresh.shows.push_back(std::move(r));
            } catch (const std::exception &e) {
                spdlog::warn("SKF media hook: invalid show rule: {}", e.what());
            }
        }
        fresh.movie_exts = j.value("movie_exts", std::vector<std::string>{});
        fresh.still_exts = j.value("still_exts", std::vector<std::string>{});
        fresh.stores = j.value("localise_stores", std::vector<std::string>{});
        std::vector<std::string> roots{"/Volumes/"};
        if (j.contains("shared_roots")) {
            try {
                roots = j.at("shared_roots").get<std::vector<std::string>>();
            } catch (const std::exception &e) {
                spdlog::warn("SKF media hook: invalid shared_roots, using the default: {}", e.what());
            }
        }
        for (auto root : roots) {
            root = fs::path(root).lexically_normal().string();
            if (root.size() < 2 || root.front() != '/') {
                spdlog::warn("SKF media hook: invalid shared root '{}'", root);
                continue;
            }
            if (root.back() != '/')
                root += '/';
            fresh.shared_roots.push_back(std::move(root));
        }
        if (fresh.base_ocio.empty() && fresh.studio_ocio.empty() && fresh.stores.empty() &&
            shows.empty())
            throw std::runtime_error("empty registry");
        transient = true;
        if (!stat_of(path, &st) || fresh.identity != file_identity(st))
            throw std::runtime_error("registry changed during load");
        entry.retry = {};
        spdlog::info("SKF media hook: config {} ({} shows)", path, fresh.shows.size());
    } catch (const std::exception &e) {
        entry.failed = identity;
        entry.retry = transient ? Clock::now() + std::chrono::seconds(2)
                                : Clock::time_point::max();
        spdlog::warn("SKF media hook: cannot read {}: {}", path, e.what());
        return entry.good;
    }
    entry.good = std::move(fresh_ptr);
    return entry.good;
}

std::string local_store(const Config &config) {
    if (const char *seat = std::getenv("SKF_LOCALISE_STORE"); seat && *seat) {
        std::error_code ec;
        fs::path root(seat);
        if (root.is_absolute() && root != root.root_path() && fs::is_directory(root, ec))
            return root.string();
        return {};
    }
    for (const auto &root : config.stores) {
        std::error_code ec;
        if (fs::path(root).is_absolute() && fs::path(root) != fs::path(root).root_path() &&
            fs::is_directory(root, ec))
            return root;
    }
    return {};
}

// The returned pointer lives as long as the caller's snapshot `c`.
const ShowRule *show_for(const Config &c, const std::string &basename, std::string *shot) {
    for (const auto &r : c.shows) {
        std::smatch m;
        if (std::regex_search(basename, m, r.shot_re) && m.position(0) == 0) {
            if (shot)
                *shot = m.str(0);
            return &r;
        }
    }
    return nullptr;
}

std::string lower_ext(const std::string &path) {
    std::string e = fs::path(path).extension().string();
    std::transform(e.begin(), e.end(), e.begin(), [](unsigned char c) {
        return static_cast<char>(c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c);
    });
    return e;
}

bool has(const std::vector<std::string> &v, const std::string &s) {
    return std::find(v.begin(), v.end(), s) != v.end();
}

using Profile = std::pair<unsigned, unsigned>;

Profile host_profile() {
    Profile version{2, 2};
    const char *s = std::getenv("SKF_OCIO_MAX_PROFILE");
    if (!s || !*s)
        return version;
    const char *end = s + std::strlen(s);
    const auto major = std::from_chars(s, end, version.first);
    if (major.ec == std::errc{} && major.ptr == end)
        return {version.first, 0};
    if (major.ec == std::errc{} && *major.ptr == '.') {
        const auto minor = std::from_chars(major.ptr + 1, end, version.second);
        if (minor.ec == std::errc{} && minor.ptr == end)
            return version;
    }
    return {2, 2};
}

bool compatible_config(const std::string &name, Profile limit) {
    namespace OCIO = OCIO_NAMESPACE;
    if (name.empty())
        return false;
    try {
        const auto path = forward_remap_file_path(name);
        OCIO::ConstConfigRcPtr cfg;
        if (name == "__raw__")
            cfg = OCIO::Config::CreateRaw();
        else if (name == "__current__")
            cfg = OCIO::GetCurrentConfig();
#if OCIO_VERSION_HEX >= 0x02020100
        else if (!fs::exists(path))
            cfg = OCIO::Config::CreateFromBuiltinConfig(path.c_str());
#endif
        else {
            struct stat st;
            if (!stat_of(path, &st) || !S_ISREG(st.st_mode))
                return false;
            const auto id = file_identity(st);
            static thread_local std::map<std::string, std::pair<FileIdentity, Profile>> cache;
            const auto it = cache.find(path);
            if (it != cache.end() && it->second.first == id)
                return it->second.second <= limit;
            cfg = OCIO::Config::CreateFromFile(path.c_str());
            const Profile version{cfg->getMajorVersion(), cfg->getMinorVersion()};
            if (cache.size() >= 64)
                cache.clear();
            cache[path] = {id, version};
            return version <= limit;
        }
        return Profile{cfg->getMajorVersion(), cfg->getMinorVersion()} <= limit;
    } catch (const std::exception &) {
        return false;
    }
}

std::string ocio_config_for(const Config &c, const ShowRule *show) {
    const Profile limit = host_profile();
    if (show) {
        const bool prefer_comp = limit >= Profile{2, 4};
        for (const auto *candidate : {&show->ocio_review,
                                      prefer_comp ? &show->ocio_comp : &show->ocio_encode,
                                      prefer_comp ? &show->ocio_encode : &show->ocio_comp})
            if (compatible_config(*candidate, limit))
                return *candidate;
    }
    for (const auto *candidate : {&c.studio_ocio, &c.base_ocio})
        if (compatible_config(*candidate, limit))
            return *candidate;
    return {};
}

// First match of `re` (its group 1) in any string value of the metadata.
// Searched per value, never over metadata.dump(): libstdc++ <regex> recurses
// per character and can overflow the stack on a long input, so values
// longer than kMaxValue (blobs, embedded XML) are skipped.
bool find_in_strings(const nlohmann::json &j, const std::regex &re, std::string *out, int depth = 0) {
    constexpr size_t kMaxValue = 1024;
    if (depth > 16)
        return false;
    if (j.is_string()) {
        const auto &v = j.get_ref<const std::string &>();
        std::smatch m;
        if (v.size() <= kMaxValue && std::regex_search(v, m, re) && m.size() > 1) {
            *out = m.str(1);
            return true;
        }
        return false;
    }
    if (j.is_object() || j.is_array())
        for (const auto &v : j)
            if (find_in_strings(v, re, out, depth + 1))
                return true;
    return false;
}

struct CopyFile {
    std::string local, source;
    struct stat copy{}, original{};
};

// Size and modification time, as the localiser preserves them. Reading both
// files in full would pull every copied file from the NAS at each launch.
bool same_file(const CopyFile &file, double tolerance) {
    const auto seconds = [](const struct stat &st) {
#ifdef __APPLE__
        const auto modified = st.st_mtimespec;
#else
        const auto modified = st.st_mtim;
#endif
        return double(modified.tv_sec) + double(modified.tv_nsec) * 1e-9;
    };
    return S_ISREG(file.original.st_mode) && file.copy.st_size == file.original.st_size &&
           std::fabs(seconds(file.copy) - seconds(file.original)) <= tolerance;
}

bool unchanged(const CopyFile &file) {
    struct stat after;
    return stat_of(file.local, &after) && file_identity(after) == file_identity(file.copy) &&
           stat_of(file.source, &after) && file_identity(after) == file_identity(file.original);
}

caf::uri local_copy(const MediaReference &mr, bool verify) {
    const auto snap = config();
    if (!snap)
        return {};
    const auto store = local_store(*snap);
    if (store.empty())
        return {};
    const auto path = uri_to_posix_path(mr.uri(), false);
    const auto inside_store = [&](const std::string &root) {
        auto relative = fs::path(path).lexically_relative(root);
        return !relative.empty() && *relative.begin() != "..";
    };
    if (mr.uri().scheme() != "file" || inside_store(store) ||
        std::any_of(snap->stores.begin(), snap->stores.end(), inside_store))
        return {};
    if (std::none_of(snap->shared_roots.begin(), snap->shared_roots.end(),
                     [&](const std::string &root) { return path.rfind(root, 0) == 0; })) {
        static std::once_flag logged;
        std::call_once(logged, [&] {
            spdlog::info("SKF media hook: no local copy for {}: outside the shared roots", path);
        });
        return {};
    }
    auto mapped = [&](const std::string &nas) {
        return (fs::path(store) / ("_" + nas.substr(1))).string();
    };
    std::vector<CopyFile> files;
    auto preflight = [&](const std::string &nas) {
        auto &file = files.emplace_back();
        file.local = mapped(nas);
        file.source = nas;
        return stat_of(file.local, &file.copy) && S_ISREG(file.copy.st_mode);
    };
    if (mr.container()) {
        if (!preflight(path))
            return {};
    } else {
        if (mr.frame_list().empty())
            return {};
        for (const auto &group : mr.frame_list().frame_groups()) {
            for (size_t i = 0; i < group.count(); ++i) {
                const auto uri = mr.uri_from_frame(group.frame(i));
                if (!uri || !preflight(uri_to_posix_path(*uri, false)))
                    return {};
            }
        }
    }
    if (!verify)
        return posix_path_to_uri(mapped(path));
    for (auto &file : files) {
        file.source = forward_remap_file_path(file.source);
        if (!stat_of(file.source, &file.original) || !same_file(file, snap->mtime_tolerance))
            return {};
    }
    if (!std::all_of(files.begin(), files.end(), unchanged))
        return {};
    return posix_path_to_uri(mapped(path));
}

class CopyVerifier : public caf::event_based_actor {
  public:
    explicit CopyVerifier(caf::actor_config &cfg) : caf::event_based_actor(cfg) {}

    caf::behavior make_behavior() override {
        return {[](gather_media_sources_atom, const MediaReference &ref, bool verify) {
            return local_copy(ref, verify);
        }};
    }
};

} // namespace

class SKFMediaHook : public MediaHook {
  public:
    SKFMediaHook() : MediaHook("SKF") {}
    ~SKFMediaHook() override = default;

    utility::JsonStore modify_metadata(
        const utility::MediaReference &mr, const utility::JsonStore &metadata) override {
        const ConfigPtr snap = config();
        if (!snap)
            return {};
        int frame = 0;
        auto uri = mr.uri();
        if (!mr.container()) {
            auto first = mr.uri(0, frame);
            if (!first && !mr.frame_list().empty())
                first = mr.uri_from_frame(mr.frame_list().start());
            if (first)
                uri = *first;
        }
        const std::string path = uri_to_posix_path(uri, false);
        const std::string basename = fs::path(path).filename().string();
        const Config &c = *snap;
        utility::JsonStore result = metadata;
        std::string shot;
        const ShowRule *show  = show_for(c, basename, &shot);
        if (show) {
            result["metadata"]["external"]["SKF"]["show"] = show->code;
            result["metadata"]["external"]["SKF"]["shot"] = shot;
        }
        const std::string cfg = ocio_config_for(c, show);
        const std::string ext = lower_ext(path);

        if (cfg.empty())
            return result == metadata ? utility::JsonStore{} : result;
        auto &block = result["colour_pipeline"];
        if (!block.is_object())
            block = nlohmann::json::object();
        const bool display_referred = has(c.movie_exts, ext) || has(c.still_exts, ext);
        const auto previous_ext = lower_ext(block.value("path", std::string{}));
        const bool legacy_raw = !block.contains("override_view_is_automatic") &&
            !block.contains("automatic_view") &&
            block.value("override_view", std::string{}) == "Raw" &&
            block.value("input_colorspace", std::string{}) == "Raw:Utility - Raw:raw" &&
            (has(c.movie_exts, previous_ext) || has(c.still_exts, previous_ext));
        if (legacy_raw)
            block["override_view_is_automatic"] = true;
        block.erase("working_space");
        block.erase("automatic_view");
        block["ocio_config"] = cfg;
        block["path"]        = path;
        if (show) {
            auto &context = block["ocio_context"];
            if (!context.is_object())
                context = nlohmann::json::object();
            context["SHOT"] = shot;
            context["SHOW"] = show->code;
        } else if (block.contains("ocio_context") && block["ocio_context"].is_object()) {
            block["ocio_context"].erase("SHOT");
            block["ocio_context"].erase("SHOW");
        }
        if (display_referred) {
            // display-referred refs/stills: pass straight through
            block["automatic_view"] = "Raw";
            block["input_colorspace"] = "Raw:Utility - Raw:raw";
        } else {
            block["working_space"] = "scene_linear";
            // The show's plate space (ACEScg for some shows, every other show and
            // unmatched media the studio default ACES2065-1); ACEScg only when
            // the JSON predates both keys.
            const std::string &exr_in = show && !show->exr_input.empty() ? show->exr_input
                                                                         : c.default_exr_input;
            block["input_colorspace"] =
                !exr_in.empty() ? exr_in : std::string("ACEScg:ACES - ACEScg:scene_linear");
            // Config default views can be Raw (a show's ACES 2.0: display OCN; the
            // stock studio config: every display) -- stamp a view.
            std::string view;
            if (cfg == c.studio_ocio && !c.studio_ocio.empty()) {
                view = c.studio_view;
            } else if (show && (cfg == show->ocio_review || cfg == show->ocio_encode ||
                                cfg == show->ocio_comp)) {
                const bool review = cfg == show->ocio_review || show->ocio_review.empty();
                view = review && !show->review_view.empty() ? show->review_view : show->ocio_view;
                if (show->has_view_re)
                    find_in_strings(metadata, show->view_re, &view);
            }
            if (!view.empty())
                block["automatic_view"] = view;
        }
        return result == metadata ? utility::JsonStore{} : result;
    }

    caf::message_handler message_handler() override {
        return caf::message_handler{
            [this](gather_media_sources_atom atom, const MediaReference &active, bool verify) {
                auto *actor = caf::actor_cast<caf::event_based_actor *>(self());
                if (!verifier_) {
                    verifier_ = actor->spawn<CopyVerifier, caf::detached>();
                    actor->link_to(verifier_);
                }
                return actor->mail(atom, active, verify).delegate(verifier_);
            }}.or_else(MediaHook::message_handler());
    }

  private:
    caf::actor verifier_;
};

extern "C" {
plugin_manager::PluginFactoryCollection *plugin_factory_collection_ptr() {
    return new plugin_manager::PluginFactoryCollection(
        std::vector<std::shared_ptr<plugin_manager::PluginFactory>>(
            {std::make_shared<MediaHookPlugin<MediaHookActor<SKFMediaHook>>>(
                Uuid("7b1c0d2e-5a4f-4c3b-9e8d-0f1a2b3c4d5e"),
                "SKF",
                "Soup Kitchen Films",
                "Per-show OCIO colour + shared SSD localise source",
                semver::version("1.0.0"))}));
}
}
