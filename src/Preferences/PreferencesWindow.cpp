#include "PreferencesWindow.h"
#include "i18n.h"
#include "UiSettings.h"
#include <cstdlib>
#include <fstream>
#include <filesystem>
#include <iomanip>
#ifdef ENABLE_NLS
#include <locale.h>
#endif
#include "Analytics/AnalyticsClient.h"
#include "Output/TtsService.h"
#include "Input/DwellClickHandler.h"
#include "UIComponents/PopoverMenuButtonInfo.h"
#ifdef HAS_TTS_DOWNLOAD
#include "Speech/SherpaModelBrowser.h"
#endif
#include <gtkmm/checkbutton.h>
#include <gtkmm/dropdown.h>
#include <gtkmm/stringlist.h>
#include <gtkmm/scale.h>
#include <gtkmm/adjustment.h>
#include <gtkmm/button.h>
#include <gtkmm/entry.h>
#include <gtkmm/switch.h>
#include <gtkmm/label.h>
#include <gtkmm/filedialog.h>
#include <gtkmm/filefilter.h>
#include <gtkmm/alertdialog.h>
#include <gtk/gtk.h>
#include <giomm/liststore.h>
#include <functional>
#include <sstream>
#include <algorithm>
#include <mutex>
#include <thread>
#include <glibmm/main.h>
#include <cstdio>
#include <cmath>

// The translation of text that has markup in it, or the English when the
// translation's markup doesn't parse (es and it each have one like that): the
// label would be left empty, or in the old language after a switch.
static const char* markup_tr(const char* msgid) {
    const char* translated = _(msgid);
    return pango_parse_markup(translated, -1, 0, nullptr, nullptr, nullptr, nullptr) ? translated : msgid;
}

static std::vector<std::string> parse_json_keys(const std::string& json) {
    std::vector<std::string> keys;
    if (json.size() < 2 || json[0] != '[') return keys;
    std::string inner = json.substr(1, json.size() - 2);
    std::stringstream ss(inner);
    std::string token;
    while (std::getline(ss, token, ',')) {
        size_t start = token.find('"');
        size_t end = token.rfind('"');
        if (start != std::string::npos && end > start) {
            keys.push_back(token.substr(start + 1, end - start - 1));
        }
    }
    return keys;
}

static std::string build_credentials_json(const std::vector<std::string>& keys,
                                          const std::vector<Gtk::Entry*>& entries) {
    std::string json = "{";
    for (size_t i = 0; i < keys.size() && i < entries.size(); i++) {
        if (i > 0) json += ",";
        json += "\"" + keys[i] + "\":\"" + entries[i]->get_text() + "\"";
    }
    json += "}";
    return json;
}

static std::string prettify_key(const std::string& key) {
    std::string result;
    for (size_t i = 0; i < key.size(); i++) {
        if (i > 0 && std::isupper(key[i])) result += ' ';
        result += key[i];
    }
    if (!result.empty()) result[0] = std::toupper(result[0]);
    return result;
}

PreferencesWindow::~PreferencesWindow() {
    // The rate readout timer must not fire into a destroyed window: GLib
    // still dispatches a timeout that is due in the main loop iteration
    // that destroys it (a quit signal with Preferences open, #136).
    m_rate_timer_conn.disconnect();
    // Closing the prefs window with a model browser open left the
    // browser alive with callbacks into freed speech-section widgets
    // (one of the GTK_IS_LABEL critical paths). Its own destructor
    // cancels any download and joins the worker. Only possible where
    // the browser exists (HAS_TTS_DOWNLOAD builds).
#ifdef HAS_TTS_DOWNLOAD
    if (m_model_browser) {
        delete m_model_browser;
        m_model_browser = nullptr;
    }
#endif
}

PreferencesWindow::PreferencesWindow(std::shared_ptr<DasherBridge> bridge, DwellClickHandler* dwell_handler)
    : m_bridge(bridge), m_dwell_handler(dwell_handler) {
    set_child(m_layout);
    localize(*this, [this]() { set_title(_("Dasher Preferences")); });
    set_default_size(600, 500);
    m_layout.append(m_sidebar);
    m_layout.append(m_stack);
    m_sidebar.set_stack(m_stack);

    rebuild_sections();
    add_speech_section();
    add_locale_section();
    add_privacy_section();

    // Adaptive learning keeps appending while the window is hidden, so the
    // training size readout would go stale between showings.
    signal_map().connect([this]() { refresh_training_row(); });

    auto* scrolled_help = Gtk::make_managed<Gtk::ScrolledWindow>();
    auto* help_box = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::VERTICAL, 8);
    help_box->set_margin(12);
    auto* about = Gtk::make_managed<Gtk::Label>("");
    localize(*about, [about]() {
        about->set_markup(std::string(markup_tr("<big><b>Dasher v6</b></big>\n")) + _("GTK Edition"));
    });
    about->set_justify(Gtk::Justification::CENTER);
    help_box->append(*about);
    scrolled_help->set_child(*help_box);
    m_stack.add(*scrolled_help, "help");
    localize(*scrolled_help, [this, scrolled_help]() { m_stack.get_page(*scrolled_help)->set_title(_("About")); });

    // Record which settings tab the user opens (opt-in gated in AnalyticsClient).
    m_stack.property_visible_child().signal_changed().connect([this]() {
        Gtk::Widget* child = m_stack.get_visible_child();
        if (!child) return;
        auto page = m_stack.get_page(*child);
        if (!page) return;
        analytics::AnalyticsClient::instance().capture("settings_viewed",
                                                       {{"tab_name", std::string(page->get_title())}});
    });

    // Refresh the Settings -> Output typing-rate readout ~2 Hz while this window is
    // open (the engine keeps a 5s rolling window). Moved from the footer (issue #35).
    m_rate_timer_conn = Glib::signal_timeout().connect(
        [this]() -> bool {
            update_rate_readout();
            return true;
        },
        500);
}

bool PreferencesWindow::load_update_check_pref() {
    // The enabled flag lives in ui.conf (UiSettings) — the same source the
    // launch-time check reads — so the switch always shows the real
    // effective preference.
    return ui::UiSettings::load().update_checks_enabled();
}

void PreferencesWindow::set_keyboard_opacity_access(std::function<double()> get, std::function<void(double)> set) {
    m_keyboard_opacity_get = std::move(get);
    m_keyboard_opacity_set = std::move(set);
}

void PreferencesWindow::set_appearance_handler(
    std::function<void(const Glib::ustring& family, bool italic, bool bold)> on_font_changed) {
    m_on_font_changed = std::move(on_font_changed);
}

