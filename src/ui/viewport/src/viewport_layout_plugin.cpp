// SPDX-License-Identifier: Apache-2.0
#include <caf/all.hpp>
#include <caf/actor_registry.hpp>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>

#include "xstudio/ui/viewport/viewport_layout_plugin.hpp"
#include "xstudio/ui/viewport/viewport_renderer_base.hpp"
#include "xstudio/utility/string_helpers.hpp"
#include "xstudio/utility/helpers.hpp"
#include "xstudio/utility/logging.hpp"

using namespace xstudio;
using namespace xstudio::utility;
using namespace xstudio::ui::viewport;

ViewportLayoutPlugin::ViewportLayoutPlugin(
    caf::actor_config &cfg, const utility::JsonStore &init_settings)
    : plugin::StandardPlugin(
          cfg, init_settings.value("name", "ViewportLayoutPlugin"), init_settings),
      is_python_plugin_(init_settings.value("is_python", false)) {
    init();
}

void ViewportLayoutPlugin::init() {

    handler_ = {
        [=](utility::get_event_group_atom) -> caf::actor {
            if (!event_group_) {
                event_group_ = spawn<broadcast::BroadcastActor>(this);
                link_to(event_group_);
            }
            return event_group_;
        },
        [=](broadcast::join_broadcast_atom, caf::actor joiner) {
            return mail(broadcast::join_broadcast_atom_v, joiner).delegate(event_group_);
        },
        [=](broadcast::leave_broadcast_atom, caf::actor joiner) {
            return mail(broadcast::leave_broadcast_atom_v, joiner).delegate(event_group_);
        },
        [=](viewport_renderer_atom,
            const std::string window_id,
            const utility::JsonStore &prefs) -> ViewportRendererPtr {
            return ViewportRendererPtr(make_renderer(window_id, prefs));
        },
        [=](viewport_layout_atom,
            const std::string &layout_mode,
            const JsonStore &python_plugin_layout) {
            // this comes in from Python - we can't get exchange size_t between
            // C++ and python, PyBind and caf get their knickers in a twist trying
            // to infer the integer type, so the hash is stringified at both
            // ends.
            try {

                size_t hash;
                auto h = python_plugin_layout.at("hash").get<std::string>();
                const auto end = h.data() + h.size();
                const auto parsed = std::from_chars(h.data(), end, hash);
                if (parsed.ec != std::errc() || parsed.ptr != end)
                    throw std::runtime_error("Invalid layout hash");
                std::ignore =
                    mail(viewport_layout_atom_v, layout_mode, python_plugin_layout, hash)
                        .delegate(caf::actor_cast<caf::actor>(this));

            } catch (std::exception &e) {
                spdlog::warn("{} {}", __PRETTY_FUNCTION__, e.what());
                for (auto it = pending_responses_.begin(); it != pending_responses_.end();) {
                    if (it->first.first != layout_mode) {
                        ++it;
                        continue;
                    }
                    for (auto &rp : it->second.responses)
                        rp.deliver(it->second.fallback);
                    it = pending_responses_.erase(it);
                }
            }
        },
        [=](viewport_layout_atom,
            const std::string &layout_mode,
            const JsonStore &python_plugin_layout,
            size_t hash) {
            auto p = pending_responses_.find({layout_mode, hash});
            if (p == pending_responses_.end())
                return;
            auto layout_data = python_layout_data_to_ours(
                python_plugin_layout, p->second.fallback->image_transforms_.size());
            if (layout_data)
                layouts_cache_[layout_mode][hash] = layout_data;
            else
                layout_data = p->second.fallback;
            for (auto &rp : p->second.responses)
                rp.deliver(layout_data);
            pending_responses_.erase(p);
        },
        [=](viewport_layout_atom,
            const std::string &layout_mode,
            const media_reader::ImageBufDisplaySetPtr &image_set)
            -> result<media_reader::ImageSetLayoutDataPtr> {
            auto rp = make_response_promise<media_reader::ImageSetLayoutDataPtr>();
            auto p  = layouts_cache_[layout_mode].find(image_set->images_layout_hash());
            if (p == layouts_cache_[layout_mode].end()) {
                __do_layout(layout_mode, image_set, rp);
            } else {
                rp.deliver(p->second);
            }
            return rp;
        },
        [=](viewport_layout_atom,
            const std::string &layout_name,
            const float menu_position,
            const xstudio::playhead::AssemblyMode mode,
            const xstudio::playhead::AutoAlignMode auto_align) {
            // used by Python ViewportLayoutPlugin api
            add_layout_mode(layout_name, menu_position, mode, auto_align);
        },
        [=](viewport_layout_atom,
            const std::string &layout_name,
            const utility::Uuid &attr_id) {
            // used by python layout plugin so that an attribute can be
            // made visible in the layou settings controls
            auto attr = get_attribute(attr_id);
            if (attr) {
                add_layout_settings_attribute(attr, layout_name);
            }
        }};

    make_behavior();

    connect_to_ui();

    layouts_manager_ = system().registry().template get<caf::actor>(viewport_layouts_manager);
    gobal_playhead_events_ =
        system().registry().template get<caf::actor>(global_playhead_events_actor);

    anon_mail(
        ui::viewport::viewport_layout_atom_v, caf::actor_cast<caf::actor>(this), Module::name())
        .send(layouts_manager_);
}

