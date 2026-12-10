#include "MainWindow.h"
#include "Output/ControlActions.h"
#include "Output/TargetContextWatcher.h"
#include "dasher.h"
#include "i18n.h"
#include <cairomm/fontface.h>
#include <gdkmm/display.h>
#include <gdkmm/monitor.h>
#include <gdkmm/texture.h>
#include <giomm/listmodel.h>
#include <pangomm/fontdescription.h>
#include <glibmm/main.h>
#include <gtkmm/gestureclick.h>
#include <algorithm>
#include <cmath>
#include <optional>
#include <glibmm/markup.h>
#include <cstdio>
#include <memory>

// Clause-6 watcher owns DBus listeners; heap + lazy so shutdown order is
// explicit and off-X11 builds pay nothing.
static TargetContextWatcher s_target_watcher;
TargetContextWatcher& MainWindow::target_watcher() {
    return s_target_watcher;
}

// RFC 0019 helper — normalise for COMPARISON only: the engine emits CRLF
// newlines, GtkTextView holds LF. Stripping \r from both sides keeps the
// pane-vs-engine equality test (origin discrimination) stable; seeds send
// the pane's text as-is.
static std::string editor_cmp_text(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s)
        if (c != '\r') out.push_back(c);
    return out;
}

// RFC 0019 (the editor contract): the output TextView is editable and its
// user edits are synchronised with the engine.GtkTextBuffer offsets count
// CODEPOINTS; the engine counts UTF-8 BYTES — every offset crossing that
// boundary goes through DasherBridge::byte_offset_from_codepoints.
// IME note: GTK preedit lives in the IM context, not the buffer — insert
// signals fire on COMMIT, so composition deferral (clause 2) is native.
void MainWindow::wire_editor_sync() {
    auto buffer = m_text_view.get_buffer();

    // Clause 2 — user edits seed the engine. Immediate, no debounce: engine
    // pushes arrive on every output change (the OnBufferChange connect in
    // the constructor), so a debounced edit would be clobbered before the
    // timer fired. Equality
    // with the engine buffer means an engine push landing (nothing to seed);
    // a difference is a user edit (same trade as Dasher-Windows#56). A failed
    // seed is surfaced, not swallowed — the pane and engine then diverge until
    // the next successful seed, and the user should know why predictions
    // stopped following (issue #85 data-loss class).
    buffer->signal_changed().connect([this, buffer]() {
        if (m_suppress_editor_sync) return;
        auto bridge = m_canvas.bridge;
        if (!bridge) return;
        const std::string pane = buffer->get_text();
        if (editor_cmp_text(pane) == editor_cmp_text(bridge->get_output_text())) return;
        const int caret_chars = buffer->property_cursor_position().get_value();
        const int caret_bytes = DasherBridge::byte_offset_from_codepoints(pane, caret_chars);
        if (caret_bytes < 0) {
            m_message_overlay.show_message(_("Could not sync your edit with the engine — it may be overwritten"));
        } else {
            // The seed's event-2 echo lands synchronously inside this call;
            // flag it so speak-on-space doesn't fire for our own seed (loop-3).
            m_seed_push_in_flight = true;
            const int rc = bridge->seed_buffer(pane, caret_bytes);
            m_seed_push_in_flight = false;
            if (rc != 0)
                m_message_overlay.show_message(_("Could not sync your edit with the engine — it may be overwritten"));
        }
    });

    // Clause 3 — pure caret moves (text already in sync) re-anchor the model:
    // v5's click-a-word-and-the-canvas-follows behaviour. The caret is in PANE
    // coordinates (LF, codepoints); the engine's buffer may still hold CRLF
    // (engine-written newlines / raw file seeds), so the byte offset is
    // MAPPED across the CR difference — a direct pane-bytes conversion would
    // anchor N bytes early per preceding CR (review-loop 2).
    buffer->property_cursor_position().signal_changed().connect([this, buffer]() {
        if (m_suppress_editor_sync) return;
        auto bridge = m_canvas.bridge;
        if (!bridge) return;
        const std::string engine = bridge->get_output_text();
        if (engine.empty()) return;
        const std::string pane = buffer->get_text();
        if (editor_cmp_text(pane) != editor_cmp_text(engine)) return;
        const int caret_chars = buffer->property_cursor_position().get_value();
        const int caret_bytes = DasherBridge::engine_byte_offset(engine, pane, caret_chars);
        if (caret_bytes >= 0 && caret_bytes != bridge->get_offset()) bridge->set_offset(caret_bytes);
    });
}

// ── RFC 0021 control-mode action dispatch (issue #109) ─────────────────────
//
// The engine fires the registered-action callback from inside dasher_frame;
// DasherBridge's trampoline has already marshalled it to a main-loop idle,
// so by the time we get here we are off the engine's stack and may touch
// both the output pane and the engine (a delete re-seeds via the pane's
// changed handler — the same user-edit path typing takes).
void MainWindow::on_control_action(const std::string& name, const DasherBridge::ActionAttributes& attrs) {
    if (!ControlActions::is_control_action(name)) return;

    const auto dist_it = attrs.find("dist");
    const auto fwd_it = attrs.find("forward");
    const std::string dist = dist_it != attrs.end() ? dist_it->second : "";
    const std::string forward = fwd_it != attrs.end() ? fwd_it->second : "";
    const auto parsed = ControlActions::parse(dist, forward);
    if (!parsed) {
        // The engine validates NO attributes for custom actions — a typo'd
        // dist lands here (log and no-op, never crash: the Windows contract).
        g_warning("Dasher: control action '%s' with unknown attributes dist=%s forward=%s — no-op", name.c_str(),
                  dist.c_str(), forward.c_str());
        return;
    }
    const auto [distance, direction] = *parsed;
    ++m_control_action_generation;

    std::string fallback; // telemetry tag when direct mode degraded sentence→paragraph
    if (m_direct_mode_active) {
        // Keyboard mode: native operations in the TARGET via ydotool chords.
        bool sentence_fallback = false;
        const auto plan = ControlActions::direct_plan(name, distance, direction, sentence_fallback);
        if (sentence_fallback) {
            g_message("Dasher: control action %s sentence: no direct-mode chord — paragraph fallback", name.c_str());
            fallback = "paragraph";
        }
        if (plan.empty()) {
            // No viable chord at all: NO-OP safely rather than inject
            // something wrong (currently unreachable — the planner maps
            // every distance — but the contract holds if that ever changes).
            g_warning("Dasher: control action %s dist=%s has no direct-mode chord — no-op", name.c_str(), dist.c_str());
            return;
        }
        for (const auto& chord : plan) {
            if (!m_direct_mode->inject_key_sequence(ControlActions::chord_sequence(chord), name == "delete")) {
                handle_keyboard_mode_failure();
                return;
            }
        }
    } else {
        // Editor mode: measured over the output pane with gtkmm's native
        // TextIter boundary primitives (moves re-anchor the engine via the
        // pane's cursor handler, deletes re-seed via its changed handler —
        // RFC 0019 clauses 3/4, exactly how arrow-key edits and backspaces
        // already sync).
        auto buffer = m_text_view.get_buffer();
        if (name == "select") {
            // A selection change is not a text edit: no seed fires (the
            // text is unchanged), only the cursor-follow re-anchor.
            ControlActions::editor_select(buffer, distance, direction);
        } else if (name == "move") {
            ControlActions::editor_move(buffer, distance, direction);
        } else {
            ControlActions::editor_delete(buffer, distance, direction);
        }
    }

    // Telemetry in the Windows style (RFC 0021 §Telemetry): ui_action with
    // the control_tree surface, granularity as a dist property, and
    // fallback=paragraph when direct mode degraded a sentence so field
    // data never reads sentence-accurate. Opt-in gated inside capture().
    std::map<std::string, std::string> props = {
        {"surface", "control_tree"},
        {"action", name},
        {"dist", ControlActions::distance_name(distance)},
        {"forward", ControlActions::is_forward(direction) ? "yes" : "no"},
    };
    if (!fallback.empty()) props.emplace("fallback", fallback);
    analytics::AnalyticsClient::instance().capture("ui_action", props);
}