void PreferencesWindow::update_rate_readout() {
    if (!m_rate_value || !get_visible()) return;
    // Engine-reported live rate over its 5s window (WPM = CPS * 12, RFC 0012);
    // the separator is a UTF-8 middle dot (\xc2\xb7).
    double cps = m_bridge->get_cps();
    double wpm = m_bridge->get_wpm();
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.1f cps \xc2\xb7 %d wpm", cps, static_cast<int>(std::llround(wpm)));
    m_rate_value->set_text(buf);
}

// Human-readable byte count for the training row. A free function on purpose:
// a captured local lambda would dangle in the async dialog callbacks that
// outlive rebuild_sections().
static Glib::ustring training_format_size(uintmax_t bytes) {
    std::ostringstream os;
    if (bytes < 1024)
        os << bytes << " B";
    else if (bytes < 1024 * 1024)
        os << (bytes / 1024) << " KB";
    else
        os << std::fixed << std::setprecision(1) << (bytes / 1048576.0) << " MB";
    return os.str();
}

void PreferencesWindow::refresh_training_row() {
    if (!m_training_size_label || !m_training_export_btn || !m_training_reset_btn || !m_bridge) return;
    const std::string path = m_bridge->get_training_path();
    std::error_code ec;
    const uintmax_t size = path.empty() ? 0 : std::filesystem::file_size(path, ec);
    const bool have = !path.empty() && !ec && size > 0;
    m_training_size_label->set_text(have ? training_format_size(size) : _("No user training data yet"));
    m_training_export_btn->set_sensitive(have);
    m_training_reset_btn->set_sensitive(have);
}