void ViewportLayoutPlugin::on_exit() {
    layouts_manager_       = caf::actor();
    gobal_playhead_events_ = caf::actor();
    plugin::StandardPlugin::on_exit();
}

void ViewportLayoutPlugin::do_layout(
    const std::string &layout_mode,
    const media_reader::ImageBufDisplaySetPtr &image_set,
    media_reader::ImageSetLayoutData &layout_data) {
    const int count = image_set->num_onscreen_images();
    layout_data.image_transforms_.resize(count);
    layout_data.layout_aspect_ = 1.0f;
    layout_data.draw_hero_overlays_only_ = false;
    if (count) {
        const int hero = std::clamp(image_set->hero_sub_playhead_index(), 0, count - 1);
        layout_data.image_draw_order_hint_ = {hero};
        const float aspect = image_layout_aspect(image_set->onscreen_image(hero));
        if (std::isfinite(aspect) && aspect > 0.0f)
            layout_data.layout_aspect_ = aspect;
        layout_data.draw_hero_overlays_only_ = hero == image_set->hero_sub_playhead_index();
    }
}

void ViewportLayoutPlugin::__do_layout(
    const std::string &layout_mode,
    const media_reader::ImageBufDisplaySetPtr &image_set,
    caf::typed_response_promise<media_reader::ImageSetLayoutDataPtr> rp) {

    // if we have an event_group_ actor, this means there is a Python
    // plugin for doing viewport layouts. We send a message to the event_group_
    // which calls the do_layout' function of
    if (is_python_plugin_ && event_group_) {
        // We need python side to receive the hash for the image layout inputs (image sizes and
        // pixel aspects) but the hash is size_t which we can't interchange directly with python
        // as it handles integers differently, so we stringify the hash. Python plugin then
        // sends back the layout data with the hash as a string which we need to decode to
        // size_t again.
        auto &pending = pending_responses_[{layout_mode, image_set->images_layout_hash()}];
        pending.responses.push_back(rp);
        if (!pending.fallback) {
            auto fallback = std::make_shared<media_reader::ImageSetLayoutData>();
            ViewportLayoutPlugin::do_layout(layout_mode, image_set, *fallback);
            fallback->compute_hash();
            pending.fallback = fallback;
        }
        mail(
            viewport_layout_atom_v,
            layout_mode,
            image_set->as_json(),
            fmt::format("{}", image_set->images_layout_hash()))
            .send(event_group_);
        return;
    }

    auto layout_data = new media_reader::ImageSetLayoutData;

    // this will callback to the plugins' implementation (or our default
    // implementation) above.
    do_layout(layout_mode, image_set, *layout_data);
    auto r = media_reader::ImageSetLayoutDataPtr(layout_data);
    layout_data->compute_hash();
    rp.deliver(r);
    layouts_cache_[layout_mode][image_set->images_layout_hash()] = r;
}

