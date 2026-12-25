#pragma once

#include "render/scene/input_dispatcher.h"
#include "ui/controls/context_menu.h"

#include <cstdint>
#include <memory>

struct KeyboardEvent;
struct PointerEvent;
struct wl_surface;
class AnimationManager;
class Flex;
class Input;
class PageContext;
class PopupSurface;
class RenderContext;
class WaylandConnection;

// Cut/Copy/Paste/Select All menu for text fields. It opens as a child of the surface that holds the field, so it
// works inside a dialog without replacing it.
class TextMenuController {
public:
  TextMenuController(
      PageContext& page, WaylandConnection& connection, RenderContext& renderer, AnimationManager& animations
  );
  ~TextMenuController();

  // True when the right press at (x, y) of `input`'s scene landed on a field, even if no menu could open.
  bool press(InputDispatcher& input, float x, float y, const PointerEvent& event);
  // True when the open menu consumed the event, including an outside press that only closes it.
  bool pointer(const PointerEvent& event);
  // The open menu swallows all keys.
  bool key(const KeyboardEvent& event);
  bool owns(const wl_surface* surface) const;
  bool isOpen() const noexcept { return m_surface != nullptr; }
  // Must be called before the dialog under the menu is destroyed.
  void close();

private:
  void open(Input& field, InputDispatcher& input, float x, float y, const PointerEvent& event);
  // Deferred close(), safe to call from the menu's own callbacks.
  void dismiss();

  PageContext& m_page;
  WaylandConnection& m_connection;
  RenderContext& m_renderer;
  AnimationManager& m_animations;
  std::unique_ptr<PopupSurface> m_surface;
  std::unique_ptr<Flex> m_root;
  ContextMenuControl* m_menu = nullptr;
  InputDispatcher m_dispatcher;
  bool m_closePending = false;
  std::shared_ptr<int> m_lifetime = std::make_shared<int>(0);
};