MainWindow::MainWindow()
    // Resolve parameter keys by their stable enum names rather than hardcoding
    // numeric indices: Dasher::Parameter values are an internal detail of
    // DasherCore and are renumbered between releases.
    : m_alphabet_chooser(
          m_canvas.bridge->find_parameter_key("SP_ALPHABET_ID"), "Alphabet", m_canvas.bridge,
          m_canvas.bridge->get_parameter_string_values(m_canvas.bridge->find_parameter_key("SP_ALPHABET_ID")),
          "main_ui"),
      m_learning_switch(m_canvas.bridge->find_parameter_key("BP_LM_ADAPTIVE"), "Adaptive learning", m_canvas.bridge,
                        "main_ui") {
    Glib::RefPtr<Gtk::CssProvider> css = Gtk::CssProvider::create();
    // Load the stylesheet from the GResource bundle compiled into the binary
    // (see src/dasher.gresource.xml). Loading from a file path meant the CSS
    // was resolved against the current working directory, so packaged builds
    // (Flatpak/AppImage), whose CWD isn't the source tree, silently fell back
    // to unstyled default GTK. Embedding it removes any CWD/layout dependency.
    css->load_from_resource("/org/alternativeinterface/dasher/UIStyle.css");
    get_style_context()->add_provider_for_display(Gdk::Display::get_default(), css,
                                                  GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);

    set_title(_("Dasher v6"));
    set_default_size(900, 600);

    // Restore the saved normal-mode geometry (issue #74): size + maximized
    // pre-map, position after map (X11 only — under Wayland the compositor
    // places the window and we must not fight it).
    {
        const auto saved = m_ui_settings.window_geometry();
        if (saved.valid) {
            set_default_size(saved.w, saved.h);
            if (saved.maximized) maximize();
            if (saved.has_position) {
                signal_map().connect([this, saved]() {
                    // After map the surface exists; defer one idle so the WM
                    // has finished its own initial placement. The window can
                    // be gone by then (a quit signal right after launch), so
                    // check the alive flag as the other idles do.
                    Glib::signal_idle().connect_once([this, saved, alive = m_ui_alive]() {
                        if (!alive->load()) return;
                        auto clamped = saved;
                        clamp_geometry_to_monitor(clamped);
                        WindowPlacementX11::move_to(*this, clamped.x, clamped.y);
                    });
                });
            }
        }
    }

    set_child(m_main_box);
    m_main_box.append(m_header_bar);
    m_main_box.append(m_pane);
    m_main_box.append(m_footer_bar);

    // GTK4 CSS dropped the 'spacing' property, so the bars' spacing is set
    // here on the internal revealer→box (the same nodes the UIStyle.css
    // 'actionbar > revealer > box' rules target). The old CSS rules were
    // parsed as errors and silently ignored. (The output-pane toolbar is a
    // FlowBox now — issue #110 — and takes its spacing below.)
    m_footer_bar.add_css_class("footer-bar"); // slimmer than the header (#110 r2)
    for (Gtk::ActionBar* bar : {&m_header_bar, &m_footer_bar}) {
        if (auto* revealer = dynamic_cast<Gtk::Revealer*>(bar->get_first_child())) {
            if (auto* box = dynamic_cast<Gtk::Box*>(revealer->get_first_child())) box->set_spacing(12);
        }
    }

    m_message_overlay.set_child(m_canvas);
    m_message_overlay.ConnectToDasher(m_canvas.bridge);

    pack_bar_start(m_header_bar, m_new_button);
    pack_bar_start(m_header_bar, m_open_button);
    pack_bar_start(m_header_bar, m_save_button);
    pack_bar_start(m_header_bar, *Gtk::make_managed<Gtk::Separator>(Gtk::Orientation::VERTICAL));
    pack_bar_start(m_header_bar, m_play_button);
    m_play_button.signal_clicked().connect([this]() {
        // RFC 0001 2026-10-28 amendment: UI-interaction telemetry (opt-in
        // gated inside capture()).
        analytics::AnalyticsClient::instance().capture("ui_action",
                                                       {{"surface", "main_toolbar"},
                                                        {"action", "game_mode"},
                                                        {"state", m_canvas.bridge->game_mode_active() ? "off" : "on"}});
        // Game mode toggle (Windows/Apple parity): enter starts the training
        // target from the engine's game-mode data; leave returns to normal.
        if (m_canvas.bridge->game_mode_active()) {
            m_canvas.bridge->leave_game_mode();
            m_play_button.set_label(_("Game"));
            m_game_target_label.set_visible(false);
        } else {
            const int rc = m_canvas.bridge->enter_game_mode();
            if (rc == 0) {
                m_play_button.set_label(_("Leave game mode"));
                update_game_target();
            } else {
                m_message_overlay.show_message(
                    "No game text available. Add a training/gamemode file to your Dasher data directory.");
            }
        }
    });
    // Layout menu replaces the bare Keyboard toggle (Apple layoutPickerMenu /
    // Windows BtnMode): Right / Left / Bottom / Top / Keyboard.
    m_layout_menu->append(_("Right side"), "layout.right");
    m_layout_menu->append(_("Left side"), "layout.left");
    m_layout_menu->append(_("Bottom"), "layout.bottom");
    m_layout_menu->append(_("Top"), "layout.top");
    m_layout_menu->append(_("_Keyboard"), "layout.keyboard");
    m_layout_button.set_menu_model(m_layout_menu);
    {
        auto* box = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 4);
        auto icon = Gtk::IconPaintable::create(
            Gio::File::create_for_uri("resource:///org/alternativeinterface/dasher/icons/panel-right.svg"), 24,
            get_scale_factor());
        auto* image = Gtk::make_managed<Gtk::Image>();
        image->property_paintable() = icon;
        image->set_pixel_size(18);
        box->append(*image);
        m_layout_label.set_valign(Gtk::Align::CENTER);
        box->append(m_layout_label);
        m_layout_button.set_child(*box);
        m_layout_button.set_tooltip_text(_("Pane position and direct-entry mode"));
    }
    pack_bar_start(m_header_bar, m_layout_button);
    {
        auto layout = Gio::SimpleActionGroup::create();
        auto activate = [this](const Glib::ustring& name) {
            if (name == "right")
                set_pane_layout(PaneLayout::Right);
            else if (name == "left")
                set_pane_layout(PaneLayout::Left);
            else if (name == "bottom")
                set_pane_layout(PaneLayout::Bottom);
            else if (name == "top")
                set_pane_layout(PaneLayout::Top);
            else
                set_pane_layout(PaneLayout::Keyboard);
        };
        for (const char* n : {"right", "left", "bottom", "top", "keyboard"}) {
            auto action = Gio::SimpleAction::create(n);
            action->signal_activate().connect([activate, n](const Glib::VariantBase&) { activate(n); });
            layout->add_action(action);
        }
        insert_action_group("layout", layout);
    }
    pack_bar_start(m_header_bar, *Gtk::make_managed<Gtk::Separator>(Gtk::Orientation::VERTICAL));
    pack_bar_start(m_header_bar, m_pref_button);
    m_header_bar.add_css_class("topbar");

    // The footer dropdowns are constructed before the engine realises, so
    // their initial model is empty and they render blank. The canvas emits
    // OnEngineReady once set_screen_size() has returned — after realisation —
    // which is the first point the alphabet/palette lists actually exist.
    m_canvas.OnEngineReady.connect([this]() {
        m_alphabet_chooser.update_from_bridge();
        update_speed_display();
        m_learning_switch.update_from_bridge();
    });
    m_pref_button.signal_clicked().connect([this]() {
        analytics::AnalyticsClient::instance().capture("ui_action",
                                                       {{"surface", "main_toolbar"}, {"action", "settings"}});
        // present() brings the window forward AND focuses it, where
        // set_visible(true) alone is a no-op if it's already visible behind.
        preferences_window().present();
    });

    m_new_button.signal_clicked().connect([this]() {
        analytics::AnalyticsClient::instance().capture("ui_action", {{"surface", "main_toolbar"}, {"action", "new"}});
        // Full reset: clear the text AND restart the model from the root so the
        // prediction context is dropped. reset_output_text() alone would keep
        // the learned position (the canvas would resume mid-sentence). The
        // canvas shadow buffer clears itself via output event type 2
        // (DasherCore v0.2.3).
        m_canvas.bridge->reset();
    });

    // Speed spinner: take the range from the engine manifest rather than the
    // previous hardcoded 20–400. Those are raw LP_MAX_BITRATE units (v5's
    // MaxBitRateTimes100), so the old cap limited v5 users to "4.0" when v5
    // itself allowed 0.1–8.0; the engine accepts 1–1000.
    // Speed stepper in the Windows bottom-bar style ("Speed [–] 5.7 [+]"),
    // showing the v5-style value (raw LP_MAX_BITRATE / 100) instead of the
    // raw integer. Steps and range come from the engine manifest, converted
    // to v5 units.
    {
        const auto info = m_canvas.bridge->find_parameter_info("LP_MAX_BITRATE");
        if (info.key >= 0 && info.max_val > info.min_val) {
            m_speed_min = info.min_val / 100.0;
            m_speed_max = info.max_val / 100.0;
            m_speed_step = std::max(0.1, info.step / 100.0);
        }
    }
    m_speed_down_btn.set_label("\u2212"); // proper minus sign
    m_speed_up_btn.set_label("+");
    m_speed_value_label.set_width_chars(4);
    m_speed_value_label.set_halign(Gtk::Align::CENTER);
    for (auto* btn : {&m_speed_down_btn, &m_speed_up_btn}) {
        btn->set_valign(Gtk::Align::CENTER);
        // Issue #110 item 4: compact stepper (Windows' ui-step-btn is a
        // borderless ~28 px button in a 28 px strip); GTK's default button
        // was visibly chunkier in the bottom bar.
        btn->add_css_class("step-btn");
        btn->set_tooltip_text("Maximum writing speed, Dasher 5 scale (1.0 = 100).");
    }
    m_speed_down_btn.signal_clicked().connect([this]() { nudge_speed(-m_speed_step); });
    m_speed_up_btn.signal_clicked().connect([this]() { nudge_speed(+m_speed_step); });
    update_speed_display();

    m_open_button.signal_clicked().connect([this]() {
        analytics::AnalyticsClient::instance().capture("ui_action", {{"surface", "main_toolbar"}, {"action", "open"}});
        auto dialog = Gtk::FileDialog::create();
        dialog->set_title(_("Open Text File"));
        auto filter = Gtk::FileFilter::create();
        filter->set_name(_("Text files"));
        filter->add_mime_type("text/plain");
        dialog->set_default_filter(filter);
        dialog->open(*this, [this, dialog](Glib::RefPtr<Gio::AsyncResult>& result) {
            try {
                auto file = dialog->open_finish(result);
                if (!file) return;
                auto stream = file->read();
                // Read ALL of it (a single read_bytes call can short-read),
                // capped at 4 MiB — beyond that the per-keystroke seed cost
                // becomes the bottleneck and truncating WITH a notice beats
                // destroying the tail silently on Save (review-loop 2).
                std::string contents;
                bool truncated = false;
                {
                    char chunk[65536];
                    while (true) {
                        const gssize n = stream->read(chunk, sizeof(chunk));
                        if (n <= 0) break;
                        // Check BEFORE appending: the cut then lands at the
                        // cap exactly, not cap + chunk − 1 (loop-3).
                        if (contents.size() + static_cast<std::size_t>(n) > 4u * 1024 * 1024) {
                            truncated = true;
                            break;
                        }
                        contents.append(chunk, static_cast<std::size_t>(n));
                    }
                }
                stream->close();
                if (truncated) {
                    m_message_overlay.show_message(_("File truncated at 4 MB — only the first part is loaded"));
                }
                // RFC 0019 clause 2: an opened file must reach the ENGINE,
                // anchored at its end (continue-writing is the point of
                // Open) — not just the pane, or the next engine push would
                // clobber it (issue #85). The seed emits event 2, which
                // (since the canvas rebuilds its shadow from the engine
                // buffer on event 2) synchronously applies the text to the
                // pane through the guarded push path; cursor placement at
                // the end happens under the guard so it cannot re-seed. A
                // failed seed leaves both sides untouched and says so.
                m_seed_push_in_flight = true;
                const int seed_rc = m_canvas.bridge->seed_buffer(contents, static_cast<int>(contents.size()));
                m_seed_push_in_flight = false;
                if (seed_rc == 0) {
                    m_suppress_editor_sync = true;
                    m_text_view.get_buffer()->place_cursor(m_text_view.get_buffer()->end());
                    m_suppress_editor_sync = false;
                } else {
                    m_message_overlay.show_message(_("Could not load the file into the engine"));
                }
                // Note: the pane holds LF-only (the push boundary strips CR),
                // so Open-then-Save rewrites a CRLF file with LF endings —
                // one coordinate system by design (RFC 0019); document with
                // the RFC's clause-7 cap when it lands.
            } catch (const Glib::Error& e) {
                m_message_overlay.show_message(std::string(_("Failed to open: ")) + std::string(e.what()));
            }
        });
    });

    m_save_button.signal_clicked().connect([this]() {
        analytics::AnalyticsClient::instance().capture("ui_action", {{"surface", "main_toolbar"}, {"action", "save"}});
        auto dialog = Gtk::FileDialog::create();
        dialog->set_title(_("Save Text File"));
        auto filter = Gtk::FileFilter::create();
        filter->set_name(_("Text files"));
        filter->add_mime_type("text/plain");
        dialog->set_default_filter(filter);
        dialog->save(*this, [this, dialog](Glib::RefPtr<Gio::AsyncResult>& result) {
            try {
                auto file = dialog->save_finish(result);
                if (!file) return;
                auto buffer = m_text_view.get_buffer();
                std::string text = buffer->get_text();
                auto stream = file->replace();
                stream->write(text);
                stream->close();
                m_message_overlay.show_message(std::string(_("Saved: ")) + file->get_basename(), true);
            } catch (const Glib::Error& e) {
                m_message_overlay.show_message(std::string(_("Failed to save: ")) + std::string(e.what()));
            }
        });
    });

    auto event_controller = Gtk::EventControllerKey::create();
    event_controller->signal_key_pressed().connect(
        [this](guint keyval, guint, Gdk::ModifierType) {
            std::string key_name = gdk_keyval_name(keyval);
            if (key_name == "space") {
                m_canvas.bridge->key_event(0, 1);
                return true;
            }
            if (key_name == "Return" || key_name == "KP_Enter") {
                m_canvas.bridge->key_event(0, 1);
                return true;
            }
            if (keyval >= GDK_KEY_1 && keyval <= GDK_KEY_4) {
                m_canvas.bridge->key_event(keyval - GDK_KEY_1 + 1, 1);
                return true;
            }
            if (keyval >= GDK_KEY_F1 && keyval <= GDK_KEY_F4) {
                m_canvas.bridge->key_event(keyval - GDK_KEY_F1 + 1, 1);
                return true;
            }
            return false;
        },
        false);
    event_controller->signal_key_released().connect(
        [this](guint keyval, guint, Gdk::ModifierType) {
            std::string key_name = gdk_keyval_name(keyval);
            if (key_name == "space" || key_name == "Return" || key_name == "KP_Enter") {
                m_canvas.bridge->key_event(0, 0);
                return;
            }
            if (keyval >= GDK_KEY_1 && keyval <= GDK_KEY_4) {
                m_canvas.bridge->key_event(keyval - GDK_KEY_1 + 1, 0);
                return;
            }
            if (keyval >= GDK_KEY_F1 && keyval <= GDK_KEY_F4) {
                m_canvas.bridge->key_event(keyval - GDK_KEY_F1 + 1, 0);
                return;
            }
        },
        false);
    add_controller(event_controller);

    pack_bar_start(m_footer_bar, m_alphabet_chooser);
    pack_bar_start(m_footer_bar, *Gtk::make_managed<Gtk::Separator>(Gtk::Orientation::VERTICAL));
    m_speed_value_label.set_valign(Gtk::Align::CENTER);
    m_speed_label.set_valign(Gtk::Align::CENTER);
    pack_bar_start(m_footer_bar, m_speed_label);
    pack_bar_start(m_footer_bar, m_speed_down_btn);
    pack_bar_start(m_footer_bar, m_speed_value_label);
    pack_bar_start(m_footer_bar, m_speed_up_btn);
    pack_bar_start(m_footer_bar, m_learning_label);
    pack_bar_start(m_footer_bar, m_learning_switch);
    pack_bar_start(m_footer_bar, *Gtk::make_managed<Gtk::Separator>(Gtk::Orientation::VERTICAL));
    pack_bar_start(m_footer_bar, m_speech_label);
    pack_bar_start(m_footer_bar, m_speech_switch);
    // Colour palette and canvas-font pickers moved to Preferences ->
    // Customization (RFC 0006; mirrors Dasher-Windows/Apple, which keep
    // appearance settings in Settings, not the toolbar). Widgets stay
    // members so the existing reset/refresh wiring keeps working.
    m_speech_switch.set_valign(Gtk::Align::CENTER);
    m_learning_switch.set_valign(Gtk::Align::CENTER);

    m_direct_mode = std::make_unique<DirectModeService>();
    // Mid-session injection failures (daemon died, permissions lost) are
    // reported from DirectModeService's worker thread; marshal to the GTK
    // main loop before touching widgets. The alive flag guards the race
    // where the idle is queued while the window is being destroyed: the
    // destructor clears the flag on this same (main) thread, so the check
    // inside the idle is authoritative.
    m_direct_mode->set_failure_callback([this, alive = m_ui_alive]() {
        Glib::signal_idle().connect_once([this, alive]() {
            if (!alive->load()) return;
            // Input events outrank default-priority idles, so a Retry click
            // can be dispatched between the failure notification being queued
            // and this idle running. If the service recovered in between
            // (Retry succeeded, generation moved on), the notification is
            // stale — don't turn the freshly re-enabled mode off again.
            if (m_direct_mode && m_direct_mode->is_available()) return;
            handle_keyboard_mode_failure();
        });
    });
    m_tts = std::make_unique<TtsService>();
    m_speech_switch.set_sensitive(m_tts->is_available());
    // Always explain what the button does; the setup-helper note below replaces
    // it when ydotool is missing ("I have no idea what the keyboard button
    // does" — first-impressions feedback).
    m_keyboard_button.set_tooltip_text("Keyboard mode: hide the output pane and type Dasher's text straight into "
                                       "the app you are pointing at (needs ydotool)");
    // Keyboard mode stays clickable even without ydotool: clicking it opens the
    // setup helper (issue #38) rather than being a dead greyed-out button.
    if (!m_direct_mode->is_available()) {
        m_keyboard_button.set_tooltip_text(_("Click to set up keyboard mode (needs ydotool)"));
    }
    if (!m_tts->is_available()) {
        // The switch itself is insensitive, so tooltip the (sensitive) label
        // beside it, otherwise GTK never shows the hint.
        m_speech_label.set_tooltip_text(_(
            "No speech engine available. Build with the system TTS feature, or set up a cloud voice in Preferences."));
    }

    m_keyboard_button.signal_toggled().connect([this]() {
        bool on = m_keyboard_button.get_active();
        if (on && !m_direct_mode->is_available()) {
            // ydotool missing: guide the user through installing it instead of
            // silently failing; revert until it is actually available (issue #38).
            m_keyboard_button.set_active(false);
            show_keyboard_setup_dialog();
            return;
        }
        // Capture the LEAVING mode's geometry before any layout change, so
        // per-mode bounds round-trip exactly (issue #74).
        ui::WindowGeometry leaving;
        capture_geometry(leaving); // still the old mode's size here

        m_direct_mode_active = on;
        // v5/Windows/Apple behaviour: hide the editor AND both tool bars —
        // the canvas fills the window as an on-screen keyboard, with only a
        // small floating mini bar (settings + exit) left (RFC 0015).
        m_side_panel.set_visible(!on);
        m_header_bar.set_visible(!on);
        m_footer_bar.set_visible(!on);
        m_keyboard_minibar.set_visible(on);

        // Persist the leaving mode's bounds, then restore the entering
        // mode's saved placement (where the user last parked it).
        {
            ui::UiSettings settings = ui::UiSettings::load();
            if (on)
                settings.set_window_geometry(leaving);
            else
                settings.set_keyboard_geometry(leaving);
            settings.save();
            m_ui_settings = settings;
        }
        const auto entering = on ? m_ui_settings.keyboard_geometry() : m_ui_settings.window_geometry();
        if (entering.valid) apply_geometry(entering, /*live=*/true);

        if (on) {
            // Stay visible but never take keyboard focus, so injected text
            // lands in the user's document, not in Dasher (v5's
            // accept-focus-off + keep-above + stick, via Xlib since GTK4
            // dropped the APIs). No-op on Wayland — see RFC 0015.
            KeyboardWindowX11::engage(*this);
            // RFC 0015 clause 8 / RFC 0019 clause 6: watch the target's
            // caret moves + focus changes and re-seed context (with the
            // self-injection + shadow-compare guards — see the watcher).
            target_watcher().start(m_canvas.bridge.get(), m_direct_mode.get());
            KeyboardWindowX11::set_opacity(*this, m_ui_settings.keyboard_opacity());
            m_pane.set_shrink_end_child(false);
        } else {
            target_watcher().stop();
            KeyboardWindowX11::release(*this);
            // Live report: exiting keyboard mode left Dasher BURIED behind
            // the target app (release only un-sets stay-above — nothing ever
            // raises the window back), reading exactly like a crash. Present
            // + raise so normal mode comes back visible and focused.
            present();
            KeyboardWindowX11::raise_overlay(*this);
            m_pane.set_shrink_end_child(true);
            m_pane.set_position(get_width() * 2 / 3);
        }
    });

    m_pane.set_start_child(m_message_overlay);
    m_pane.set_resize_start_child(true);
    m_pane.set_end_child(m_side_panel);

    // Keyboard-mode mini bar (Dasher-Windows/Apple pattern): floating
    // top-right over the canvas with settings + exit, visible only while
    // keyboard mode is on and the main bars are hidden.
    // Keyboard-mode mini-bar: New (RFC 0019 clause 5 — buffer + context +
    // rate window; the hidden pane clears via the engine's buffer-cleared
    // event) + the RFC 0015 clipboard bridge (Select All / Copy / Paste are
    // TARGET-side injections — the engine cannot act on another app's
    // selection; v5 and Dasher-Windows#56 do it frontend-side too).
    // Catalogue msgids: new/copy/paste carry 32 locales; "Select All" is a
    // new key for the next shared-resources batch.
    // Bundled-Lucide icon for a mini-bar button (the same resource set
    // ImageButton uses — the raw theme icon_names rendered whatever the
    // XFCE theme shipped, which looked nothing like the rest of the app).
    auto set_lucide_icon = [](Gtk::Button& btn, const char* stem) {
        auto* image = Gtk::make_managed<Gtk::Image>();
        auto file = Gio::File::create_for_uri(std::string("resource:///org/alternativeinterface/dasher/icons/") + stem +
                                              ".svg");
        if (file->query_exists()) {
            auto paintable = Gtk::IconPaintable::create(file, 24, btn.get_scale_factor());
            image->property_paintable() = paintable;
            image->set_pixel_size(17);
        }
        btn.set_child(*image);
    };

    set_lucide_icon(m_minibar_new_btn, "file-plus");
    m_minibar_new_btn.set_tooltip_text(_("New"));
    m_minibar_new_btn.set_valign(Gtk::Align::START);
    m_minibar_new_btn.signal_clicked().connect([this]() { m_canvas.bridge->reset(); });

    // RFC 0015 sentence-window amendment (governance#40): manual re-anchor
    // for edge cases where the caret-moved event doesn't fire (some apps'
    // accessibility providers miss same-field clicks) or the user wants
    // certainty about the current context.
    set_lucide_icon(m_minibar_reanchor_btn, "search");
    m_minibar_reanchor_btn.set_tooltip_text(_("Re-anchor context"));
    m_minibar_reanchor_btn.set_valign(Gtk::Align::START);
    m_minibar_reanchor_btn.signal_clicked().connect([this]() {
        // The watcher's read_and_seed is normally triggered by atspi events;
        // for a manual trigger we call it directly (the quiet window is
        // bypassed — the user explicitly asked for this).
        s_target_watcher.force_reanchor();
    });

    set_lucide_icon(m_minibar_selectall_btn, "text-select");
    m_minibar_selectall_btn.set_tooltip_text(_("Select All"));
    m_minibar_selectall_btn.set_valign(Gtk::Align::START);
    m_minibar_selectall_btn.signal_clicked().connect([this]() {
        analytics::AnalyticsClient::instance().capture("ui_action",
                                                       {{"surface", "ime_toolbar"}, {"action", "select_all"}});
        m_direct_mode->inject_ctrl_key(30); // A
    });

    set_lucide_icon(m_minibar_copy_btn, "copy");
    m_minibar_copy_btn.set_tooltip_text(_("Copy"));
    m_minibar_copy_btn.set_valign(Gtk::Align::START);
    m_minibar_copy_btn.signal_clicked().connect([this]() {
        analytics::AnalyticsClient::instance().capture("ui_action", {{"surface", "ime_toolbar"}, {"action", "copy"}});
        m_direct_mode->inject_ctrl_key(46); // C
    });

    set_lucide_icon(m_minibar_paste_btn, "paste");
    m_minibar_paste_btn.set_tooltip_text(_("Paste"));
    m_minibar_paste_btn.set_valign(Gtk::Align::START);
    m_minibar_paste_btn.signal_clicked().connect([this]() {
        analytics::AnalyticsClient::instance().capture("ui_action", {{"surface", "ime_toolbar"}, {"action", "paste"}});
        m_direct_mode->inject_ctrl_key(47); // V
    });

    set_lucide_icon(m_minibar_settings_btn, "settings");
    m_minibar_settings_btn.set_tooltip_text(_("Settings"));
    m_minibar_settings_btn.set_valign(Gtk::Align::START);
    m_minibar_settings_btn.signal_clicked().connect([this]() {
        // While keyboard mode is active the main window is a no-activate,
        // stay-above dock — a merely-"presented" dialog lands UNDER it and
        // is unreachable (live report: "you can never see settings"). Raise
        // the dialog above the dock explicitly after presenting.
        preferences_window().present();
        KeyboardWindowX11::raise_overlay(preferences_window());
    });
    set_lucide_icon(m_minibar_exit_btn, "keyboard");
    m_minibar_exit_btn.set_tooltip_text(_("Exit keyboard mode"));
    m_minibar_exit_btn.set_valign(Gtk::Align::START);
    m_minibar_exit_btn.signal_clicked().connect([this]() { m_keyboard_button.set_active(false); });

    // ── Issue #110 item 1: drag affordance ──
    // The keyboard-mode window is an undecorated dock (no title bar), so
    // it has no way to move. A grip at the mini-bar's leading edge lets
    // the user drag it — see the gesture below for why the move is done
    // with client-side X11 requests rather than the WM's interactive-move
    // path (GTK4 removed gtk_window_begin_move_drag).
    // The grip icon is a bundled asset loaded as a plain texture rather
    // than an IconPaintable: IconPaintable runs the icon-theme lookup
    // machinery, which on an overlay child of the no-activate keyboard
    // window churned WM_NORMAL_HINTS every layout pass and left the dock
    // without an input region (live XFCE report — issue #110 testing).
    m_minibar_drag_grip.set(Gdk::Texture::create_from_resource("/org/alternativeinterface/dasher/icons/grip.svg"));
    m_minibar_drag_grip.add_css_class("drag-grip");
    // Deliberately NOT _()-wrapped: check-po-content hard-fails any code
    // msgid missing from the shared catalogue ("English-forever"), and no
    // key exists for this yet — queued for the next shared-resources batch
    // (wrap it the day the key lands).
    m_minibar_drag_grip.set_tooltip_text("Drag to move the keyboard window");
    m_minibar_drag_grip.set_cursor("grab");
    {
        // A drag grip that moves the window directly (X11 configure
        // requests) rather than delegating to the WM: the keyboard-mode
        // window is _NET_WM_WINDOW_TYPE_DOCK, and XFWM4 (like most WMs)
        // ignores _NET_WM_MOVERESIZE for docks — panels position
        // themselves. Pure client-side moves work everywhere on X11 and
        // leave focus alone. No-op off X11 (see WindowPlacementX11).
        // Deltas come from the events' SURFACE coordinates: GestureDrag's
        // own offsets are widget-relative, and the drag moves the widget,
        // which would feed back into itself (the drag settles at half the
        // pointer travel — live test, issue #110).
        auto drag = Gtk::GestureDrag::create();
        auto drag_ref = drag;
        drag->signal_drag_begin().connect([this, drag_ref](double, double) { on_grip_drag_begin(*drag_ref); });
        drag->signal_drag_update().connect([this, drag_ref](double, double) { on_grip_drag_update(*drag_ref); });
        m_minibar_drag_grip.add_controller(drag);
    }

    // ── Issue #110 item 2: mini-bar parity with Windows/Apple ──
    // The editing keys come first, exactly like Dasher-Windows' mini-bar
    // (WireEditingKeyRepeat) and Apple's RepeatActionButton row: for AAC
    // users these are the most-used controls. Plain-key injections aimed
    // at the target. Catalogue msgids (33 locales each, from the Windows/
    // Apple tooltips).
    set_lucide_icon(m_minibar_backspace_btn, "delete");
    m_minibar_backspace_btn.set_tooltip_text(_("Delete (hold to repeat)"));
    m_minibar_backspace_btn.set_valign(Gtk::Align::START);
    wire_editing_key(m_minibar_backspace_btn, "backspace", 14 /*KEY_BACKSPACE*/, 90);

    set_lucide_icon(m_minibar_left_btn, "arrow-left");
    m_minibar_left_btn.set_tooltip_text(_("Move caret left (hold to repeat)"));
    m_minibar_left_btn.set_valign(Gtk::Align::START);
    wire_editing_key(m_minibar_left_btn, "arrow_left", 105 /*KEY_LEFT*/, 120);

    set_lucide_icon(m_minibar_right_btn, "arrow-right");
    m_minibar_right_btn.set_tooltip_text(_("Move caret right (hold to repeat)"));
    m_minibar_right_btn.set_valign(Gtk::Align::START);
    wire_editing_key(m_minibar_right_btn, "arrow_right", 106 /*KEY_RIGHT*/, 120);

    // Cut completes the target-side clipboard bridge (Select All / Copy /
    // Paste already inject chords): Ctrl+X, as in Dasher-Windows #95.
    set_lucide_icon(m_minibar_cut_btn, "scissors");
    m_minibar_cut_btn.set_tooltip_text(_("Cut selection in target app"));
    m_minibar_cut_btn.set_valign(Gtk::Align::START);
    m_minibar_cut_btn.signal_clicked().connect([this]() {
        analytics::AnalyticsClient::instance().capture("ui_action", {{"surface", "ime_toolbar"}, {"action", "cut"}});
        m_direct_mode->inject_ctrl_key(45); // X
    });

    // GTK #97: compact live-WPM (RFC 0012 direct-entry clause) — current
    // rate only, refreshed by the existing 2 Hz footer timeout.
    m_minibar_wpm_label.set_text("0 wpm");
    m_minibar_wpm_label.add_css_class("dim-label");
    m_minibar_wpm_label.set_valign(Gtk::Align::CENTER);
    m_minibar_wpm_label.set_margin_start(4);
    m_minibar_wpm_label.set_margin_end(4);

    // Windows' order (KeyboardMiniBar): rate readout, editing keys,
    // re-anchor, new, clipboard, settings, exit — with the drag grip at
    // the leading edge and GTK's extra Select All kept before Copy.
    m_keyboard_minibar.add_css_class("minibar");
    m_keyboard_minibar.append(m_minibar_drag_grip);
    m_keyboard_minibar.append(m_minibar_wpm_label);
    m_keyboard_minibar.append(m_minibar_backspace_btn);
    m_keyboard_minibar.append(m_minibar_left_btn);
    m_keyboard_minibar.append(m_minibar_right_btn);
    m_keyboard_minibar.append(m_minibar_reanchor_btn);
    m_keyboard_minibar.append(m_minibar_new_btn);
    m_keyboard_minibar.append(m_minibar_selectall_btn);
    m_keyboard_minibar.append(m_minibar_copy_btn);
    m_keyboard_minibar.append(m_minibar_cut_btn);
    m_keyboard_minibar.append(m_minibar_paste_btn);
    m_keyboard_minibar.append(m_minibar_settings_btn);
    m_keyboard_minibar.append(m_minibar_exit_btn);
    m_keyboard_minibar.set_halign(Gtk::Align::END);
    m_keyboard_minibar.set_valign(Gtk::Align::START);
    m_keyboard_minibar.set_margin(6);
    m_keyboard_minibar.set_visible(false); // keyboard mode off at start
    m_message_overlay.float_widget(m_keyboard_minibar);

    // ── Issue #110 item 3: wrapping output-pane toolbar ──
    // The old single-row ActionBar clipped its overflow once the text pane
    // got narrow (Copy all / Read slid out of view). A FlowBox wraps its
    // children onto extra rows, like Dasher-Windows' toolbar panel, so
    // every action stays reachable. Same margins the ActionBar children
    // got via pack_bar_start().
    {
        auto pack_panel = [this](Gtk::Widget& child) {
            const int margin = dynamic_cast<Gtk::Separator*>(&child) ? 4 : 3;
            child.set_margin_start(margin);
            child.set_margin_end(margin);
            m_panel_bar.append(child);
        };
        pack_panel(m_copy_button);
        pack_panel(m_copyall_button);
        pack_panel(m_paste_button);
        // No separator here: inside a FlowBox it picks up child styling and
        // reads as a blank grey button once rows wrap (maintainer report).
        pack_panel(m_read_button);
        m_panel_bar.set_selection_mode(Gtk::SelectionMode::NONE);
        m_panel_bar.set_activate_on_single_click(false);
        m_panel_bar.set_homogeneous(false);
        m_panel_bar.set_min_children_per_line(1);
        m_panel_bar.set_max_children_per_line(8); // all five actions fit one row when wide
        m_panel_bar.set_column_spacing(6);
        m_panel_bar.set_row_spacing(3);
        m_panel_bar.set_hexpand(true);
    }
    m_panel_bar.set_size_request(150, -1);
    m_panel_bar.add_css_class("topbar");

    m_read_button.signal_clicked().connect([this]() {
        if (!m_tts || !m_tts->is_available()) return;
        auto buffer = m_text_view.get_buffer();
        std::string text = buffer->get_text();
        if (!text.empty()) {
            // X-SAMPA alphabets speak through SpeechMarkdown phoneme
            // tags (parity with Dasher-Apple's phonemeMode).
            m_tts->set_phoneme_mode(m_canvas.bridge->get_alphabet_id().find("X-SAMPA") != std::string::npos);
            m_tts->speak(text);
        }
    });

    m_canvas.OnBufferChange.connect([this](const std::string& text) {
        // RFC 0019 clause 4 — engine-origin pushes apply with the loop-guard
        // raised and the cursor preserved: at the end follows growth (zooming
        // keeps the caret with the new text), otherwise clamped in place.
        // Never a bare set_text: that is what silently destroyed user edits
        // (issue #85). The pushed text is CR-stripped HERE so the pane holds
        // LF-only and every caret/length below shares one coordinate system;
        // the comparison against the engine (which emits CRLF) still strips.
        const std::string text_lf = editor_cmp_text(text);
        auto buffer = m_text_view.get_buffer();
        const std::string current = buffer->get_text();
        if (current != text_lf) {
            m_suppress_editor_sync = true;
            const int old_caret = buffer->property_cursor_position().get_value();
            const int old_char_count = g_utf8_strlen(current.c_str(), -1);
            buffer->set_text(text_lf);
            const int new_chars = static_cast<int>(g_utf8_strlen(text_lf.c_str(), -1));
            const int new_caret = old_caret >= old_char_count ? new_chars : std::min(old_caret, new_chars);
            buffer->place_cursor(buffer->get_iter_at_offset(new_caret));
            m_suppress_editor_sync = false;

            // Speak-on-space lives INSIDE the changed branch: event-2 pushes
            // now arrive with the full (unchanged) text, and speaking those
            // would echo the user's own pane edits back at them (loop-2).
            // Seed echoes (flagged below/above) are excluded too — opening a
            // file ending in a space must not speak its last word (loop-3).
            if (!m_seed_push_in_flight && m_speech_switch.get_active() && m_tts && m_tts->is_available()) {
                if (!text_lf.empty() && text_lf.back() == ' ') {
                    std::string last_word;
                    auto pos = text_lf.rfind(' ', text_lf.size() - 2);
                    if (pos == std::string::npos) {
                        last_word = text_lf.substr(0, text_lf.size() - 1);
                    } else {
                        last_word = text_lf.substr(pos + 1, text_lf.size() - pos - 2);
                    }
                    if (!last_word.empty()) {
                        m_tts->stop();
                        m_tts->set_phoneme_mode(m_canvas.bridge->get_alphabet_id().find("X-SAMPA") !=
                                                std::string::npos);
                        m_tts->speak(last_word);
                    }
                }
            }
        }
    });

    m_canvas.OnOutputEvent.connect([this](int event_type, const std::string& text) {
        if (!m_direct_mode_active || text.empty()) return;
        bool ok = true;
        if (event_type == 0) {
            ok = m_direct_mode->inject_text(text);
        } else if (event_type == 1) {
            // inject_delete counts UTF-8 characters, not bytes, so multibyte
            // output doesn't over-delete.
            ok = m_direct_mode->inject_delete(text);
        }
        if (!ok) handle_keyboard_mode_failure();
    });

    // RFC 0021: the engine's select/move/delete control actions arrive here
    // (the bridge registered the handlers at engine creation and marshals
    // each callback to a main-loop idle — see DasherBridge). Attached in the
    // constructor, long before the first resize realises the engine, so no
    // action can fire unwired; the alive flag guards teardown races the same
    // way the DirectModeService failure callback does.
    m_canvas.bridge->set_action_callback(
        [this, alive = m_ui_alive](const std::string& name, const DasherBridge::ActionAttributes& attrs) {
            if (!alive->load()) return;
            on_control_action(name, attrs);
        });

    m_side_panel.append(m_panel_bar);
    m_side_panel.append(m_text_view);
    m_text_view.set_vexpand(true);
    m_text_view.set_valign(Gtk::Align::FILL);
    m_text_view.set_margin(5);
    m_text_view.add_css_class("dasher-output");
    wire_editor_sync();

    m_paste_button.signal_clicked().connect([this]() { m_text_view.activate_action("clipboard.paste"); });
    m_copy_button.signal_clicked().connect([this]() { m_text_view.activate_action("clipboard.copy"); });
    m_copyall_button.signal_clicked().connect([this]() {
        m_text_view.activate_action("selection.select-all");
        m_text_view.activate_action("clipboard.copy");
    });

    // Analytics event wiring. Every capture() is opt-in gated inside
    // AnalyticsClient, so these can be connected unconditionally.
    m_alphabet_chooser.OnSelectionChanged.connect([](Glib::ustring id) {
        analytics::AnalyticsClient::instance().capture("alphabet_selected", {{"alphabet_id", std::string(id)}});
    });
    capture_app_launched(); // no-op unless already opted in

    // RFC 0017: passive update check for self-managed builds. Runs on a
    // background thread after the window is up (never blocks launch), at
    // most weekly. On success, shows a non-modal notification via the
    // message overlay — just a link, never a download or modal dialog.
    // Flatpak builds skip entirely (flatpak update owns updates).
    if (UpdateChecker::should_check()) {
        const std::string version = DASHER_GTK_VERSION;
        // Capture ONLY the alive token (shared_ptr keeps the atomic on the
        // heap) and the info by value — never `this`, which may be gone by
        // the time the idle callback runs. The overlay's show_message is
        // called via a raw pointer that the alive flag guards; a full fix
        // would use a weak reference to the overlay widget, but the flag
        // plus the main-thread marshalling makes the window safe: the
        // destructor sets the flag false before any widget teardown, and
        // this idle runs on the same (main) thread as the destructor.
        auto alive = m_ui_alive;
        auto* overlay = &m_message_overlay;
        std::thread([alive, overlay, version]() {
            const auto info = UpdateChecker::check(version);
            UpdateChecker::record_check();
            if (!info.available) return;
            Glib::signal_idle().connect_once([alive, overlay, info]() {
                if (!alive->load()) return;
                overlay->show_message_markup(std::string("<a href=\"") + info.release_url +
                                             "\" title=\"Open the release page\">" + "Dasher " +
                                             Glib::Markup::escape_text(info.latest_tag) + " is available</a> — " +
                                             Glib::Markup::escape_text(info.release_name));
            });
        }).detach();
    }
    maybe_show_consent_dialog(); // first launch only

    // Live typing-rate readout at the end of the footer (RFC 0012; Windows'
    // right-aligned WpmLabel). Always shows the current rolling-window rate
    // (0.0 at rest, keeping the last rate while paused, per the RFC) rather
    // than hiding; the engine keeps a 5s window and ~2 Hz matches the
    // Preferences readout.
    m_wpm_label.set_text("0.0 cps \xc2\xb7 0 wpm");
    m_wpm_label.add_css_class("dim-label");
    m_wpm_label.set_valign(Gtk::Align::CENTER);
    m_footer_bar.pack_end(m_wpm_label);

    // Game mode target overlay (Windows parity — SyncGameModeState): styled
    // label floating at the top of the canvas showing the target sentence
    // with the correct prefix, wrong text in brackets, remaining text, and
    // live WPM. Visible only while game mode is active.
    m_game_target_label.set_visible(false);
    m_game_target_label.set_halign(Gtk::Align::CENTER);
    m_game_target_label.set_valign(Gtk::Align::START);
    m_game_target_label.set_margin_top(8);
    m_game_target_label.set_use_markup(true);
    m_game_target_label.set_wrap(true);
    m_game_target_label.set_max_width_chars(60);
    m_game_target_label.set_name("GameTargetLabel");
    m_message_overlay.float_widget(m_game_target_label);
    m_rate_timer_conn = Glib::signal_timeout().connect(
        [this]() -> bool {
            const double cps = m_canvas.bridge->get_cps();
            const double wpm = m_canvas.bridge->get_wpm();
            char buf[48];
            std::snprintf(buf, sizeof(buf), "%.1f cps \xc2\xb7 %d wpm", cps, static_cast<int>(std::lround(wpm)));
            m_wpm_label.set_text(buf);
            // GTK #97: compact form for the keyboard-mode mini-bar.
            char wpm_buf[16];
            std::snprintf(wpm_buf, sizeof(wpm_buf), "%d wpm", static_cast<int>(std::lround(wpm)));
            m_minibar_wpm_label.set_text(wpm_buf);
            update_game_target();
            return true;
        },
        500);
}