/*void HUDPluginBase::hud_element_qml(
    const std::string qml_code, const HUDElementPosition position) {

    hud_data_->set_role_data(module::Attribute::QmlCode, qml_code);

    if (position == FullScreen) {
        hud_data_->expose_in_ui_attrs_group("hud_elements_fullscreen");
        return;
    } else if (!hud_item_position_) {
        // add settings attribute for the position of the HUD element
        hud_item_position_ = add_string_choice_attribute(
            "Position On Screen",
            "Position On Screen",
            position_names_[position],
            utility::map_value_to_vec(position_names_));
        add_hud_settings_attribute(hud_item_position_);
        hud_item_position_->set_preference_path(
            fmt::format("/plugin/{}/hud_item_position", plugin_underscore_name_));
    }

    if (hud_item_position_) {
        attribute_changed(hud_item_position_->uuid(), module::Attribute::Value);
    }
}*/

media_reader::ImageSetLayoutDataPtr
ViewportLayoutPlugin::python_layout_data_to_ours(
    const utility::JsonStore &python_data, size_t image_count) const {
    auto result = std::make_shared<media_reader::ImageSetLayoutData>();
    try {
        const auto number = [](const nlohmann::json &value) {
            if (!value.is_number())
                throw std::runtime_error("Expected a numeric layout value");
            return value.get<float>();
        };
        result->layout_aspect_ = number(python_data.at("layout_aspect_ratio"));
        if (!std::isfinite(result->layout_aspect_) || result->layout_aspect_ <= 0.0f)
            throw std::runtime_error("Invalid layout aspect ratio");

        if (python_data.contains("draw_hero_overlays_only")) {
            result->draw_hero_overlays_only_ =
                python_data["draw_hero_overlays_only"].get<bool>();
        } else {
            result->draw_hero_overlays_only_ = false;
        }

        if (python_data.contains("image_draw_order")) {
            if (python_data["image_draw_order"].is_array()) {
                for (const auto &v : python_data["image_draw_order"]) {
                    if (!v.is_number_integer() || v < 0 || v >= image_count)
                        throw std::runtime_error("Invalid image draw index");
                    result->image_draw_order_hint_.push_back(v.get<int>());
                }
            } else {
                throw std::runtime_error("image_draw_order entry must be an array");
            }
        } else {
            throw std::runtime_error("expected image_draw_order entry");
        }

        if (python_data.contains("transforms")) {
            if (python_data["transforms"].is_array() &&
                python_data["transforms"].size() == image_count) {
                for (const auto &v : python_data["transforms"]) {
                    if (v.is_array() && v.size() == 16) {
                        // SKF 0019: full row-major 4x4 from python
                        Imath::M44f m;
                        for (int r = 0; r < 4; ++r)
                            for (int c = 0; c < 4; ++c)
                                m[r][c] = number(v[r * 4 + c]);
                        result->image_transforms_.push_back(m);
                    } else if (v.is_array() && v.size() == 7) {
                        // SKF 0019: (tx, ty, sx, sy, rotate_degrees, flipH, flipV) —
                        // everything a conform reposition needs: scale/flip, then
                        // rotate, then translate (in normalised image space)
                        const float tx = number(v[0]), ty = number(v[1]);
                        const float sx = number(v[2]), sy = number(v[3]);
                        const float rot = number(v[4]) * 3.14159265358979f / 180.0f;
                        const float fh = v[5].get<bool>() ? -1.0f : 1.0f;
                        const float fv = v[6].get<bool>() ? -1.0f : 1.0f;
                        Imath::M44f m;
                        m.translate(Imath::V3f(tx, ty, 0.0f));
                        m.rotate(Imath::V3f(0.0f, 0.0f, rot));
                        m.scale(Imath::V3f(sx * fh, sy * fv, 1.0f));
                        result->image_transforms_.push_back(m);
                    } else if (v.is_array() && v.size() == 3) {
                        float tx = number(v[0]);
                        float ty = number(v[1]);
                        float s  = number(v[2]);
                        Imath::M44f m;
                        m.translate(Imath::V3f(tx, ty, 0.0f));
                        m.scale(Imath::V3f(s, s, 1.0f));
                        result->image_transforms_.push_back(m);
                    } else {
                        throw std::runtime_error(
                            "Expected a transform with 3, 7 or 16 elements.");
                    }
                    const auto &matrix = result->image_transforms_.back();
                    for (const auto &row : matrix.x)
                        for (float element : row)
                            if (!std::isfinite(element))
                                throw std::runtime_error("Invalid transform value");
                }
            } else {
                throw std::runtime_error("Expected one transform per image");
            }
        } else {
            throw std::runtime_error("expected transforms entry");
        }

    } catch (std::exception &e) {
        spdlog::warn("{} {}", __PRETTY_FUNCTION__, e.what());
        return {};
    }

    result->compute_hash();
    return result;
}