void PreferencesWindow::rebuild_sections() {
    // Detach the sidebar before tearing pages out of the stack (issue #42, fix
    // by @owenpkent in #43). GtkStackSidebar tracks the stack's pages model,
    // and on GTK 4.14 the handler it runs during gtk_stack_remove ends up
    // calling g_signal_handlers_disconnect_matched on a stale instance,
    // segfaulting on the very first removal. The pages themselves are still
    // live widgets, so taking the sidebar out of the loop is enough;
    // re-attach once the stack is quiet again and it repopulates from the
    // rebuilt pages.
    m_sidebar.unset_stack();
    for (auto* w : m_dynamic_pages) {
        m_stack.remove(*w);
    }
    m_sidebar.set_stack(m_stack);
    m_dynamic_pages.clear();
    m_rate_value = nullptr; // rebuilt below with the Output section
    // Training widgets are about to be destroyed with their pages; async
    // dialog callbacks still in flight null-check through these members.
    m_training_size_label = nullptr;
    m_training_status = nullptr;
    m_training_export_btn = nullptr;
    m_training_reset_btn = nullptr;

    struct GroupDef {
        std::string id;
        std::string label;
        std::string group; // the engine's name for it: never translated
    };

    std::vector<GroupDef> groups = {
        {"customization", _("Customization"), "Customization"},
        {"input", _("Input"), "Input"},
        {"language", _("Language"), "Language"},
        {"output", _("Output"), "Output"},
        {"gamemode", _("Game Mode"), "Game Mode"},
    };

    // Control Mode (RFC 0021 / issue #109) is rendered by a deliberate
    // hand-built row inside the Input section below, so the generic loop
    // skips it there (exclude_key) — before this it appeared as an
    // accidental mid-list row labelled by the engine's human name with a
    // description that never mentioned selection, the capability this
    // frontend actually adds.
    const int control_mode_key = m_bridge->find_parameter_key("BP_CONTROL_MODE");

    for (auto& g : groups) {
        auto* scrolled = Gtk::make_managed<Gtk::ScrolledWindow>();
        auto* section = Gtk::make_managed<SettingsSection>(g.label, m_bridge, g.group, /*subgroup_filter=*/"",
                                                           g.id == "input" ? control_mode_key : -1);
        if (g.id == "input" && control_mode_key >= 0) {
            // RFC 0021: Control Mode gets a deliberate, discoverable row at
            // the top of Input (mirroring the dwell-to-click row pattern):
            // a catalogue-localised label + a description that says what it
            // actually adds — Select/Move/Delete editing commands on the
            // canvas. The switch itself is the engine parameter via
            // SyncedSwitch, so persistence, the engine link and the
            // setting_changed telemetry all match the generic rows.
            const auto info = m_bridge->find_parameter_info("BP_CONTROL_MODE");
            auto* row = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 8);
            row->set_margin_top(4);
            row->set_margin_bottom(4);

            // Catalogue msgid (32 locales — key control_mode_tooltip); the
            // engine's own human name is English-only today.
            auto* name_label = Gtk::make_managed<Gtk::Label>(_("Control mode"));
            name_label->set_halign(Gtk::Align::START);
            name_label->set_hexpand(true);
            row->append(*name_label);

            row->append(*Gtk::make_managed<SyncedSwitch>(info.key, info.name, m_bridge));

            // Description deliberately NOT _()-wrapped: the shared catalogue
            // has no string for it and a local .po edit would break the
            // strings-freshness pipeline (same English-only precedent as the
            // dwell-to-click and typing-rate descriptions; next catalogue
            // batch should pick it up as a new key).
            row->append(*Gtk::make_managed<PopoverMenuButtonInfo>(
                "Adds Select, Move and Delete editing commands to the Dasher canvas. Navigate into the Control "
                "node while writing to select a character, word, paragraph or all text, move the cursor, or "
                "delete — without the toolbar. Works in the output pane and in Keyboard mode (typing into other "
                "apps)."));

            section->prepend(*row);
        }
        // Dwell-to-click is a GTK-side input mode (no backing DasherCore parameter,
        // so SettingsSection can't auto-render it). Hand-build its toggle here so it
        // lives under Input alongside the engine's input settings, instead of in the
        // footer bar (issue #35). The row mirrors SettingsSection's layout.
        if (g.id == "input" && m_dwell_handler) {
            auto* row = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 8);
            row->set_margin_top(4);
            row->set_margin_bottom(4);

            auto* name_label = Gtk::make_managed<Gtk::Label>(_("Dwell to click"));
            name_label->set_halign(Gtk::Align::START);
            name_label->set_hexpand(true);
            row->append(*name_label);

            auto* dwell_switch = Gtk::make_managed<Gtk::Switch>();
            dwell_switch->set_valign(Gtk::Align::CENTER);
            dwell_switch->set_active(m_dwell_handler->get_enabled());
            dwell_switch->property_active().signal_changed().connect(
                [this, dwell_switch]() { m_dwell_handler->set_enabled(dwell_switch->get_active()); });
            row->append(*dwell_switch);

            row->append(*Gtk::make_managed<PopoverMenuButtonInfo>(
                "Hover in one spot to trigger a click, instead of pressing a button or switch."));

            section->append(*row);
        }
        // Appearance controls (colour palette + canvas font) hosted here per
        // RFC 0006 — the same placement Dasher-Windows and Dasher-Apple use —
        // instead of the old footer-bar cluster. Owned by this window so the
        // reset-rebuild can't tear them out from under anyone.
        if (g.id == "customization") {
            auto* row = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 12);
            row->set_margin_top(4);
            row->set_margin_bottom(4);

            auto* palette = Gtk::make_managed<SyncedColorDropdown>(m_bridge);
            m_reset_color_chooser = palette;
            row->append(*palette);

            auto* font_btn = Gtk::make_managed<Gtk::FontDialogButton>(Gtk::FontDialog::create());
            m_reset_font_btn = font_btn;
            font_btn->property_font_desc().signal_changed().connect([this, font_btn]() {
                if (!m_on_font_changed) return;
                Pango::FontDescription font = font_btn->get_font_desc();
                const bool italic = font.get_style() != Pango::Style::NORMAL;
                const bool bold = font.get_weight() != Pango::Weight::NORMAL;
                m_on_font_changed(font.get_family(), italic, bold);
            });
            row->append(*font_btn);

            section->append(*row);
        }
        if (g.id == "language") {
            // Training data management (issue #83, DasherCore#84/#85/#86):
            // everything binds to the ENGINE-OWNED training path — the one
            // file adaptive learning appends to — never a derived location.
            // Import persists FIRST (the file is the source of truth at
            // startup; a live-model failure converges at next launch, the
            // reverse order could lose the text), then trains the live
            // model, matching Dasher-Windows #54's ordering. Widgets are
            // tracked in members and nulled on rebuild: async dialog
            // callbacks may outlive a rebuild_sections() pass and must go
            // through refresh_training_row()/null checks.
            auto* row = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 8);
            row->set_margin_top(4);
            row->set_margin_bottom(4);

            auto* name_label = Gtk::make_managed<Gtk::Label>(_("Training Data"));
            name_label->set_halign(Gtk::Align::START);
            name_label->set_hexpand(true);
            row->append(*name_label);

            m_training_size_label = Gtk::make_managed<Gtk::Label>("");
            m_training_size_label->add_css_class("dim-label");
            m_training_size_label->set_valign(Gtk::Align::CENTER);
            row->append(*m_training_size_label);

            row->append(*Gtk::make_managed<PopoverMenuButtonInfo>(
                // Catalogue msgid (33 locales) — do not reword locally; the
                // reset nuance lives in the dialog detail + status strings.
                _("Import adds text to the language model (appends to existing learning). Export saves your "
                  "accumulated training data for backup or transfer. Reset deletes custom training data — the model "
                  "returns to its built-in defaults on next launch.")));

            section->append(*row);

            auto* btns = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 8);
            auto* import_btn = Gtk::make_managed<Gtk::Button>(_("Import Training Text"));
            m_training_export_btn = Gtk::make_managed<Gtk::Button>(_("Export Training Text"));
            m_training_reset_btn = Gtk::make_managed<Gtk::Button>(_("Reset Training Data"));
            btns->append(*import_btn);
            btns->append(*m_training_export_btn);
            btns->append(*m_training_reset_btn);
            section->append(*btns);

            m_training_status = Gtk::make_managed<Gtk::Label>("");
            m_training_status->set_halign(Gtk::Align::START);
            m_training_status->set_wrap(true);
            m_training_status->add_css_class("dim-label");
            section->append(*m_training_status);

            refresh_training_row();

            import_btn->signal_clicked().connect([this]() {
                auto dialog = Gtk::FileDialog::create();
                dialog->set_title(_("Import Training Text"));
                auto filter = Gtk::FileFilter::create();
                filter->set_name(_("Text files"));
                filter->add_pattern("*.txt");
                auto filters = Gio::ListStore<Gtk::FileFilter>::create();
                filters->append(filter);
                dialog->set_filters(filters);
                dialog->open(*this, [this, dialog](const Glib::RefPtr<Gio::AsyncResult>& result) {
                    // This callback can fire after a rebuild_sections() pass
                    // destroyed the widgets; every touch goes through the
                    // null-checked members.
                    try {
                        const auto file = dialog->open_finish(result);
                        if (!file) return;
                        const std::string path = file->get_path();
                        if (path.empty()) return;
                        const std::string training_pre = m_bridge->get_training_path();
                        // Cap BEFORE reading: the slurp below runs on the UI
                        // thread, so an oversized file must be rejected
                        // without being read (loop-2 review).
                        // Self-import (an Export round-trip) would append the
                        // file to itself and double every count. ec overloads:
                        // the throwing weakly_canonical would escape a catch
                        // that only handles Glib::Error.
                        std::error_code ec_a, ec_b;
                        const auto canon_src = std::filesystem::weakly_canonical(std::filesystem::path(path), ec_a);
                        const auto canon_dst =
                            std::filesystem::weakly_canonical(std::filesystem::path(training_pre), ec_b);
                        // Both must have resolved: two failures both yield empty
                        // paths and would false-positive as "already yours".
                        if (!ec_a && !ec_b && canon_src == canon_dst) {
                            if (m_training_status)
                                m_training_status->set_text(_("That file already is your training data."));
                            return;
                        }
                        constexpr uintmax_t kMaxImportBytes = 10ull * 1024 * 1024;
                        std::error_code ec_sz;
                        const uintmax_t fsize = std::filesystem::file_size(path, ec_sz);
                        if (!ec_sz && fsize > kMaxImportBytes) {
                            if (m_training_status)
                                m_training_status->set_text(
                                    _("The file is too large (over 10 MB) to import as training text."));
                            return;
                        }
                        std::ifstream in(path, std::ios::binary);
                        if (!in) {
                            if (m_training_status) m_training_status->set_text(_("Could not open the selected file."));
                            return;
                        }
                        // Bounded read: covers streams that lie about their
                        // size AND non-terminating ones (FIFO/char device via
                        // a typed path) — either way at most cap+1 bytes are
                        // pulled, and the UI thread cannot hang.
                        std::string text;
                        {
                            std::istreambuf_iterator<char> it(in), end;
                            const uintmax_t limit = kMaxImportBytes + 1;
                            for (uintmax_t i = 0; i < limit && it != end; ++i, ++it)
                                text.push_back(*it);
                        }
                        if (in.bad()) {
                            if (m_training_status) m_training_status->set_text(_("Could not read the selected file."));
                            return;
                        }
                        if (text.empty()) {
                            if (m_training_status) m_training_status->set_text(_("The selected file is empty."));
                            return;
                        }
                        const std::string training = training_pre;
                        if (training.empty()) {
                            if (m_training_status)
                                m_training_status->set_text(
                                    _("Training is not available yet — try again once the canvas has rendered."));
                            return;
                        }
                        if (static_cast<uintmax_t>(text.size()) > kMaxImportBytes) {
                            if (m_training_status)
                                m_training_status->set_text(
                                    _("The file is too large (over 10 MB) to import as training text."));
                            return;
                        }
                        // Persist first — see the comment above the section.
                        std::error_code ec;
                        std::filesystem::create_directories(std::filesystem::path(training).parent_path(), ec);
                        {
                            // Boundary: the engine appends raw buffers with
                            // no trailing newline, so an existing file may
                            // end mid-line — start the import on a fresh one.
                            bool needs_newline = false;
                            {
                                std::ifstream probe(training, std::ios::binary);
                                probe.seekg(-1, std::ios::end);
                                char last = '\n';
                                if (probe && probe.get(last) && last != '\n') needs_newline = true;
                            }
                            std::ofstream out(training, std::ios::app | std::ios::binary);
                            if (needs_newline) out << '\n';
                            out << text << "\n";
                            out.flush();
                            if (!out) {
                                if (m_training_status)
                                    m_training_status->set_text(_("Could not write the training data."));
                                return;
                            }
                        }
                        const int rc = m_bridge->import_training_text(text);
                        if (m_training_status) {
                            m_training_status->set_text(
                                rc == 0 ? Glib::ustring::compose(_("Imported %1 of training text"),
                                                                 training_format_size(text.size()))
                                        : Glib::ustring::compose(_("Imported %1 — applies fully on next launch"),
                                                                 training_format_size(text.size())));
                        }
                        refresh_training_row();
                    } catch (const Glib::Error& err) {
                        // Cancel is the most common way this dialog ends —
                        // open_finish throws GtkDialogError::DISMISSED for it
                        // (GTK4 C enum; this gtkmm ships no C++ wrapper).
                        // Anything else is a real failure to report.
                        if (err.domain() == gtk_dialog_error_quark() && err.code() == GTK_DIALOG_ERROR_DISMISSED)
                            return;
                        if (m_training_status) m_training_status->set_text(_("Could not open the selected file."));
                    }
                });
            });

            m_training_export_btn->signal_clicked().connect([this]() {
                const std::string training = m_bridge->get_training_path();
                if (training.empty() || !std::filesystem::exists(training)) return;
                auto dialog = Gtk::FileDialog::create();
                dialog->set_title(_("Export Training Text"));
                dialog->set_initial_name("dasher_training.txt");
                dialog->save(*this, [this, dialog, training](const Glib::RefPtr<Gio::AsyncResult>& result) {
                    try {
                        const auto file = dialog->save_finish(result);
                        if (!file) return;
                        const std::string path = file->get_path();
                        if (path.empty()) return;
                        // Canonical compare, not raw strings ("./x" vs the
                        // absolute path would slip through).
                        std::error_code ec_x, ec_y;
                        const auto ex_src = std::filesystem::weakly_canonical(std::filesystem::path(path), ec_x);
                        const auto ex_dst = std::filesystem::weakly_canonical(std::filesystem::path(training), ec_y);
                        if (!ec_x && !ec_y && ex_src == ex_dst) return;
                        std::error_code ec;
                        std::filesystem::copy_file(training, path, std::filesystem::copy_options::overwrite_existing,
                                                   ec);
                        if (m_training_status)
                            m_training_status->set_text(ec ? _("Could not write the export file.")
                                                           : _("Training data exported."));
                    } catch (const Glib::Error&) {
                        // dismissed
                    }
                });
            });

            m_training_reset_btn->signal_clicked().connect([this]() {
                auto dialog = Gtk::AlertDialog::create(_("Reset Training Data?"));
                // Catalogue key this_deletes_your_accumulated_training_data_for_every_
                // alphab… (the honest DasherCore#87 variant — English-only until the
                // next translate batch). Copy is deliberately careful: the files are
                // deleted, but text typed since the last context switch is still in
                // the engine's pending buffer and gets flushed back at exit until the
                // engine grows dasher_reset_training.
                dialog->set_detail(_("This deletes your accumulated training data for every "
                                     "alphabet. Predictions keep the influence of very recent "
                                     "typing."));
                dialog->set_buttons({"_Cancel", "_Reset"});
                dialog->set_default_button(0);
                dialog->set_cancel_button(0);
                dialog->choose(*this, [this, dialog](const Glib::RefPtr<Gio::AsyncResult>& result) {
                    if (dialog->choose_finish(result) != 1) return;
                    const std::string training = m_bridge->get_training_path();
                    if (training.empty()) return;
                    std::error_code ec;
                    const auto dir = std::filesystem::path(training).parent_path();
                    int removed = 0;
                    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
                        const std::string name = entry.path().filename().string();
                        if (entry.is_regular_file(ec) && name.rfind("training_", 0) == 0 && name.size() > 4 &&
                            name.compare(name.size() - 4, 4, ".txt") == 0) {
                            std::filesystem::remove(entry.path(), ec);
                            if (!ec)
                                removed++;
                            else
                                ec.clear();
                        }
                    }
                    if (m_training_status) {
                        m_training_status->set_text(removed > 0
                                                        ? _("Training data deleted — restart Dasher to fully apply")
                                                        : _("No user training data yet"));
                    }
                    refresh_training_row();
                    analytics::AnalyticsClient::instance().capture("training_reset");
                });
            });
        }
        if (g.id == "output") {
            // Typing-rate readout, moved here from the footer (issue #35 / RFC 0012):
            // a live CPS/WPM value in subtle text, with a Reset that clears the
            // engine's rolling window via dasher_reset_cps (DasherCore v0.1.9).
            auto* row = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 8);
            row->set_margin_top(4);
            row->set_margin_bottom(4);

            auto* name_label = Gtk::make_managed<Gtk::Label>(_("Typing rate"));
            name_label->set_halign(Gtk::Align::START);
            name_label->set_hexpand(true);
            row->append(*name_label);

            m_rate_value = Gtk::make_managed<Gtk::Label>("-");
            m_rate_value->add_css_class("dim-label"); // subtle text (issue #35)
            m_rate_value->set_valign(Gtk::Align::CENTER);
            row->append(*m_rate_value);

            auto* reset_btn = Gtk::make_managed<Gtk::Button>(_("Reset"));
            reset_btn->set_valign(Gtk::Align::CENTER);
            reset_btn->signal_clicked().connect([this]() {
                m_bridge->reset_cps();
                update_rate_readout();
            });
            row->append(*reset_btn);

            row->append(*Gtk::make_managed<PopoverMenuButtonInfo>(
                "Live characters-per-second and words-per-minute over the last few seconds. "
                "Reset restarts the measurement."));

            section->append(*row);
            update_rate_readout();

            // Keyboard-mode window opacity (RFC 0015 parity with
            // Dasher-Windows' "Keyboard Mode Opacity" and Apple's directOpacity
            // slider): live-updates the keyboard-mode window, persisted
            // frontend-side. Only meaningful where the compositor supports it
            // (X11); harmless elsewhere.
            if (m_keyboard_opacity_get) {
                auto* op_row = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 8);
                op_row->set_margin_top(4);
                op_row->set_margin_bottom(4);

                auto* op_label = Gtk::make_managed<Gtk::Label>(_("Keyboard mode opacity"));
                op_label->set_halign(Gtk::Align::START);
                op_label->set_hexpand(true);
                op_row->append(*op_label);

                auto* pct_label = Gtk::make_managed<Gtk::Label>("85%");
                auto adj = Gtk::Adjustment::create(m_keyboard_opacity_get() * 100.0, 20.0, 100.0, 5.0, 10.0, 0.0);
                auto* scale = Gtk::make_managed<Gtk::Scale>(adj, Gtk::Orientation::HORIZONTAL);
                scale->set_hexpand(true);
                scale->set_size_request(160, -1);
                scale->set_draw_value(false);
                scale->set_valign(Gtk::Align::CENTER);
                op_row->append(*scale);
                op_row->append(*pct_label);

                scale->signal_value_changed().connect([this, adj, pct_label]() {
                    const double pct = adj->get_value();
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "%d%%", static_cast<int>(pct));
                    pct_label->set_text(buf);
                    if (m_keyboard_opacity_set) m_keyboard_opacity_set(pct / 100.0);
                });

                op_row->append(*Gtk::make_managed<PopoverMenuButtonInfo>(
                    "How opaque the Dasher window is in Keyboard mode, so it can overlay the app you are "
                    "typing into. Applies live."));

                section->append(*op_row);
            }
        }
        scrolled->set_child(*section);
        scrolled->set_vexpand(true);
        scrolled->set_hexpand(true);
        m_stack.add(*scrolled, g.id, g.label);
        m_dynamic_pages.push_back(scrolled);
    }
}