void MainWindow::update_game_target() {
    if (!m_canvas.bridge->game_mode_active()) {
        m_game_target_label.set_visible(false);
        return;
    }

    const std::string target = m_canvas.bridge->game_target_text();
    const int correct = m_canvas.bridge->game_correct_count();
    const std::string wrong = m_canvas.bridge->game_wrong_text();
    const int total = m_canvas.bridge->game_target_length();

    if (target.empty() || total < 0) {
        m_game_target_label.set_visible(false);
        return;
    }

    // Build the display: green correct prefix, red wrong in brackets,
    // normal remaining, WPM on a second line. Pango markup.
    const int safe_correct = std::min(correct, static_cast<int>(target.size()));
    const std::string correct_part = Glib::Markup::escape_text(target.substr(0, safe_correct));
    const std::string wrong_part = Glib::Markup::escape_text(wrong);
    const std::string remaining = Glib::Markup::escape_text(target.substr(safe_correct));

    const double wpm = m_canvas.bridge->get_wpm();
    char wpm_line[32];
    std::snprintf(wpm_line, sizeof(wpm_line), "%d wpm", static_cast<int>(std::llround(wpm)));

    m_game_target_label.set_markup(std::string("<span foreground='#4ade80' weight='bold'>") + correct_part +
                                   "</span><span foreground='#f87171'>[" + wrong_part + "]</span>" + remaining +
                                   "\n<span size='smaller' foreground='#aaa'>" + wpm_line + "</span>");
    m_game_target_label.set_visible(true);
}