void ViewportLayoutPlugin::add_layout_settings_attribute(
    module::Attribute *attr, const std::string &layout_name) {
    attr->expose_in_ui_attrs_group(layout_name + " Settings");
    // this means the 'settings' button WILL be visible!
    layouts_with_settings_.insert(layout_name);
    for (auto &p : layout_names_) {
        if (p.second->value() == layout_name) {
            p.second->set_role_data(module::Attribute::UserData, true);
        }
    }
}

void ViewportLayoutPlugin::add_viewport_layout_qml_overlay(
    const std::string &layout_name, const std::string &qml_code) {

    auto attr = add_boolean_attribute(layout_name, layout_name, true);
    attr->set_role_data(module::Attribute::QmlCode, qml_code);
    attr->expose_in_ui_attrs_group("viewport_overlay_plugins");
}


void ViewportLayoutPlugin::add_layout_mode(
    const std::string &name,
    const float menu_position,
    const playhead::AssemblyMode mode,
    const playhead::AutoAlignMode default_auto_align) {

    mail(
        viewport_layout_atom_v,
        caf::actor_cast<caf::actor>(this),
        name,
        mode,
        default_auto_align)
        .request(layouts_manager_, infinite)
        .then(
            [=](bool accepted) {
                if (accepted) {
                    auto layout_toggle = add_string_attribute(name, name, "");
                    layout_toggle->expose_in_ui_attrs_group("viewport_layouts");
                    layout_toggle->set_role_data(
                        module::Attribute::ToolbarPosition, menu_position);
                    layout_names_[layout_toggle->uuid()] = layout_toggle;
                    if (layouts_with_settings_.find(name) != layouts_with_settings_.end()) {
                        layout_toggle->set_role_data(module::Attribute::UserData, true);
                    } else {
                        layout_toggle->set_role_data(module::Attribute::UserData, false);
                    }
                }
            },
            [=](caf::error &err) {
                log_caf_error(err);
            });
}

void ViewportLayoutPlugin::attribute_changed(
    const utility::Uuid &attribute_uuid, const int role) {
    // this forces re-computation of the layout geometry
    layouts_cache_.clear();
    // now force viewports to redraw
    anon_mail(playhead::redraw_viewport_atom_v).send(gobal_playhead_events_);
    // anon_mail(playhead::redraw_viewport_atom_v).send(gobal_playhead_events_);

    StandardPlugin::attribute_changed(attribute_uuid, role);
}

