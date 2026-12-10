// Unit tests for DwellClickHandler — the dwell-to-click input helper used for
// hands-light / switch-free access. These cover the deterministic geometry,
// input clamping and state-machine behaviour. The single timing case uses a
// real short wait because the handler reads steady_clock directly.
// On Windows, doctest's DOCTEST_CONFIG_IMPLEMENT drags in <windows.h>, whose
// macros collide with glibmm (e.g. Glib::IOChannel::read), breaking the gtkmm
// headers with cascading C2059/C3646 errors. Parse the glibmm/gtkmm headers
// first so they compile cleanly, then bring in the doctest implementation.
#include <glibmm/init.h>
#include <glibmm/main.h>

#include "Input/DwellClickHandler.h"

#include <chrono>
#include <thread>

#define DOCTEST_CONFIG_IMPLEMENT
#include <doctest/doctest.h>

TEST_CASE("duration is clamped to a 100ms floor") {
    DwellClickHandler h;
    CHECK(h.get_duration_ms() == 800); // default
    h.set_duration_ms(50);
    CHECK(h.get_duration_ms() == 100);
    h.set_duration_ms(1000);
    CHECK(h.get_duration_ms() == 1000);
}

TEST_CASE("radius is clamped to a 1.0 floor") {
    DwellClickHandler h;
    h.set_radius(0.0f);
    CHECK(h.get_radius() == doctest::Approx(1.0f));
    h.set_radius(25.0f);
    CHECK(h.get_radius() == doctest::Approx(25.0f));
}

TEST_CASE("a disabled handler never tracks or activates") {
    DwellClickHandler h;
    CHECK_FALSE(h.get_enabled());
    h.on_pointer_move(10.0f, 10.0f);
    CHECK_FALSE(h.is_active());
    CHECK(h.get_progress() == doctest::Approx(0.0f));
}

TEST_CASE("first move after enabling starts a dwell at that point") {
    DwellClickHandler h;
    h.set_enabled(true);
    h.on_pointer_move(10.0f, 20.0f);
    CHECK(h.is_active());
    CHECK(h.get_center_x() == doctest::Approx(10.0f));
    CHECK(h.get_center_y() == doctest::Approx(20.0f));
}

TEST_CASE("movement within the radius keeps the dwell centre") {
    DwellClickHandler h;
    h.set_enabled(true);
    h.set_radius(20.0f);
    h.on_pointer_move(0.0f, 0.0f); // start dwell at the origin
    h.on_pointer_move(5.0f, 5.0f); // ~7.07px, inside the 20px radius
    CHECK(h.get_center_x() == doctest::Approx(0.0f));
    CHECK(h.get_center_y() == doctest::Approx(0.0f));
}

TEST_CASE("movement beyond the radius restarts the dwell at the new point") {
    DwellClickHandler h;
    h.set_enabled(true);
    h.set_radius(20.0f);
    h.on_pointer_move(0.0f, 0.0f);
    h.on_pointer_move(100.0f, 0.0f); // 100px, outside the 20px radius
    CHECK(h.get_center_x() == doctest::Approx(100.0f));
    CHECK(h.get_center_y() == doctest::Approx(0.0f));
}

TEST_CASE("movement exactly at the radius does not restart the dwell") {
    // The reset uses a strict '>' comparison, so a point on the boundary holds.
    DwellClickHandler h;
    h.set_enabled(true);
    h.set_radius(10.0f);
    h.on_pointer_move(0.0f, 0.0f);
    h.on_pointer_move(10.0f, 0.0f); // distance == radius, not greater
    CHECK(h.get_center_x() == doctest::Approx(0.0f));
}

TEST_CASE("disabling cancels an in-progress dwell") {
    DwellClickHandler h;
    h.set_enabled(true);
    h.on_pointer_move(0.0f, 0.0f);
    REQUIRE(h.is_active());
    h.set_enabled(false);
    CHECK_FALSE(h.is_active());
}

TEST_CASE("no click is emitted before the dwell duration elapses") {
    DwellClickHandler h;
    int clicks = 0;
    h.signal_dwell_click().connect([&clicks]() { ++clicks; });
    h.set_enabled(true);
    h.set_duration_ms(100);
    h.on_pointer_move(0.0f, 0.0f);
    h.on_frame(); // ~0ms elapsed
    CHECK(clicks == 0);
}

TEST_CASE("a click is emitted once the dwell duration elapses") {
    DwellClickHandler h;
    int clicks = 0;
    h.signal_dwell_click().connect([&clicks]() { ++clicks; });
    h.set_enabled(true);
    h.set_duration_ms(100);
    h.on_pointer_move(0.0f, 0.0f);
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    h.on_frame();
    CHECK(clicks == 1);
    CHECK_FALSE(h.is_active()); // the handler latches after firing
}

TEST_CASE("turning dwell off and on during a press does not start a second press") {
    // The 150 ms release timer of a press is still pending when dwell is
    // toggled. A second press must wait for it: it would replace the tracked
    // timer, and the first timer would then release the second press early
    // and could outlive the handler.
    DwellClickHandler h;
    int clicks = 0;
    int unclicks = 0;
    h.signal_dwell_click().connect([&clicks]() { ++clicks; });
    h.signal_dwell_unclick().connect([&unclicks]() { ++unclicks; });
    h.set_enabled(true);
    h.set_duration_ms(100);
    h.on_pointer_move(0.0f, 0.0f);
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    h.on_frame();
    REQUIRE(clicks == 1);

    h.set_enabled(false);
    h.set_enabled(true);
    h.on_pointer_move(0.0f, 0.0f);
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    h.on_frame(); // a full dwell later, but the first press is not released yet
    CHECK(clicks == 1);
    CHECK(unclicks == 0);

    // Let the release timer fire: one release for the one press.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (unclicks == 0 && std::chrono::steady_clock::now() < deadline) {
        Glib::MainContext::get_default()->iteration(false);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(unclicks == 1);
    CHECK(clicks == 1);

    // Released: the next move starts a dwell again.
    h.on_pointer_move(0.0f, 0.0f);
    CHECK(h.is_active());
}

int main(int argc, char** argv) {
    Glib::init(); // on_frame() schedules an unclick via Glib::signal_timeout()
    doctest::Context context;
    context.applyCommandLine(argc, argv);
    return context.run();
}
