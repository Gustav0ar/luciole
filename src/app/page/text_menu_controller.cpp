#include "app/page/text_menu_controller.h"

#include "app/page/page_context.h"
#include "clipboard/text_clipboard.h"
#include "config/keybinds.h"
#include "config/settings.h"
#include "core/deferred_call.h"
#include "core/ui_phase.h"
#include "platform/desktop_integration.h"
#include "render/animation/animation_manager.h"
#include "render/render_context.h"
#include "render/scene/input_area.h"
#include "ui/builders.h"
#include "ui/controls/context_menu.h"
#include "ui/controls/input.h"
#include "ui/controls/scroll_view.h"
#include "ui/palette.h"
#include "ui/style.h"
#include "ui/text_edit_menu.h"
#include "wayland/popup_surface.h"
#include "wayland/wayland_connection.h"
#include "xdg-shell-client-protocol.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <memory>
#include <utility>

namespace {

  Input* fieldAt(const InputArea* area) {
    if (area == nullptr) {
      return nullptr;
    }
    if (auto* field = dynamic_cast<Input*>(area->textInputClient())) {
      return field;
    }
    // The clear button is an area of its own inside the field.
    return dynamic_cast<Input*>(area->parent());
  }

  // Returns false once `area` is destroyed.
  std::function<bool()> aliveCheck(InputArea& area) {
    const auto alive = std::make_shared<bool>(true);
    auto owner = std::make_shared<int>(0);
    area.observeDestruction(owner, [alive](InputArea*) { *alive = false; });
    // The observer is only registered while `owner` lives.
    return [alive, owner = std::move(owner)] { return *alive; };
  }

} // namespace

TextMenuController::TextMenuController(
    PageContext& page, WaylandConnection& connection, RenderContext& renderer, AnimationManager& animations
)
    : m_page(page), m_connection(connection), m_renderer(renderer), m_animations(animations) {}

TextMenuController::~TextMenuController() { close(); }

bool TextMenuController::press(InputDispatcher& input, float x, float y, const PointerEvent& event) {
  auto* area = input.inputAreaAt(x, y);
  auto* field = fieldAt(area);
  if (field == nullptr) {
    return false;
  }
  // Consumed even without a menu, so the page's other right-press handlers don't get it.
  if (m_page.choosing() || !m_page.popupAvailable()) {
    return true;
  }
  auto* fieldArea = field->inputArea();
  const auto selection = field->textInputState();
  const auto accepted = fieldArea->acceptedButtons();
  const auto alive = aliveCheck(*fieldArea);
  if (area == fieldArea) {
    // shortcut: Input has no context-menu hook, so the right button is enabled for one press to focus the field and
    // move the caret.
    fieldArea->setAcceptedButtons(accepted | InputArea::buttonMask(BTN_RIGHT));
    input.pointerButton(x, y, BTN_RIGHT, true, event.serial, event.time, event.touch);
    input.cancelPointerCapture();
  } else {
    // The clear button takes no right press.
    input.setFocus(fieldArea);
  }
  // Focusing can destroy the field along with its container.
  if (!alive()) {
    return true;
  }
  fieldArea->setAcceptedButtons(accepted);
  if (input.focusedArea() != fieldArea) {
    return true;
  }
  luciole::keepTextSelection(*field, selection);
  open(*field, input, x, y, event);
  return true;
}