MainWindow::~MainWindow() {
    target_watcher().stop();
    // A held editing key's repeat timer must not fire into a half-torn-down
    // window (its action captures `this`).
    stop_edit_key_repeat();
    // Nor may the typing-rate timer. Sources that are due are still dispatched
    // after the window is destroyed: in the rest of that main loop iteration,
    // and when GApplication drains the loop before run() returns.
    m_rate_timer_conn.disconnect();
    // Retire cross-thread idles before any member (or widget) teardown: the
    // DirectModeService worker's failure callback checks this flag inside its
    // queued idle, so nothing reaches a half-destroyed window afterwards.
    m_ui_alive->store(false);
}

void MainWindow::capture_app_launched() {
    analytics::AnalyticsClient::instance().capture("app_launched", {{"locale", m_canvas.bridge->get_locale()}});
}

void MainWindow::pack_bar_start(Gtk::ActionBar& bar, Gtk::Widget& child) {
    // 3px either side = ~6px between neighbours; separators a touch more so
    // groups read as groups without eating the bar's width.
    const int margin = dynamic_cast<Gtk::Separator*>(&child) ? 4 : 3;
    child.set_margin_start(margin);
    child.set_margin_end(margin);
    bar.pack_start(child);
}

void MainWindow::maybe_show_consent_dialog() {
    if (m_analytics.prompt_shown()) return;

    auto dialog = Gtk::AlertDialog::create();
    dialog->set_modal(true);
    dialog->set_message("Help improve Dasher?");
    dialog->set_detail("Share anonymous usage analytics and crash reports? No typed text, clipboard "
                       "contents or personal information is ever collected. You can change this any "
                       "time under Preferences → Privacy.");
    dialog->set_buttons({"Not now", "Help improve Dasher"});
    dialog->set_default_button(1);
    dialog->set_cancel_button(0);
    dialog->choose(*this, [this, dialog](const Glib::RefPtr<Gio::AsyncResult>& result) {
        int choice = 0;
        try {
            choice = dialog->choose_finish(result);
        } catch (const Glib::Error&) {
            choice = 0; // dismissed → treat as "not now"
        }
        const bool opted = (choice == 1);
        m_analytics.set_opted_in(opted);
        m_analytics.set_prompt_shown(true);
        m_analytics.save();
        analytics::AnalyticsClient::instance().set_opted_in(opted);
        if (opted) {
            analytics::AnalyticsClient::instance().init(m_analytics);
            analytics::AnalyticsClient::instance().capture("analytics_opted_in");
            capture_app_launched();
        }
    });
}