// Speech / TTS page. Built ONCE in the constructor and deliberately NOT part
// of m_dynamic_pages: localize() keeps its text current, and tearing it down
// mid-rebuild is the use-after-free family behind issue #42 (the engine
// dropdown's notify::selected can fire during dispose, when sibling widgets
// captured by rebuild_creds — creds_box first in child order — are already
// freed; cf. 0f0f793). Keeping it alive also avoids re-instantiating
// TtsService on every locale change.
void PreferencesWindow::add_speech_section() {
    auto* scrolled_speech = Gtk::make_managed<Gtk::ScrolledWindow>();
    auto* speech_box = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::VERTICAL, 8);
    speech_box->set_margin(12);

    auto* speech_title = Gtk::make_managed<Gtk::Label>("");
    localize(*speech_title, [speech_title]() { speech_title->set_markup(markup_tr("<b>Speech Settings</b>")); });
    speech_title->set_halign(Gtk::Align::START);
    speech_box->append(*speech_title);

    auto tts = std::make_shared<TtsService>();
    // NOTE: the cloud-credential widgets below ("Credentials", "Connect", the
    // per-engine key labels, and the no-TTS fallback message) are deliberately
    // NOT localised: the TTS backend is slated for rework, so these strings
    // will change. Only strings already in the shared catalogue are wrapped.
    if (tts->is_available()) {
        auto engines = tts->get_engines();
        std::vector<Glib::ustring> engine_names;
        for (auto& e : engines) {
            engine_names.push_back(e.name.empty() ? e.id : e.name);
        }

        auto* engine_label = Gtk::make_managed<Gtk::Label>();
        localize(*engine_label, [engine_label]() { engine_label->set_text(_("TTS Engine")); });
        engine_label->set_halign(Gtk::Align::START);
        speech_box->append(*engine_label);

        auto engine_list = Gtk::StringList::create(engine_names);
        auto* engine_dropdown = Gtk::make_managed<Gtk::DropDown>(engine_list);
        speech_box->append(*engine_dropdown);

        auto* creds_box = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::VERTICAL, 4);
        speech_box->append(*creds_box);

        auto cred_keys = std::make_shared<std::vector<std::string>>();
        auto cred_entries = std::make_shared<std::vector<Gtk::Entry*>>();

        auto* voice_label = Gtk::make_managed<Gtk::Label>();
        localize(*voice_label, [voice_label]() { voice_label->set_text(_("Voice")); });
        voice_label->set_halign(Gtk::Align::START);
        speech_box->append(*voice_label);

        auto voice_list = Gtk::StringList::create({});
        auto* voice_dropdown = Gtk::make_managed<Gtk::DropDown>(voice_list);
        speech_box->append(*voice_dropdown);

        // Engine switching + voice enumeration run OFF the UI thread:
        // sherpa's tts_create loads an ONNX model (and provisions the
        // G2P bundle on first use) — seconds of work that froze the
        // whole window (and visually detached the engine dropdown on
        // X11). Jobs serialize on one mutex so the TtsService context
        // is never touched concurrently; the UI half runs via
        // signal_idle holding only the StringList ref (kept alive by
        // the RefPtr capture, so closing the window mid-load cannot
        // leave the idle holding a dead widget).
        auto apply_engine = [tts, voice_list](std::string engine_id, std::string credentials) {
            static std::mutex serial;
            std::thread([tts, voice_list, id = std::move(engine_id), creds = std::move(credentials)]() {
                std::lock_guard<std::mutex> lock(serial);
                if (creds.empty()) {
                    tts->set_engine(id);
                } else {
                    tts->set_engine(id, creds);
                }
                auto voices = tts->get_voices();
                Glib::signal_idle().connect_once([tts, voice_list, voices = std::move(voices)]() {
                    while (voice_list->get_n_items() > 0)
                        voice_list->remove(0);
                    for (auto& v : voices) {
                        voice_list->append(v.name.empty() ? v.id : v.name);
                    }
                    if (!voices.empty()) {
                        tts->set_voice(voices[0].id);
                    }
                });
            }).detach();
        };

        auto rebuild_creds = [this, creds_box, cred_keys, cred_entries, tts, engines, engine_dropdown, apply_engine]() {
        // An open model browser captures widgets this rebuild frees;
        // close it first (see m_model_browser). Same deferred-delete
        // rule as the close handler — a download-in-progress joins
        // here, so never delete inside this rebuild either. Only
        // possible where the browser exists.
#ifdef HAS_TTS_DOWNLOAD
            if (m_model_browser) {
                Dasher::SherpaModelBrowser* stale = m_model_browser;
                m_model_browser = nullptr;
                stale->hide();
                Glib::signal_idle().connect_once([stale]() { delete stale; });
            }
#endif
            while (creds_box->get_first_child() != nullptr) {
                auto* child = creds_box->get_first_child();
                creds_box->remove(*child);
            }
            cred_keys->clear();
            cred_entries->clear();

            guint idx = engine_dropdown->get_selected();
            if (idx >= engines.size()) return;

            auto& engine = engines[idx];
            auto keys = parse_json_keys(engine.credential_keys_json);

#ifdef HAS_TTS_DOWNLOAD
            if (engine.id == "sherpaonnx") {
                // Provider → model → voice, nothing else. Sherpa's
                // credential keys (modelId, modelPath, threads, …) are
                // engine plumbing and stay out of the UI (parity with
                // Dasher-Apple's modelSection). The chosen model id is
                // kept in shared state — no text entries to type into
                // or go stale.
                auto sherpa_model = std::make_shared<std::string>();
                auto apply_sherpa = [sherpa_model, apply_engine](const std::string& id) {
                    *sherpa_model = id;
                    if (id.empty()) {
                        apply_engine("sherpaonnx", "");
                    } else {
                        apply_engine("sherpaonnx", "{\"modelId\":\"" + id + "\"}");
                    }
                };

                auto* model_lbl = Gtk::make_managed<Gtk::Label>();
                localize(*model_lbl, [model_lbl, sherpa_model]() {
                    model_lbl->set_text(sherpa_model->empty() ? Glib::ustring(_("Default English model"))
                                                              : Glib::ustring::compose(_("Model: %1"), *sherpa_model));
                });
                model_lbl->set_halign(Gtk::Align::START);
                creds_box->append(*model_lbl);

                auto* browse_btn = Gtk::make_managed<Gtk::Button>();
                localize(*browse_btn, [browse_btn]() { browse_btn->set_label(_("Browse Models…")); });
                browse_btn->set_margin_top(4);
                browse_btn->set_margin_bottom(4);
                creds_box->append(*browse_btn);
                browse_btn->signal_clicked().connect([this, tts, apply_sherpa, model_lbl, sherpa_model]() {
                    auto* browser = new Dasher::SherpaModelBrowser(
                        *this, tts, [apply_sherpa, model_lbl, sherpa_model](const std::string& model_id) {
                            apply_sherpa(model_id);
                            model_lbl->set_text(Glib::ustring::compose(_("Model: %1"), model_id));
                            (void)sherpa_model;
                        });
                    m_model_browser = browser;
                    browser->signal_close_request().connect(
                        [this, browser]() {
                            if (m_model_browser == browser) m_model_browser = nullptr;
                            // Hide now, delete on the next idle: "Use
                            // Model" closes the dialog from inside its
                            // own clicked signal, and deleting the
                            // window mid-emission leaves GTK dispatching
                            // on freed widgets (the GTK_IS_LABEL /
                            // GTK_IS_WIDGET criticals).
                            browser->hide();
                            Glib::signal_idle().connect_once([browser]() { delete browser; });
                            return true;
                        },
                        false);
                    browser->show();
                });

                // Configure immediately (off-thread): no credentials
                // means the engine's default model; voices populate
                // when it finishes.
                apply_engine("sherpaonnx", "");
                return;
            }
#endif

            // Shared apply step so the Connect button configures the
            // engine through one path.
            auto apply_creds = std::make_shared<std::function<void()>>();
            *apply_creds = [engine, cred_keys, cred_entries, apply_engine]() {
                auto json = build_credentials_json(*cred_keys, *cred_entries);
                apply_engine(engine.id, json);
            };

            if (keys.empty()) {
                apply_engine(engine.id, "");
                return;
            }

            auto* title = Gtk::make_managed<Gtk::Label>("");
            title->set_markup("<b>Credentials</b>");
            title->set_halign(Gtk::Align::START);
            creds_box->append(*title);

            for (auto& key : keys) {
                auto* lbl = Gtk::make_managed<Gtk::Label>(prettify_key(key) + ":");
                lbl->set_halign(Gtk::Align::START);
                creds_box->append(*lbl);

                auto* entry = Gtk::make_managed<Gtk::Entry>();
                entry->set_hexpand(true);
                creds_box->append(*entry);
                cred_keys->push_back(key);
                cred_entries->push_back(entry);
            }

            auto* connect_btn = Gtk::make_managed<Gtk::Button>("Connect");
            connect_btn->set_halign(Gtk::Align::START);
            connect_btn->set_margin_top(4);
            creds_box->append(*connect_btn);

            connect_btn->signal_clicked().connect([apply_creds]() { (*apply_creds)(); });
        };

        engine_dropdown->property_selected().signal_changed().connect([rebuild_creds]() { rebuild_creds(); });

        voice_dropdown->property_selected().signal_changed().connect([tts, voice_dropdown]() {
            auto voices = tts->get_voices();
            guint idx = voice_dropdown->get_selected();
            if (idx < voices.size()) {
                tts->set_voice(voices[idx].id);
            }
        });

        rebuild_creds();

        auto add_slider = [&](std::function<const char*()> label_text, float min, float max, float def, float step,
                              std::function<void(float)> setter) {
            auto* lbl = Gtk::make_managed<Gtk::Label>();
            localize(*lbl, [lbl, label_text]() { lbl->set_text(label_text()); });
            lbl->set_halign(Gtk::Align::START);
            speech_box->append(*lbl);

            auto adj = Gtk::Adjustment::create(def, min, max, step, step * 5, 0);
            auto* scale = Gtk::make_managed<Gtk::Scale>(adj, Gtk::Orientation::HORIZONTAL);
            scale->set_hexpand(true);
            scale->set_digits(1);
            scale->set_draw_value(true);
            speech_box->append(*scale);

            adj->signal_value_changed().connect(
                [adj, setter = std::move(setter)]() { setter(static_cast<float>(adj->get_value())); });
        };

        add_slider([]() { return _("Rate"); }, 0.1, 3.0, 1.0, 0.1, [tts](float v) { tts->set_rate(v); });
        add_slider([]() { return _("Pitch"); }, 0.1, 3.0, 1.0, 0.1, [tts](float v) { tts->set_pitch(v); });
        add_slider([]() { return _("Volume"); }, 0.0, 2.0, 1.0, 0.1, [tts](float v) { tts->set_volume(v); });

        auto* preview_btn = Gtk::make_managed<Gtk::Button>();
        localize(*preview_btn, [preview_btn]() { preview_btn->set_label(_("Preview")); });
        preview_btn->set_halign(Gtk::Align::START);
        preview_btn->set_margin_top(8);
        speech_box->append(*preview_btn);

        preview_btn->signal_clicked().connect([tts]() {
            tts->stop();
            tts->speak(_("Hello, this is a preview of the selected voice."));
        });

        // ── Pronunciation exceptions (rust-tts-wrapper #125/#131) ────
        // The wrapper applies ~/.rust-tts-wrapper/pronunciations.txt to
        // every utterance automatically (whole-word matching, reloaded
        // on edit). This row surfaces the state and opens the file.
        auto* pron_title = Gtk::make_managed<Gtk::Label>("");
        localize(*pron_title, [pron_title]() { pron_title->set_markup(markup_tr("<b>Pronunciation exceptions</b>")); });
        pron_title->set_halign(Gtk::Align::START);
        pron_title->set_margin_top(8);
        speech_box->append(*pron_title);

        auto* pron_status = Gtk::make_managed<Gtk::Label>("");
        pron_status->set_halign(Gtk::Align::START);
        pron_status->set_wrap(true);
        speech_box->append(*pron_status);

        auto refresh_pron_status = [pron_status]() {
            if (TtsService::pronunciations_active()) {
                int n = TtsService::pronunciations_entry_count();
                if (n > 0)
                    pron_status->set_text(Glib::ustring::compose(_("Active — %1 word overrides"), n));
                else
                    pron_status->set_text(_("Active"));
            } else {
                pron_status->set_text(_("No overrides yet — teach Dasher how words should sound"));
            }
        };
        localize(*pron_status, refresh_pron_status);

        auto* pron_hint = Gtk::make_managed<Gtk::Label>();
        localize(*pron_hint, [pron_hint]() {
            pron_hint->set_text(
                _("One per line:  botox = bow tocks   (or  botox = /ˈboʊ.tɑːks/ for engines with phoneme support)"));
        });
        pron_hint->set_halign(Gtk::Align::START);
        pron_hint->set_wrap(true);
        pron_hint->set_opacity(0.7);
        speech_box->append(*pron_hint);

        auto* pron_btn = Gtk::make_managed<Gtk::Button>();
        localize(*pron_btn, [pron_btn]() { pron_btn->set_label(_("Open overrides file")); });
        pron_btn->set_halign(Gtk::Align::START);
        speech_box->append(*pron_btn);

        pron_btn->signal_clicked().connect([this, refresh_pron_status]() {
            std::string path = TtsService::pronunciations_default_path();
            if (path.empty()) return;
            std::error_code ec;
            std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
            if (!std::filesystem::exists(path, ec)) {
                // Create with a commented template so the editor opens
                // onto something self-explanatory; an all-comment file
                // counts as "no entries" (stays inactive) until the
                // user adds a first line.
                std::ofstream out(path, std::ios::app);
                out << "# Dasher pronunciation exceptions - one per line:\n"
                       "#   word = respell        (works on every engine)\n"
                       "#   word = /ipa/          (engines with phoneme support)\n"
                       "# Example:\n"
                       "#   botox = bow tocks\n";
            }
            char* uri = g_filename_to_uri(path.c_str(), nullptr, nullptr);
            if (uri) {
                g_app_info_launch_default_for_uri(uri, nullptr, nullptr);
                g_free(uri);
            }
            refresh_pron_status();
        });
    } else {
        auto* no_tts =
            Gtk::make_managed<Gtk::Label>("No TTS engine available.\nInstall speech-dispatcher for system TTS.");
        no_tts->set_halign(Gtk::Align::START);
        speech_box->append(*no_tts);
    }

    scrolled_speech->set_child(*speech_box);
    m_stack.add(*scrolled_speech, "speech");
    localize(*scrolled_speech,
             [this, scrolled_speech]() { m_stack.get_page(*scrolled_speech)->set_title(_("Speech")); });
    // Intentionally NOT pushed to m_dynamic_pages — see the note above.
}