void TextMenuController::open(Input& field, InputDispatcher& input, float x, float y, const PointerEvent& event) {
  close();
  const bool dialog = &input == &m_page.popupDispatcher();
  auto* parent = dialog ? m_page.popupSurface() : nullptr;
  if (dialog && parent == nullptr) {
    return;
  }
  auto entries = luciole::textEditEntries(field);
  const bool compact = m_page.settings().compactMenus;
  const float height =
      std::min(ContextMenuControl::preferredHeight(entries, entries.size(), 1.0F, compact), m_page.popupMaxHeight());
  auto& renderer = (dialog ? parent->renderTarget() : m_page.surface().renderTarget()).renderer();
  const float width = std::ceil(ContextMenuControl::preferredWidth(renderer, entries, 1.0F, false, compact, !compact));

  auto menu = std::make_unique<ContextMenuControl>();
  m_menu = menu.get();
  m_menu->setCompact(compact);
  m_menu->setBodyText(!compact);
  m_menu->setMaxVisible(entries.size());
  m_menu->setMenuWidth(width);
  m_menu->setEntries(std::move(entries));

  const auto alive = aliveCheck(*field.inputArea());
  auto* clipboard = &m_page.clipboard();
  m_menu->setOnActivate([this, &field, clipboard, alive](const ContextMenuControlEntry& entry) {
    // Queued ahead of dismiss()'s close: the clipboard needs a recent input serial.
    DeferredCall::callLater([&field, clipboard, alive, id = entry.id] {
      if (alive()) {
        luciole::runTextEdit(field, static_cast<luciole::TextEdit>(id), *clipboard, alive);
      }
    });
    dismiss();
  });

  auto scroll =
      ui::scrollView({.viewportPaddingH = 0.0F, .viewportPaddingV = 0.0F, .fillWidth = true, .flexGrow = 1.0F});
  scroll->content()->addChild(std::move(menu));
  m_root = ui::column(
      {.fill = colorSpecFromRole(ColorRole::SurfaceContainerHigh), .styleRadius = Style::radiusLg}, std::move(scroll)
  );
  m_root->setAnimationManager(&m_animations);

  m_surface = std::make_unique<PopupSurface>(m_connection);
  m_surface->setRenderContext(&m_renderer);
  m_surface->setAnimationManager(&m_animations);
  m_surface->setDismissedCallback([this] { dismiss(); });
  m_surface->setPrepareFrameCallback([this](bool, bool) {
    if (m_surface && m_renderer.makeCurrent(m_surface->renderTarget())) {
      UiPhaseScope phase(UiPhase::Layout);
      m_root->arrange(
          m_surface->renderTarget().renderer(),
          {0, 0, static_cast<float>(m_surface->width()), static_cast<float>(m_surface->height())}
      );
    }
  });
  m_surface->setSceneRoot(m_root.get());
  m_dispatcher.setSceneRoot(m_root.get());
  m_dispatcher.setCursorShapeCallback([this](std::uint32_t serial, std::uint32_t shape) {
    m_connection.extension<luciole::DesktopIntegration>().setCursorShape(serial, shape);
  });
  m_surface->setConfigureCallback([this](std::uint32_t, std::uint32_t) { m_surface->requestLayout(); });
  const PopupSurfaceConfig config{
      .anchorX = static_cast<std::int32_t>(x),
      .anchorY = static_cast<std::int32_t>(y),
      .anchorWidth = 1,
      .anchorHeight = 1,
      .width = static_cast<std::uint32_t>(width),
      .height = static_cast<std::uint32_t>(std::ceil(height)),
      .anchor = XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT,
      .gravity = XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT,
      .constraintAdjustment = XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X
          | XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_Y
          | XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_Y,
      .serial = event.serial,
      .grab = true,
  };
  if (!m_surface->initializeAsChild(
          dialog ? parent->xdgSurface() : m_page.surface().xdgSurface(),
          m_connection.outputForSurface(m_page.surface().wlSurface()), config
      )) {
    close();
  }
}

void TextMenuController::close() {
  m_closePending = false;
  m_dispatcher.setSceneRoot(nullptr);
  if (m_surface) {
    m_surface->setSceneRoot(nullptr);
  }
  m_root.reset();
  m_menu = nullptr;
  m_surface.reset();
}

void TextMenuController::dismiss() {
  if (std::exchange(m_closePending, true)) {
    return;
  }
  DeferredCall::callLater([this, lifetime = std::weak_ptr<int>(m_lifetime)] {
    if (!lifetime.expired() && m_closePending) {
      close();
    }
  });
}

bool TextMenuController::owns(const wl_surface* surface) const {
  return m_surface && m_surface->wlSurface() == surface;
}

bool TextMenuController::pointer(const PointerEvent& event) {
  if (!m_surface) {
    return false;
  }
  if (event.surface != m_surface->wlSurface()) {
    // Swallow the press, as native menus do.
    if (event.type == PointerEvent::Type::Button && event.pressed) {
      close();
      return true;
    }
    return false;
  }
  const auto x = static_cast<float>(event.sx), y = static_cast<float>(event.sy);
  switch (event.type) {
  case PointerEvent::Type::Enter:
    m_dispatcher.pointerEnter(x, y, event.serial);
    break;
  case PointerEvent::Type::Leave:
    m_dispatcher.pointerLeave();
    break;
  case PointerEvent::Type::Motion:
    m_dispatcher.pointerMotion(x, y, event.serial);
    break;
  case PointerEvent::Type::Button:
    m_dispatcher.pointerButton(x, y, event.button, event.pressed, event.serial, event.time, event.touch);
    break;
  case PointerEvent::Type::Axis:
    m_dispatcher.pointerAxis(
        x, y, event.axis, event.axisSource, event.axisValue, event.axisDiscrete, event.axisValue120, event.axisLines,
        event.axisGestureSerial
    );
    break;
  }
  return true;
}

bool TextMenuController::key(const KeyboardEvent& event) {
  if (!m_surface) {
    return false;
  }
  if (!event.pressed || event.preedit) {
    return true;
  }
  using K = luciole::KeybindCommand;
  const bool up = luciole::keybindMatches(K::MoveUp, event.sym, event.modifiers);
  if (luciole::keybindMatches(K::Cancel, event.sym, event.modifiers)) {
    dismiss();
  } else if (luciole::keybindMatches(K::Validate, event.sym, event.modifiers)) {
    if (m_menu->highlightedIndex() >= m_menu->entryCount()) {
      (void)m_menu->moveHighlight(1);
    }
    (void)m_menu->activateHighlighted();
  } else if (up || luciole::keybindMatches(K::MoveDown, event.sym, event.modifiers)) {
    (void)m_menu->moveHighlight(up ? -1 : 1);
    m_surface->requestLayout();
  }
  return true;
}