void MainWindow::show_keyboard_setup_dialog() {
    if (!m_keyboard_setup_dialog) {
        m_keyboard_setup_dialog = std::make_unique<KeyboardSetupDialog>(
            *this, m_direct_mode.get(), [this]() { m_keyboard_button.set_active(true); });
    }
    m_keyboard_setup_dialog->present();
}

void MainWindow::handle_keyboard_mode_failure() {
    m_direct_mode_active = false;
    // Flipping the toggle runs the normal teardown path (restores the pane).
    if (m_keyboard_button.get_active()) {
        m_keyboard_button.set_active(false);
    }
    m_message_overlay.show_message(
        std::string(_("Keyboard mode stopped: ydotool could not inject text. Is the ydotoold ")) +
        _("service running? See the setup help on the Keyboard button for install commands."));
}

double MainWindow::keyboard_opacity() const {
    return m_ui_settings.keyboard_opacity();
}

// ── Issue #110: keyboard-mode UX parity ─────────────────────────────────────

void MainWindow::on_grip_drag_begin(Gtk::EventController& ctrl) {
    // Basis for the drag: the pointer's SURFACE coordinates at press, plus
    // the window's root position (query() is X11-only — off X11 the drag
    // stays inactive; Wayland compositors own placement and keyboard mode
    // is X11-first anyway).
    double sx = 0.0, sy = 0.0;
    auto ev = ctrl.get_current_event();
    if (!ev || !ev->get_position(sx, sy)) return;
    m_drag_begin_surf_x = sx;
    m_drag_begin_surf_y = sy;
    m_drag_applied_dx = 0;
    m_drag_applied_dy = 0;
    m_window_drag_active = WindowPlacementX11::query(*this, m_window_drag_x0, m_window_drag_y0);
}