void PreferencesWindow::add_locale_section() {
    auto* scrolled = Gtk::make_managed<Gtk::ScrolledWindow>();
    auto* box = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::VERTICAL, 8);
    box->set_margin(12);

    auto* title = Gtk::make_managed<Gtk::Label>("");
    localize(*title, [title]() { title->set_markup(markup_tr("<b>Language / Locale</b>")); });
    title->set_halign(Gtk::Align::START);
    box->append(*title);

    auto locales = m_bridge->get_available_locales();
    std::string current = m_bridge->get_locale();

    std::vector<Glib::ustring> names;
    guint selected_idx = 0;
    for (size_t i = 0; i < locales.size(); i++) {
        names.push_back(locales[i].display_name + " (" + locales[i].code + ")");
        if (locales[i].code == current) {
            selected_idx = static_cast<guint>(i);
        }
    }

    auto list = Gtk::StringList::create(names);
    auto* dropdown = Gtk::make_managed<Gtk::DropDown>(list);
    dropdown->set_selected(selected_idx);
    box->append(*dropdown);

    dropdown->property_selected().signal_changed().connect([this, dropdown, locales]() {
        guint idx = dropdown->get_selected();
        if (idx >= locales.size()) return;
        m_bridge->set_locale(locales[idx].code);
#ifdef ENABLE_NLS
        // RFC 0003 "two layers, one locale": switching the engine's locale
        // also switches the gettext LC_MESSAGES category so the chrome
        // follows. The rebuild and m_language_changed pick up the new strings.
        // gettext's name for it: zh_CN where the engine says zh-CN.
        std::string language = locales[idx].code;
        std::replace(language.begin(), language.end(), '-', '_');
#ifdef _WIN32
        _putenv_s("LANGUAGE", language.c_str());
#else
        setenv("LANGUAGE", language.c_str(), 1);
#endif
        setlocale(LC_ALL, locales[idx].code.c_str());
#ifdef LC_MESSAGES
        // gettext ignores LANGUAGE while the messages locale is "C" (or
        // C.UTF-8), so that one category gets a real locale. Numbers and the
        // character set stay as they were.
        const char* messages = setlocale(LC_MESSAGES, nullptr);
        if (!messages || messages[0] == 'C' || std::string(messages) == "POSIX") {
            if (!setlocale(LC_MESSAGES, (language + ".UTF-8").c_str())) setlocale(LC_MESSAGES, "en_US.UTF-8");
        }
#endif
        // Makes gettext forget the strings it looked up in the old language.
        textdomain(textdomain(nullptr));
#endif
        rebuild_sections();
        m_language_changed.emit();
    });

    scrolled->set_child(*box);
    m_stack.add(*scrolled, "locale");
    localize(*scrolled, [this, scrolled]() { m_stack.get_page(*scrolled)->set_title(_("Locale")); });
}

