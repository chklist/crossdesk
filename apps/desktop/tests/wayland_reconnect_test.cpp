#include <cassert>
#include <cmath>
#include <string>

#include "common/shared_cursor_state.h"
#include "gui/features/input/remote_mouse_buttons.h"
#include "platform/linux/common/wayland_portal_shared.h"
#include "platform/linux/input/mouse/wayland_pointer_motion.h"

namespace {
using namespace crossdesk;

void TestSharedPortalLifetime() {
  // The shared registry stores an opaque handle. No D-Bus traffic is needed.
  int token;
  SharedWaylandPortalSessionInfo capture;
  capture.connection = reinterpret_cast<DBusConnection*>(&token);
  capture.session_handle = "/session/1";
  capture.stream = {41, 1920, 1080, 1.25};
  SharedWaylandPortalSessionInfo mouse;
  assert(!AcquireSharedWaylandPortalSession(true, &mouse));
  assert(PublishSharedWaylandPortalSession(capture));
  assert(!AcquireSharedWaylandPortalSession(true, &mouse));
  capture.pointer_granted = true;
  assert(PublishSharedWaylandPortalSession(capture));
  assert(AcquireSharedWaylandPortalSession(true, &mouse));
  assert(mouse.stream.id == 41 && mouse.stream.absolute_scale == 1.25);

  DBusConnection* close = nullptr;
  std::string session;
  assert(ReleaseSharedWaylandPortalSession(&close, &session));
  assert(!close && session.empty());
  capture.session_handle = "/session/2";
  assert(!PublishSharedWaylandPortalSession(capture));
  assert(ReleaseSharedWaylandPortalSession(&close, &session));
  assert(close == capture.connection && session == "/session/1");
  assert(!AcquireSharedWaylandPortalSession(true, &mouse));
  assert(PublishSharedWaylandPortalSession(capture));
  assert(ReleaseSharedWaylandPortalSession(&close, &session));
  assert(close == capture.connection && session == "/session/2");
}

void TestRevokedInput() {
  RemoteMouseButtons buttons;
  int sent = 0;
  auto send = [&] { ++sent; return InputOutcome::applied; };
  assert(buttons.Apply("old", MouseFlag::left_down, send) == InputOutcome::applied);
  assert(buttons.Apply("new", MouseFlag::left_down, send) == InputOutcome::ignored);
  buttons.SetEnabled(false);
  assert(buttons.Apply("new", MouseFlag::left_down, send) == InputOutcome::ignored);
  buttons.SetEnabled(true);
  assert(buttons.Apply("old", MouseFlag::left_up, send) == InputOutcome::ignored);
  assert(buttons.Apply("new", MouseFlag::left_down, send) == InputOutcome::applied);
  assert(buttons.Apply("old", MouseFlag::left_up, send) == InputOutcome::ignored);
  assert(buttons.Apply("new", MouseFlag::left_up, send) == InputOutcome::applied);
  assert(sent == 3);
}

void TestCursorUpdates() {
  int display;
  SharedCursorState state;
  PublishSharedCursorState(CursorRenderMode::separate, RemoteCursorShape::text,
                           {&display, 0.25f, 0.5f});
  assert(GetSharedCursorState(&state) && state.visible);
  const auto generation = state.generation;
  UpdateSharedCursorPosition({&display, 0.75f, 0.5f});
  assert(GetSharedCursorState(&state) && state.generation > generation);
  assert(state.position.display_handle == &display && state.position.x == 0.75f);
  assert(state.shape == RemoteCursorShape::text);
  UpdateSharedCursorPosition({});
  assert(GetSharedCursorState(&state) && !state.position.display_handle);
  PublishSharedCursorState(CursorRenderMode::hidden, RemoteCursorShape::none);
  UpdateSharedCursorPosition({&display, 0.5f, 0.5f});
  assert(GetSharedCursorState(&state) && !state.visible && !state.position.display_handle);
  ClearSharedCursorState();
  assert(!GetSharedCursorState(&state));
}

void TestScaledClicks() {
  constexpr int width = 1920, height = 1080;
  for (double scale : {1.0, 1.25, 1.5, 2.0}) {
    double x = 0, y = 0;
    int anchors = 0, deltas = 0;
    auto absolute = [&](double ax, double ay) {
      assert(ax >= 0 && ay >= 0 && ax < width && ay < height);
      ++anchors;
      x = ax / scale;
      y = ay / scale;
      return true;
    };
    auto relative = [&](double dx, double dy) {
      ++deltas;
      x += dx;
      y += dy;
      return true;
    };
    const auto edge = WaylandPointerPosition::FromNormalized(1, 1, width, height, scale);
    assert(edge.Send(width, height, scale, nullptr, true, false, absolute, relative));
    assert(anchors == 1 && deltas == (scale > 1 ? 1 : 0));
    assert(std::abs(x * scale - (width * scale - 1)) < 1e-6);
    assert(std::abs(y * scale - (height * scale - 1)) < 1e-6);

    const auto top = WaylandPointerPosition::FromNormalized(1, 0, width, height, scale);
    if (scale > 1) {
      assert(top.Send(width, height, scale, &edge, true, true, absolute, relative));
      assert(anchors == 1 && std::abs(y) < 1e-6);
      auto refused = [](double, double) { return false; };
      assert(edge.Send(width, height, scale, &top, true, false, refused, relative));
      assert(!edge.Send(width, height, scale, nullptr, true, false, refused, relative));
      assert(!edge.Send(width, height, scale, &top, true, false, absolute, refused));
      const auto inside = WaylandPointerPosition::FromNormalized(0.1, 0.1, width, height, scale);
      assert(!inside.Send(width, height, scale, &edge, true, false, refused, relative));
    }
  }
}
}  // namespace

int main() {
  TestSharedPortalLifetime();
  TestRevokedInput();
  TestCursorUpdates();
  TestScaledClicks();
}