void MainWindow::on_grip_drag_update(Gtk::EventController& ctrl) {
    if (!m_window_drag_active) return;
    double sx = 0.0, sy = 0.0;
    auto ev = ctrl.get_current_event();
    if (!ev || !ev->get_position(sx, sy)) return;
    // Screen delta = surface delta + what we already moved the window (the
    // surface itself travels with the window, so surface coords alone
    // under-report by exactly the applied move).
    const double dx = (sx - m_drag_begin_surf_x) + m_drag_applied_dx;
    const double dy = (sy - m_drag_begin_surf_y) + m_drag_applied_dy;
    int target_x = m_window_drag_x0 + static_cast<int>(dx);
    int target_y = m_window_drag_y0 + static_cast<int>(dy);
    // Clamp roughly on-screen so an enthusiastic fling can't park the
    // keyboard irretrievably off-view: keep the mini-bar band (top strip,
    // where the grip lives) inside the primary monitor.
    auto display = Gdk::Display::get_default();
    if (display && display->get_monitors() && display->get_monitors()->get_n_items() > 0) {
        if (auto monitor = std::dynamic_pointer_cast<Gdk::Monitor>(display->get_monitors()->get_object(0))) {
            Gdk::Rectangle b;
            monitor->get_geometry(b);
            target_x = std::clamp(target_x, b.get_x() - get_width() + 120, b.get_x() + b.get_width() - 120);
            target_y = std::clamp(target_y, b.get_y(), b.get_y() + b.get_height() - 80);
        }
    }
    WindowPlacementX11::move_to(*this, target_x, target_y);
    // Accumulate the APPLIED (post-clamp) delta: once the window pins at a
    // screen edge, overshoot is not banked — the window resumes following
    // the pointer after only the pointer's own retrace, not twice that
    // (review: clamp hysteresis).
    m_drag_applied_dx = static_cast<double>(target_x - m_window_drag_x0);
    m_drag_applied_dy = static_cast<double>(target_y - m_window_drag_y0);
}