void PreferencesWindow::add_privacy_section() {
    auto* scrolled = Gtk::make_managed<Gtk::ScrolledWindow>();
    auto* box = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::VERTICAL, 8);
    box->set_margin(12);

    auto* title = Gtk::make_managed<Gtk::Label>("");
    localize(*title, [title]() { title->set_markup(markup_tr("<b>Privacy</b>")); });
    title->set_halign(Gtk::Align::START);
    box->append(*title);

    auto* blurb = Gtk::make_managed<Gtk::Label>();
    localize(*blurb, [blurb]() {
        blurb->set_text(
            _("Dasher collects anonymous usage analytics and crash reports to understand how the app is used and to "
              "fix bugs. No typed text, clipboard contents, or personal information is ever collected."));
    });
    blurb->set_halign(Gtk::Align::START);
    blurb->set_wrap(true);
    blurb->set_xalign(0.0f);
    box->append(*blurb);

    auto* opt_in = Gtk::make_managed<Gtk::CheckButton>();
    localize(*opt_in, [opt_in]() { opt_in->set_label(_("Share anonymous analytics and crash reports")); });
    opt_in->set_active(m_analytics.opted_in());
    box->append(*opt_in);

    auto* reset_btn = Gtk::make_managed<Gtk::Button>();
    localize(*reset_btn, [reset_btn]() { reset_btn->set_label(_("Reset analytics ID")); });
    reset_btn->set_halign(Gtk::Align::START);
    reset_btn->set_sensitive(false);
    box->append(*reset_btn);

    // RFC 0017: update check opt-out (only shown for self-managed builds —
    // Flatpak/store builds skip the check entirely).
    if (!UpdateChecker::is_managed_build()) {
        auto* update_row = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 8);
        update_row->set_margin_top(4);
        update_row->set_margin_bottom(4);
        auto* update_label = Gtk::make_managed<Gtk::Label>();
        localize(*update_label, [update_label]() { update_label->set_text(_("Check for updates")); });
        update_label->set_halign(Gtk::Align::START);
        update_label->set_hexpand(true);
        update_row->append(*update_label);
        auto* update_switch = Gtk::make_managed<Gtk::Switch>();
        update_switch->set_active(load_update_check_pref());
        update_switch->set_valign(Gtk::Align::CENTER);
        update_row->append(*update_switch);
        update_switch->property_active().signal_changed().connect([this, update_switch]() {
            ui::UiSettings settings = ui::UiSettings::load();
            settings.set_update_checks_enabled(update_switch->get_active());
            settings.save();
        });
        box->append(*update_row);
    }

    opt_in->signal_toggled().connect([this, opt_in, reset_btn]() {
        bool on = opt_in->get_active();
        m_analytics.set_opted_in(on);
        m_analytics.set_prompt_shown(true);
        m_analytics.save();
        analytics::AnalyticsClient::instance().set_opted_in(on);
        reset_btn->set_sensitive(on);
        if (on) {
            // Materialise the anonymous id and record the consent event.
            analytics::AnalyticsClient::instance().init(m_analytics);
            analytics::AnalyticsClient::instance().capture("analytics_opted_in");
        }
    });

    reset_btn->signal_clicked().connect([this]() {
        m_analytics.reset_anonymous_id();
        analytics::AnalyticsClient::instance().init(m_analytics);
        analytics::AnalyticsClient::instance().capture("analytics_id_reset");
    });

    // Reset every ENGINE parameter to its built-in default (dasher_reset_settings,
    // DasherCore v0.1.6+; mirrors DasherApple #18 / Dasher-Windows). Scoped name:
    // this does not touch GTK-side state (analytics opt-in/ID, dwell-to-click,
    // canvas font). Irreversible + persists immediately, so confirm first —
    // dwell-to-click makes accidental activation a real risk for our users
    // (review feedback on #41).
    auto* settings_reset_btn = Gtk::make_managed<Gtk::Button>();
    localize(*settings_reset_btn,
             [settings_reset_btn]() { settings_reset_btn->set_label(_("Reset engine settings to defaults")); });
    settings_reset_btn->set_halign(Gtk::Align::START);
    box->append(*settings_reset_btn);

    settings_reset_btn->signal_clicked().connect([this]() {
        auto dialog = Gtk::AlertDialog::create(_("Reset all engine settings to their built-in defaults?"));
        dialog->set_detail("Speed, alphabet, language model, colours and input options return to "
                           "their defaults. This takes effect immediately and cannot be undone. "
                           "Your analytics choice and accessibility options on this screen are "
                           "not affected.");
        dialog->set_buttons({"_Cancel", "_Reset"});
        dialog->set_default_button(0);
        dialog->set_cancel_button(0);
        dialog->choose(*this, [this, dialog](const Glib::RefPtr<Gio::AsyncResult>& result) {
            // Index into set_buttons; -1 (dismissed) also means cancel.
            if (dialog->choose_finish(result) != 1) return;
            m_bridge->reset_settings();
            rebuild_sections();
            // The rebuild created fresh appearance widgets; sync them to the
            // engine's reset palette now that sections exist again.
            if (auto* palette = dynamic_cast<SyncedColorDropdown*>(m_reset_color_chooser)) {
                palette->update_from_bridge();
            }
            OnSettingsReset.emit();
            analytics::AnalyticsClient::instance().capture("settings_reset_defaults");
        });
    });

    // RFC 0016: the app version, so support conversations can start from
    // "which build are you on?". Same constant the crash reporter sends, so
    // the UI can never disagree with telemetry. Interim home: bottom of the
    // Privacy tab, pending the About section (RFC 0006).
#ifndef DASHER_GTK_VERSION
#define DASHER_GTK_VERSION "0.0.0-dev"
#endif
    auto* version_label = Gtk::make_managed<Gtk::Label>();
    localize(*version_label,
             [version_label]() { version_label->set_text(std::string(_("Dasher ")) + DASHER_GTK_VERSION); });
    version_label->set_halign(Gtk::Align::START);
    version_label->set_margin_top(12);
    version_label->add_css_class("dim-label");
    box->append(*version_label);

    scrolled->set_child(*box);
    m_stack.add(*scrolled, "privacy");
    localize(*scrolled, [this, scrolled]() { m_stack.get_page(*scrolled)->set_title(_("Privacy")); });
}