ViewportLayoutManager::ViewportLayoutManager(caf::actor_config &cfg)
    : caf::event_based_actor(cfg) {
    spdlog::debug("Created ViewportLayoutManager");
    print_on_exit(this, "ViewportLayoutManager");

    system().registry().put(viewport_layouts_manager, this);
    event_group_ = spawn<broadcast::BroadcastActor>(this);
    link_to(event_group_);

    behavior_ = {

        [=](broadcast::broadcast_down_atom, const caf::actor_addr &) {},
        [=](utility::get_event_group_atom) -> caf::actor { return event_group_; },
        [=](broadcast::join_broadcast_atom, caf::actor joiner) {
            return mail(broadcast::join_broadcast_atom_v, joiner).delegate(event_group_);
        },
        [=](broadcast::leave_broadcast_atom, caf::actor joiner) {
            return mail(broadcast::leave_broadcast_atom_v, joiner).delegate(event_group_);
        },
        [=](ui::viewport::viewport_layout_atom,
            caf::actor layout_actor,
            const std::string &name) {
            // this message is sent by instances of ViewportLayoutPlugin
            // on construction
            viewport_layout_plugins_[name] = layout_actor;
            link_to(layout_actor);
        },
        [=](ui::viewport::viewport_layout_atom,
            caf::actor layout_actor,
            const std::string &layout_name,
            const playhead::AssemblyMode mode,
            const playhead::AutoAlignMode default_align_mode) -> result<bool> {
            // Here a layout actor is registering a layout with us
            if (viewport_layouts_.contains(layout_name)) {
                return make_error(
                    xstudio_error::error,
                    fmt::format(
                        "A viewport layout name \"{}\" is already registered.", layout_name));
            }
            viewport_layouts_[layout_name] =
                std::make_pair(layout_actor, std::make_pair(default_align_mode, mode));
            return true;
        },
        [=](viewport_layout_atom,
            const std::string &layout_name,
            const bool /*shared_instance*/,
            const std::string /*viewport_name*/) -> result<caf::actor> {
            if (not viewport_layouts_.contains(layout_name)) {
                return make_error(
                    xstudio_error::error,
                    fmt::format(
                        "Requested viewport layout named \"{}\" which is not registered.",
                        layout_name));
            }
            return viewport_layouts_[layout_name].first;
        },
        [=](playhead::compare_mode_atom, const std::string &layout_name)
            -> result<
                std::pair<xstudio::playhead::AutoAlignMode, xstudio::playhead::AssemblyMode>> {
            if (not viewport_layouts_.contains(layout_name)) {
                return make_error(
                    xstudio_error::error,
                    fmt::format(
                        "Requested viewport layout named \"{}\" which is not registered.",
                        layout_name));
            }
            return viewport_layouts_[layout_name].second;
        }};

    spawn_plugins();
}

// ViewportLayoutManager::~ViewportLayoutManager() {}

void ViewportLayoutManager::on_exit() {
    system().registry().erase(viewport_layouts_manager);
    viewport_layouts_.clear();
    caf::event_based_actor::on_exit();
}

void ViewportLayoutManager::spawn_plugins() {

    // get the plugin manager
    auto pm = system().registry().template get<caf::actor>(plugin_manager_registry);

    const auto ptype =
        plugin_manager::PluginType(plugin_manager::PluginFlags::PF_VIEWPORT_RENDERER);

    // SPAWN C++ PLUGINS (Python plugins are loaded in python startup script)

    // get details of viewport layout plugins
    mail(utility::detail_atom_v, ptype)
        .request(pm, infinite)
        .then(

            [=](const std::vector<plugin_manager::PluginDetail> &renderer_plugin_details) {
                // loop over plugin details
                for (const auto &pd : renderer_plugin_details) {

                    // instance the plugin. Each plugin automatically registeres
                    // itself with this class on construction (see above)
                    utility::JsonStore j;
                    j["name"]             = pd.name_;
                    j["is_python_plugin"] = false;
                    mail(plugin_manager::spawn_plugin_atom_v, pd.uuid_, j)
                        .request(pm, infinite)
                        .then(
                            [=](caf::actor) {},
                            [=](caf::error &err) {
                                log_caf_error(err);
                            });
                }
            },
            [=](caf::error &err) {
                log_caf_error(err);
            });
}