void MainWindow::wire_editing_key(Gtk::Button& btn, const char* telemetry_action, int evdev_code, int repeat_ms) {
    // Wired with a GestureClick rather than signal_clicked so the action
    // lands on PRESS (one action + telemetry per press; repeat ticks are
    // not activations) and hold-to-repeat can drive it — the same pointer-
    // event shape as Dasher-Windows' WireEditingKeyRepeat.
    auto click = Gtk::GestureClick::create();
    click->signal_pressed().connect([this, telemetry_action, evdev_code, repeat_ms](int, double, double) {
        analytics::AnalyticsClient::instance().capture("ui_action",
                                                       {{"surface", "ime_toolbar"}, {"action", telemetry_action}});
        start_edit_key_repeat([this, evdev_code]() { m_direct_mode->inject_key(evdev_code); }, repeat_ms);
    });
    click->signal_released().connect([this](int, double, double) { stop_edit_key_repeat(); });
    click->signal_cancel().connect([this](Gdk::EventSequence*) { stop_edit_key_repeat(); });
    btn.add_controller(click);
}

void MainWindow::start_edit_key_repeat(const std::function<void()>& action, int repeat_ms) {
    stop_edit_key_repeat();
    action(); // immediate action on press
    // 350 ms deliberate-hold delay before repeating begins (Windows'
    // constant), then a repeat tick every repeat_ms until release/cancel.
    m_editkey_delay_conn = Glib::signal_timeout().connect(
        [this, action, repeat_ms]() -> bool {
            m_editkey_repeat_conn = Glib::signal_timeout().connect(
                [action]() -> bool {
                    action();
                    return true; // keep repeating
                },
                repeat_ms);
            return false; // one-shot: hand over to the repeat timer
        },
        350);
}

void MainWindow::stop_edit_key_repeat() {
    m_editkey_delay_conn.disconnect();
    m_editkey_repeat_conn.disconnect();
}

void MainWindow::nudge_speed(double delta_v5) {
    const int bitrate_key = m_canvas.bridge->find_parameter_key("LP_MAX_BITRATE");
    if (bitrate_key < 0) return;
    const double current = m_canvas.bridge->get_long_parameter(bitrate_key) / 100.0;
    double next = current + delta_v5;
    if (next < m_speed_min) next = m_speed_min;
    if (next > m_speed_max) next = m_speed_max;
    m_canvas.bridge->set_long_parameter(bitrate_key, static_cast<long>(std::lround(next * 100.0)));
    update_speed_display();
    // RFC 0001 2026-10-28 amendment: one event per committed nudge, from the
    // main UI (vs. the settings window — different UX question).
    analytics::AnalyticsClient::instance().capture(
        "setting_changed", {{"setting_id", "Max Bitrate"},
                            {"value_type", "number"},
                            {"value", std::to_string(m_canvas.bridge->get_long_parameter(bitrate_key))},
                            {"surface", "main_ui"}});
}

void MainWindow::update_speed_display() {
    const int bitrate_key = m_canvas.bridge->find_parameter_key("LP_MAX_BITRATE");
    if (bitrate_key < 0) return;
    const double v5 = m_canvas.bridge->get_long_parameter(bitrate_key) / 100.0;
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%.1f", v5);
    m_speed_value_label.set_text(buf);
}

void MainWindow::set_pane_layout(PaneLayout layout) {
    // Keyboard layout is just keyboard mode (which hides everything); the
    // four pane layouts re-orient the canvas/text split and leave mode alone.
    const bool keyboard = (layout == PaneLayout::Keyboard);
    if (keyboard) {
        if (!m_keyboard_button.get_active()) m_keyboard_button.set_active(true);
        m_layout_label.set_text(_("Keyboard"));
        return;
    }
    if (m_keyboard_button.get_active()) m_keyboard_button.set_active(false);

    m_pane_layout = layout;

    // The main box order is fixed (header, pane, footer) — the footer never
    // moves. Only the pane re-orients: start_child renders top (vertical) or
    // left (horizontal), so the TEXT panel (m_side_panel) goes in start for
    // Top/Left and in end for Bottom/Right. Swapping live children needs both
    // slots cleared first, or GTK4 Paned keeps stale positions.
    // Detach both children before re-seating them in the new slots; GTK
    // keeps stale packing when the same widget moves between slots live.
    gtk_paned_set_start_child(m_pane.gobj(), nullptr);
    gtk_paned_set_end_child(m_pane.gobj(), nullptr);
    switch (layout) {
    case PaneLayout::Left:
        m_pane.set_orientation(Gtk::Orientation::HORIZONTAL);
        m_pane.set_start_child(m_side_panel);
        m_pane.set_end_child(m_message_overlay);
        m_layout_label.set_text(_("Left side"));
        break;
    case PaneLayout::Bottom:
        m_pane.set_orientation(Gtk::Orientation::VERTICAL);
        m_pane.set_start_child(m_message_overlay);
        m_pane.set_end_child(m_side_panel);
        m_layout_label.set_text(_("Bottom"));
        break;
    case PaneLayout::Top:
        m_pane.set_orientation(Gtk::Orientation::VERTICAL);
        m_pane.set_start_child(m_side_panel);
        m_pane.set_end_child(m_message_overlay);
        m_layout_label.set_text(_("Top"));
        break;
    case PaneLayout::Right:
    default:
        m_pane.set_orientation(Gtk::Orientation::HORIZONTAL);
        m_pane.set_start_child(m_message_overlay);
        m_pane.set_end_child(m_side_panel);
        m_layout_label.set_text(_("Right side"));
        break;
    }
    m_pane.set_position(get_width() / 3);
    m_side_panel.set_visible(true);
}

PreferencesWindow& MainWindow::preferences_window() {
    // First open: build now. By the time a user clicks Prefs the engine has
    // long realised, so the palette/parameter tables are full and this first
    // build is the only one — section order stays the constructor order and
    // every engine-fed list is populated (the eager-construction bug: lists
    // built pre-realise came up empty and had to be rebuilt, which re-ordered
    // the sidebar pages).
    if (!m_preferences_window) {
        m_preferences_window = std::make_unique<PreferencesWindow>(m_canvas.bridge, m_canvas.dwell_handler.get());
        m_preferences_window->signal_close_request().connect(
            [this]() {
                m_preferences_window->set_visible(false);
                return true;
            },
            false);
        // RFC 0015: keyboard-mode opacity slider in Preferences → Output reads
        // and writes MainWindow's persisted value (live while keyboard mode on).
        m_preferences_window->set_keyboard_opacity_access([this]() { return keyboard_opacity(); },
                                                          [this](double v) { set_keyboard_opacity(v); });
        // RFC 0006: appearance controls (palette + canvas font) live in
        // Preferences → Customization. The font callback applies the picked
        // family/style to renderer + engine.
        m_preferences_window->set_appearance_handler([this](const Glib::ustring& family, bool italic, bool bold) {
            const auto slant = italic ? Cairo::ToyFontFace::Slant::ITALIC : Cairo::ToyFontFace::Slant::NORMAL;
            const auto weight = bold ? Cairo::ToyFontFace::Weight::BOLD : Cairo::ToyFontFace::Weight::NORMAL;
            m_canvas.bridge->set_canvas_font(family, slant, weight);
        });
        // Re-read footer widgets after "Reset engine settings to defaults"
        // (dasher_reset_settings fires change notifications, but nothing pushes
        // them into the synced widgets yet).
        m_preferences_window->OnSettingsReset.connect([this]() {
            m_alphabet_chooser.update_from_bridge();
            update_speed_display();
            m_learning_switch.update_from_bridge();
        });
    }
    return *m_preferences_window;
}

void MainWindow::set_keyboard_opacity(double v) {
    // Read-modify-write: load the current settings (which may have been
    // changed by the Preferences window since startup), apply this one
    // change, then save. Saving a startup-time snapshot would clobber any
    // concurrent preference update — the update-check toggle was the bug.
    ui::UiSettings settings = ui::UiSettings::load();
    settings.set_keyboard_opacity(v);
    settings.save();
    // Refresh the cached value used for the live window opacity.
    m_ui_settings = settings;
    if (m_direct_mode_active) {
        KeyboardWindowX11::set_opacity(*this, v); // live, like Windows/Apple
    }
}

// ── Saved window geometry (issue #74) ─────────────────────────────────────

void MainWindow::capture_geometry(ui::WindowGeometry& g) {
    const int w = get_width();
    const int h = get_height();
    if (w < 50 || h < 50) return; // not mapped yet / degenerate
    g.w = w;
    g.h = h;
    g.valid = true;
    g.maximized = is_maximized();
    // Position via XLib (GTK4 removed gtk_window_get_position). Off X11 the
    // window keeps its size memory but not its placement — Wayland compositors
    // own positioning anyway.
    int x = 0, y = 0;
    if (WindowPlacementX11::query(*this, x, y)) {
        g.x = x;
        g.y = y;
        g.has_position = true;
    }
}

void MainWindow::save_geometry_for_current_mode() {
    ui::WindowGeometry g;
    capture_geometry(g);
    if (!g.valid) return;
    ui::UiSettings settings = ui::UiSettings::load();
    if (m_direct_mode_active)
        settings.set_keyboard_geometry(g);
    else
        settings.set_window_geometry(g);
    settings.save();
    m_ui_settings = settings;
}

void MainWindow::clamp_geometry_to_monitor(ui::WindowGeometry& g) {
    // Guard against restoring onto a disconnected monitor or an off-screen
    // position (Dasher-GTK #80: a saved geometry whose window hangs off the
    // bottom of a small display was silently skipped and the app came back
    // at the WM's default placement — "doesn't remember"). Clamp to the
    // nearest monitor so the restore always lands somewhere reachable.
    auto display = Gdk::Display::get_default();
    if (!display) return;
    auto monitors = display->get_monitors();
    if (!monitors) return;

    const int cx = g.x + g.w / 2;
    const int cy = g.y + g.h / 2;

    // The monitor whose bounds contain the centre, else the nearest one.
    std::optional<Gdk::Rectangle> best;
    long best_dist = -1;
    const guint n = monitors->get_n_items();
    for (guint i = 0; i < n; i++) {
        auto monitor = std::dynamic_pointer_cast<Gdk::Monitor>(monitors->get_object(i));
        if (!monitor) continue;
        Gdk::Rectangle bounds;
        monitor->get_geometry(bounds);
        const bool inside = cx >= bounds.get_x() && cx < bounds.get_x() + bounds.get_width() && cy >= bounds.get_y() &&
                            cy < bounds.get_y() + bounds.get_height();
        if (inside) return; // centre already on a live monitor
        const long dx = std::max({bounds.get_x() - cx, 0, cx - (bounds.get_x() + bounds.get_width())});
        const long dy = std::max({bounds.get_y() - cy, 0, cy - (bounds.get_y() + bounds.get_height())});
        const long dist = dx * dx + dy * dy;
        if (best_dist < 0 || dist < best_dist) {
            best_dist = dist;
            best = bounds;
        }
    }
    if (!best) return;

    // Slide the position so the centre lands inside the nearest monitor;
    // the size is untouched (the WM still enforces its own limits).
    g.x = std::clamp(cx, best->get_x(), best->get_x() + best->get_width() - 1) - g.w / 2;
    g.y = std::clamp(cy, best->get_y(), best->get_y() + best->get_height() - 1) - g.h / 2;
}

void MainWindow::apply_geometry(const ui::WindowGeometry& g, bool live) {
    if (live) {
        // Mapped window: X11 configure request (no-op under Wayland).
        if (g.has_position) {
            auto clamped = g;
            clamp_geometry_to_monitor(clamped);
            WindowPlacementX11::move_to(*this, clamped.x, clamped.y, clamped.w, clamped.h);
        } else {
            WindowPlacementX11::resize(*this, g.w, g.h);
        }
        return;
    }
    // Pre-map: default size (and the caller handles maximize).
    set_default_size(g.w, g.h);
}

bool MainWindow::on_close_request() {
    // Last chance to persist where the user left the window (issue #74).
    save_geometry_for_current_mode();
    return Gtk::Window::on_close_request(); // false = allow the close
}
